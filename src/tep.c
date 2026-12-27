#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <string.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <errno.h>
#include <fnmatch.h>
#include <linux/string.h>
#include <linux/time64.h>
#include <api/fs/tracing_path.h>
#include <monitor.h>
#include <tep.h>
#include <stack_helpers.h>
#include <api/fs/fs.h>
#include <trace_helpers.h>
#include <event-parse-local.h>
#include <bpf_event.h>
#include "perf_regs_mask.h"

#define PLUGINS_DIR "/usr/lib64/perf-prof/traceevent/plugins"

static struct tep_handle *tep = NULL;
static struct tep_plugin_list *plugins = NULL;
static int resolver_ref = 0;
static int global_comm = 0;
int kprobe_type = 0;
int uprobe_type = 0;
static char *kprobe_retprobe = NULL;
static char *uprobe_retprobe = NULL;

/*
 * The tp->id of a BPF event source: BPF_EVENT_BASE + its index in this table,
 * appended the first time a source is used. The ids are not stable across
 * processes, which is why push= and pull= refuse BPF events.
 */
static struct bpf_event_source **bpf_ids;
static int nr_bpf_ids;

static int tp_bpf_id(struct bpf_event_source *src)
{
    struct bpf_event_source **ids;
    int i;

    for (i = 0; i < nr_bpf_ids; i++)
        if (bpf_ids[i] == src)
            return BPF_EVENT_BASE + i;
    ids = realloc(bpf_ids, (nr_bpf_ids + 1) * sizeof(*ids));
    if (!ids)
        return -1;
    bpf_ids = ids;
    bpf_ids[nr_bpf_ids] = src;
    return BPF_EVENT_BASE + nr_bpf_ids++;
}

static struct bpf_event_source *tp_bpf_source(int id)
{
    id -= BPF_EVENT_BASE;
    return id >= 0 && id < nr_bpf_ids ? bpf_ids[id] : NULL;
}

/*
 * Kernel constraint: the reserved field names of the kprobe/uprobe events,
 * taken from kernel/trace/trace_probe.h, already in v3.10.
 */
#define FIELD_STRING_IP     "__probe_ip"
#define FIELD_STRING_RETIP  "__probe_ret_ip"
#define FIELD_STRING_FUNC   "__probe_func"

/*
 * Kernel constraint: the perf_kprobe and perf_uprobe PMUs create a probe by
 * perf_event_open() alone, no kprobe_events / uprobe_events, since
 * e12f03d7031a ("perf/core: Implement the 'perf_kprobe' PMU") and
 * 33ea4b24277b ("perf/core: Implement the 'perf_uprobe' PMU"), in v4.17. Their
 * type and the retprobe bit of attr.config are in sysfs. Without them the type
 * is 0, and kprobe:/uprobe: events are refused.
 */
__ctor
static void __kprobe_uprobe(void)
{
    size_t size;
    sysfs__read_int("bus/event_source/devices/kprobe/type", &kprobe_type);
    sysfs__read_int("bus/event_source/devices/uprobe/type", &uprobe_type);
    if (sysfs__read_str("bus/event_source/devices/kprobe/format/retprobe", &kprobe_retprobe, &size) < 0)
        kprobe_type = 0;
    else
        kprobe_retprobe = realloc(kprobe_retprobe, size);
    if (sysfs__read_str("bus/event_source/devices/uprobe/format/retprobe", &uprobe_retprobe, &size) < 0)
        uprobe_type = 0;
    else
        uprobe_retprobe = realloc(uprobe_retprobe, size);

}

void pr_stat(const char *fmt, ...)
{
    /* Disable libtraceevent printing.
     *
     * registering plugin:
     * overriding event
     * removing override handler for event
     */
}

/*
 * on_demand_ksym_resolver - Delayed kernel symbol resolver with lazy loading
 *
 * This function implements lazy loading of kernel symbols to avoid the expensive
 * ksyms__load() operation during program startup. The /proc/kallsyms file can
 * be very large and loading it is time-consuming.
 *
 * The resolver only triggers symbol table loading on first actual use, such as
 * when printing events with %ps format specifier for kernel function names.
 * This significantly improves perf-prof startup performance for use cases that
 * don't require symbol resolution.
 */
static char *on_demand_ksym_resolver(void *priv, unsigned long long *addrp, char **modp)
{
    /* Load kernel symbols only on first actual resolution request */
    if (resolver_ref == 0) {
        function_resolver_ref();  /* This calls ksyms__load() internally */
        resolver_ref = 1;
    }

    return function_resolver(priv, addrp, modp);
}

/*
 * tep__ref() - Get fully initialized tep handle with plugins and global_comm
 *
 * Use this when you need:
 * - Global comm tracking: Process name tracking across the system
 * - Plugin support: Event pretty-printing and enhanced formatting
 * - Full tracepoint functionality: Complete event processing capabilities
 */
struct tep_handle *tep__ref(void)
{
    if (!tep) {
        tep = tep_alloc();
        if (!tep)
            return NULL;
    } else
        tep_ref(tep);

    if (!plugins) {
        tep_add_plugin_path(tep, (char *)PLUGINS_DIR, TEP_PLUGIN_FIRST);
        plugins = tep_load_plugins(tep);
        tep_set_function_resolver(tep, on_demand_ksym_resolver, NULL);
    }
    if (global_comm == 0 && global_comm_ref() == 0)
        global_comm = 1;
    return tep;
}

/*
 * tep__ref_light() - Get lightweight tep handle without plugins or global_comm
 *
 * This is a performance-optimized version of tep__ref() that provides minimal
 * tep functionality without expensive initialization overhead. It can be called
 * from both internal tep.c functions and external code that doesn't need full
 * initialization.
 *
 * Use this when you only need:
 * - Event ID lookup: Query event identifiers
 * - Field information: Access event field definitions
 * - Basic tep operations: Event structure queries
 * - Internal utility functions: Helper operations within tep.c
 *
 * Benefits:
 * - Fast initialization: Avoids expensive global_comm_ref() call
 * - Lower overhead: Suitable for frequent internal calls
 * - Flexible upgrade: Can call tep__ref() later if full features needed
 *
 * Typical users:
 * - Internal tep.c functions (tep__event_id, tep__pid_to_comm, etc.)
 * - Utility functions that only query event metadata
 * - Code paths that don't need process name tracking
 * - Performance-sensitive event lookups
 *
 * Lifecycle scenarios:
 *
 * Scenario 1: Full initialization already done
 *   caller:   tep__ref()       -> tep with full init (refcount=1)
 *   caller:   tep__ref_light() -> increment refcount (refcount=2)
 *   caller:   tep__unref()     -> decrement (refcount=1)
 *   caller:   tep__unref()     -> free with full cleanup
 *
 * Scenario 2: Only lightweight operations needed
 *   caller:   tep__ref_light() -> minimal tep (refcount=1, no plugins/global_comm)
 *   caller:   tep__unref()     -> free minimal tep (plugins=NULL safely handled)
 *
 * Scenario 3: Upgrade from light to full
 *   caller:   tep__ref_light() -> minimal tep (refcount=1)
 *   caller:   tep__ref()       -> initialize plugins/global_comm (refcount=2)
 *   caller:   tep__unref()     -> decrement (refcount=1)
 *   caller:   tep__unref()     -> free with full cleanup
 *
 * Important notes:
 * - Always pair with tep__unref() to properly manage reference counting
 * - Returned tep may have limited functionality (no plugins, no resolver)
 * - Can safely call tep__ref() later to upgrade to full initialization
 * - tep__unref() safely handles both minimal and full tep cleanup
 * - Safe to mix with tep__ref() calls
 */
struct tep_handle *tep__ref_light(void)
{
    if (tep != NULL) {
        tep_ref(tep);
        return tep;
    }
    tep = tep_alloc();
    return tep;
}

void tep__unref(void)
{
    if (tep == NULL)
        return;

    if (tep_get_ref(tep) == 1) {
        if (global_comm) {
            global_comm_unref();
            global_comm = 0;
        }
        tep_reset_function_resolver(tep);
        if (resolver_ref) {
            function_resolver_unref();
            resolver_ref = 0;
        }
        if (plugins) {
            tep_unload_plugins(plugins, tep);
            plugins = NULL;
        }
        tep_free(tep);
        tep = NULL;
    } else
        tep_unref(tep);
}

int tep__event_id(const char *sys, const char *name)
{
    char format[256];
    struct stat st;
    struct tep_event *event;
    int id = -1;

    if (!tep) {
        char path[256];
        snprintf(path, sizeof(path), "%s/events/%s/%s/id", tracing_path_mount(), sys, name);
        filename__read_int(path, &id);
        return id;
    }

    tep__ref_light();
    event = tep_find_event_by_name(tep, sys, name);
    if (event) {
        id = event->id;
        goto unref;
    }
    snprintf(format, sizeof(format), "%s/events/%s/%s/format", tracing_path_mount(), sys, name);
    if (stat(format, &st) == 0) {
        FILE *fp;
        size_t size = 65536;
        char *buff = malloc(size);

        if (!buff)
            goto unref;
        fp = fopen(format, "r");
        if (!fp) {
            free(buff);
            goto unref;
        }
        size = fread(buff, 1, size, fp);
        if (ferror(fp) || size == 0) {
            fclose(fp);
            free(buff);
            goto unref;
        }
        fclose(fp);

        if (tep_parse_format(tep, &event, buff, size, sys) != TEP_ERRNO__SUCCESS)
            event = NULL;
        free(buff);

        if (event)
            id = event->id;
    }
unref:
    tep__unref();
    return id;
}

void tep__update_comm(const char *comm, int pid)
{
    char buff[16];

    if (global_comm)
        return;

    if (comm == NULL) {
        char path[64];
        int fd, len;

        snprintf(path, sizeof(path), "/proc/%d/comm", pid);
        fd = open(path, O_RDONLY);
        if (fd < 0)
            return;
        len = (int)read(fd, buff, sizeof(buff));
        close(fd);
        if (len <= 0)
            return;
        len--;
        if (buff[len] == '\n' || len == sizeof(buff)-1)
            buff[len] = '\0';
        comm = buff;
    }
    tep__ref_light();
    tep_override_comm(tep, comm, pid);
    tep__unref();
}

const char *tep__pid_to_comm(int pid)
{
    const char *comm;

    if (global_comm) {
        comm = global_comm_get(pid);
        return comm ? comm : "<...>";
    }

    tep__ref_light();
    comm = tep_data_comm_from_pid(tep, pid);
    tep__unref();
    return comm;
}

