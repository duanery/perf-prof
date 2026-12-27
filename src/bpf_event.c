// SPDX-License-Identifier: GPL-2.0
/*
 * BPF event sources.
 *
 * Every src/bpf-skel/xxx.bpf.c listed as 'xxx.event.o' in src/bpf-skel/Build
 * is compiled into a skeleton, and bpf_event.tmpl.c registers that skeleton
 * here from a constructor. The source is then the event `bpf:xxx', which
 * tep.c turns into a struct tp like any tracepoint.
 *
 * What a source must follow (see also docs/bpf_event_filter.md):
 *
 *  - Output through the `perf_events' map (bpf-skel/perf_output.bpf.h), and
 *    always the whole event struct: an expression reads the raw data at BTF
 *    offsets without bounds checks.
 *  - Define its filter with DEFINE_EXPR_FILTER(struct T): T is the event, and
 *    the only place its layout is read from.
 *  - Members are scalars or arrays of scalars. Bitfields, nested structs and
 *    pointers are listed by help, but no expression can reach them.
 *  - tp/ programs must return 1, or the tracepoint stops reaching the other
 *    perf users; prefer raw_tp/.
 *  - Describe itself with BPF_EVENT_DESC("...") (bpf-skel/bpf_event.bpf.h).
 *
 * The perf_events map and the description are members of the skeleton, and
 * bpf_event.tmpl.c fails to compile without them.
 *
 * Everything here about a source is read from the opened skeleton, without
 * loading it, so list and help work unprivileged.
 *
 * A source can also be a module: `make M=dir' builds dir/xxx.bpf.c
 * and the same bpf_event.tmpl.c into dir/xxx.event.so (build/Makefile.bpf-event),
 * loaded with dlopen() the first time the registry is queried. Its
 * constructors register it just as above; libbpf and the two register
 * functions are exported to it by perf-prof (perf-prof-dynamic-list, and
 * lib/bpf/libbpf.map as a dynamic list in Build.bin).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <limits.h>
#include <unistd.h>
#include <dirent.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/stat.h>
#include <sys/eventfd.h>
#include <sys/syscall.h>
#include <pwd.h>
#include <grp.h>
#include <monitor.h>
#include <expr.h>
#include <bpf_event.h>

#include <bpf/libbpf.h>
#include <bpf/btf.h>
#include <bpf/bpf.h>
#include <linux/bpf_disasm.h>
#include <perf/evsel.h>
#include <perf/cpumap.h>
#include <perf/threadmap.h>
#include <bpf_expr_filter.h>
#include <bpf-skel/bpf_event.bpf.h>

/* ---- structures ---- */
#define BPF_EVENT_MODULE_SUFFIX ".event.so"

struct bpf_event_source {
    struct bpf_event_source *next;      /* registry, sorted by name */
    const char *name;
    const char *module;                 /* the path of its .event.so, NULL if built in */
    const struct bpf_event_skel *skel;
    const struct bpf_event_ops *ops;

    /* Parsed on first use, kept until exit. */
    bool parsed;
    int err;
    bool iter;                          /* a BPF iterator source (BPF_TRACE_ITER) */
    void *s;                            /* opened, never loaded: owns the BTF */
    struct btf *btf;
    int type_id;                        /* the event struct */
    int size;
    const char *desc;                   /* in the rodata of the opened object */
    struct global_var_declare *fields;
};

struct bpf_event_pending_ops {
    struct bpf_event_pending_ops *next;
    const char *name;
    const char *module;
    const struct bpf_event_ops *ops;
};

/* A loaded .event.so. Never unloaded: its sources point into it until exit. */
struct bpf_event_module {
    struct bpf_event_module *next;
    char *path;                         /* realpath() */
};

struct bpf_event {
    struct bpf_event_source *src;
    struct bpf_event_scope scope;       /* own copy: cpus and tgids copied */
    struct perf_evsel *evsel;           /* not owned, see bpf_event_new() */
    void *s;                            /* the skeleton, once started */
    void *src_ev;                       /* pointer returned by ops->new(); corresponds
                                         * one-to-one with this struct bpf_event; NULL if
                                         * the source has no new */
    struct prof_dev *dev;               /* the device this event belongs to */
    u64 iter_period;                    /* iter source: ns; 0 = one-shot, >0 = periodic */
    u64 next_row;                       /* simple format: row of the next event printed */

    /* Iterator source state, owned by the module's reader worker. */
    struct bpf_link *iter_link;
    int iter_fd;
    int iter_state;                     /* enum bpf_iter_read_state */
    int iter_result;                    /* bytes read, or negative errno */
    size_t iter_k;                      /* token bytes requested per read */
    char *iter_tokbuf;
    bool iter_stopped;
    bool iter_closed;
    struct list_head iter_node;         /* worker ready/done list */
    struct timer iter_timer;            /* periodic source: delay to the next round */
    bool iter_timer_inited;
    struct prof_dev_hook iter_start_hook;   /* prof_dev enable hook */
    struct prof_dev_hook iter_stop_hook;    /* prof_dev disable hook */
};

enum bpf_iter_read_state {
    ITER_READ_IDLE = 0,
    ITER_READ_QUEUED,                   /* on worker.ready */
    ITER_READ_RUNNING,                  /* the worker is in read() */
    ITER_READ_DONE,                     /* on worker.done */
};

/*
 * The one iterator reader thread of the process. Created by the first iter
 * bpf_event_new() (a per-task evsel needs its tid before perf_evlist__open())
 * and kept until exit. The worker only does read(); the main thread submits
 * reads and handles their completions through the notify eventfd.
 */
struct bpf_iter_worker {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    pid_t tid;
    bool tid_ready;
    bool started;
    int notify_fd;
    struct list_head ready;             /* ITER_READ_QUEUED */
    struct list_head done;              /* ITER_READ_DONE */
    struct bpf_event *in_flight;        /* ITER_READ_RUNNING, at most one globally */
    bool release;                       /* main thread processed the completion */
};

static struct bpf_iter_worker iter_worker = {
    .lock = PTHREAD_MUTEX_INITIALIZER,
    .cond = PTHREAD_COND_INITIALIZER,
    .notify_fd = -1,
};

static struct bpf_event_source *sources;
static struct bpf_event_pending_ops *pending_ops;
static struct bpf_event_module *modules;
/* The module being dlopen()ed, whose constructors are registering; NULL for perf-prof's own. */
static const char *loading;

static struct bpf_event_source *source_lookup(const char *name);

/* ---- registration ---- */
static bool abi_ok(const char *name, int abi)
{
    if (abi == BPF_EVENT_ABI)
        return true;
    fprintf(stderr, "bpf:%s: %s is built for BPF event ABI %d, perf-prof has %d, rebuild it\n",
            name, loading ? : "perf-prof", abi, BPF_EVENT_ABI);
    return false;
}

void bpf_event_register(const char *name, const struct bpf_event_skel *skel, int abi)
{
    struct bpf_event_source *src, **p;

    if (!abi_ok(name, abi))
        return;
    src = source_lookup(name);
    if (src) {
        fprintf(stderr, "bpf:%s: already registered by %s, the one of %s is ignored\n",
                name, src->module ? : "perf-prof", loading ? : "perf-prof");
        return;
    }

    src = calloc(1, sizeof(*src));
    if (!src)
        return;
    src->name = name;
    src->module = loading;
    src->skel = skel;

    for (p = &sources; *p && strcmp((*p)->name, name) < 0; p = &(*p)->next)
        ;
    src->next = *p;
    *p = src;
}

void bpf_event_register_ops(const char *name, const struct bpf_event_ops *ops, int abi)
{
    struct bpf_event_pending_ops *pend;

    if (!abi_ok(name, abi))
        return;
    pend = malloc(sizeof(*pend));
    if (!pend)
        return;
    pend->name = name;
    pend->module = loading;
    pend->ops = ops;
    pend->next = pending_ops;
    pending_ops = pend;
}

