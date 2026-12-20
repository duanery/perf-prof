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
#include <sys/stat.h>
#include <pwd.h>
#include <grp.h>
#include <monitor.h>
#include <expr.h>
#include <bpf_event.h>

#ifdef CONFIG_LIBBPF

#include <bpf/libbpf.h>
#include <bpf/btf.h>
#include <bpf/bpf.h>
#include <linux/bpf_disasm.h>
#include <perf/evsel.h>
#include <perf/cpumap.h>
#include <perf/threadmap.h>
#include <bpf_expr_filter.h>
#include <bpf-skel/bpf_event.bpf.h>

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
};

static struct bpf_event_source *sources;
static struct bpf_event_pending_ops *pending_ops;
static struct bpf_event_module *modules;
/* The module being dlopen()ed, whose constructors are registering; NULL for perf-prof's own. */
static const char *loading;

static struct bpf_event_source *source_lookup(const char *name);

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
    int i;

    if (source_parse(src) < 0) {
        printf("\n");
        return;
    }
    if (src->ops && src->ops->print) {
        src->ops->print(data, size);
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
            printf(" %s=", name);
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
        if (is_char(src, elem)) {
            printf(" %s=%.*s", name, (int)strnlen(p, n), (const char *)p);
            continue;
        }
        printf(" %s={", name);
        for (j = 0; j < n; j++) {
            if (j)
                printf(",");
            print_scalar(src, elem, p + j * esize, esize);
        }
        printf("}");
    }
    printf("\n");
}

/* ---- instances ---- */

struct bpf_event *bpf_event_new(struct bpf_event_source *src, const struct bpf_event_scope *scope,
                                const struct perf_event_attr *tmpl)
{
    struct perf_event_attr attr = *tmpl;
    struct perf_cpu_map *cpus = NULL;
    struct perf_thread_map *threads = NULL;
    struct bpf_event *ev;

    if (source_parse(src) < 0)
        return NULL;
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

    ev = calloc(1, sizeof(*ev));
    if (!ev)
        return NULL;
    ev->src = src;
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

    /*
     * Kernel constraint: __bpf_perf_event_output() in kernel/trace/bpf_trace.c
     * outputs to the map entry of the current cpu, and drops the event if
     * that is empty (-ENOENT) or holds an event of another cpu (-EOPNOTSUPP),
     * already in a43eec304259 ("bpf: introduce bpf_perf_event_output()
     * helper"), in v4.4. So the evsel is opened per cpu, for no task, on every
     * cpu an event may happen on: the traced ones, or all of them when tracing
     * processes, which run anywhere. Events on other cpus are lost.
     */
    cpus = scope->type == BPF_EVENT_SCOPE_CPU ? perf_cpu_map__new_array(scope->nr_cpus, scope->cpus) :
                                                perf_cpu_map__new(NULL);
    threads = perf_thread_map__new_dummy();
    if (!cpus || !threads)
        goto failed;
    ev->evsel = perf_evsel__new(&attr);
    if (!ev->evsel)
        goto failed;
    perf_evsel__set_own_cpus(ev->evsel, cpus);
    perf_evsel__set_own_threads(ev->evsel, threads);
    perf_cpu_map__put(cpus);
    perf_thread_map__put(threads);
    return ev;

failed:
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
    libbpf_print_fn_t old = NULL;
    int err;

    ev->s = src->skel->open();
    if (!ev->s) {
        fprintf(stderr, "bpf:%s: failed to open the BPF object\n", src->name);
        return STEP_FAILED;
    }
    /* The fallback without the filter follows, the error of this try only distracts. */
    if (quiet && !verbose)
        old = libbpf_set_print(quiet_print);

    err = STEP_FILTER;
    if (filter && bpf_expr_filter_apply(src->skel->obj(ev->s), filter, verbose) < 0)
        goto failed;

    err = STEP_FAILED;
    if (src->ops && src->ops->prepare) {
        int ret = src->ops->prepare(ev->s, &ev->scope);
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
            bpf_event_dump_progs(src->skel->obj(ev->s));
        goto failed;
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
        err = src->skel->attach(ev->s);
        if (err)
            fprintf(stderr, "bpf:%s: failed to attach: %s\n", src->name, strerror(-err));
    }
    if (err) {
        src->skel->destroy(ev->s);
        ev->s = NULL;
        return err < 0 ? err : -EINVAL;
    }
    return ret;
}

void *bpf_event_skel(struct bpf_event *ev)
{
    return ev->s;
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
    if (ev->s)
        ev->src->skel->destroy(ev->s);
    free((int *)ev->scope.cpus);
    free((int *)ev->scope.tgids);
    free(ev);
}

#endif