void tep__print_event(unsigned long long ts, int cpu, void *data, int size)
{
    struct tep_record record;
    struct trace_seq s;
    struct tep_event *e;

    ts = (ts + 500) / 1000; // us

    memset(&record, 0, sizeof(record));
    record.ts = ts;
    record.cpu = cpu;
    record.size = size;
    record.data = data;

    tep__ref();
    // For KPROBE, common_type = 0, e = NULL.
    e = tep_find_event_by_record(tep, &record);

    trace_seq_init(&s);
    if (global_comm) {
        int pid = tep_data_pid(tep, &record);
        char *comm = global_comm_get(pid);
        trace_seq_printf(&s, "%16s %6u ", comm ? : "<...>", pid);
        tep_print_event(tep, &s, &record, "%s", TEP_PRINT_LATENCY);
        if (likely(cpu >= 0))
            trace_seq_printf(&s, " [%03d] %llu.%06llu: %s:%s: ", cpu, ts/USEC_PER_SEC, ts%USEC_PER_SEC,
                         e ? e->system : "NULL", e ? e->name : "NULL");
        else
            trace_seq_printf(&s, " [---] %llu.%06llu: %s:%s: ", ts/USEC_PER_SEC, ts%USEC_PER_SEC,
                         e ? e->system : "NULL", e ? e->name : "NULL");
    } else {
        if (likely(cpu >= 0))
            tep_print_event(tep, &s, &record, "%16s %6u %s [%03d] %6d: ", TEP_PRINT_COMM, TEP_PRINT_PID,
                    TEP_PRINT_LATENCY, TEP_PRINT_CPU, TEP_PRINT_TIME);
        else
            tep_print_event(tep, &s, &record, "%16s %6u %s [---] %6d: ", TEP_PRINT_COMM, TEP_PRINT_PID,
                    TEP_PRINT_LATENCY, TEP_PRINT_TIME);
        trace_seq_printf(&s, "%s:%s: ", e ? e->system : "NULL", e ? e->name : "NULL");
    }
    if (e)
        tep_print_event(tep, &s, &record, "%s\n", TEP_PRINT_INFO);
    else
        trace_seq_printf(&s, "\n");
    tep__unref();
    trace_seq_do_fprintf(&s, stdout);
    trace_seq_destroy(&s);
}

bool tep__event_has_field(int id, const char *field)
{
    bool has_field = false;
    struct tep_event *event;

    tep__ref_light();
    event = tep_find_event(tep, id);
    if (event) {
        has_field = !!tep_find_any_field(event, field);
    }
    tep__unref();

    return has_field;
}

int tep__event_field_size(int id, const char *field)
{
    struct tep_event *event;
    struct tep_format_field *format;
    int size = -1;

    tep__ref_light();
    event = tep_find_event(tep, id);
    if (event) {
        format = tep_find_any_field(event, field);
        if (format)
            size = format->size;
    }
    tep__unref();

    return size;
}

/*
 * Check if a string field should be treated as binary data.
 *
 * Determination order:
 *  1. %p format in print_fmt → binary (pointer-formatted data, e.g., %pI4, %pM)
 *  2. %s format in print_fmt → string
 *  3. u8 or unsigned char type → binary
 *     Uses strstr instead of TEP_FIELD_IS_SIGNED because kernel commit
 *     3bc753c06dd0 ("kbuild: treat char as always unsigned") makes char
 *     unsigned, so IS_SIGNED is unreliable for distinguishing char arrays.
 *  4. Otherwise → string
 *
 * Returns true if the field's IS_STRING flag should be cleared.
 */
bool tep__string_field_as_binary(struct tep_event *event, struct tep_format_field *field)
{
    struct tep_print_parse *parse = event->print_fmt.print_cache;

    if (!(field->flags & TEP_FIELD_IS_STRING))
        return false;

    while (parse) {
        if (parse->type == PRINT_FMT_ARG_POINTER &&
            parse->arg && parse->arg->type == TEP_PRINT_FIELD) {
            if (strcmp(parse->arg->field.name, field->name) == 0)
                return true;
        }
        if (parse->type == PRINT_FMT_ARG_STRING &&
            parse->arg && parse->arg->type == TEP_PRINT_FIELD) {
            if (strcmp(parse->arg->field.name, field->name) == 0)
                return false;
        }
        parse = parse->next;
    }

    if (strstr(field->type, "u8") || strstr(field->type, "unsigned"))
        return true;

    return false;
}

int tep__event_size(int id)
{
    struct tep_event *event;
    struct tep_format_field **fields;
    int size = -1;

    if (id >= BPF_EVENT_BASE) {
        struct bpf_event_source *src = tp_bpf_source(id);
        return src ? bpf_event_source_size(src) : -1;
    } else if (id == KPROBE || id == UPROBE)
        return sizeof(struct kprobe_trace_entry_head);
    else if (id == KRETPROBE || id == URETPROBE)
        return sizeof(struct kretprobe_trace_entry_head);

    tep__ref_light();
    event = tep_find_event(tep, id);
    if (event) {
        fields = tep_event_fields(event);
        if (fields) {
            int i = 0;
            while (fields[i]) {
                if (fields[i]->offset + fields[i]->size > size)
                    size = fields[i]->offset + fields[i]->size;
                i++;
            }
            free(fields);
        }
    }
    tep__unref();
    return size;
}

static event_fields *kprobe_uprobe_event_fields(int id)
{
    event_fields *ef = NULL;
    int nr_fields = 0;
    struct trace_entry entry;
    int offset = 0;

    if (id == KPROBE || id == UPROBE)
        nr_fields = 5;
    else if (id == KRETPROBE || id == URETPROBE)
        nr_fields = 6;
    else
        return NULL;

    ef = calloc(1, (nr_fields+1) * sizeof(*ef));
    if (!ef) return NULL;

    #define EF(i, _name, _size, _unsigned) \
        ef[i].name = _name; \
        ef[i].offset = offset; \
        ef[i].size = ef[i].elementsize = _size; \
        ef[i].is_unsigned = _unsigned; \
        offset += _size;

    EF(0, "common_type", sizeof(entry.common_type), 1);
    EF(1, "common_flags", sizeof(entry.common_flags), 1);
    EF(2, "common_preempt_count", sizeof(entry.common_preempt_count), 1);
    EF(3, "common_pid", sizeof(entry.common_pid), 0);
    if (id == KPROBE || id == UPROBE) {
        EF(4, FIELD_STRING_IP, sizeof(unsigned long), 1);
    } else if (id == KRETPROBE || id == URETPROBE) {
        EF(4, FIELD_STRING_FUNC, sizeof(unsigned long), 1);
        EF(5, FIELD_STRING_RETIP, sizeof(unsigned long), 1);
    }
    return ef;
}

event_fields *tep__event_fields(int id)
{
    struct tep_event *event;
    struct tep_format_field **common_fields;
    struct tep_format_field **fields;
    int nr_common = 0, nr_fields = 0, nr_dynamic = 0, first_dynamic = -1;
    int extra_len = 0;
    event_fields *ef = NULL;
    char *extra = NULL;
    int i = 0, f = 0;

    if (id >= BPF_EVENT_BASE) {
        struct bpf_event_source *src = tp_bpf_source(id);
        return src ? bpf_event_source_fields(src) : NULL;
    }
    if (id > TRACE_EVENT_TYPE_MAX)
        return kprobe_uprobe_event_fields(id);

    tep__ref_light();
    event = tep_find_event(tep, id);
    if (!event)
        goto _return;

    common_fields = tep_event_common_fields(event);
    fields = tep_event_fields(event);
    if (!common_fields || !fields)
        goto _return;

    while (common_fields[nr_common]) nr_common++;
    while (fields[nr_fields]) {
        if (fields[nr_fields]->flags & TEP_FIELD_IS_DYNAMIC) {
            /* For dynamic fields, we need to create additional fields:
             * - First dynamic field creates 3 entries: base, base_offset, base_len
             * - Subsequent dynamic fields create 2 entries: base_offset, base_len
             */
            int dyns = (nr_dynamic==0 ? 3 : 2);
            extra_len += dyns * strlen(fields[nr_fields]->name) + sizeof("_offset") + sizeof("_len");
            nr_dynamic += dyns-1;
        }
        nr_fields++;
    }

    ef = calloc(1, (nr_common + nr_fields + nr_dynamic + 1) * sizeof(*ef) + extra_len);
    if (!ef)
        goto _free;
    extra = (char *)ef + (nr_common + nr_fields + nr_dynamic + 1) * sizeof(*ef);

    f = 0;
    while (common_fields[f]) {
        ef[i].name = common_fields[f]->name;
        ef[i].offset = common_fields[f]->offset;
        ef[i].size = common_fields[f]->size;
        ef[i].elementsize = common_fields[f]->elementsize;
        ef[i].is_unsigned = !(common_fields[f]->flags & TEP_FIELD_IS_SIGNED);
        i++;
        f++;
    }
    f = 0;
    while (fields[f]) {
        if (fields[f]->flags & TEP_FIELD_IS_DYNAMIC) {
            ef[i].name = extra;
            extra += sprintf((char *)ef[i].name, "%s_offset", fields[f]->name)+1;
            ef[i].offset = fields[f]->offset;
            ef[i].size = 2;
            ef[i].elementsize = 2;
            ef[i].is_unsigned = 1;
            i++;

            ef[i].name = extra;
            extra += sprintf((char *)ef[i].name, "%s_len", fields[f]->name)+1;
            ef[i].offset = fields[f]->offset + 2;
            ef[i].size = 2;
            ef[i].elementsize = 2;
            ef[i].is_unsigned = 1;

            if (first_dynamic < 0)
                first_dynamic = f;
        } else {
            ef[i].name = fields[f]->name;
            ef[i].offset = fields[f]->offset;
            ef[i].size = fields[f]->size;
            ef[i].elementsize = fields[f]->elementsize;
            ef[i].is_unsigned = !(fields[f]->flags & TEP_FIELD_IS_SIGNED);
        }
        i++;
        f++;
    }
    if (first_dynamic >= 0 && i > 0) {
        /* Create the base field entry for the first dynamic field.
         * This field represents the actual dynamic data and is marked
         * as an array type (size=0) to indicate variable length. */
        ef[i].name = fields[first_dynamic]->name;
        ef[i].offset = ef[i-1].offset + ef[i-1].size;
        ef[i].size = 0; /* Mark as ARRAY type for variable length */
        ef[i].elementsize = 1;
        i++;
    }
    ef[i].name = NULL;

_free:
    if (common_fields) free(common_fields);
    if (fields) free(fields);
_return:
    tep__unref();
    return ef;
}

char *next_sep(char *s, int c)
{
    while (*s) {
        if (*s == (char)c)
            return (char *)s;
        if (*s == '\'' || *s == '"') {
            int quote = *s++;
            while (*s && *s++ != quote);
        } else if (*s == '(') {
            s = next_sep(++s, ')');
            if (!s) break;
            s++;
        } else
            s++;
    }
    return NULL;
}

static char *rm_quotes(char *s, char fill)
{
    // Remove single and double quotes around `s'
    if (s && (s[0] == '\'' || s[0] == '"')) {
        int len = strlen(s);
        if (s[len-1] == s[0]) {
            s[len-1] = fill;
            s[0] = fill;
            return s+1;
        }
    }
    return s;
}

/*
 * The SQL clauses of agg take a space as well as '=', and are matched by
 * prefix: "groupby pid", "label comm", "orderby group asc", "having sum>10", or
 * "having=sum==10". Matching the keyword first keeps a '=' in the value,
 * e.g. "having sum==10", from splitting the attribute.
 *
 * Returns the value, and terminates attr after the keyword, or NULL if attr
 * is not a clause.
 */
static char *sql_clause(char *attr)
{
    static const char *clauses[] = {"groupby", "label", "orderby", "having"};
    int i;

    for (i = 0; i < ARRAY_SIZE(clauses); i++) {
        size_t len = strlen(clauses[i]);
        char *value = attr + len;

        if (strncmp(attr, clauses[i], len) != 0)
            continue;
        if (*value == '=')
            value++;
        else if (*value == ' ') {
            while (*value == ' ')
                value++;
        } else
            continue;
        attr[len] = '\0';
        return value;
    }
    return NULL;
}