static struct bpf_event_source *source_lookup(const char *name)
{
    struct bpf_event_source *src;

    for (src = sources; src; src = src->next)
        if (strcmp(src->name, name) == 0)
            return src;
    return NULL;
}

/* ---- modules ---- */
/*
 * All constructors have run by the time anyone queries the registry. The ops
 * of a module only go to its own sources, not to perf-prof's or another's.
 */
static void bind_pending_ops(void)
{
    struct bpf_event_pending_ops *pend;
    struct bpf_event_source *src;

    while ((pend = pending_ops)) {
        pending_ops = pend->next;
        src = source_lookup(pend->name);
        if (src && src->module == pend->module)
            src->ops = pend->ops;
        else
            fprintf(stderr, "bpf event: BPF_EVENT_OPS(%s) names no source of %s\n",
                    pend->name, pend->module ? : "perf-prof");
        free(pend);
    }
}

/*
 * The users who may have written a module: root, the user running perf-prof,
 * and the user who ran it with sudo (a module built as oneself, loaded by
 * `sudo perf-prof'). Whoever sets the environment of perf-prof, SUDO_UID
 * included, can already make it load anything with PERF_PROF_BPF_EVENT_PATH.
 */
static bool uid_trusted(uid_t uid)
{
    const char *sudo = getenv("SUDO_UID");

    return uid == 0 || uid == geteuid() || (sudo && uid == (uid_t)strtoul(sudo, NULL, 10));
}

/* Is the group made of trusted users only, like the private group of a user? */
static bool group_trusted(gid_t gid)
{
    struct group *gr = getgrgid(gid);
    struct passwd *pw;
    bool trusted = true;
    char **mem;

    for (mem = gr ? gr->gr_mem : NULL; mem && *mem && trusted; mem++)
        if ((pw = getpwnam(*mem)) && !uid_trusted(pw->pw_uid))
            trusted = false;
    // gr_mem has the members besides those whose primary group it is.
    setpwent();
    while (trusted && (pw = getpwent()))
        if (pw->pw_gid == gid && !uid_trusted(pw->pw_uid))
            trusted = false;
    endpwent();
    return trusted;
}

/*
 * dlopen() runs the code of a module as perf-prof, usually root: only take
 * files and directories that no one but the trusted users can have replaced.
 * Writable by the group is fine when the group is only such users, which is
 * what a umask of 002 gives on a system with private groups.
 */
static bool module_trusted(const char *path)
{
    struct stat st;

    if (stat(path, &st) < 0)
        return false;
    if (!uid_trusted(st.st_uid)) {
        fprintf(stderr, "bpf events: %s is owned by uid %u, not root or you, not loaded (chown it)\n",
                path, (unsigned)st.st_uid);
        return false;
    }
    if (st.st_mode & S_IWOTH) {
        fprintf(stderr, "bpf events: %s is writable by others, not loaded (chmod o-w it)\n", path);
        return false;
    }
    if ((st.st_mode & S_IWGRP) && !group_trusted(st.st_gid)) {
        fprintf(stderr, "bpf events: %s is writable by group %u, which has other users, not loaded (chmod g-w it)\n",
                path, (unsigned)st.st_gid);
        return false;
    }
    return true;
}

static int module_filter(const struct dirent *d)
{
    size_t len = strlen(d->d_name), sfx = strlen(BPF_EVENT_MODULE_SUFFIX);

    return len > sfx && strcmp(d->d_name + len - sfx, BPF_EVENT_MODULE_SUFFIX) == 0;
}

static void load_module(const char *dir, const char *file)
{
    char path[PATH_MAX], real[PATH_MAX];
    struct bpf_event_module *m;
    struct bpf_event_source *src;
    int before = 0, after = 0;
    void *handle;

    if (snprintf(path, sizeof(path), "%s/%s", dir, file) >= (int)sizeof(path) ||
        !realpath(path, real))
        return;
    // A directory given twice, or by two of its names.
    for (m = modules; m; m = m->next)
        if (strcmp(m->path, real) == 0)
            return;
    if (!module_trusted(real))
        return;

    m = calloc(1, sizeof(*m));
    if (!m || !(m->path = strdup(real))) {
        free(m);
        return;
    }
    for (src = sources; src; src = src->next)
        before++;

    /*
     * RTLD_LOCAL: the modules do not see each other's symbols, all of them
     * having bpf_event.tmpl.c's. RTLD_NOW: a symbol perf-prof does not export
     * fails here, not in the middle of tracing. The constructors run inside.
     */
    loading = m->path;
    handle = dlopen(real, RTLD_NOW | RTLD_LOCAL);
    loading = NULL;
    if (!handle) {
        fprintf(stderr, "bpf events: cannot load: %s\n", dlerror());
        free(m->path);
        free(m);
        return;
    }
    m->next = modules;
    modules = m;

    for (src = sources; src; src = src->next)
        after++;
    if (after == before)
        fprintf(stderr, "bpf events: %s registers no BPF event source\n", real);
}

static void load_dir(const char *dir, bool missing_ok)
{
    struct dirent **list;
    bool trusted;
    int i, n;

    n = scandir(dir, &list, module_filter, alphasort);
    if (n < 0) {
        if (!missing_ok || errno != ENOENT)
            fprintf(stderr, "bpf events: cannot read %s: %s\n", dir, strerror(errno));
        return;
    }
    trusted = n > 0 && module_trusted(dir);
    for (i = 0; i < n; i++) {
        if (trusted)
            load_module(dir, list[i]->d_name);
        free(list[i]);
    }
    free(list);
}

/*
 * Once, before the first query: perf-prof's own sources are registered by
 * then, so a module cannot take their names. The directories of the
 * environment come first, in their order; the files of a directory in name
 * order. Later sources of a name taken are refused.
 */
static void load_modules(void)
{
    static bool loaded;
    const char *env = getenv("PERF_PROF_BPF_EVENT_PATH");
    char *dirs, *dir, *saveptr = NULL;

    if (loaded)
        return;
    loaded = true;

    if (env && (dirs = strdup(env))) {
        for (dir = strtok_r(dirs, ":", &saveptr); dir; dir = strtok_r(NULL, ":", &saveptr))
            load_dir(dir, false);
        free(dirs);
    }
    load_dir(BPF_EVENT_DIR, true);
}

/* ---- bpf_event_source ---- */
struct bpf_event_source *bpf_event_source_find(const char *name)
{
    load_modules();
    bind_pending_ops();
    return source_lookup(name);
}

struct bpf_event_source *bpf_event_source_next(struct bpf_event_source *prev)
{
    load_modules();
    bind_pending_ops();
    return prev ? prev->next : sources;
}

const char *bpf_event_source_name(struct bpf_event_source *src)
{
    return src->name;
}

static int source_parse(struct bpf_event_source *src)
{
    struct bpf_object *obj;
    struct bpf_program *prog;
    int nr_iter = 0;

    if (src->parsed)
        return src->err;
    src->parsed = true;
    src->err = -1;

    src->s = src->skel->open();
    if (!src->s) {
        fprintf(stderr, "bpf:%s: failed to open the BPF object\n", src->name);
        return -1;
    }
    obj = src->skel->obj(src->s);
    src->desc = src->skel->desc(src->s);

    /*
     * An iterator source is recognized only by the program's expected attach
     * type, which libbpf sets from the "iter+" section definition when the
     * object is opened (no load needed).
     */
    bpf_object__for_each_program(prog, obj) {
        if (bpf_program__expected_attach_type(prog) == BPF_TRACE_ITER)
            nr_iter++;
    }
    if (nr_iter > 1) {
        fprintf(stderr, "bpf:%s: an iterator source can have only one iterator program\n",
                src->name);
        return -1;
    }
    src->iter = nr_iter == 1;
    if (src->iter) {
        struct bpf_map *map = src->skel->perf_events(src->s);

        if (!map || bpf_map__max_entries(map) != 1) {
            fprintf(stderr, "bpf:%s: an iterator source's perf_events map must have max_entries 1\n",
                    src->name);
            return -1;
        }
    }

    src->type_id = bpf_expr_filter_event_id(obj);
    if (src->type_id < 0)
        goto bad;
    src->btf = bpf_object__btf(obj);
    src->size = btf__resolve_size(src->btf, src->type_id);
    if (src->size <= 0)
        goto bad;
    src->fields = bpf_expr_filter_fields(obj);
    if (!src->fields)
        goto bad;
    src->err = 0;
    return 0;

bad:
    fprintf(stderr, "bpf:%s: cannot tell the event struct, see DEFINE_EXPR_FILTER()\n", src->name);
    return -1;
}