enum event_head_kind {
    EVT_HEAD_TRACEPOINT,   /* sys:name */
    EVT_HEAD_PROFILER,     /* profiler[/option/...] */
    EVT_HEAD_KPROBE,       /* kprobe:[module:]fn[+off] | kprobe:0xADDR */
    EVT_HEAD_KRETPROBE,    /* kretprobe:[module:]fn    | kretprobe:0xADDR */
    EVT_HEAD_UPROBE,       /* uprobe:binary:fn[+off]   | uprobe:binary:offset */
    EVT_HEAD_URETPROBE,    /* uretprobe:binary:fn      | uretprobe:binary:offset */
    EVT_HEAD_BPF,          /* bpf:name, a BPF event source */
};

struct event_head {
    enum event_head_kind kind;
    /* For tracepoint & probe: `sys` and `body` are '\0'-terminated slices of
     * the original event string (the ':' between them has been overwritten
     * with '\0'). For profiler: `sys` is the profiler name; `body` is NULL. */
    char *sys;
    char *body;
    /* Points at the '/' that starts /filter/... within the event string,
     * or NULL if there is no /filter/ block. Not '\0'-terminated by the
     * parser — the caller is responsible for splitting further. */
    char *head_end;
};

static bool head_starts_with(const char *s, const char *prefix, char **rest)
{
    size_t n = strlen(prefix);
    if (strncmp(s, prefix, n) == 0) {
        if (rest) *rest = (char *)s + n;
        return true;
    }
    return false;
}

/* For kprobe/kretprobe head, first '/' is the filter delimiter — head has no
 * '/' inside. */
static char *kprobe_head_end(char *body)
{
    return next_sep(body, '/');
}

/* For uprobe/uretprobe, head is "binary:target". `binary` may contain '/',
 * but not ':' (matching bpftrace); if the binary path really needs a ':',
 * quote it as '"…"'. Find the first ':' at the top level → target start,
 * then find the first '/' after target → filter delimiter. */
static char *uprobe_head_end(char *body)
{
    char *colon = next_sep(body, ':');
    if (!colon)
        return NULL; /* malformed; caller detects via tp_kprobe_uprobe */
    return next_sep(colon + 1, '/');
}

/*
 * Classify an event head; leave the input string untouched.
 *
 * `out->sys` and `out->body` are pointers *into* @s but the parser writes
 * NO '\0' anywhere: sys and body are not independent C strings on return.
 * `out->head_end` points at the '/' that starts /filter/... (or NULL).
 *
 * The caller is responsible for any splitting it needs, e.g.:
 *   if (head.head_end) *head.head_end = '\0';   // detach filter
 *   if (head.body)     head.body[-1]  = '\0';   // detach sys from body
 */
static int parse_event_head(char *s, struct event_head *out)
{
    char *rest = NULL;
    char *colon;
    char *slash_naive;
    profiler *prof;

    memset(out, 0, sizeof(*out));

    if (head_starts_with(s, "kprobe:", &rest)) {
        out->kind = EVT_HEAD_KPROBE;
        out->sys = s;
        out->body = rest;
        out->head_end = kprobe_head_end(rest);
        return 0;
    }
    if (head_starts_with(s, "kretprobe:", &rest)) {
        out->kind = EVT_HEAD_KRETPROBE;
        out->sys = s;
        out->body = rest;
        out->head_end = kprobe_head_end(rest);
        return 0;
    }
    if (head_starts_with(s, "uprobe:", &rest)) {
        out->kind = EVT_HEAD_UPROBE;
        out->sys = s;
        out->body = rest;
        out->head_end = uprobe_head_end(rest);
        return 0;
    }
    if (head_starts_with(s, "uretprobe:", &rest)) {
        out->kind = EVT_HEAD_URETPROBE;
        out->sys = s;
        out->body = rest;
        out->head_end = uprobe_head_end(rest);
        return 0;
    }

    /*
     * A BPF event source comes before the profilers: `-e bpf:sched_rundelay' is
     * the source. It also hides a tracepoint of the same name; tracefs had a
     * `bpf' system since a67edbf4fb6d ("bpf: add initial bpf tracepoints"), in
     * v4.11, until 4d220ed0f814 ("bpf: remove tracepoints from bpf core"), in
     * v4.18. A name of the `bpf' system that is not a source falls through, and
     * the head is parsed as before it.
     */
    if (head_starts_with(s, "bpf:", &rest)) {
        bool found;
        char *paren, saved = 0;

        slash_naive = next_sep(rest, '/');
        if (slash_naive) *slash_naive = '\0';
        /* Lookup uses the name before '(', so bpf:name(args) finds the source. */
        paren = strchr(rest, '(');
        if (paren) {
            saved = *paren;
            *paren = '\0';
        }
        found = !!bpf_event_source_find(rest);
        if (paren)
            *paren = saved;
        if (slash_naive) *slash_naive = '/';
        if (found) {
            out->kind = EVT_HEAD_BPF;
            out->sys = s;
            out->body = rest;
            out->head_end = slash_naive;
            return 0;
        }
    }

    /* Non-probe. Determine tracepoint vs profiler.
     *
     * A name registered via MONITOR_REGISTER is tried whole, colon or not, so
     * the head — up to the first '/' if any — must be tried against
     * monitor_find() FIRST. Only if that fails, and the head contains ':', do
     * we fall back to "sys:name" tracepoint parsing.
     *
     * monitor_find() needs a null-terminated string, so temporarily terminate
     * at slash_naive and restore before returning — the input must be pristine
     * on any return path. */
    slash_naive = next_sep(s, '/');
    if (slash_naive) *slash_naive = '\0';
    prof = monitor_find(s);
    if (slash_naive) *slash_naive = '/';

    if (prof) {
        out->kind = EVT_HEAD_PROFILER;
        out->sys = s;
        out->body = NULL;
        out->head_end = slash_naive;
        return 0;
    }

    colon = strchr(s, ':');
    if (colon && (!slash_naive || colon < slash_naive)) {
        /* tracepoint sys:name */
        out->kind = EVT_HEAD_TRACEPOINT;
        out->sys = s;
        out->body = colon + 1;
        out->head_end = slash_naive;
        return 0;
    }

    /* No ':' in head, and monitor_find() didn't recognize it either — treat
     * as profiler; the caller will produce a "profiler X not found" error
     * once it re-runs monitor_find(). */
    out->kind = EVT_HEAD_PROFILER;
    out->sys = s;
    out->body = NULL;
    out->head_end = slash_naive;
    return 0;
}

static int parse_offset(const char *s, unsigned long *out)
{
    char *end = NULL;
    unsigned long v;
    if (!s || !*s) return -1;
    v = strtoul(s, &end, 0); /* auto-detects 0x prefix */
    if (!end || *end) return -1;
    *out = v;
    return 0;
}

/*
 * Fill tp->{kprobe_func, uprobe_path, probe_offset} from a probe body.
 *
 * `kind` is one of EVT_HEAD_K{,RET}PROBE / EVT_HEAD_U{,RET}PROBE.
 * `body` is the substring AFTER the leading "sys:" prefix, with any /filter/
 *        already stripped (i.e., the head's target-only portion).
 *
 * Formats accepted:
 *   k[ret]probe:  fn | fn+off | module:fn | module:fn+off | 0xADDR
 *                 (kretprobe rejects +off)
 *   uprobe:       /path/to/bin:fn | /path/to/bin:fn+off | /path/to/bin:offset
 *   uretprobe:    /path/to/bin:fn | /path/to/bin:offset
 *                 (rejects fn+off; a bare offset is allowed to disambiguate
 *                  duplicate-named symbols in the binary)
 *
 * Returns id (KPROBE / KRETPROBE / UPROBE / URETPROBE) or -1.
 */
static int tp_kprobe_uprobe(struct tp *tp, enum event_head_kind kind, char *body, char **name_out)
{
    int id;
    bool is_ret;
    bool is_uprobe;
    char resolved_path[PATH_MAX];

    switch (kind) {
    case EVT_HEAD_KPROBE:    id = kprobe_type ? KPROBE    : -1; is_ret = false; is_uprobe = false; break;
    case EVT_HEAD_KRETPROBE: id = kprobe_type ? KRETPROBE : -1; is_ret = true;  is_uprobe = false; break;
    case EVT_HEAD_UPROBE:    id = uprobe_type ? UPROBE    : -1; is_ret = false; is_uprobe = true;  break;
    case EVT_HEAD_URETPROBE: id = uprobe_type ? URETPROBE : -1; is_ret = true;  is_uprobe = true;  break;
    case EVT_HEAD_TRACEPOINT:
    case EVT_HEAD_PROFILER:
    case EVT_HEAD_BPF:
    default: return -1;
    }
    if (id < 0)
        return -1;

    tp->kprobe_func = NULL;
    tp->uprobe_path = NULL;
    tp->probe_offset = 0;

    if (is_uprobe) {
        /* body = "/path/to/bin:target" (binary contains no ':' at top level;
         * a binary path with a literal ':' can be quoted). */
        char *first_colon = next_sep(body, ':');
        char *target;
        char *plus;
        unsigned long off = 0;

        if (!first_colon || first_colon == body) {
            fprintf(stderr, "uprobe: expected 'binary:target', got '%s'\n", body);
            return -1;
        }
        *first_colon = '\0';
        target = first_colon + 1;
        body = rm_quotes(body, '\0');

        if (!realpath(body, resolved_path) ||
            access(resolved_path, X_OK) != 0) {
            fprintf(stderr, "uprobe: binary '%s' not accessible\n", body);
            return -1;
        }
        tp->uprobe_path = strdup(resolved_path);
        if (!tp->uprobe_path)
            return -1;
        /* Pin the parsed symbol table so subsequent syms__file_offset()
         * for the same binary in this tp_list_new() reuses it. Balanced
         * by syms__file_unpin() at the tp_list_new() exit. */
        syms__file_pin(tp->uprobe_path);
        *name_out = target;

        plus = strchr(target, '+');
        if (plus) {
            if (is_ret) {
                fprintf(stderr, "uretprobe: '+offset' not supported\n");
                return -1;
            }
            *plus = '\0';
            if (parse_offset(plus + 1, &off) < 0) {
                fprintf(stderr, "uprobe:%s:%s bad offset '+%s'\n", body, target, plus + 1);
                return -1;
            }
        }
        if (*target) {
            char *err_msg = NULL;
            unsigned long sym_off = syms__file_offset(resolved_path, target, &err_msg);
            if (err_msg) {
                fputs(err_msg, stderr);
                free(err_msg);
                return -1;
            }
            if (sym_off) {
                tp->probe_offset = sym_off + off;
            } else if (plus) {
                fprintf(stderr, "uprobe symbol '%s' not found in %s\n",
                        target, resolved_path);
                return -1;
            } else {
                unsigned long num_off;
                if (parse_offset(target, &num_off) < 0) {
                    fprintf(stderr, "uprobe: '%s' is neither a symbol in %s nor a valid offset\n",
                            target, resolved_path);
                    return -1;
                }
                tp->probe_offset = num_off;
            }
        } else {
            fprintf(stderr, "uprobe: empty target after '%s:' (expected fn, fn+off, or offset)\n", body);
            return -1;
        }
        if (!tp->probe_offset) {
            fprintf(stderr, "uprobe: resolved offset for '%s' is 0 in %s\n",
                    target, resolved_path);
            return -1;
        }
        return id;
    }

    /* k[ret]probe */
    {
        char *plus;
        unsigned long off = 0;
        char *first_colon = strchr(body, ':');
        char *module = NULL;
        char *fn;
        struct ksyms *ksyms;
        const struct ksym *ksym;

        /* "0xADDR" (or decimal address) form: only valid when there is no
         * module prefix and no '+offset'. */
        if (!first_colon &&
            body[0] == '0' && (body[1] == 'x' || body[1] == 'X')) {
            unsigned long addr;
            if (strchr(body, '+')) {
                fprintf(stderr, "%s: '+offset' not allowed with absolute address '%s'\n",
                        is_ret ? "kretprobe" : "kprobe", body);
                return -1;
            }
            if (parse_offset(body, &addr) < 0) {
                fprintf(stderr, "kprobe: bad address '%s'\n", body);
                return -1;
            }
            tp->kprobe_func = NULL;
            tp->probe_offset = addr;
            *name_out = body;
            return id;
        }

        /* Symbol form: fn | fn+off | module:fn | module:fn+off.
         * Kernel accepts "module:fn" via kprobe_func passthrough. */
        plus = strchr(first_colon ? first_colon + 1 : body, '+');
        if (plus) {
            if (is_ret) {
                fprintf(stderr, "kretprobe: '+offset' not supported\n");
                return -1;
            }
            *plus = '\0';
            if (parse_offset(plus + 1, &off) < 0) {
                fprintf(stderr, "kprobe:%s bad offset '+%s'\n", body, plus + 1);
                return -1;
            }
        }

        if (!*body || (first_colon && !first_colon[1])) {
            fprintf(stderr, "%s:%s empty function name (expected fn, fn+off, module:fn, or 0xADDR)\n",
                    is_ret ? "kretprobe" : "kprobe", body);
            return -1;
        }

        /* Split "module:fn" for the symbol-table lookup. body itself is
         * left intact (still "module:fn") so it can be handed to the
         * kernel as kprobe_func — the kernel parses the module prefix
         * itself. */
        if (first_colon) {
            *first_colon = '\0';
            module = body;
            fn = first_colon + 1;
        } else {
            fn = body;
        }

        /* Verify the target function exists in /proc/kallsyms.
         * ksyms is pinned here (via ksyms_get) so a burst of kprobes
         * in a single -e reuses one parsed symbol table. The matching
         * global_ksyms_put() is issued at tp_list_new() exit, keyed on
         * tp->kprobe_func being non-NULL — mirroring the uprobe_path
         * pin/unpin pattern. */
        ksyms = global_ksyms_get();
        if (!ksyms) {
            fprintf(stderr, "%s: cannot load /proc/kallsyms to verify '%s'\n",
                    is_ret ? "kretprobe" : "kprobe", fn);
            if (first_colon)
                *first_colon = ':';
            return -1;
        }
        ksym = ksyms__get_symbol(ksyms, fn, module);
        if (!ksym) {
            if (module)
                fprintf(stderr, "%s: symbol '%s' not found in module '%s' (/proc/kallsyms)\n",
                        is_ret ? "kretprobe" : "kprobe", fn, module);
            else
                fprintf(stderr, "%s: symbol '%s' not found in /proc/kallsyms\n",
                        is_ret ? "kretprobe" : "kprobe", fn);
            global_ksyms_put();
            if (first_colon)
                *first_colon = ':';
            return -1;
        }

        /* Restore body to its original "module:fn" form for the kernel. */
        if (first_colon)
            *first_colon = ':';

        tp->kprobe_func = body;
        tp->probe_offset = off;
        *name_out = first_colon ? first_colon + 1 : body;
    }
    return id;
}

struct wildcard_match_ctx {
    const char *pattern;
    const char *slash;
    char *result;
};

static bool has_wildcard(const char *str)
{
    return strchr(str, '*') != NULL || strchr(str, '?') != NULL || strchr(str, '[') != NULL;
}

// Callback for matching events against wildcard pattern
static void wildcard_match_cb(char **evt_list, int evt_num, void *opaque)
{
    struct wildcard_match_ctx *ctx = opaque;
    int i;

    for (i = 0; i < evt_num; i++) {
        if (fnmatch(ctx->pattern, evt_list[i], 0) == 0) {
            ctx->result = straddf(ctx->result, free, "%s%s%s,", evt_list[i],
                                  ctx->slash ? "/" : "",
                                  ctx->slash ? ctx->slash+1 : "");
            if (!ctx->result)
                return;
        }
    }
}

// Expand wildcard event pattern to concrete event names
// Returns: expanded event string (comma-separated), or NULL on error
// Caller must free the returned string
static char *expand_wildcard_events(const char *pattern, const char *slash)
{
    struct wildcard_match_ctx ctx = {
        .pattern = pattern,
        .slash = slash,
        .result = NULL,
    };

    list_events(wildcard_match_cb, &ctx);
    if (ctx.result == NULL)
        fprintf(stderr, "No events matching pattern '%s'\n", pattern);
    return ctx.result;
}

// Expand all wildcard patterns in event_str
// Returns: expanded event string, or original string if no wildcards
// Caller must free the returned string if it differs from input
static char *expand_event_wildcards(const char *event_str)
{
    char *result = NULL;
    char *tmp_str = NULL;
    char *s, *sep;
    int result_len = 0;

    tmp_str = event_str && *event_str ? strdup(event_str) : NULL;
    if (!tmp_str)
        return NULL;

    s = tmp_str;
    while ((sep = next_sep(s, ',')) != NULL || *s) {
        char *event_name = s;
        char *slash;
        struct event_head head;

        if (sep) {
            *sep = '\0';
            s = sep + 1;
        }

        /* Classify the head. Only tracepoints (sys:name) support wildcards.
         * Probe events may embed '/' in the head (e.g. uprobe binary paths),
         * so a naive strchr('/') would misidentify path separators as the
         * filter delimiter. parse_event_head() writes no '\0' anywhere, so
         * event_name stays a complete string and non-tracepoints pass
         * through verbatim. */
        parse_event_head(event_name, &head);

        slash = head.head_end;
        if (slash)
            *slash = '\0';

        // Check if event name (before any '/') contains wildcard
        if (head.kind == EVT_HEAD_TRACEPOINT && has_wildcard(event_name)) {
            // Expand this event pattern
            // If there were attributes after the event, append them to each expanded event
            char *expanded = expand_wildcard_events(event_name, slash);
            if (!expanded) {
                free(tmp_str);
                free(result);
                return NULL;
            }
            result = straddf(result, free, expanded);
            free (expanded);
        } else {
            if (slash)
                *slash = '/';
            result = straddf(result, free, "%s,", event_name);
        }

        if (sep) *sep = ',';

        if (!result || !sep)
            break;
    }

    if (result) {
        result_len = strlen(result);
        result[result_len - 1] = '\0'; // Remove ','
        free(tmp_str);
        return result;
    } else
        return tmp_str;
}

struct tp_list *tp_list_new(struct prof_dev *dev, char *event_str)
{
    char *expanded_str;
    char *s;
    char *sep;
    int i;
    int nr_tp = 0;
    struct tp_list *tp_list = NULL;

    // Expand wildcard patterns if present
    expanded_str = expand_event_wildcards(event_str);
    if (!expanded_str)
        return NULL;

    if (dev->env->verbose)
        fprintf(stdout, "Wildcard expansion: '%s' -> '%s'\n", event_str, expanded_str);

    s = expanded_str;
    while ((sep = next_sep(s, ',')) != NULL) {
        nr_tp ++;
        s = sep + 1;
    }
    if (*s)
        nr_tp ++;

    if (nr_tp == 0) {
        free(expanded_str);
        return NULL;
    }

    tp_list = calloc(1, sizeof(struct tp_list) + nr_tp * sizeof(struct tp));
    if (!tp_list) {
        free(expanded_str);
        return NULL;
    }

    tp_list->event_str = expanded_str;
    tp_list->nr_tp = nr_tp;
    s = tp_list->event_str;
    i = 0;
    while ((sep = next_sep(s, ',')) != NULL) {
        tp_list->tp[i++].name = s;
        *sep = '\0';
        s = sep + 1;
    }
    if (*s)
        tp_list->tp[i++].name = s;