static __attribute__((destructor)) void bpf_event_sources_free(void)
{
    struct bpf_event_source *src;
    struct bpf_event_module *m;

    bind_pending_ops();
    while ((src = sources)) {
        sources = src->next;
        free(src->fields);
        if (src->s)
            src->skel->destroy(src->s);
        free(src);
    }
    while ((m = modules)) {
        modules = m->next;
        free(m->path);
        free(m);
    }
}

struct global_var_declare *bpf_event_source_fields(struct bpf_event_source *src)
{
    struct global_var_declare *fields;
    int n = 0;

    if (source_parse(src) < 0)
        return NULL;
    while (src->fields[n].name)
        n++;
    fields = malloc((n + 1) * sizeof(*fields));
    if (fields)
        memcpy(fields, src->fields, (n + 1) * sizeof(*fields));
    return fields;
}

int bpf_event_source_size(struct bpf_event_source *src)
{
    return source_parse(src) < 0 ? -1 : src->size;
}

const char *bpf_event_source_desc(struct bpf_event_source *src)
{
    return source_parse(src) < 0 || !src->desc ? "" : src->desc;
}

bool bpf_event_source_is_iter(struct bpf_event_source *src)
{
    if (!src || source_parse(src) < 0)
        return false;
    return src->iter;
}

bool bpf_event_source_has_new(struct bpf_event_source *src)
{
    return src && src->ops && src->ops->new;
}

static bool field_accessible(struct bpf_event_source *src, const char *name)
{
    struct global_var_declare *f;

    for (f = src->fields; f->name; f++)
        if (strcmp(f->name, name) == 0)
            return true;
    return false;
}

static void help_printf(void *ctx, const char *fmt, va_list args)
{
    vprintf(fmt, args);
}

void bpf_event_source_help(struct bpf_event_source *src)
{
    const struct btf_type *st, *t;
    const struct btf_member *m;
    struct btf_dump *d;
    int i;

    if (source_parse(src) < 0)
        return;

    d = btf_dump__new(src->btf, help_printf, NULL, NULL);
    if (!d)
        return;

    st = btf__type_by_id(src->btf, src->type_id);
    printf("name: bpf:%s\n", src->name);
    if (src->module)
        printf("module: %s\n", src->module);
    if (src->ops && src->ops->args_help) {
        const char *help = src->ops->args_help;
        size_t len = strlen(help);

        printf("%s", help);
        if (len && help[len - 1] != '\n')
            printf("\n");
    }
    if (src->desc && src->desc[0])
        printf("desc: %s\n", src->desc);
    printf("format: %s %s, size %d\n", btf_is_union(st) ? "union" : "struct",
           btf__name_by_offset(src->btf, st->name_off), src->size);

    for (i = 0, m = btf_members(st); i < btf_vlen(st); i++, m++) {
        DECLARE_LIBBPF_OPTS(btf_dump_emit_type_decl_opts, opts,
                            .field_name = btf__name_by_offset(src->btf, m->name_off));
        __u32 bit_off = btf_member_bit_offset(st, i);
        __u32 bit_size = btf_member_bitfield_size(st, i);
        int id = btf__resolve_type(src->btf, m->type);
        bool is_signed = false;

        t = id < 0 ? NULL : btf__type_by_id(src->btf, id);
        while (t && btf_is_array(t)) {
            id = btf__resolve_type(src->btf, btf_array(t)->type);
            t = id < 0 ? NULL : btf__type_by_id(src->btf, id);
        }
        if (t && btf_is_int(t))
            is_signed = btf_int_encoding(t) & BTF_INT_SIGNED;
        else if (t && btf_is_any_enum(t))
            is_signed = btf_kflag(t);

        printf("\tfield:");
        btf_dump__emit_type_decl(d, m->type, &opts);
        if (bit_size)
            printf(":%u;\toffset:%u.%u;\tbits:%u;", bit_size, bit_off / 8, bit_off % 8, bit_size);
        else
            printf(";\toffset:%u;\tsize:%lld;", bit_off / 8,
                   (long long)btf__resolve_size(src->btf, m->type));
        printf("\tsigned:%d;%s\n", is_signed,
               field_accessible(src, opts.field_name) ? "" : "\t(not accessible)");
    }
    btf_dump__free(d);
}

static void print_scalar(struct bpf_event_source *src, const struct btf_type *t,
                         const void *p, int size)
{
    bool is_signed = btf_is_int(t) ? !!(btf_int_encoding(t) & BTF_INT_SIGNED) : false;
    unsigned long long u = 0;
    long long v = 0;

    switch (size) {
    case 1: u = *(const __u8 *)p;  v = *(const __s8 *)p;  break;
    case 2: u = *(const __u16 *)p; v = *(const __s16 *)p; break;
    case 4: u = *(const __u32 *)p; v = *(const __s32 *)p; break;
    case 8: u = *(const __u64 *)p; v = *(const __s64 *)p; break;
    default: break;
    }

    if (btf_is_enum(t)) {
        const struct btf_enum *e = btf_enum(t);
        int i;

        for (i = 0; i < btf_vlen(t); i++, e++)
            if ((__u32)e->val == (__u32)u) {
                printf("%s", btf__name_by_offset(src->btf, e->name_off));
                return;
            }
        is_signed = btf_kflag(t);
    }
    if (is_signed)
        printf("%lld", v);
    else
        printf("%llu", u);
}

static bool is_char(struct bpf_event_source *src, const struct btf_type *t)
{
    return btf_is_int(t) && t->size == 1 &&
           strcmp(btf__name_by_offset(src->btf, t->name_off), "char") == 0;
}

void bpf_event_source_print(struct bpf_event_source *src, const void *data, int size)
{
    const struct btf_type *st;
    const struct btf_member *m;
    bool first = true;
    int i;

    if (source_parse(src) < 0) {
        printf("\n");
        return;
    }
    if (src->ops && src->ops->print) {
        /* No struct bpf_event exists here, so ops->new() was never called. */
        src->ops->print(NULL, data, size);
        return;
    }

    st = btf__type_by_id(src->btf, src->type_id);
    for (i = 0, m = btf_members(st); i < btf_vlen(st); i++, m++) {
        const char *name = btf__name_by_offset(src->btf, m->name_off);
        __u32 bit_off = btf_member_bit_offset(st, i);
        __s64 msize = btf__resolve_size(src->btf, m->type);
        const void *p = data + bit_off / 8;
        const struct btf_type *t, *elem;
        int id, esize, n, j;

        if (bit_off % 8 || btf_member_bitfield_size(st, i) || msize <= 0 ||
            bit_off / 8 + msize > size)
            continue;
        id = btf__resolve_type(src->btf, m->type);
        t = id < 0 ? NULL : btf__type_by_id(src->btf, id);
        if (!t)
            continue;

        if (btf_is_int(t) || btf_is_enum(t)) {
            if (msize != 1 && msize != 2 && msize != 4 && msize != 8)
                continue;
            if (!first) printf(" ");
            first = false;
            printf("%s=", name);
            print_scalar(src, t, p, msize);
            continue;
        }
        if (!btf_is_array(t))
            continue;

        id = btf__resolve_type(src->btf, btf_array(t)->type);
        elem = id < 0 ? NULL : btf__type_by_id(src->btf, id);
        esize = btf__resolve_size(src->btf, btf_array(t)->type);
        if (!elem || (!btf_is_int(elem) && !btf_is_enum(elem)) ||
            (esize != 1 && esize != 2 && esize != 4 && esize != 8))
            continue;
        n = msize / esize;

        if (!first) printf(" ");
        first = false;
        if (is_char(src, elem)) {
            printf("%s=%.*s", name, (int)strnlen(p, n), (const char *)p);
            continue;
        }
        printf("%s={", name);
        for (j = 0; j < n; j++) {
            if (j)
                printf(",");
            print_scalar(src, elem, p + j * esize, esize);
        }
        printf("}");
    }
    printf("\n");
}