    tep__ref_light();
    /*
     * Event syntax:
     *    EVENT,EVENT,...
     * EVENT:
     *    sys:name[/filter/ATTR/ATTR/.../]
     *    profiler[/option/ATTR/ATTR/.../]
     * ATTR:
     *    stack : sample_type PERF_SAMPLE_CALLCHAIN
     *    max-stack=int : sample_max_stack
     *    top-by=field : top add and sort by this field
     *    top-add=field: top add this field
     *    ...
    **/
    for (i = 0; i < nr_tp; i++) {
        struct tp *tp = &tp_list->tp[i];
        struct tep_event *event = NULL;
        char *sys = NULL;
        char *name = NULL;
        char *filter = NULL;
        char *attr = NULL;
        int stack = 0;
        int max_stack = 0;
        bool top_by;
        char *alias = NULL;
        int id = -1;
        event_fields *fields = NULL;
        struct expr_prog *prog = NULL;
        profiler *prof = NULL;
        struct env *env = NULL;
        struct event_head head;
        char *paren;
        char *close;

        tp->dev = dev;

        parse_event_head(tp->name, &head);

        filter = head.head_end;
        if (filter) {
            *filter++ = '\0';
            attr = next_sep(filter, '/');
            if (!attr) {
                fprintf(stderr, "malformed event: %s: /filter/ATTR/../ block "
                                "must be closed with '/'\n", tp->name);
                goto err_out;
            }
            *attr++ = '\0';
        }

        /* parse_event_head leaves the input untouched. For tracepoint /
         * probe events, split sys from body by terminating the ':' between
         * them. For profiler heads, `body` is NULL and a ':' in the name
         * must be preserved as part of `sys`. */
        if (head.body)
            head.body[-1] = '\0';

        switch (head.kind) {
        case EVT_HEAD_PROFILER:
            sys = head.sys;
            prof = monitor_find(sys);
            if (!prof) {
                fprintf(stderr, "profiler %s not found\n", sys);
                goto err_out;
            }
            if (filter && filter[0])
                filter[-1] = ' ';
            rm_quotes(filter, ' ');

            env = parse_string_options(sys);
            if (!env) {
                fprintf(stderr, "profiler %s: bad option string\n", sys);
                goto err_out;
            }
            // --tsc, --kvmclock remains the same.
            env->tsc = dev->env->tsc;
            env->clock_offset = dev->env->clock_offset;
            if (env->kvmclock) free(env->kvmclock);
            env->kvmclock = dev->env->kvmclock ? strdup(dev->env->kvmclock) : NULL;
            // Using (dev->cpus, dev->threads).
            // Make sure instance is consistent between source_dev and dev.
            tp->source_dev = prof_dev_open_cpu_thread_map(prof, env, dev->cpus, dev->threads, dev);
            if (!tp->source_dev)
                goto err_out;
            prof_dev_use(tp->source_dev);
            name = sys;
            sys = NULL;
            break;

        case EVT_HEAD_TRACEPOINT:
            sys = head.sys;
            name = rm_quotes(head.body, '\0');
            id = tep__event_id(sys, name);
            if (id < 0) {
                fprintf(stderr, "%s:%s not found\n", sys, name);
                goto err_out;
            }
            event = tep_find_event_by_name(tep, sys, name);
            if (!event)
                goto err_out;
            filter = rm_quotes(filter, '\0');
            break;

        case EVT_HEAD_KPROBE:
        case EVT_HEAD_KRETPROBE:
        case EVT_HEAD_UPROBE:
        case EVT_HEAD_URETPROBE:
            sys = head.sys;
            id = tp_kprobe_uprobe(tp, head.kind, head.body, &name);
            if (id < 0)
                goto err_out;
            filter = rm_quotes(filter, '\0');
            break;

        case EVT_HEAD_BPF:
            sys = head.sys;
            name = head.body;
            paren = strchr(name, '(');
            if (paren) {
                if (paren == name) {
                    fprintf(stderr, "bpf: empty event name before '('\n");
                    goto err_out;
                }
                close = next_sep(paren + 1, ')');
                if (!close || close[1] != '\0') {
                    fprintf(stderr, "bpf:%.*s: unmatched parentheses\n",
                            (int)(paren - name), name);
                    goto err_out;
                }
                tp->bpf_args = strdup(paren + 1);
                if (!tp->bpf_args)
                    goto err_out;
                tp->bpf_args[strlen(tp->bpf_args) - 1] = '\0';
                *paren = '\0';
            }
            tp->bpf_src = bpf_event_source_find(name);
            if (tp->bpf_args && !bpf_event_source_has_new(tp->bpf_src)) {
                fprintf(stderr, "bpf:%s: this source does not take arguments\n", name);
                goto err_out;
            }
            id = tp_bpf_id(tp->bpf_src);
            if (id < 0)
                goto err_out;
            filter = rm_quotes(filter, '\0');
            break;

        default:
            goto err_out;
        }

        // ATTR
        if (attr) {
            s = attr;
            while ((sep = next_sep(s, '/')) != NULL) {
                char *value = NULL;
                attr = s;
                *sep = '\0';
                s = sep + 1;
                if ((value = sql_clause(attr)) == NULL &&
                    (sep = next_sep(attr, '=')) != NULL) {
                    *sep = '\0';
                    value = sep + 1;
                }
                // Remove single and double quotes around value
                value = rm_quotes(value, '\0');

                top_by = false;
                prog = NULL;
                if (strcmp(attr, "stack") == 0)
                    stack = 1;
                else if (strcmp(attr, "max-stack") == 0) {
                    stack = 1;
                    max_stack = value ? atoi(value) : 0;
                    if (max_stack > PERF_MAX_STACK_DEPTH)
                        max_stack = PERF_MAX_STACK_DEPTH;
                } else if (strcmp(attr, "top-by") == 0 ||
                           strcmp(attr, "top_by") == 0) {
                    top_by = true;
                    goto top_add;
                } else if (strcmp(attr, "top-add") == 0 ||
                           strcmp(attr, "top_add") == 0) {
                    top_add:
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->nr_top ++;
                    tp->top_add = realloc(tp->top_add, tp->nr_top * sizeof(*tp->top_add));
                    tp->top_add[tp->nr_top-1].field_prog = prog;
                    tp->top_add[tp->nr_top-1].field = value;
                    tp->top_add[tp->nr_top-1].event = false;
                    tp->top_add[tp->nr_top-1].top_by = top_by;
                } else if (strcmp(attr, "comm") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->comm_prog = prog;
                    tp->comm = value;
                } else if (strcmp(attr, "alias") == 0) {
                    alias = value;
                } else if (strcmp(attr, "ptr") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->mem_ptr_prog = prog;
                    tp->mem_ptr = value;
                } else if (strcmp(attr, "size") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->mem_size_prog = prog;
                    tp->mem_size = value;
                } else if (strcmp(attr, "num") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->num_prog = prog;
                    tp->num = value;
                } else if (strcmp(attr, "groupby") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->groupby_prog = prog;
                    tp->groupby = value;
                } else if (strcmp(attr, "label") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->label_prog = prog;
                    tp->label = value;
                } else if (strcmp(attr, "orderby") == 0) {
                    tp->orderby = value;
                } else if (strcmp(attr, "having") == 0) {
                    tp->having = value;
                } else if (strcmp(attr, "unit") == 0) {
                    tp->unit = value;
                } else if (strcmp(attr, "key") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->key_prog = prog;
                    tp->key = value;
                } else if (strcmp(attr, "printkey") == 0) {
                    struct global_var_declare declare[2];
                    declare[0].name = "key";
                    declare[0].offset = 0;
                    declare[0].size = declare[0].elementsize = sizeof(u64);
                    declare[0].is_unsigned = 1;
                    declare[1].name = NULL;
                    tp->printkey_prog = expr_compile(value, declare);
                    tp->printkey = value;
                    if (!tp->printkey_prog)
                        goto err_out;
                } else if (strcmp(attr, "role") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->role_prog = prog;
                    tp->role = value;
                } else if (strcmp(attr, "untraced") == 0) {
                    tp->untraced = true;
                } else if (strcmp(attr, "trigger") == 0) {
                    tp->trigger = true;
                } else if ((strcmp(attr, "push") == 0 || strcmp(attr, "pull") == 0) &&
                           id >= BPF_EVENT_BASE) {
                    fprintf(stderr, "%s:%s: %s= is not supported by BPF events\n", sys, name, attr);
                    goto err_out;
                } else if (strcmp(attr, "push") == 0) {
                    if (id >= 0 && tp_broadcast_new(tp, value) < 0) goto err_out;
                } else if (strcmp(attr, "pull") == 0) {
                    if (id >= 0 && tp_receive_new(tp, value) < 0) goto err_out;
                } else if (strcmp(attr, "vm") == 0) {
                    tp->vcpu = vcpu_info_get(value);
                    if (tp->vcpu)
                        tp->vm = value;
                } else  if (strcmp(attr, "exec") == 0) {
                    if (!fields) fields = tep__event_fields(id);
                    if (fields)  prog = expr_compile(value, fields);
                    if (!prog) { free(fields); goto err_out; }

                    tp->exec_prog = prog;
                    tp->exec = value;
                } else  if (strcmp(attr, "cpus") == 0) {
                    tp->cpus = perf_cpu_map__new(value);
                    tp->cpus = perf_cpu_map__and(tp->cpus, dev->cpus);
                    if (perf_cpu_map__nr(tp->cpus) == 0) {
                        perf_cpu_map__put(tp->cpus);
                        tp->cpus = NULL;
                    }
                } else if (strcmp(attr, "index") == 0) {
                    tp->index = value;
                } else if (strcmp(attr, "batch") == 0) {
                    tp->batch = value ? atoi(value) : 1;
                    if (tp->batch < 1) tp->batch = 1;
                } else if (strcmp(attr, "period") == 0) {
                    char *end = NULL;
                    unsigned long ns;

                    if (!tp->bpf_src || !bpf_event_source_is_iter(tp->bpf_src)) {
                        fprintf(stderr, "%s:%s: period= is only supported by BPF iterator events\n",
                                sys, name);
                        goto err_out;
                    }
                    if (!value || !value[0]) {
                        fprintf(stderr, "Syntax error: period= needs a time value\n");
                        goto err_out;
                    }
                    ns = nsparse(value, &end);
                    if (!end || *end != '\0') {
                        fprintf(stderr, "Syntax error: invalid period value: %s\n", value);
                        goto err_out;
                    }
                    tp->period = ns;
                    tp->period_set = true;
                } else if (*attr) {
                    fprintf(stderr, "Syntax error: Unknown attr %s\n", attr);
                    goto err_out;
                }
            }
            if (*s) {
                fprintf(stderr, "Syntax error: %s\n", s);
                goto err_out;
            }
        }

        tp->id = id;
        tp->idx = i;
        tp->sys = sys;
        tp->name = name;
        tp->filter = (filter && filter[0]) ? strdup(filter) : NULL;
        tp->stack = stack;
        tp->max_stack = max_stack;
        tp->alias = alias;
        tp->kernel = !tp->receive;
        tp->matcher = tp_matcher_find(tp, sys, name);
        if (tp->nr_top == 0) {
            tp->nr_top = 1;
            tp->top_add = realloc(tp->top_add, tp->nr_top * sizeof(*tp->top_add));
            tp->top_add[0].field_prog = NULL;
            tp->top_add[0].field = alias ? : name;
            tp->top_add[0].event = true;
            tp->top_add[0].top_by = false;
        }

        if (!tp->mem_ptr && event && tep_find_any_field(event, "ptr")) {
            if (!fields) fields = tep__event_fields(id);
            if (fields)  prog = expr_compile((char *)"ptr", fields);
            if (!prog) { free(fields); goto err_out; }

            tp->mem_ptr_prog = prog;
            tp->mem_ptr = "ptr";
        }
        if (!tp->mem_size && event && tep_find_any_field(event, "bytes_alloc")) {
            if (!fields) fields = tep__event_fields(id);
            if (fields)  prog = expr_compile((char *)"bytes_alloc", fields);
            if (!prog) { free(fields); goto err_out; }

            tp->mem_size_prog = prog;
            tp->mem_size = "bytes_alloc";
        }

        tp_list->nr_real_tp += id >= 0;
        tp_list->nr_need_stack += stack;
        tp_list->nr_top += tp->nr_top;
        tp_list->nr_comm += !!tp->comm_prog;
        tp_list->nr_mem_size += !!tp->mem_size_prog;
        tp_list->nr_num_prog += !!tp->num_prog;
        tp_list->nr_untraced += !!tp->untraced;
        tp_list->nr_push_to += !!tp->broadcast;
        tp_list->nr_pull_from += !!tp->receive;
        tp_list->nr_exec_prog += !!tp->exec_prog;
        tp_list->nr_bpf += tp_is_bpf(tp);

        if (fields)
            free(fields);
    }

    tp_list->need_stream_id = (tp_list->nr_need_stack && tp_list->nr_need_stack != tp_list->nr_real_tp);

    for (i = 0; i < nr_tp; i++) {
        if (tp_list->tp[i].uprobe_path)
            syms__file_unpin(tp_list->tp[i].uprobe_path);
        if (tp_list->tp[i].kprobe_func)
            global_ksyms_put();
    }

    tep__unref();
    return tp_list;

err_out:
    for (i = 0; i < nr_tp; i++) {
        if (tp_list->tp[i].uprobe_path)
            syms__file_unpin(tp_list->tp[i].uprobe_path);
        if (tp_list->tp[i].kprobe_func)
            global_ksyms_put();
    }
    tep__unref();
    tp_list_free(tp_list);
    return NULL;
}

static void tp_bpf_ksyms_del(void *priv, unsigned long long addr, unsigned int len, const char *name);

void tp_list_free(struct tp_list *tp_list)
{
    int i, j;
    if (!tp_list)
        return ;
    for (i = 0; i < tp_list->nr_tp; i++) {
        struct tp *tp = &tp_list->tp[i];
        if (tp_is_dev(tp) && tp->source_dev)
            prof_dev_unuse(tp->source_dev);
        if (tp->filter)
            free(tp->filter);
        if (tp->uprobe_path)
            free(tp->uprobe_path);
        if (tp->ftrace_filter)
            expr_destroy(tp->ftrace_filter);
        for (j = 0; j < tp->nr_top; j++) {
            if (tp->top_add[j].field_prog)
                expr_destroy(tp->top_add[j].field_prog);
        }
        if (tp->top_add)
            free(tp->top_add);
        if (tp->comm_prog)
            expr_destroy(tp->comm_prog);
        if (tp->mem_ptr_prog)
            expr_destroy(tp->mem_ptr_prog);
        if (tp->mem_size_prog)
            expr_destroy(tp->mem_size_prog);
        if (tp->num_prog)
            expr_destroy(tp->num_prog);
        if (tp->groupby_prog)
            expr_destroy(tp->groupby_prog);
        if (tp->label_prog)
            expr_destroy(tp->label_prog);
        if (tp->key_prog)
            expr_destroy(tp->key_prog);
        if (tp->printkey_prog)
            expr_destroy(tp->printkey_prog);
        if (tp->role_prog)
            expr_destroy(tp->role_prog);
        tp_broadcast_free(tp);
        tp_receive_free(tp);
        if (tp->vcpu)
            vcpu_info_put(tp->vcpu);
        if (tp->exec_prog)
            expr_destroy(tp->exec_prog);
        if (tp->cpus) {
            // The cpus of a BPF evsel are its instance's, see tp_evsel_new().
            if (!tp_is_dev(tp) && !tp_is_bpf(tp) && tp->evsel)
                perf_evsel__set_own_cpus(tp->evsel, NULL);
            perf_cpu_map__put(tp->cpus);
        }
        if (tp->bpf)
            bpf_event_ksyms(tp->bpf, tp_bpf_ksyms_del, NULL);
        bpf_event_free(tp->bpf);
        free(tp->bpf_args);
        if (tp->tp_cpu_prog)
            expr_destroy(tp->tp_cpu_prog);
        if (tp->tp_pid_prog)
            expr_destroy(tp->tp_pid_prog);
    }
    free(tp_list->event_str);
    free(tp_list);
}