/* ---- bpf_event_iter ---- */
/*
 * Iterator reader worker.
 *
 * A read(iter_fd, tokbuf, K) executes the iter program synchronously, writing
 * one event per output into the per-task evsel's ring buffer and one token
 * byte into the seq file; it returns once K tokens (or EOF) are reached.
 * Kernel constraint: bpf_seq_read() in kernel/bpf/bpf_iter.c breaks when
 * seq->count >= size, returns -EAGAIN after MAX_ITER_OBJECTS (e679654a704e,
 * in v5.9) without output, and returns 0 at the end. The token keeps a read
 * bounded by the ring buffer's capacity, and retrying -EAGAIN/-EINTR resumes
 * the same iteration (v5.8 onwards).
 *
 * At most one read is in flight in the whole process. The main thread
 * processes each completion (draining the ring buffer first) before it
 * submits the next read.
 */

static size_t bpf_event_iter_chunk(struct bpf_event *ev)
{
    struct perf_evsel *evsel = ev->evsel;
    long page_size = sysconf(_SC_PAGESIZE);
    long pages, bytes, k;
    int max_record;

    if (page_size <= 0)
        page_size = 4096;
    /*
     * Bound one read to the ring buffer's capacity: a batch of K events plus
     * the perf record headers must fit, or events are lost before the main
     * thread drains them. 4096 also fits the v5.8 4K seq buffer (32K since
     * af65320948b8, in v5.10).
     */
    max_record = sizeof(struct perf_event_header) +
                 perf_sample_max_size(evsel) + 64;
    pages = ev->dev ? ev->dev->pages : 0;
    if (pages <= 0)
        pages = 1;
    bytes = pages * page_size;
    k = bytes / max_record;
    if (k < 1)
        k = 1;
    if (k > 4096)
        k = 4096;
    return (size_t)k;
}

static void bpf_event_iter_close(struct bpf_event *ev)
{
    if (ev->iter_closed)
        return;
    ev->iter_closed = true;
    ev->iter_stopped = true;
    if (ev->iter_fd >= 0) {
        close(ev->iter_fd);
        ev->iter_fd = -1;
    }
    if (ev->iter_link) {
        bpf_link__destroy(ev->iter_link);
        ev->iter_link = NULL;
    }
    if (ev->s) {
        ev->src->skel->destroy(ev->s);
        ev->s = NULL;
    }
}

static void iter_worker_submit(struct bpf_event *ev)
{
    pthread_mutex_lock(&iter_worker.lock);
    ev->iter_state = ITER_READ_QUEUED;
    list_add_tail(&ev->iter_node, &iter_worker.ready);
    pthread_cond_signal(&iter_worker.cond);
    pthread_mutex_unlock(&iter_worker.lock);
}

static void iter_worker_release(void)
{
    pthread_mutex_lock(&iter_worker.lock);
    iter_worker.release = true;
    pthread_cond_broadcast(&iter_worker.cond);
    pthread_mutex_unlock(&iter_worker.lock);
}

/* Withdraw @ev from the worker: drop it if queued, wait out a read in flight. */
static void iter_worker_cancel(struct bpf_event *ev)
{
    pthread_mutex_lock(&iter_worker.lock);
    if (ev->iter_state == ITER_READ_RUNNING) {
        while (ev->iter_state == ITER_READ_RUNNING)
            pthread_cond_wait(&iter_worker.cond, &iter_worker.lock);
    }
    if (ev->iter_state == ITER_READ_QUEUED) {
        list_del_init(&ev->iter_node);
        ev->iter_state = ITER_READ_IDLE;
    } else if (ev->iter_state == ITER_READ_DONE) {
        list_del_init(&ev->iter_node);
        ev->iter_state = ITER_READ_IDLE;
        /* The worker is waiting for the main thread to consume this completion. */
        iter_worker.release = true;
        pthread_cond_broadcast(&iter_worker.cond);
    }
    pthread_mutex_unlock(&iter_worker.lock);
}

static void bpf_event_iter_complete(struct bpf_event *ev, int ret)
{
    struct prof_dev *dev = ev->dev;

    if (!dev || !prof_dev_get(dev))
        return;

    if (ret > 0) {
        /* Deliver the events of this batch before the next read. */
        if (ev->evsel)
            prof_dev_drain_evsel(dev, ev->evsel);
        if (!ev->iter_stopped && !ev->iter_closed && ev->iter_fd >= 0 &&
            !dev->inclose && dev->state != PROF_DEV_STATE_EXIT)
            iter_worker_submit(ev);
        prof_dev_put(dev);
        return;
    }

    if (ret < 0)
        fprintf(stderr, "bpf:%s: iterator read failed: %s\n",
                ev->src->name, strerror(-ret));

    if (ev->iter_period == 0) {
        /*
         * One-shot: EOF closes the event's own resources, then the evsel is
         * removed. prof_dev_close_evsel() may synchronously close the device
         * and free @ev (prof_dev_close -> tp_list_free -> bpf_event_free), so
         * do not touch @ev after it.
         */
        struct perf_evsel *evsel = ev->evsel;

        ev->evsel = NULL;
        bpf_event_iter_close(ev);
        if (evsel)
            prof_dev_close_evsel(dev, evsel);
    } else if (ret == 0) {
        /*
         * Periodic: EOF only ends this round. The iter fd cannot be rewound
         * (no llseek, no poll), so close it and keep the link, skeleton,
         * evsel and ring; the timer opens a new one after the period.
         */
        if (ev->iter_fd >= 0) {
            close(ev->iter_fd);
            ev->iter_fd = -1;
        }
        if (!ev->iter_stopped && !ev->iter_closed && ev->iter_timer_inited &&
            !dev->inclose && dev->state == PROF_DEV_STATE_ACTIVE) {
            if (timer_start(&ev->iter_timer, ev->iter_period, true) < 0) {
                fprintf(stderr, "bpf:%s: failed to arm the iterator timer: %s\n",
                        ev->src->name, strerror(errno));
                ev->iter_stopped = true;
            }
        }
    } else {
        /*
         * A failed read ends a periodic source; disable/enable starts it
         * again. Close this round's fd so the next round starts clean.
         */
        ev->iter_stopped = true;
        if (ev->iter_fd >= 0) {
            close(ev->iter_fd);
            ev->iter_fd = -1;
        }
    }
    prof_dev_put(dev);
}

static void bpf_event_iter_notify(int fd, unsigned int revents, void *ptr)
{
    uint64_t val;
    struct bpf_event *ev;
    int ret;

    while (read(fd, &val, sizeof(val)) > 0)
        ;

    pthread_mutex_lock(&iter_worker.lock);
    if (list_empty(&iter_worker.done)) {
        pthread_mutex_unlock(&iter_worker.lock);
        return;
    }
    ev = list_first_entry(&iter_worker.done, struct bpf_event, iter_node);
    list_del_init(&ev->iter_node);
    ret = ev->iter_result;
    ev->iter_state = ITER_READ_IDLE;
    pthread_mutex_unlock(&iter_worker.lock);

    bpf_event_iter_complete(ev, ret);
    iter_worker_release();
}

static void *bpf_iter_worker_fn(void *arg)
{
    struct bpf_iter_worker *w = &iter_worker;

    pthread_detach(pthread_self());
    pthread_mutex_lock(&w->lock);
    w->tid = (pid_t)syscall(SYS_gettid);
    w->tid_ready = true;
    pthread_cond_broadcast(&w->cond);

    for (;;) {
        struct bpf_event *ev;
        char *buf;
        size_t k;
        int fd;
        ssize_t ret;

        while (list_empty(&w->ready))
            pthread_cond_wait(&w->cond, &w->lock);
        ev = list_first_entry(&w->ready, struct bpf_event, iter_node);
        list_del_init(&ev->iter_node);
        ev->iter_state = ITER_READ_RUNNING;
        w->in_flight = ev;
        fd = ev->iter_fd;
        buf = ev->iter_tokbuf;
        k = ev->iter_k;
        pthread_mutex_unlock(&w->lock);

        do {
            ret = read(fd, buf, k);
        } while (ret < 0 && (errno == EINTR || errno == EAGAIN));

        pthread_mutex_lock(&w->lock);
        w->in_flight = NULL;
        ev->iter_result = ret < 0 ? -errno : (int)ret;
        ev->iter_state = ITER_READ_DONE;
        list_add_tail(&ev->iter_node, &w->done);
        w->release = false;
        pthread_cond_broadcast(&w->cond);
        pthread_mutex_unlock(&w->lock);

        if (w->notify_fd >= 0) {
            uint64_t one = 1;
            ssize_t n = write(w->notify_fd, &one, sizeof(one));
            (void)n;
        }

        /*
         * At most one read is in flight: wait until the main thread has
         * drained its ring buffer and consumed this completion.
         */
        pthread_mutex_lock(&w->lock);
        while (!w->release)
            pthread_cond_wait(&w->cond, &w->lock);
        w->release = false;
        pthread_mutex_unlock(&w->lock);
    }
    return NULL;
}

/* Make sure the reader thread exists; the first iter event needs its tid. */
static int iter_worker_ensure(void)
{
    int err;

    if (iter_worker.started)
        return 0;
    if (iter_worker.notify_fd < 0) {
        iter_worker.notify_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (iter_worker.notify_fd < 0)
            return -errno;
        err = main_epoll_add(iter_worker.notify_fd, EPOLLIN, NULL,
                             bpf_event_iter_notify);
        if (err < 0) {
            close(iter_worker.notify_fd);
            iter_worker.notify_fd = -1;
            return err;
        }
    }
    INIT_LIST_HEAD(&iter_worker.ready);
    INIT_LIST_HEAD(&iter_worker.done);
    err = pthread_create(&iter_worker.thread, NULL, bpf_iter_worker_fn, NULL);
    if (err) {
        fprintf(stderr, "bpf: failed to create the iterator reader thread: %s\n",
                strerror(err));
        return -err;
    }
    pthread_mutex_lock(&iter_worker.lock);
    while (!iter_worker.tid_ready)
        pthread_cond_wait(&iter_worker.cond, &iter_worker.lock);
    pthread_mutex_unlock(&iter_worker.lock);
    iter_worker.started = true;
    return 0;
}

/* Iterator sources: attach the single iter program directly, not via skel->attach(). */
static int bpf_event_attach_iter(struct bpf_event *ev)
{
    struct bpf_object *obj = ev->src->skel->obj(ev->s);
    struct bpf_program *prog;

    bpf_object__for_each_program(prog, obj) {
        struct bpf_link *link;
        long lerr;

        if (bpf_program__expected_attach_type(prog) != BPF_TRACE_ITER)
            continue;
        link = bpf_program__attach_iter(prog, NULL);
        lerr = libbpf_get_error(link);
        if (lerr) {
            fprintf(stderr, "bpf:%s: failed to attach the iterator: %s\n",
                    ev->src->name, strerror((int)-lerr));
            return (int)lerr;
        }
        ev->iter_link = link;
        return 0;
    }
    fprintf(stderr, "bpf:%s: no iterator program found\n", ev->src->name);
    return -EINVAL;
}

static int bpf_event_iter_round_start(struct bpf_event *ev)
{
    size_t k;
    int fd, link_fd;

    if (ev->iter_closed || ev->iter_stopped)
        return 0;
    if (!ev->s || !ev->iter_link)
        return 0;
    if (ev->iter_fd >= 0)
        return 0;

    link_fd = bpf_link__fd(ev->iter_link);
    if (link_fd < 0)
        return 0;
    fd = bpf_iter_create(link_fd);
    if (fd < 0) {
        fprintf(stderr, "bpf:%s: failed to create the iterator: %s\n",
                ev->src->name, strerror(-fd));
        return fd;
    }

    k = bpf_event_iter_chunk(ev);
    if (!ev->iter_tokbuf || ev->iter_k != k) {
        char *buf = realloc(ev->iter_tokbuf, k);

        if (!buf) {
            close(fd);
            return -ENOMEM;
        }
        ev->iter_tokbuf = buf;
        ev->iter_k = k;
    }
    ev->iter_fd = fd;
    ev->next_row = 0;
    iter_worker_submit(ev);
    return 0;
}

static void bpf_event_iter_start(struct bpf_event *ev)
{
    if (!ev || !ev->src->iter)
        return;
    if (ev->iter_closed)
        return;
    if (!ev->s || !ev->iter_link)
        return;
    if (ev->iter_timer_inited)
        timer_cancel(&ev->iter_timer);
    ev->iter_stopped = false;
    bpf_event_iter_round_start(ev);
}

static void bpf_event_iter_stop(struct bpf_event *ev)
{
    if (!ev || !ev->src->iter)
        return;
    if (ev->iter_timer_inited)
        timer_cancel(&ev->iter_timer);
    iter_worker_cancel(ev);
    ev->iter_stopped = true;
    if (ev->iter_fd >= 0) {
        close(ev->iter_fd);
        ev->iter_fd = -1;
    }
}

static void bpf_event_iter_timer_expire(struct timer *timer)
{
    struct bpf_event *ev = container_of(timer, struct bpf_event, iter_timer);
    struct prof_dev *dev = ev->dev;

    if (ev->iter_closed || ev->iter_stopped || !dev ||
        dev->inclose || dev->state != PROF_DEV_STATE_ACTIVE)
        return;
    if (bpf_event_iter_round_start(ev) < 0)
        ev->iter_stopped = true;
}

static void bpf_event_iter_start_hook(struct prof_dev_hook *hook)
{
    struct bpf_event *ev = container_of(hook, struct bpf_event, iter_start_hook);

    bpf_event_iter_start(ev);
}

static void bpf_event_iter_stop_hook(struct prof_dev_hook *hook)
{
    struct bpf_event *ev = container_of(hook, struct bpf_event, iter_stop_hook);

    bpf_event_iter_stop(ev);
}

static void bpf_event_iter_hook(struct bpf_event *ev)
{
    struct prof_dev *dev = ev->dev;

    if (!dev)
        return;
    ev->iter_start_hook.fn = bpf_event_iter_start_hook;
    list_add_tail(&ev->iter_start_hook.node, &dev->enable_hooks);
    ev->iter_stop_hook.fn = bpf_event_iter_stop_hook;
    list_add_tail(&ev->iter_stop_hook.node, &dev->disable_hooks);
}

/* ---- bpf_event ---- */

/* Skip leading blanks and drop trailing blanks. Returns the trimmed start. */
static char *bpf_event_trim_arg(char *s)
{
    char *end;

    while (*s == ' ' || *s == '\t')
        s++;
    end = s + strlen(s);
    while (end > s && (end[-1] == ' ' || end[-1] == '\t'))
        *--end = '\0';
    return s;
}