void tp_update_filter(struct tp *tp, const char *filter)
{
    if (tp->filter)
        free(tp->filter);
    tp->filter = strdup(filter);
}

void tp_print_marker(struct tp *tp)
{
    printf("%c ", (!tp || tp_kernel(tp)) ? ' ' : 'G');
}

struct expr_prog *tp_new_prog(struct tp *tp, char *expr_str)
{
    event_fields *fields = tep__event_fields(tp->id);
    struct expr_prog *prog = NULL;
    if (fields) {
        prog = expr_compile(expr_str, fields);
        free(fields);
    }
    return prog;
}

long tp_prog_run(struct tp *tp, struct expr_prog *prog, struct expr_global *global)
{
    if (expr_load_global(prog, global) != 0) {
        expr_dump(prog);
        fprintf(stderr, "tp %s:%s prog load global failed!\n", tp->sys, tp->name);
        return -1;
    }
    return expr_run(prog);
}

int tp_set_key(struct tp *tp, const char *key)
{
    if (!tp->key || strcmp(tp->key, key)) {
        if (tp->key_prog)
            expr_destroy(tp->key_prog);

        tp->key_prog = tp_new_prog(tp, (char *)key);
        if (!tp->key_prog)
            return -1;
        tp->key = key;

        if (tp->dev->env->verbose >= VERBOSE_NOTICE)
            printf("%s:%s key \"%s\"\n", tp->sys, tp->name, tp->key);
    }
    return 0;
}

long tp_print_key(struct tp *tp, u64 key)
{
    if (tp->printkey_prog)
        return tp_prog_run(tp, tp->printkey_prog, GLOBAL(0, 0, &key, sizeof(key)));
    else
        return 0;
}

char *tp_get_comm(struct tp *tp, struct expr_global *global)
{
    long comm = tp_prog_run(tp, tp->comm_prog, global);
    return comm == -1 ? (char *)"Error" : (char *)(unsigned long)comm;
}

unsigned long tp_get_key(struct tp *tp, struct expr_global *global)
{
    long key = tp_prog_run(tp, tp->key_prog, global);
    return key == -1 ? 0 : (unsigned long)key;
}

unsigned long tp_get_role(struct tp *tp, struct expr_global *global)
{
    long key = tp_prog_run(tp, tp->role_prog, global);
    return key == -1 ? 0 : (unsigned long)key;
}

unsigned long tp_get_num(struct tp *tp, struct expr_global *global)
{
    long num = tp_prog_run(tp, tp->num_prog, global);
    return num == -1 ? 0 : (unsigned long)num;
}

void *tp_get_mem_ptr(struct tp *tp, struct expr_global *global)
{
    long mem_ptr = tp_prog_run(tp, tp->mem_ptr_prog, global);
    return mem_ptr == -1 ? NULL : (void *)mem_ptr;
}

unsigned long tp_get_mem_size(struct tp *tp, struct expr_global *global)
{
    long mem_size = tp_prog_run(tp, tp->mem_size_prog, global);
    return mem_size == -1 ? 1 : (unsigned long)mem_size;
}

/* taken from kernel/trace/trace_output.c */
static void trace_print_lat_fmt(struct trace_entry *entry)
{
    unsigned char flags = entry->common_flags;
    unsigned char preempt_count = entry->common_preempt_count;
    char hardsoft_irq;
    char need_resched;
    char irqs_off;
    int hardirq;
    int softirq;
    int bh_off;
    int nmi;

    nmi = flags & TRACE_FLAG_NMI;
    hardirq = flags & TRACE_FLAG_HARDIRQ;
    softirq = flags & TRACE_FLAG_SOFTIRQ;
    bh_off = flags & TRACE_FLAG_BH_OFF;

    irqs_off =
        (flags & TRACE_FLAG_IRQS_OFF && bh_off) ? 'D' :
        (flags & TRACE_FLAG_IRQS_OFF) ? 'd' :
        bh_off ? 'b' :
        '.';

    switch (flags & (TRACE_FLAG_NEED_RESCHED | TRACE_FLAG_NEED_RESCHED_LAZY |
                TRACE_FLAG_PREEMPT_RESCHED)) {
    case TRACE_FLAG_NEED_RESCHED | TRACE_FLAG_NEED_RESCHED_LAZY | TRACE_FLAG_PREEMPT_RESCHED:
        need_resched = 'B';
        break;
    case TRACE_FLAG_NEED_RESCHED | TRACE_FLAG_PREEMPT_RESCHED:
        need_resched = 'N';
        break;
    case TRACE_FLAG_NEED_RESCHED_LAZY | TRACE_FLAG_PREEMPT_RESCHED:
        need_resched = 'L';
        break;
    case TRACE_FLAG_NEED_RESCHED | TRACE_FLAG_NEED_RESCHED_LAZY:
        need_resched = 'b';
        break;
    case TRACE_FLAG_NEED_RESCHED:
        need_resched = 'n';
        break;
    case TRACE_FLAG_PREEMPT_RESCHED:
        need_resched = 'p';
        break;
    case TRACE_FLAG_NEED_RESCHED_LAZY:
        need_resched = 'l';
        break;
    default:
        need_resched = '.';
        break;
    }

    hardsoft_irq =
        (nmi && hardirq)     ? 'Z' :
        nmi                  ? 'z' :
        (hardirq && softirq) ? 'H' :
        hardirq              ? 'h' :
        softirq              ? 's' :
                               '.' ;

    if (!preempt_count)
        printf("%c%c%c.", irqs_off, need_resched, hardsoft_irq);
    else {
        printf("%c%c%c", irqs_off, need_resched, hardsoft_irq);
        if (preempt_count & 0xf)
            printf("%x", preempt_count & 0xf);
        if (preempt_count & 0xf0)
            printf("%x", preempt_count >> 4);
    }
}

/*
 * Kernel constraint: perf_event_pid() and perf_event_tid() in
 * kernel/events/core.c report -1 in the sample header for an exiting task
 * (pid_alive() is false), to tell it from an idle thread's 0. Since
 * 1d953111b648 ("perf/core: Don't report zero PIDs for exiting tasks"),
 * in v4.14. tp_print_event() prints the tid as -1 and its comm as "<exit>";
 * before v4.14 it is 0, printed as 0 and "<...>".
 */
void tp_print_event(struct tp *tp, unsigned long long ts, int cpu, int tid, void *data, int size)
{
    if (!tp)
        tep__print_event(ts, cpu, data, size);
    else {
        struct trace_entry *entry = data;
        char *comm = tid < 0 ? NULL : global_comm_get(tid);
        char *name = tp->id <= TRACE_EVENT_TYPE_MAX ? tp->name : (tp->alias ? : tp->name);

        printf("%16s %6d ", comm ? : (tid < 0 ? "<exit>" : "<...>"), tid);
        // The raw data of a BPF event has no trace_entry with the flags: empty, as "....".
        if (tp_is_bpf(tp))
            printf("....");
        else
            trace_print_lat_fmt(entry);

        if (likely(cpu >= 0))
             printf(" [%03d]", cpu);
        else printf(" [---]");

        ts = (ts + 500) / 1000; // us
        printf(" %llu.%06llu: %s:%s: ", ts/USEC_PER_SEC, ts%USEC_PER_SEC, tp->sys, name);

        if (tp->id <= TRACE_EVENT_TYPE_MAX) {
            struct tep_record record = {.size = size, .data = data};
            struct tep_event *e = tep_find_event_by_record(tep__ref_light(), &record);
            if (e) {
                static struct trace_seq s;
                static int inited = 0;

                if (!inited) {
                    inited = 1;
                    trace_seq_init(&s);
                } else
                    trace_seq_reset(&s);

                tep_print_event(tep, &s, &record, "%s\n", TEP_PRINT_INFO);
                trace_seq_do_fprintf(&s, stdout);
            } else
                printf("\n");
            tep__unref();
        } else if (tp_is_bpf(tp)) {
            bpf_event_print(tp->bpf, data, size);
        } else {
            if (tp->id == KPROBE) {
                struct kprobe_trace_entry_head *field = data;
                printf("(0x%lx)\n", field->ip);
            } else if (tp->id == KRETPROBE) {
                struct kretprobe_trace_entry_head *field = data;
                printf("(0x%lx <- 0x%lx)\n", field->ret_ip, field->func);
            } else if (tp->id == UPROBE) {
                struct uprobe_trace_entry_head *field = data;
                printf("(0x%lx)\n", field->vaddr[0]);
            } else if (tp->id == URETPROBE) {
                struct uprobe_trace_entry_head *field = data;
                printf("(0x%lx <- 0x%lx)\n", field->vaddr[1], field->vaddr[0]);
            }
        }
    }
}

static void __config_retprobe(const char *retprobe, struct perf_event_attr *attr)
{
    const char *sep = strchr(retprobe, ':');
    int bit = atoi(sep + 1);

    //config:0
    if (strncmp(retprobe, "config", 6) == 0)
        attr->config |= (1<<bit);
}

// Create a per-event evsel from the template attr. Copy tmpl to a local attr
// so per-event modifications (type, config, callchain, DWARF sampling) don't
// leak back to the caller. When tp->stack is set (via /stack/ attribute or
// env->callchain), enable PERF_SAMPLE_CALLCHAIN and DWARF regs/stack sampling.
struct perf_evsel *tp_evsel_new(struct tp *tp, struct perf_event_attr *tmpl)
{
    struct perf_event_attr new;
    struct perf_event_attr *attr = &new;
    struct perf_evsel *evsel;

    if (tp_is_dev(tp))
        return NULL;

    *attr = *tmpl;

    if (tp->id <= TRACE_EVENT_TYPE_MAX) {
        attr->type = PERF_TYPE_TRACEPOINT;
        attr->config = tp->id;
    } else if (tp_is_bpf(tp)) {
        // A BPF_OUTPUT sample has no common_type: find its tp by the evsel.
        // A counting attr is refused by bpf_event_new().
        if (attr->sample_period != 0 &&
            !(attr->sample_type & (PERF_SAMPLE_IDENTIFIER | PERF_SAMPLE_ID |
                                   PERF_SAMPLE_STREAM_ID))) {
            fprintf(stderr, "bpf: PERF_SAMPLE_ID is required.\n");
            return NULL;
        }
        // bpf_event_new() sets type and config.
    } else {
        if (attr->sample_period != 0 &&
            !(attr->sample_type & (PERF_SAMPLE_IDENTIFIER | PERF_SAMPLE_ID |
                                   PERF_SAMPLE_STREAM_ID))) {
            fprintf(stderr, "kprobe, uprobe: PERF_SAMPLE_ID is required.\n");
            return NULL;
        }
        attr->config = 0;

        switch (tp->id) {
        case KRETPROBE:
            __config_retprobe(kprobe_retprobe, attr);
            // passthrough
        case KPROBE:
            attr->type = kprobe_type;
            if (tp->kprobe_func) {
                attr->kprobe_func = (__u64)tp->kprobe_func;
                attr->probe_offset = tp->probe_offset;
            } else {
                attr->kprobe_func = 0;
                attr->kprobe_addr = tp->probe_offset;
            }
            break;

        case URETPROBE:
            __config_retprobe(uprobe_retprobe, attr);
            // passthrough
        case UPROBE:
            attr->type = uprobe_type;
            attr->uprobe_path = (__u64)tp->uprobe_path;
            attr->probe_offset = tp->probe_offset;
            break;
        default:
            return NULL;
        }
    }