/*
 * Split @arg_text on commas into @argc/@argv. Quotes are skipped, not
 * stripped. Each argument has leading and trailing blanks removed.
 * @copy and @argv are for the caller to free; argv pointers live in @copy.
 */
static int bpf_event_split_args(const char *arg_text, int *argc, char ***argv, char **copy)
{
    char *s, *sep, **v = NULL, **nv;
    int n = 0, cap = 0;

    *argc = 0;
    *argv = NULL;
    *copy = NULL;
    if (!arg_text || !arg_text[0])
        return 0;

    *copy = strdup(arg_text);
    if (!*copy)
        return -1;

    s = *copy;
    for (;;) {
        if (n == cap) {
            cap = cap ? cap * 2 : 4;
            nv = realloc(v, cap * sizeof(*v));
            if (!nv)
                goto failed;
            v = nv;
        }
        sep = next_sep(s, ',');
        if (sep)
            *sep = '\0';
        v[n++] = bpf_event_trim_arg(s);
        if (!sep)
            break;
        s = sep + 1;
    }
    *argc = n;
    *argv = v;
    return 0;

failed:
    free(v);
    free(*copy);
    *copy = NULL;
    return -1;
}

static void bpf_event_release_src(struct bpf_event *ev)
{
    if (!ev || !ev->src_ev)
        return;
    if (ev->src->ops && ev->src->ops->release)
        ev->src->ops->release(ev->src_ev);
    ev->src_ev = NULL;
}

struct bpf_event *bpf_event_new(struct bpf_event_source *src,
                                const struct bpf_event_config *config,
                                const struct perf_event_attr *tmpl,
                                struct prof_dev *dev)
{
    const struct bpf_event_scope *scope = &config->scope;
    struct perf_event_attr attr = *tmpl;
    struct perf_cpu_map *cpus = NULL;
    struct perf_thread_map *threads = NULL;
    struct bpf_event *ev;
    void *src_ev = NULL;

    if (source_parse(src) < 0)
        return NULL;
    if (src->ops && src->ops->new) {
        if (!src->ops->release || !src->ops->args_help) {
            fprintf(stderr, "bpf:%s: a source with new() must also provide release() and args_help\n",
                    src->name);
            return NULL;
        }
    } else if (config->arg_text) {
        fprintf(stderr, "bpf:%s: this source does not take arguments\n", src->name);
        return NULL;
    }
    if (src->iter && src->ops && src->ops->attach) {
        fprintf(stderr, "bpf:%s: an iterator source cannot provide attach()\n",
                src->name);
        return NULL;
    }
    if (scope->type == BPF_EVENT_SCOPE_PROCESS && !(src->ops && src->ops->prepare)) {
        fprintf(stderr, "bpf:%s: can only trace cpus, not processes\n", src->name);
        return NULL;
    }
    /*
     * Kernel constraint: a BPF output sample has period 0 and does not count
     * the event, bpf_perf_event_output() in kernel/trace/bpf_trace.c inits it
     * with perf_sample_data_init(sd, 0, 0), already in a43eec304259 ("bpf:
     * introduce bpf_perf_event_output() helper"), in v4.4. Counting it would
     * always read 0, so only sampling is allowed.
     */
    if (!attr.freq && attr.sample_period == 0) {
        fprintf(stderr, "bpf:%s: can only be sampled, not counted\n", src->name);
        return NULL;
    }

    if (src->ops && src->ops->new) {
        int argc = 0;
        char **argv = NULL, *arg_copy = NULL;

        if (bpf_event_split_args(config->arg_text, &argc, &argv, &arg_copy) < 0)
            return NULL;
        src_ev = src->ops->new(argc, argv);
        free(argv);
        free(arg_copy);
        if (!src_ev)
            return NULL;
    }

    ev = calloc(1, sizeof(*ev));
    if (!ev) {
        if (src_ev && src->ops && src->ops->release)
            src->ops->release(src_ev);
        return NULL;
    }
    ev->src = src;
    ev->src_ev = src_ev;
    ev->dev = dev;
    ev->iter_period = config->period;
    ev->iter_fd = -1;
    ev->iter_state = ITER_READ_IDLE;
    INIT_LIST_HEAD(&ev->iter_node);
    INIT_LIST_HEAD(&ev->iter_start_hook.node);
    INIT_LIST_HEAD(&ev->iter_stop_hook.node);
    if (src->iter && ev->iter_period > 0) {
        if (timer_init(&ev->iter_timer, 1, bpf_event_iter_timer_expire) < 0)
            goto failed;
        ev->iter_timer_inited = true;
    }
    ev->scope.type = scope->type;
    if (scope->type == BPF_EVENT_SCOPE_CPU) {
        ev->scope.cpus = malloc(scope->nr_cpus * sizeof(*scope->cpus));
        if (!ev->scope.cpus)
            goto failed;
        memcpy((int *)ev->scope.cpus, scope->cpus, scope->nr_cpus * sizeof(*scope->cpus));
        ev->scope.nr_cpus = scope->nr_cpus;
    } else {
        ev->scope.tgids = malloc(scope->nr_tgids * sizeof(*scope->tgids));
        if (!ev->scope.tgids)
            goto failed;
        memcpy((int *)ev->scope.tgids, scope->tgids, scope->nr_tgids * sizeof(*scope->tgids));
        ev->scope.nr_tgids = scope->nr_tgids;
    }

    /*
     * Kernel constraint: a perf event stored in a PERF_EVENT_ARRAY must not
     * be inherited, perf_event_fd_array_get_ptr() in kernel/bpf/arraymap.c:
     * the map update fails with -EINVAL since 62544ce8e01c ("bpf: fix
     * bpf_perf_event_read() helper"), in v4.4, and with -EOPNOTSUPP, through
     * perf_event_read_local(), since f91840a32dee ("perf, bpf: Add BPF support
     * to all perf_event types"), in v4.13.
     */
    attr.type = PERF_TYPE_SOFTWARE;
    attr.config = PERF_COUNT_SW_BPF_OUTPUT;
    attr.inherit = 0;

    if (src->iter) {
        /*
         * Kernel constraint: __bpf_perf_event_output() in
         * kernel/trace/bpf_trace.c checks event->oncpu == smp_processor_id(),
         * since d79313303181 ("bpf, trace: fetch current cpu only once"), in
         * v4.8. A per-task event's oncpu is set by event_sched_in() only
         * while its task runs, and the iter program runs in the context of
         * the thread calling read(). So the evsel is bound to the module's
         * iterator reader thread (cpu == -1, tid == reader tid), and the
         * map's single entry must use flags 0 (index 0), not
         * BPF_F_CURRENT_CPU.
         */
        if (iter_worker_ensure() < 0)
            goto failed;
        attr.watermark = 0;
        attr.wakeup_events = 1;
        cpus = perf_cpu_map__dummy_new();
        threads = perf_thread_map__new_dummy();
        if (!cpus || !threads)
            goto failed;
        perf_thread_map__set_pid(threads, 0, iter_worker.tid);
    } else {
        /*
         * Kernel constraint: __bpf_perf_event_output() in
         * kernel/trace/bpf_trace.c outputs to the map entry of the current
         * cpu, and drops the event if that is empty (-ENOENT) or holds an
         * event of another cpu (-EOPNOTSUPP), already in a43eec304259 ("bpf:
         * introduce bpf_perf_event_output() helper"), in v4.4. So the evsel
         * is opened per cpu, for no task, on every cpu an event may happen
         * on: the traced ones, or all of them when tracing processes, which
         * run anywhere. Events on other cpus are lost.
         */
        cpus = scope->type == BPF_EVENT_SCOPE_CPU ?
               perf_cpu_map__new_array(scope->nr_cpus, scope->cpus) :
               perf_cpu_map__new(NULL);
        threads = perf_thread_map__new_dummy();
        if (!cpus || !threads)
            goto failed;
    }
    ev->evsel = perf_evsel__new(&attr);
    if (!ev->evsel)
        goto failed;
    perf_evsel__set_own_cpus(ev->evsel, cpus);
    perf_evsel__set_own_threads(ev->evsel, threads);
    perf_cpu_map__put(cpus);
    perf_thread_map__put(threads);
    return ev;

failed:
    bpf_event_release_src(ev);
    if (ev->iter_timer_inited)
        timer_destroy(&ev->iter_timer);
    perf_cpu_map__put(cpus);
    perf_thread_map__put(threads);
    free((int *)ev->scope.cpus);
    free((int *)ev->scope.tgids);
    free(ev);
    return NULL;
}