    attr->sample_max_stack = tp->max_stack;
    if (tp->stack) {
        attr->sample_type |= PERF_SAMPLE_CALLCHAIN;

        // --user-callchain=dwarf
        // Only sample REGS_USER/STACK_USER for events with callchain enabled.
        if (tp->dev->env->dwarf_record_size) {
            attr->sample_type |= PERF_SAMPLE_REGS_USER | PERF_SAMPLE_STACK_USER;
            attr->sample_regs_user = PERF_REGS_MASK;
            attr->sample_stack_user = tp->dev->env->dwarf_record_size;
            /* Enable kernel FP-based user callchain */
            attr->exclude_callchain_user = 0;
            tp->dwarf_unwind = 1;
        }
    }

    // batch=N: per-event wakeup_events control
    if (tp->batch > 0) {
        attr->watermark = 0;
        attr->wakeup_events = tp->batch;
    }

    if (tp_is_bpf(tp)) {
        struct bpf_event_scope scope;
        struct bpf_event_config config;
        int cpu_list[perf_cpu_map__nr(tp->cpus ? : tp->dev->cpus)];
        int tgids[perf_thread_map__nr(tp->dev->threads)];
        struct env *env = tp->dev->env;
        static bool warned = false;

        /*
         * Kernel constraint: a BPF program runs for every task on every cpu
         * its hook fires on, whatever the perf event it outputs through
         * excludes; already so in a43eec304259 ("bpf: introduce
         * bpf_perf_event_output() helper"), in v4.4.
         */
        if (!warned && (env->exclude_user || env->exclude_kernel ||
                        env->exclude_guest || env->exclude_host)) {
            fprintf(stderr, "bpf events: --exclude-* do not apply to them\n");
            warned = true;
        }

        // tp->cpus is in the scope: the evsel has the cpus of the instance.
        if (tp_bpf_scope(tp->dev, tp->cpus, &scope, cpu_list, tgids) < 0)
            return NULL;
        config.scope = scope;
        config.period = tp->period;
        config.arg_text = tp->bpf_args;
        tp->bpf = bpf_event_new(tp->bpf_src, &config, attr, tp->dev);
        evsel = tp->bpf ? bpf_event_evsel(tp->bpf) : NULL;
    } else
        evsel = perf_evsel__new(attr);
    if (!evsel) {
        return NULL;
    }

    tp->evsel = evsel;
    if (!tp->stack)
        tp->stack = attr->sample_type & PERF_SAMPLE_CALLCHAIN;

    if (!tp->dwarf_unwind) {
        u64 dwarf_sample_type = PERF_SAMPLE_CALLCHAIN |
                                PERF_SAMPLE_REGS_USER | PERF_SAMPLE_STACK_USER;
        tp->dwarf_unwind = (attr->sample_type & dwarf_sample_type) == dwarf_sample_type;
    }

    if (!tp_kernel(tp))
        perf_evsel__keep_disable(evsel, true);
    if (tp->cpus && !tp_is_bpf(tp))
        perf_evsel__set_own_cpus(evsel, tp->cpus);

    perf_evsel_link_tp(evsel, tp);

    return evsel;
}

struct tp *tp_from_evsel(struct perf_evsel *evsel, struct tp_list *tp_list)
{
    /* Fast path: direct access via the evsel private data */
    struct tp *tp = evsel ? perf_evsel_tp(evsel) : NULL;
    int i;

    if (tp)
        return tp;

    /* Fallback: iterate tp_list if perf_evsel_link_tp() failed */
    for_each_real_tp(tp_list, tp, i) {
        if (tp->evsel == evsel)
            return tp;
    }
    return NULL;
}

/* Run tp->filter, compiled to @prog, in userspace by the profiler's ftrace_filter callback. */
static void tp_filter_userspace(struct prof_dev *dev, struct tp *tp, struct expr_prog *prog)
{
    tp->ftrace_filter = prog;
    printf("%s:%s filters '%s' in userspace\n", tp->sys, tp->name, tp->filter);
    if (dev)
        dev->ftrace_filter = 1;
}

int tp_list_apply_filter(struct prof_dev *dev, struct tp_list *tp_list)
{
    struct expr_prog *prog;
    struct tp *tp;
    int i, err;
    int fallback = 0;

    for_each_real_tp(tp_list, tp, i) {
        // Started with its filter by tp_bpf_start().
        if (tp_is_bpf(tp))
            continue;
        if (tp->filter && tp->filter[0] && tp->evsel) {
            err = perf_evsel__apply_filter(tp->evsel, tp->filter);
            if (err < 0) {
                err = -errno;
                if (dev && !dev->prof->ftrace_filter)
                    goto err_return;
                prog = tp_new_prog(tp, tp->filter);
                if (!prog)
                    goto err_return;
                tp_filter_userspace(dev, tp, prog);
                fallback++;
            }
        }
    }
    return fallback;

err_return:
    fprintf(stderr, "%s:%s filter '%s' failed, %d\n", tp->sys, tp->name, tp->filter, err);
    return err;
}

static void tp_bpf_ksyms_add(void *priv, unsigned long long addr, unsigned int len, const char *name)
{
    global_ksyms_add_dyn(addr, len, name, "bpf");
}

static void tp_bpf_ksyms_del(void *priv, unsigned long long addr, unsigned int len, const char *name)
{
    global_ksyms_del_dyn(addr, len);
}

int tp_bpf_start(struct tp *tp)
{
    struct expr_prog *prog = NULL;
    struct prof_dev *dev;
    int err;

    if (!tp || !tp_is_bpf(tp) || !tp->bpf)
        return 0;
    dev = tp->dev;

    /*
     * Compiled in userspace first: a bad expression is reported once, here,
     * and the kernel can only fail for what its BPF backend lacks. Kept for
     * the fallback.
     */
    if (tp->filter && dev->prof->ftrace_filter) {
        prog = tp_new_prog(tp, tp->filter);
        if (!prog)
            return -1;
    }
    err = bpf_event_start(tp->bpf, tp->filter, prog ? BPF_EVENT_USERSPACE_OK : 0, dev->env->verbose);
    if (err == 1) {
        tp_filter_userspace(dev, tp, prog);
        prog = NULL;
        err = 0;
    }
    if (prog)
        expr_destroy(prog);
    if (err < 0) {
        fprintf(stderr, "%s:%s failed to start\n", tp->sys, tp->name);
        return err;
    }
    /*
     * Add the JITed functions of the programs just loaded to the kernel
     * symbols, which were read before they existed: a callchain through them
     * would otherwise resolve to whatever static symbol is nearest below,
     * often another process's BPF program.
     */
    bpf_event_ksyms(tp->bpf, tp_bpf_ksyms_add, NULL);
    return err;
}

int tp_bpf_scope(struct prof_dev *dev, struct perf_cpu_map *cpus, struct bpf_event_scope *scope,
                 int *cpu_list, int *tgids)
{
    int idx, cpu, tid, tgid, i, n = 0;

    if (dev->env->cgroups) {
        fprintf(stderr, "bpf events: --cgroups is not supported\n");
        return -EOPNOTSUPP;
    }
    if (prof_dev_oncpu(dev)) {
        memset(scope, 0, sizeof(*scope));
        perf_cpu_map__for_each_cpu(cpu, idx, cpus ? : dev->cpus)
            cpu_list[n++] = cpu;
        scope->type = BPF_EVENT_SCOPE_CPU;
        scope->cpus = cpu_list;
        scope->nr_cpus = n;
        return 0;
    }

    // -p gives processes; a thread of -t stands for its process.
    perf_thread_map__for_each_thread(tid, idx, dev->threads) {
        tgid = tid > 0 ? get_tgid(tid) : -1;
        if (tgid <= 0)
            continue;
        for (i = 0; i < n; i++)
            if (tgids[i] == tgid)
                break;
        if (i == n)
            tgids[n++] = tgid;
    }
    if (!n) {
        fprintf(stderr, "bpf events: no process to trace\n");
        return -ESRCH;
    }
    memset(scope, 0, sizeof(*scope));
    scope->type = BPF_EVENT_SCOPE_PROCESS;
    scope->tgids = tgids;
    scope->nr_tgids = n;
    return 0;
}

/*
 * Kernel constraint: the probes created by the perf_kprobe and perf_uprobe
 * PMUs are local, create_local_trace_kprobe() in kernel/trace/trace_kprobe.c
 * and create_local_trace_uprobe() in kernel/trace/trace_uprobe.c never
 * register a trace event type: common_type is 0 in their records. Since
 * e12f03d7031a ("perf/core: Implement the 'perf_kprobe' PMU") and
 * 33ea4b24277b ("perf/core: Implement the 'perf_uprobe' PMU"), in v4.17.
 * Their tp->id is KPROBE..URETPROBE, never equal to it: such a record is
 * matched to its tp by the evsel, or it would be dropped.
 */
long tp_list_ftrace_filter(struct prof_dev *dev, struct tp_list *tp_list,
                           union perf_event *event, struct expr_global *global)
{
    unsigned short common_type;
    struct perf_evsel *evsel;
    struct tp *tp;
    int i;

    if (!global || !global->data)
        return -1;

    /*
     * The raw data of a BPF event has no common_type, nor can it be told
     * apart from a tracepoint's before its tp is known: with BPF events in
     * the list, find the tp by the evsel only.
     */
    if (!tp_list->nr_bpf) {
        common_type = *(unsigned short *)global->data;
        for_each_real_tp(tp_list, tp, i) {
            if (tp->id == common_type)
                goto found;
        }
    }

    evsel = perf_event_evsel(dev, event);
    tp = evsel ? perf_evsel_tp(evsel) : NULL;
    if (!tp || tp < tp_list->tp || tp >= tp_list->tp + tp_list->nr_tp)
        return -1;

found:
    if (!tp->ftrace_filter)
        return 1;
    return tp_prog_run(tp, tp->ftrace_filter, global);
}

static LIST_HEAD(tp_matcher_list);
static struct tp_matcher default_tp_matcher;

void tp_matcher_register(struct tp_matcher *matcher)
{
    INIT_LIST_HEAD(&matcher->link);
    list_add_tail(&matcher->link, &tp_matcher_list);
}

static bool event_fields_find(event_fields *fields, const char *name)
{
    for (; fields->name; fields++)
        if (strcmp(fields->name, name) == 0)
            return true;
    return false;
}

struct tp_matcher *tp_matcher_find(struct tp *tp, const char *sys, const char *name)
{
    struct tp_matcher *matcher;
    event_fields *fields = NULL;

    if (!name)
        return NULL;

    list_for_each_entry(matcher, &tp_matcher_list, link) {
        if ((matcher->sys == sys /* sys == NULL */ ||
                (matcher->sys != NULL && sys != NULL && strcmp(matcher->sys, sys) == 0)) &&
            strcmp(matcher->name, name) == 0)
            return matcher;
    }

    if (!tp || tp_is_dev(tp))
        return NULL;

    /*
     * default tp_matcher
     *
     * The 'cpu' and 'pid' fields of the event, a tracepoint or a BPF event,
     * are compiled as expressions, and compared with the cpu and tid to match.
     */
    fields = tep__event_fields(tp->id);
    if (!fields)
        return NULL;

    if (!tp->tp_cpu_prog && event_fields_find(fields, "cpu"))
        tp->tp_cpu_prog = expr_compile((char *)"cpu", fields);
    if (!tp->tp_pid_prog && event_fields_find(fields, "pid"))
        tp->tp_pid_prog = expr_compile((char *)"pid", fields);

    free(fields);
    return (tp->tp_cpu_prog || tp->tp_pid_prog) ? &default_tp_matcher : NULL;
}

static bool default_refer_cpu(struct tp *tp, void *raw, int size, int cpu)
{
    if (tp->tp_cpu_prog) {
        long result = tp_prog_run(tp, tp->tp_cpu_prog, GLOBAL(0, 0, raw, size));
        return result == cpu;
    } else
        return false;
}

static bool default_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    if (tp->tp_pid_prog) {
        long result = tp_prog_run(tp, tp->tp_pid_prog, GLOBAL(0, 0, raw, size));
        return result == tid;
    } else
        return false;
}

static struct tp_matcher default_tp_matcher = {
    .sys = "default",
    .name = "default",
    .refer_cpu = default_refer_cpu,
    .refer_tid = default_refer_tid,
    .task_cpu = NULL,
    .switch_to = NULL,
};


static bool __sched_wakeup_refer_cpu(struct tp *tp, void *raw, int size, int cpu)
{
    if (size == TP_RAW_SIZE(struct sched_wakeup)) {
        return ((struct sched_wakeup *)raw)->target_cpu == cpu;
    } else if (size == TP_RAW_SIZE(struct sched_wakeup_no_success)) {
        return ((struct sched_wakeup_no_success *)raw)->target_cpu == cpu;
    } else
        return false;
}

static bool __sched_wakeup_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_wakeup *)raw)->pid;
}

static bool __sched_wakeup_task_cpu(struct tp *tp, void *raw, int size, int cpu, int tid, int *new_cpu, const char **reason)
{
    if (tid == ((struct sched_wakeup *)raw)->pid) {
        if (size == TP_RAW_SIZE(struct sched_wakeup)) {
            *new_cpu = ((struct sched_wakeup *)raw)->target_cpu;
            *reason = "[wakeup]";
            return true;
        } else if (size == TP_RAW_SIZE(struct sched_wakeup_no_success)) {
            *new_cpu = ((struct sched_wakeup_no_success *)raw)->target_cpu;
            *reason = "[wakeup]";
            return true;
        }
    }
    return false;
}

static bool __sched_switch_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_switch *)raw)->prev_pid ||
           tid == ((struct sched_switch *)raw)->next_pid;
}

/*
 * Kernel constraint: sched:sched_switch reports a preempted prev task by one
 * prev_state value, __trace_sched_switch_state() in
 * include/trace/events/sched.h, and that value changed:
 *  - up to v4.13, TASK_RUNNING | TASK_STATE_MAX. TASK_STATE_MAX moves with the
 *    task states: 1024 up to v4.1, 2048 since 80ed87c8a9ca ("sched/wait:
 *    Introduce TASK_NOLOAD and TASK_IDLE"), in v4.2, 4096 since 7dc603c9028e
 *    ("sched/fair: Fix PELT integrity for new tasks"), in v4.8;
 *  - TASK_STATE_MAX, 0x1000, since efb40f588b43 ("sched/tracing: Fix
 *    trace_sched_switch task-state printing"), in v4.14;
 *  - TASK_REPORT_MAX, 0x100, since 3f5fe9fef5b2 ("sched/debug: Fix task state
 *    recording/printout"), in v4.15.
 * Each one is the bit the print fmt tests to print "+":
 *   REC->prev_state & <bit> ? "+" : ""
 * so the bit is read from the format, not guessed by the kernel version: a
 * distribution kernel backports these. A wrong value takes the preempted tasks
 * for sleeping ones: rundelay misses them, task-state counts them as S/D.
 */
static long preempt_state = -1;

static bool preempt_arg_eval(struct tep_print_arg *arg, long long *val)
{
    long long left, right;

    if (arg->type == TEP_PRINT_ATOM) {
        *val = strtoll(arg->atom.atom, NULL, 0);
        return true;
    }
    if (arg->type == TEP_PRINT_TYPE)
        return preempt_arg_eval(arg->typecast.item, val);
    if (arg->type != TEP_PRINT_OP || !arg->op.left || !arg->op.right ||
        !preempt_arg_eval(arg->op.left, &left) ||
        !preempt_arg_eval(arg->op.right, &right))
        return false;

    if (!strcmp(arg->op.op, "|")) *val = left | right;
    else if (!strcmp(arg->op.op, "&")) *val = left & right;
    else if (!strcmp(arg->op.op, "+")) *val = left + right;
    else if (!strcmp(arg->op.op, "-")) *val = left - right;
    else if (!strcmp(arg->op.op, "<<")) *val = left << right;
    else if (!strcmp(arg->op.op, ">>")) *val = left >> right;
    else return false;
    return true;
}

static bool preempt_arg_is_prev_state(struct tep_print_arg *arg)
{
    while (arg && arg->type == TEP_PRINT_TYPE)
        arg = arg->typecast.item;
    return arg && arg->type == TEP_PRINT_FIELD && !strcmp(arg->field.name, "prev_state");
}

/* The bit of `REC->prev_state & <bit> ? "+" : ""', -1 if not there. */
static long preempt_arg_search(struct tep_print_arg *arg)
{
    struct tep_print_arg *cond, *sel;
    long long bit;
    long ret;

    if (!arg || arg->type != TEP_PRINT_OP)
        return -1;

    cond = arg->op.left;
    sel = arg->op.right;
    if (!strcmp(arg->op.op, "?") && cond && sel &&
        cond->type == TEP_PRINT_OP && !strcmp(cond->op.op, "&") &&
        sel->type == TEP_PRINT_OP && !strcmp(sel->op.op, ":") &&
        sel->op.left && sel->op.left->type == TEP_PRINT_ATOM &&
        !strcmp(sel->op.left->atom.atom, "+")) {
        if (preempt_arg_is_prev_state(cond->op.left) && cond->op.right &&
            preempt_arg_eval(cond->op.right, &bit))
            return bit;
        if (preempt_arg_is_prev_state(cond->op.right) && cond->op.left &&
            preempt_arg_eval(cond->op.left, &bit))
            return bit;
    }
    ret = preempt_arg_search(arg->op.left);
    return ret >= 0 ? ret : preempt_arg_search(arg->op.right);
}

long tep__sched_switch_preempt_state(void)
{
    struct tep_print_arg *arg;
    struct tep_event *event;
    int id;

    if (preempt_state >= 0)
        return preempt_state;

    preempt_state = 0;
    tep__ref_light();
    id = tep__event_id("sched", "sched_switch");
    event = id >= 0 ? tep_find_event(tep, id) : NULL;
    for (arg = event ? event->print_fmt.args : NULL; arg; arg = arg->next) {
        long bit = preempt_arg_search(arg);
        if (bit > 0) {
            preempt_state = bit;
            break;
        }
    }
    tep__unref();

    // No such format: prev_state==0 only, the preempted tasks are not told apart.
    if (!preempt_state)
        fprintf(stderr, "sched:sched_switch: the preempted prev_state is unknown\n");
    return preempt_state;
}

static bool __sched_switch_task_cpu(struct tp *tp, void *raw, int size, int cpu, int tid, int *new_cpu, const char **reason)
{
    struct sched_switch *sched_switch = raw;

    if (tid == sched_switch->next_pid) {
        *new_cpu = cpu;
        *reason = "[running]";
        return true;
    } else if (tid == sched_switch->prev_pid) {
        if (sched_switch->prev_state == 0 ||
            sched_switch->prev_state == tep__sched_switch_preempt_state()) {
            *new_cpu = cpu;
            *reason = "[preempt]";
        } else {
            *new_cpu = -1;
            *reason = sched_switch->prev_state == 1 ? "[sleeping]" : "[waiting]";
        }
        return true;
    }
    return false;
}

static bool __sched_switch_to(struct tp *tp, void *raw, int size, int *next_tid, const char **prev_comm)
{
    struct sched_switch *sched_switch = raw;
    *next_tid = sched_switch->next_pid;
    *prev_comm = sched_switch->prev_comm;
    return true;
}

static bool __sched_migrate_task_refer_cpu(struct tp *tp, void *raw, int size, int cpu)
{
    return cpu == ((struct sched_migrate_task *)raw)->orig_cpu ||
           cpu == ((struct sched_migrate_task *)raw)->dest_cpu;
}

static bool __sched_migrate_task_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_migrate_task *)raw)->pid;
}

static bool __sched_migrate_task_task_cpu(struct tp *tp, void *raw, int size, int cpu, int tid, int *new_cpu, const char **reason)
{
    if (tid == ((struct sched_migrate_task *)raw)->pid) {
        *new_cpu = ((struct sched_migrate_task *)raw)->dest_cpu;
        *reason = "[migrate]";
        return true;
    }
    return false;
}

static bool __sched_stat_runtime_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_stat_runtime *)raw)->pid;
}

static bool __sched_process_free_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_process_free *)raw)->pid;
}

static bool __sched_process_fork_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_process_fork *)raw)->parent_pid ||
           tid == ((struct sched_process_fork *)raw)->child_pid;
}

static bool __sched_process_exec_refer_tid(struct tp *tp, void *raw, int size, int tid)
{
    return tid == ((struct sched_process_exec *)raw)->pid;
}


TP_MATCHER_REGISTER5("sched", "sched_wakeup", __sched_wakeup_refer_cpu, __sched_wakeup_refer_tid, __sched_wakeup_task_cpu);
TP_MATCHER_REGISTER5("sched", "sched_waking", __sched_wakeup_refer_cpu, __sched_wakeup_refer_tid, __sched_wakeup_task_cpu);
TP_MATCHER_REGISTER5("sched", "sched_wakeup_new", __sched_wakeup_refer_cpu, __sched_wakeup_refer_tid, __sched_wakeup_task_cpu);
TP_MATCHER_REGISTER6("sched", "sched_switch", NULL, __sched_switch_refer_tid, __sched_switch_task_cpu, __sched_switch_to);
TP_MATCHER_REGISTER5("sched", "sched_migrate_task", __sched_migrate_task_refer_cpu, __sched_migrate_task_refer_tid, __sched_migrate_task_task_cpu);
TP_MATCHER_REGISTER("sched", "sched_stat_runtime", NULL, __sched_stat_runtime_refer_tid);
TP_MATCHER_REGISTER("sched", "sched_process_free", NULL, __sched_process_free_refer_tid);
TP_MATCHER_REGISTER("sched", "sched_process_exit", NULL, __sched_process_free_refer_tid);
TP_MATCHER_REGISTER("sched", "sched_process_fork", NULL, __sched_process_fork_refer_tid);
TP_MATCHER_REGISTER("sched", "sched_process_exec", NULL, __sched_process_exec_refer_tid);