struct perf_evsel *bpf_event_evsel(struct bpf_event *ev)
{
    return ev->evsel;
}

static int quiet_print(enum libbpf_print_level level, const char *format, va_list args)
{
    return 0;
}

static void insn_print(void *private_data, const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
}

/*
 * For debugging a failed load: the instructions of every program of @obj as
 * they are handed to the kernel, after the filter replaced the placeholder
 * and libbpf appended and relocated the subprograms.
 */
static void bpf_event_dump_progs(struct bpf_object *obj)
{
    const struct bpf_insn_cbs cbs = {
        .cb_print = insn_print,
    };
    struct bpf_program *prog;

    bpf_object__for_each_program(prog, obj) {
        const struct bpf_insn *insns = bpf_program__insns(prog);
        size_t nr = bpf_program__insn_cnt(prog), i;
        bool double_insn = false;

        if (!nr)
            continue;
        fprintf(stderr, "bpf: program '%s', %zu insns:\n", bpf_program__name(prog), nr);
        for (i = 0; i < nr; i++) {
            if (double_insn) {
                double_insn = false;
                continue;
            }
            double_insn = insns[i].code == (BPF_LD | BPF_IMM | BPF_DW);
            fprintf(stderr, "  %3zu: ", i);
            print_bpf_insn(&cbs, &insns[i], true);
        }
    }
}

enum {
    STEP_OK,
    STEP_FILTER,    /* failed, and @filter may be why */
    STEP_FAILED,
};

/* open -> filter -> prepare -> load. The skeleton is in ev->s on STEP_OK only. */
static int bpf_event_load(struct bpf_event *ev, const char *filter, bool quiet, int verbose)
{
    struct bpf_event_source *src = ev->src;
    struct bpf_program *prog;
    struct bpf_object *obj;
    libbpf_print_fn_t old = NULL;
    int err;

    ev->s = src->skel->open();
    if (!ev->s) {
        fprintf(stderr, "bpf:%s: failed to open the BPF object\n", src->name);
        return STEP_FAILED;
    }
    obj = src->skel->obj(ev->s);
    /* The fallback without the filter follows, the error of this try only distracts. */
    if (quiet && !verbose)
        old = libbpf_set_print(quiet_print);

    err = STEP_FILTER;
    if (filter && bpf_expr_filter_apply(obj, filter, verbose) < 0)
        goto failed;

    err = STEP_FAILED;
    if (src->ops && src->ops->prepare) {
        int ret = src->ops->prepare(ev->src_ev, ev->s, &ev->scope);
        if (ret < 0) {
            if (ret == -EOPNOTSUPP)
                fprintf(stderr, "bpf:%s: cannot trace %s\n", src->name,
                        ev->scope.type == BPF_EVENT_SCOPE_CPU ? "cpus" : "these processes");
            else
                fprintf(stderr, "bpf:%s: failed to prepare the BPF object\n", src->name);
            goto failed;
        }
    }

    if (src->skel->load(ev->s) < 0) {
        err = filter ? STEP_FILTER : STEP_FAILED;
        /*
         * Kernel constraint: a source needs bpf-to-bpf calls (expr_filter() is
         * a subprog), since cc8b0b92a169 ("bpf: introduce function calls
         * (function boundaries)"), in v4.16, and global data in .bss/.rodata,
         * since d8eca5bbb2be ("bpf: implement lookup-free direct value access
         * for maps"), in v5.2. A source using CO-RE also needs the kernel's
         * BTF, which libbpf looks for in several places. The verifier log
         * alone does not say this.
         */
        if (!quiet || verbose)
            fprintf(stderr, "bpf:%s: failed to load the BPF object, may need a newer kernel or kernel BTF\n",
                    src->name);
        if (verbose)
            bpf_event_dump_progs(obj);
        goto failed;
    }

    bpf_object__for_each_program(prog, obj) {
        const char *sec;

        if (!bpf_program__autoload(prog))
            continue;
        sec = bpf_program__section_name(prog);
        if (!sec || (strcmp(sec, "kprobe") && strcmp(sec, "kretprobe")))
            continue;
        if (!(src->ops && src->ops->attach)) {
            fprintf(stderr, "bpf:%s: program '%s' uses SEC(\"%s\"), which is not attached automatically; the source needs attach()\n",
                    src->name, bpf_program__name(prog), sec);
            err = STEP_FAILED;
            goto failed;
        }
        break;
    }

    if (old)
        libbpf_set_print(old);
    return STEP_OK;

failed:
    if (old)
        libbpf_set_print(old);
    src->skel->destroy(ev->s);
    ev->s = NULL;
    return err;
}

/*
 * Point the perf_events map at the evsel's fds.
 *
 * Kernel constraint: BPF_F_CURRENT_CPU indexes the map with
 * smp_processor_id(), __bpf_perf_event_output() in kernel/trace/bpf_trace.c,
 * since 1e33759c788c ("bpf, trace: add BPF_F_CURRENT_CPU flag for
 * bpf_perf_event_output"), in v4.7. The key is the cpu number, not an index
 * into the cpu map: they differ once the cpus are not 0..n-1. A map without
 * max_entries is sized by libbpf to the possible cpus.
 */
static int bpf_event_bind_outputs(struct bpf_event *ev)
{
    struct bpf_map *map = ev->src->skel->perf_events(ev->s);
    struct perf_evsel_fd *pos;

    if (ev->src->iter) {
        u32 key = 0;
        int fd;

        /* The single map entry: the per-task evsel of the reader thread. */
        pos = perf_evsel__next_fd(ev->evsel, NULL);
        if (!pos)
            return -EINVAL;
        fd = perf_evsel__fd(ev->evsel, perf_evsel_fd__cpu(pos),
                            perf_evsel_fd__tid(pos));
        if (fd < 0)
            return -EINVAL;
        if (bpf_map__update_elem(map, &key, sizeof(key), &fd, sizeof(fd), 0)) {
            int err = -errno;

            fprintf(stderr, "bpf:%s: failed to bind the output: %s\n",
                    ev->src->name, strerror(-err));
            return err;
        }
        return 0;
    }

    perf_evsel__for_each_fd(ev->evsel, pos) {
        int cpu = perf_evsel_fd__cpu(pos);
        int fd = perf_evsel__fd(ev->evsel, cpu, perf_evsel_fd__tid(pos));
        int err = bpf_map__update_elem(map, &cpu, sizeof(cpu), &fd, sizeof(fd), 0);

        if (err) {
            fprintf(stderr, "bpf:%s: failed to bind the output on cpu %d: %s\n",
                    ev->src->name, cpu, strerror(-err));
            return err;
        }
    }
    return 0;
}

int bpf_event_start(struct bpf_event *ev, const char *filter, int flags, int verbose)
{
    struct bpf_event_source *src = ev->src;
    bool userspace_ok = flags & BPF_EVENT_USERSPACE_OK;
    int ret = 0, err;

    if (ev->s)
        return -EBUSY;
    if (!perf_evsel__next_fd(ev->evsel, NULL))
        return -EINVAL;
    if (filter && !filter[0])
        filter = NULL;

    err = bpf_event_load(ev, filter, userspace_ok, verbose);
    if (err == STEP_FILTER && userspace_ok) {
        if (verbose)
            fprintf(stderr, "bpf:%s: the filter cannot run in the kernel, retrying without it\n", src->name);
        err = bpf_event_load(ev, NULL, false, verbose);
        ret = 1;
    }
    if (err != STEP_OK)
        return -EINVAL;

    err = bpf_event_bind_outputs(ev);
    if (!err) {
        if (src->iter)
            err = bpf_event_attach_iter(ev);
        else
            err = src->skel->attach(ev->s);

        if (err && !src->iter)
            fprintf(stderr, "bpf:%s: failed to attach: %s\n", src->name, strerror(-err));

        if (!err && src->ops && src->ops->attach) {
            err = src->ops->attach(ev->src_ev, ev->s);
            if (err)
                fprintf(stderr, "bpf:%s: failed to attach\n", src->name);
        }
    }
    if (err) {
        src->skel->destroy(ev->s);
        ev->s = NULL;
        return err < 0 ? err : -EINVAL;
    }
    if (src->iter)
        bpf_event_iter_hook(ev);
    return ret;
}

/*
 * The JITed functions of @prog, named as /proc/kallsyms names them:
 * bpf_prog_<tag>_<name> for the main program, and bpf_prog_<tag>_<func> for
 * each subprogram (BPF-to-BPF calls: what expr_filter() is compiled into).
 *
 * Kernel constraint: the JITed image is not visible to libbpf, whose
 * bpf_program__fd() gives a fd only; its addresses come from
 * bpf_prog_get_info_by_fd() (BPF_OBJ_GET_INFO_BY_FD), whose jited_ksyms,
 * jited_func_lens and prog_tags are the same values bpf_prog_ksym_set_addr()
 * and bpf_prog_ksym_set_name() in kernel/bpf/core.c put into the ksym tree
 * behind /proc/kallsyms. Since dbecd7388476 ("bpf: get kernel symbol addresses
 * via syscall"), in v4.18; per-subprogram tags since c872bdb38feb ("bpf:
 * include sub program tags in bpf_prog_info"), in v5.0. The addresses are
 * zeroed, and not copied at all, unless the caller may read raw kernel
 * pointers (bpf_dump_raw_ok(), CAP_SYSLOG and kptr_restrict); then nothing
 * is registered.
 */
static void prog_ksyms(struct bpf_event_source *src, struct bpf_program *prog,
                       bpf_event_ksym_fn fn, void *priv)
{
    struct bpf_prog_info info;
    struct bpf_func_info *finfo = NULL;
    unsigned char (*tags)[BPF_TAG_SIZE] = NULL;
    __u64 *ksyms = NULL, *lens = NULL;
    __u32 len, n, nfinfo = 0, ntags = 0;
    const char *prog_name = bpf_program__name(prog);
    char name[256];
    int fd, i;

    fd = bpf_program__fd(prog);
    if (fd < 0)
        return;

    memset(&info, 0, sizeof(info));
    len = sizeof(info);
    if (bpf_prog_get_info_by_fd(fd, &info, &len) < 0 || !info.nr_jited_ksyms)
        return;
    n = info.nr_jited_ksyms;

    ksyms = calloc(n, sizeof(*ksyms));
    lens = calloc(n, sizeof(*lens));
    finfo = calloc(n, sizeof(*finfo));
    tags = calloc(n, sizeof(*tags));
    if (!ksyms || !lens || !finfo || !tags)
        goto out;

    memset(&info, 0, sizeof(info));
    info.nr_jited_ksyms = n;
    info.jited_ksyms = (__u64)(unsigned long)ksyms;
    info.nr_jited_func_lens = n;
    info.jited_func_lens = (__u64)(unsigned long)lens;
    info.func_info_rec_size = sizeof(*finfo);
    info.nr_func_info = n;
    info.func_info = (__u64)(unsigned long)finfo;
    info.nr_prog_tags = n;
    info.prog_tags = (__u64)(unsigned long)tags;
    len = sizeof(info);
    if (bpf_prog_get_info_by_fd(fd, &info, &len) < 0)
        goto out;
    nfinfo = info.nr_func_info < n ? info.nr_func_info : n;
    ntags = info.nr_prog_tags < n ? info.nr_prog_tags : n;

    for (i = 0; i < n; i++) {
        const char *fname = NULL;
        char *p = name;

        if (!ksyms[i] || !lens[i])
            continue;
        p += sprintf(p, "bpf_prog_");
        if (i < ntags) {
            int j;
            for (j = 0; j < BPF_TAG_SIZE; j++)
                p += sprintf(p, "%02x", tags[i][j]);
        } else {
            /* no per-function tag: the main program's, the same for all */
            int j;
            for (j = 0; j < BPF_TAG_SIZE; j++)
                p += sprintf(p, "%02x", info.tag[j]);
        }
        if (i < nfinfo && finfo[i].type_id) {
            const struct btf_type *t = btf__type_by_id(src->btf, finfo[i].type_id);
            if (t)
                fname = btf__name_by_offset(src->btf, t->name_off);
        }
        if (!fname || !fname[0])
            fname = prog_name;
        sprintf(p, "_%s", fname);
        fn(priv, ksyms[i], lens[i], name);
    }

out:
    free(ksyms);
    free(lens);
    free(finfo);
    free(tags);
}

void bpf_event_ksyms(struct bpf_event *ev, bpf_event_ksym_fn fn, void *priv)
{
    struct bpf_program *prog;
    struct bpf_object *obj;

    if (!ev || !ev->s)
        return;
    obj = ev->src->skel->obj(ev->s);
    bpf_object__for_each_program(prog, obj)
        prog_ksyms(ev->src, prog, fn, priv);
}

void bpf_event_print(struct bpf_event *ev, const void *data, int size)
{
    struct bpf_event_source *src;

    if (!ev || source_parse(ev->src) < 0) {
        printf("\n");
        return;
    }
    src = ev->src;
    if (src->ops && src->ops->print) {
        src->ops->print(ev->src_ev, data, size);
        return;
    }
    bpf_event_source_print(src, data, size);
}

void bpf_event_print_row(struct bpf_event *ev, const void *data, int size)
{
    struct bpf_event_source *src;

    if (!ev || source_parse(ev->src) < 0) {
        printf("\n");
        return;
    }
    src = ev->src;
    if (src->ops && src->ops->print_row) {
        src->ops->print_row(ev->src_ev, data, size, ev->next_row++);
        return;
    }
    bpf_event_print(ev, data, size);
}

/*
 * Kernel constraint: a perf event in a PERF_EVENT_ARRAY is held by a
 * reference to its file, and the entries a map file added are removed when it
 * is released, perf_event_fd_array_release() in kernel/bpf/arraymap.c, since
 * 3b1efb196eee ("bpf, maps: flush own entries on perf map release"), in v4.8
 * (before, when the map is freed). So the BPF object and the evsel's fds can
 * go in either order.
 */
void bpf_event_free(struct bpf_event *ev)
{
    if (!ev)
        return;
    bpf_event_release_src(ev);
    if (ev->src->iter) {
        list_del_init(&ev->iter_start_hook.node);
        list_del_init(&ev->iter_stop_hook.node);
        if (ev->iter_timer_inited) {
            timer_destroy(&ev->iter_timer);
            ev->iter_timer_inited = false;
        }
        iter_worker_cancel(ev);
        ev->iter_stopped = true;
        if (ev->iter_fd >= 0) {
            close(ev->iter_fd);
            ev->iter_fd = -1;
        }
        if (ev->iter_link) {
            bpf_link__destroy(ev->iter_link);
            ev->iter_link = NULL;
        }
        free(ev->iter_tokbuf);
        ev->iter_tokbuf = NULL;
    }
    if (ev->s)
        ev->src->skel->destroy(ev->s);
    free((int *)ev->scope.cpus);
    free((int *)ev->scope.tgids);
    free(ev);
}
