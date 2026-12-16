// SPDX-License-Identifier: GPL-2.0
/*
 * agg: aggregate a number of events, grouped by a number or a string.
 *
 *   SELECT groupby AS group, label AS label, agg(num) FROM event WHERE filter
 *   GROUP BY groupby HAVING having ORDER BY orderby [ASC|DESC] LIMIT --limit
 *
 * agg(num): count(num), sum(num), min(num), avg(num), p50(num), p95(num), p99(num), max(num)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <linux/zalloc.h>
#include <linux/strlist.h>
#include <monitor.h>
#include <tep.h>
#include <latency_helpers.h>
#include <expr.h>

enum agg_func {
    AGG_COUNT,
    AGG_SUM,
    AGG_MIN,
    AGG_AVG,
    AGG_P50,
    AGG_P95,
    AGG_P99,
    AGG_MAX,
    NR_AGG,
};

// orderby, beyond the aggregates
#define ORDERBY_GROUP NR_AGG
#define ORDERBY_LABEL (NR_AGG + 1)

static const struct {
    const char *name;
    int width;
    double q;   // the quantile of AGG_P*
} agg_funcs[NR_AGG] = {
    [AGG_COUNT] = {"count", 8},
    [AGG_SUM]   = {"sum", 16},
    [AGG_MIN]   = {"min", 12},
    [AGG_AVG]   = {"avg", 12},
    [AGG_P50]   = {"p50", 12, 0.50},
    [AGG_P95]   = {"p95", 12, 0.95},
    [AGG_P99]   = {"p99", 12, 0.99},
    [AGG_MAX]   = {"max", 12},
};

struct agg_event {
    struct tp *tp;
    int orderby;                // enum agg_func, ORDERBY_GROUP or ORDERBY_LABEL
    bool asc;
    struct expr_prog *having;   // over struct agg_values
    int having_size;    // of struct agg_values, up to the last variable of having
    int width[NR_AGG];  // of the column, wider for the unit
    int group_width;    // of the group column, the widest group printed
    int label_width;    // of the label column, the widest label printed
};

/*
 * latency_node::extra: the quantiles, computed once per node. Sorting asks
 * for them many times, and printing again.
 */
struct agg_quantile {
    bool done;
    u64 q[AGG_P99 - AGG_P50 + 1];
};

// latency_node::extra
struct agg_node {
    struct agg_quantile quantile;
    long label;     // a number, or a string of agg_ctx::strings
};

// The variables of having=EXPR: count, sum, ..., max of a group.
// group, the value of groupby, and label: a number, or a string truncated to 255 bytes.
struct agg_values {
    u64 v[NR_AGG];
    union {
        long group;
        char str[256];
    };
    union {
        long label;
        char label_str[256];
    };
};

struct agg_ctx {
    struct tp_list *tp_list;
    struct agg_event *events;   // indexed by tp->idx, the instance of the nodes
    struct latency_dist *dist;  // key: the group
    struct strlist *strings;    // the values of string groups and labels, the key of their nodes
    // printing
    int instance;
    int nr_printed;
    char time[80];  // of the interval, for --json
};

// PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ID | PERF_SAMPLE_CPU | PERF_SAMPLE_PERIOD | PERF_SAMPLE_RAW
struct sample_type_raw {
    struct {
        __u32    pid;
        __u32    tid;
    }    tid_entry;
    __u64   time;
    __u64   id;
    struct {
        __u32    cpu;
        __u32    reserved;
    }    cpu_entry;
    __u64   period;
    struct {
        __u32   size;
        union {
            __u8    data[0];
            unsigned short common_type;
        };
    } __packed raw;
};

/*
 * orderby FUNC|group|label [asc|desc]
 *
 * Dflt: sum desc. Without a direction, the aggregates are descending, for
 * the top groups, and the group is ascending, a histogram of its values,
 * and so is the label.
 */
static int agg_orderby(struct tp *tp, struct agg_event *ev)
{
    char by[16], dir[16], extra[2];
    int i, n;

    ev->orderby = AGG_SUM;
    ev->asc = false;
    if (!tp->orderby)
        return 0;

    n = sscanf(tp->orderby, "%15s %15s %1s", by, dir, extra);
    if (n < 1 || n > 2)
        goto err;

    if (strcmp(by, "group") == 0) {
        if (!tp->groupby_prog) {
            fprintf(stderr, "%s:%s: orderby %s: group needs groupby\n", tp->sys, tp->name, tp->orderby);
            return -1;
        }
        ev->orderby = ORDERBY_GROUP;
        ev->asc = true;
    } else if (strcmp(by, "label") == 0) {
        if (!tp->label_prog) {
            fprintf(stderr, "%s:%s: orderby %s: label needs label=\n", tp->sys, tp->name, tp->orderby);
            return -1;
        }
        ev->orderby = ORDERBY_LABEL;
        ev->asc = true;
    } else {
        for (i = 0; i < NR_AGG; i++)
            if (strcmp(by, agg_funcs[i].name) == 0)
                break;
        if (i == NR_AGG)
            goto err;
        ev->orderby = i;
    }

    if (n == 2) {
        if (strcasecmp(dir, "asc") == 0)
            ev->asc = true;
        else if (strcasecmp(dir, "desc") == 0)
            ev->asc = false;
        else
            goto err;
    }
    return 0;

err:
    fprintf(stderr, "%s:%s: orderby %s: not count|sum|min|avg|p50|p95|p99|max|group|label [asc|desc]\n",
                    tp->sys, tp->name, tp->orderby);
    return -1;
}

static struct expr_prog *agg_having(struct tp *tp, int *size)
{
    struct global_var_declare declare[NR_AGG + 3] = {};
    struct expr_prog *prog;
    int i;

    for (i = 0; i < NR_AGG; i++) {
        declare[i].name = agg_funcs[i].name;
        declare[i].offset = offsetof(struct agg_values, v[i]);
        declare[i].size = declare[i].elementsize = sizeof(u64);
        declare[i].is_unsigned = true;
    }
    *size = offsetof(struct agg_values, group);
    // Without groupby, group is undefined, and so is label.
    if (tp->groupby_prog) {
        declare[i].name = "group";
        declare[i].offset = offsetof(struct agg_values, group);
        if (tp->groupby_prog->ret_string) {
            // char group[256], e.g. strncmp(group, "kworker", 7) == 0
            declare[i].size = sizeof(((struct agg_values *)0)->str);
            declare[i].elementsize = 1;
        } else
            declare[i].size = declare[i].elementsize = sizeof(long);
        *size = declare[i].offset + declare[i].size;
        i++;
    }
    if (tp->label_prog) {
        declare[i].name = "label";
        declare[i].offset = offsetof(struct agg_values, label);
        if (tp->label_prog->ret_string) {
            declare[i].size = sizeof(((struct agg_values *)0)->label_str);
            declare[i].elementsize = 1;
        } else
            declare[i].size = declare[i].elementsize = sizeof(long);
        *size = declare[i].offset + declare[i].size;
    }
    // Not a sample: _cpu and _pid are undefined.
    prog = expr_compile_flags((char *)tp->having, declare, EXPR_F_NO_SAMPLE_GLO);
    if (!prog)
        fprintf(stderr, "%s:%s: having=%s: failed to compile\n",
                        tp->sys, tp->name, tp->having);
    return prog;
}

static void monitor_ctx_exit(struct prof_dev *dev);
static int monitor_ctx_init(struct prof_dev *dev)
{
    int i, j;
    struct tp *tp;
    struct env *env = dev->env;
    struct agg_ctx *ctx = zalloc(sizeof(*ctx));
    if (!ctx)
        return -1;
    dev->private = ctx;

    if (env->verbose >= VERBOSE_EVENT)
        tep__ref();
    else
        tep__ref_light();

    if (!env->event)
        goto failed;

    ctx->tp_list = tp_list_new(dev, env->event);
    if (!ctx->tp_list)
        goto failed;

    if (ctx->tp_list->nr_real_tp == 0 ||
        ctx->tp_list->nr_real_tp != ctx->tp_list->nr_num_prog) {
        fprintf(stderr, "Each event needs num=EXPR\n");
        goto failed;
    }

    ctx->events = calloc(ctx->tp_list->nr_tp, sizeof(*ctx->events));
    ctx->dist = latency_dist_new_quantile(true, true, sizeof(struct agg_node));
    ctx->strings = strlist__new(NULL, NULL);
    if (!ctx->events || !ctx->dist || !ctx->strings)
        goto failed;

    for_each_real_tp(ctx->tp_list, tp, i) {
        struct agg_event *ev = &ctx->events[i];

        if (tp->stack) {
            fprintf(stderr, "%s:%s: the stack attribute is not supported\n", tp->sys, tp->name);
            goto failed;
        }
        if (tp->label_prog && !tp->groupby_prog) {
            fprintf(stderr, "%s:%s: label=%s: label needs groupby\n", tp->sys, tp->name, tp->label);
            goto failed;
        }
        if (agg_orderby(tp, ev) < 0)
            goto failed;
        // The title of the column, groupby=EXPR, until a wider group is printed.
        // A string column is 20 wide at least, a number is as wide as its title.
        if (tp->groupby_prog) {
            ev->group_width = strlen(tp->groupby);
            if (tp->groupby_prog->ret_string && ev->group_width < 20)
                ev->group_width = 20;
        }
        if (tp->label_prog) {
            ev->label_width = strlen(tp->label);
            if (tp->label_prog->ret_string && ev->label_width < 20)
                ev->label_width = 20;
        }
        if (tp->having) {
            ev->having = agg_having(tp, &ev->having_size);
            if (!ev->having)
                goto failed;
        }

        ev->tp = tp;
        for (j = 0; j < NR_AGG; j++) {
            // "sum(us)": unit=str is the unit of num, but not of count.
            int len = strlen(agg_funcs[j].name);

            if (tp->unit && j != AGG_COUNT)
                len += strlen(tp->unit) + 2;
            ev->width[j] = len > agg_funcs[j].width ? len : agg_funcs[j].width;
        }

        if (env->verbose)
            printf("name %s id %d filter %s num %s groupby %s label %s having %s orderby %s\n", tp->name,
                   tp->id, tp->filter, tp->num, tp->groupby, tp->label, tp->having, tp->orderby);
    }

    return 0;

failed:
    monitor_ctx_exit(dev);
    return -1;
}

static void monitor_ctx_exit(struct prof_dev *dev)
{
    struct agg_ctx *ctx = dev->private;
    int i;

    if (ctx->events) {
        for (i = 0; i < ctx->tp_list->nr_tp; i++)
            if (ctx->events[i].having)
                expr_destroy(ctx->events[i].having);
    }
    free(ctx->events);
    latency_dist_free(ctx->dist);
    strlist__delete(ctx->strings);
    tp_list_free(ctx->tp_list);
    tep__unref();
    free(ctx);
}

static int agg_init(struct prof_dev *dev)
{
    struct perf_evlist *evlist = dev->evlist;
    struct agg_ctx *ctx;
    struct perf_event_attr attr = {
        .type          = PERF_TYPE_TRACEPOINT,
        .config        = 0,
        .size          = sizeof(struct perf_event_attr),
        .sample_period = 1,
        .sample_type   = PERF_SAMPLE_TID | PERF_SAMPLE_TIME | PERF_SAMPLE_ID | PERF_SAMPLE_CPU | PERF_SAMPLE_PERIOD |
                         PERF_SAMPLE_RAW,
        .read_format   = PERF_FORMAT_ID,
        .pinned        = 1,
        .disabled      = 1,
        .watermark     = 1,
    };
    struct tp *tp;
    int i;

    if (monitor_ctx_init(dev) < 0)
        return -1;
    ctx = dev->private;

    attr.wakeup_watermark = (dev->pages << 12) / 3;
    prof_dev_env2attr(dev, &attr);

    for_each_real_tp(ctx->tp_list, tp, i) {
        struct perf_evsel *evsel;
        evsel = tp_evsel_new(tp, &attr);
        if (!evsel)
            goto failed;
        perf_evlist__add(evlist, evsel);
    }
    return 0;

failed:
    monitor_ctx_exit(dev);
    return -1;
}

static int agg_filter(struct prof_dev *dev)
{
    struct agg_ctx *ctx = dev->private;
    return tp_list_apply_filter(dev, ctx->tp_list);
}

static u64 agg_value(const struct latency_node *node, enum agg_func func)
{
    struct agg_quantile *quantile = &((struct agg_node *)node->extra)->quantile;
    int i;

    switch (func) {
    case AGG_COUNT: return node->n;
    case AGG_SUM:   return node->sum;
    case AGG_MIN:   return node->min;
    case AGG_AVG:   return node->sum / node->n;
    case AGG_MAX:   return node->max;
    case AGG_P50:
    case AGG_P95:
    case AGG_P99:
        if (!quantile->done) {
            for (i = AGG_P50; i <= AGG_P99; i++) {
                double q = tdigest_quantile(node->td, agg_funcs[i].q);
                quantile->q[i - AGG_P50] = (u64)q;
            }
            quantile->done = true;
        }
        return quantile->q[func - AGG_P50];
    case NR_AGG:
    default:
        return 0;
    }
}

static const char *agg_orderby_name(struct agg_event *ev)
{
    if (ev->orderby == ORDERBY_GROUP)
        return "group";
    if (ev->orderby == ORDERBY_LABEL)
        return "label";
    return agg_funcs[ev->orderby].name;
}

static long agg_label(const struct latency_node *node)
{
    return ((struct agg_node *)node->extra)->label;
}

// strcmp() for strings, signed for numbers.
static int agg_cmp_value(bool string, long a, long b)
{
    if (string)
        return strcmp((const char *)a, (const char *)b);
    return a < b ? -1 : a > b;
}

// Events in the order of -e, the groups of an event by its orderby.
static int agg_cmp(void *opaque, const struct latency_node *a, const struct latency_node *b)
{
    struct prof_dev *dev = opaque;
    struct agg_ctx *ctx = dev->private;
    struct agg_event *ev;
    int cmp;

    if (a->instance != b->instance)
        return a->instance < b->instance ? -1 : 1;

    ev = &ctx->events[a->instance];
    if (ev->orderby == ORDERBY_GROUP)
        cmp = agg_cmp_value(ev->tp->groupby_prog->ret_string, (long)a->key, (long)b->key);
    else if (ev->orderby == ORDERBY_LABEL)
        cmp = agg_cmp_value(ev->tp->label_prog->ret_string, agg_label(a), agg_label(b));
    else {
        u64 va = agg_value(a, ev->orderby);
        u64 vb = agg_value(b, ev->orderby);

        cmp = va < vb ? -1 : va > vb;
    }
    return ev->asc ? cmp : -cmp;
}

/*
 * SELECT pid AS group, comm AS label, agg(runtime/1000) FROM sched_stat_runtime GROUP BY pid ORDER BY p99 DESC LIMIT 10
 * pid     comm                    count          sum(us)      min(us) ...      max(us)
 * ------- -------------------- -------- ---------------- ------------ ... ------------
 *
 * The group comes first, as the key of the aggregates, and the key column of
 * multi-trace and kvm-exit, followed by its label.
 *
 * agg(num) stands for the columns, count(num) ... max(num), with the unit
 * of unit=, e.g. sum(us).
 */
static void agg_print_header(struct prof_dev *dev, struct agg_event *ev)
{
    struct env *env = dev->env;
    struct tp *tp = ev->tp;
    int i, j;

    printf("SELECT ");
    if (tp->groupby)
        printf("%s AS group, ", tp->groupby);
    if (tp->label)
        printf("%s AS label, ", tp->label);
    printf("agg(%s)", tp->num);
    // The event name, without sys, as the table names of sql.
    printf(" FROM %s", tp->name);
    if (tp->filter && tp->filter[0])
        printf(" WHERE %s", tp->filter);
    if (tp->groupby)
        printf(" GROUP BY %s", tp->groupby);
    if (tp->having)
        printf(" HAVING %s", tp->having);
    if (tp->groupby) {
        printf(" ORDER BY %s %s", agg_orderby_name(ev), ev->asc ? "ASC" : "DESC");
        if (env->limit)
            printf(" LIMIT %d", env->limit);
    }
    printf("\n");

    if (tp->groupby)
        printf("%-*s ", ev->group_width, tp->groupby);
    if (tp->label)
        printf("%-*s ", ev->label_width, tp->label);
    for (i = 0; i < NR_AGG; i++) {
        char title[64];

        if (tp->unit && i != AGG_COUNT)
            snprintf(title, sizeof(title), "%s(%s)", agg_funcs[i].name, tp->unit);
        else
            snprintf(title, sizeof(title), "%s", agg_funcs[i].name);
        printf("%s%*s", i ? " " : "", ev->width[i], title);
    }
    printf("\n");

    if (tp->groupby) {
        for (j = 0; j < ev->group_width; j++) printf("-");
        printf(" ");
    }
    if (tp->label) {
        for (j = 0; j < ev->label_width; j++) printf("-");
        printf(" ");
    }
    for (i = 0; i < NR_AGG; i++) {
        printf("%s", i ? " " : "");
        for (j = 0; j < ev->width[i]; j++) printf("-");
    }
    printf("\n");
}

static void agg_print_json_string(const char *s)
{
    putchar('"');
    for (; *s; s++) {
        unsigned char c = *s;

        if (c == '"' || c == '\\')
            printf("\\%c", c);
        else if (c < 0x20)
            printf("\\u%04x", c);
        else
            putchar(c);
    }
    putchar('"');
}

/*
 * --json: a group per line.
 * {"time":"2026-12-11 10:33:09.070549","event":"sched_stat_runtime","pid":1009,"comm":"sap1009",
 *  "count":273,"sum":121812,"min":9,"avg":446,"p50":443,"p95":848,"p99":892,"max":894,"unit":"us"}
 *
 * The key of the group is groupby=EXPR, and of the label label=EXPR, as their
 * titles in the table.
 */
static void agg_print_json_value(bool string, long value)
{
    if (string)
        agg_print_json_string((const char *)value);
    else
        printf("%ld", value);
}

static void agg_print_json(struct agg_ctx *ctx, struct agg_event *ev, struct latency_node *node,
                           struct agg_values *values)
{
    struct tp *tp = ev->tp;
    int i;

    printf("{\"time\":\"%s\",\"event\":", ctx->time);
    agg_print_json_string(tp->name);
    if (tp->groupby_prog) {
        putchar(',');
        agg_print_json_string(tp->groupby);
        putchar(':');
        agg_print_json_value(tp->groupby_prog->ret_string, (long)node->key);
    }
    if (tp->label_prog) {
        putchar(',');
        agg_print_json_string(tp->label);
        putchar(':');
        agg_print_json_value(tp->label_prog->ret_string, agg_label(node));
    }
    for (i = 0; i < NR_AGG; i++)
        printf(",\"%s\":%lu", agg_funcs[i].name, values->v[i]);
    if (tp->unit) {
        printf(",\"unit\":");
        agg_print_json_string(tp->unit);
    }
    printf("}\n");
}

// A left-aligned column, widened by a wider value for the rest of the rows.
static void agg_print_column(int *width, bool string, long value)
{
    int w;

    if (string)
        w = printf("%-*s ", *width, (const char *)value);
    else
        w = printf("%-*ld ", *width, value);
    if (w - 1 > *width)
        *width = w - 1;
}

static void agg_print_node(void *opaque, struct latency_node *node)
{
    struct prof_dev *dev = opaque;
    struct env *env = dev->env;
    struct agg_ctx *ctx = dev->private;
    struct agg_event *ev = &ctx->events[node->instance];
    struct tp *tp = ev->tp;
    struct agg_values values;
    int i;

    if (node->instance != ctx->instance) {
        bool first = ctx->instance < 0;

        ctx->instance = node->instance;
        ctx->nr_printed = 0;
        if (env->json) {
            if (first)
                time_str(ctx->time, sizeof(ctx->time));
        } else {
            if (first)
                print_time(stdout);
            printf("\n");
            agg_print_header(dev, ev);
        }
    }

    if (env->limit && ctx->nr_printed >= env->limit)
        return;

    for (i = 0; i < NR_AGG; i++)
        values.v[i] = agg_value(node, i);
    // HAVING before LIMIT: the first N groups that have it.
    if (ev->having) {
        if (tp->groupby_prog && tp->groupby_prog->ret_string)
            snprintf(values.str, sizeof(values.str), "%s", (const char *)(unsigned long)node->key);
        else if (tp->groupby_prog)
            values.group = (long)node->key;
        if (tp->label_prog) {
            long label = agg_label(node);

            if (tp->label_prog->ret_string)
                snprintf(values.label_str, sizeof(values.label_str), "%s", (const char *)label);
            else
                values.label = label;
        }
        if (expr_load_data(ev->having, &values, ev->having_size) < 0 ||
            !expr_run(ev->having))
            return;
    }
    ctx->nr_printed++;

    if (env->json) {
        agg_print_json(ctx, ev, node, &values);
        return;
    }
    if (tp->groupby_prog)
        agg_print_column(&ev->group_width, tp->groupby_prog->ret_string, (long)node->key);
    if (tp->label_prog)
        agg_print_column(&ev->label_width, tp->label_prog->ret_string, agg_label(node));
    for (i = 0; i < NR_AGG; i++)
        printf("%s%*lu", i ? " " : "", ev->width[i], values.v[i]);
    printf("\n");
}

static void agg_interval(struct prof_dev *dev)
{
    struct agg_ctx *ctx = dev->private;

    ctx->instance = -1;
    latency_dist_print_cmp(ctx->dist, agg_cmp, agg_print_node, dev);
    // The nodes, keyed by these strings, are all freed by printing.
    rblist__exit(&ctx->strings->rblist);
}

static void agg_exit(struct prof_dev *dev)
{
    agg_interval(dev);
    monitor_ctx_exit(dev);
}

static long agg_ftrace_filter(struct prof_dev *dev, union perf_event *event, int cpu, int tid)
{
    struct agg_ctx *ctx = dev->private;
    struct sample_type_raw *data = (void *)event->sample.array;
    struct perf_evsel *evsel = perf_evlist__id_to_evsel(dev->evlist, data->id, NULL);
    struct tp *tp = tp_from_evsel(evsel, ctx->tp_list);

    if (!tp) return 0;
    if (!tp->ftrace_filter)
        return 1;
    return tp_prog_run(tp, tp->ftrace_filter,
                       GLOBAL(data->cpu_entry.cpu, data->tid_entry.pid, data->raw.data, data->raw.size));
}

/*
 * The value of groupby or label: a number, or a string of ctx->strings, a
 * copy of the string in the event or of comm_get(), freed after printing.
 */
static int agg_prog_value(struct agg_ctx *ctx, struct tp *tp, struct expr_prog *prog,
                          struct expr_global *glo, long *value)
{
    long v = tp_prog_run(tp, prog, glo);

    if (prog->ret_string) {
        const char *str = v == -1 ? "Error" : (v ? (const char *)v : "(null)");
        struct rb_node *rbn = rblist__findnew(&ctx->strings->rblist, str);

        if (!rbn)
            return -1;
        v = (long)rb_entry(rbn, struct str_node, rb_node)->s;
    }
    *value = v;
    return 0;
}

static void agg_sample(struct prof_dev *dev, union perf_event *event, int cpu, int tid)
{
    struct agg_ctx *ctx = dev->private;
    struct env *env = dev->env;
    struct sample_type_raw *data = (void *)event->sample.array;
    struct expr_global *glo;
    struct perf_evsel *evsel;
    struct latency_node *node;
    struct tp *tp;
    u64 num, key = 0;

    evsel = perf_evlist__id_to_evsel(dev->evlist, data->id, NULL);
    tp = tp_from_evsel(evsel, ctx->tp_list);
    if (!tp)
        return;

    glo = GLOBAL(data->cpu_entry.cpu, data->tid_entry.pid, data->raw.data, data->raw.size);
    num = tp_get_num(tp, glo);
    if (tp->groupby_prog) {
        if (agg_prog_value(ctx, tp, tp->groupby_prog, glo, (long *)&key) < 0)
            return;
    }
    node = latency_dist_input(ctx->dist, tp->idx, key, num, 0);
    // The label of the first event of the group, in this interval.
    if (node && node->n == 1 && tp->label_prog) {
        struct agg_node *an = (void *)node->extra;

        if (agg_prog_value(ctx, tp, tp->label_prog, glo, &an->label) < 0)
            an->label = (long)"Error";
    }

    if (env->verbose >= VERBOSE_EVENT ||
        (env->greater_than && num > env->greater_than)) {
        if (dev->print_title) prof_dev_print_time(dev, data->time, stdout);
        tep__update_comm(NULL, data->tid_entry.tid);
        tp_print_event(tp, data->time, data->cpu_entry.cpu, data->tid_entry.tid,
                       data->raw.data, data->raw.size);
    }
}

static void agg_help(struct help_ctx *hctx)
{
    int i, j;
    struct env *env = hctx->env;

    printf(PROGRAME " agg ");
    printf("-e \"");
    for (i = 0; i < hctx->nr_list; i++) {
        struct tp *tp;
        for_each_real_tp(hctx->tp_list[i], tp, j) {
            printf("%s:%s/%s/num=%s/groupby=%s/label=%s/having=%s/orderby=%s/unit=%s/", tp->sys, tp->name,
                   tp->filter&&tp->filter[0]?tp->filter:".", tp->num?:".", tp->groupby?:".",
                   tp->label?:".", tp->having?:".", tp->orderby?:".", tp->unit?:".");
            if (i != hctx->nr_list - 1 ||
                j != hctx->tp_list[i]->nr_tp - 1)
                printf(",");
        }
    }
    printf("\" ");

    if (env->limit)
        printf("--limit %d ", env->limit);
    if (env->json)
        printf("--json ");
    common_help(hctx, true, true, true, true, false, false, true);

    if (!env->limit)
        printf("[--limit .] ");
    if (!env->json)
        printf("[--json] ");
    common_help(hctx, false, true, true, true, false, false, true);
    printf("\n");
}


static const char *agg_desc[] = PROFILER_DESC("agg",
    "[OPTION...] -e EVENT[...] [-i INT] [--limit N] [--json]",
    "Aggregate a number of events, grouped by a field.", "",
    "SYNOPSIS",
    "    Group the events, and aggregate a number of each group, like SQL:",
    "",
    "        SELECT groupby AS group, label AS label, agg(num) FROM EVENT WHERE filter",
    "        GROUP BY groupby HAVING having ORDER BY orderby LIMIT N",
    "",
    "    agg(num) stands for count(num), sum(num), min(num), avg(num), p50(num),",
    "    p95(num), p99(num) and max(num), the columns of the output. Each event",
    "    is printed as this SQL, followed by the table of its groups.",
    "",
    "    ATTR of each event, groupby, label, orderby and having take a space or '=':",
    "        num=EXPR      The number to aggregate. Required.",
    "        groupby EXPR  Group by a number, or by a string if EXPR is a char *,",
    "                      e.g. comm, ksymbol(call_site). Dflt: one group.",
    "        label EXPR    A column next to the group, not a group by itself: the",
    "                      value of the first event of the group, a number or a",
    "                      string, e.g. groupby pid/label comm. Needs groupby.",
    "        orderby FUNC [asc|desc]",
    "                      Sort the groups by FUNC: count|sum|min|avg|p50|p95|",
    "                      p99|max, desc if no direction, or by group, the value",
    "                      of groupby, or by label, asc if no direction.",
    "                      Dflt: sum desc.",
    "        having EXPR   Print the groups whose count, sum, min, avg, p50, p95,",
    "                      p99, max, group and label make EXPR true, e.g. count>10",
    "                      &&p99>1000, group>=10, strncmp(group,\"kworker\",7)==0.",
    "        unit=str      The unit of num, shown in the titles: sum(str), ...",
    "",
    "    --limit N prints the first N groups of each event. The groups are printed",
    "    and cleared every interval, or once at exit without -i.",
    "",
    "    --json prints a JSON object per group, one per line, instead of the SQL",
    "    and the table: time, event, the group keyed by groupby=EXPR, the label",
    "    keyed by label=EXPR, count, sum, ..., max, and unit if unit= is set.",
    "",
    "EXAMPLES",
    "    "PROGRAME" agg -e sched:sched_stat_runtime help",
    "    "PROGRAME" agg -e sched:sched_stat_runtime//num=runtime/ -C 0 -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=\"runtime/1000\"/unit=us/' -C 0 -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p99/' -i 1000 --limit 10",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby comm/having count>100/' -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby \"runtime/1000000\"/orderby group/' -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/' -i 1000 --limit 10 --json",
    "    "PROGRAME" agg -e 'kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/orderby=count/' -i 1000 --limit 10",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=pid/label=comm/orderby=p99/' -i 1000 --limit 10",
    "    "PROGRAME" agg -e 'sched:sched_stat_wait//num=delay/groupby=pid/label=comm_get(pid)/having strncmp(label,\"kworker\",7)==0/' -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=pid/,sched:sched_stat_wait//num=delay/groupby=pid/' -i 1000");
static const char *agg_argv[] = PROFILER_ARGV("agg",
    PROFILER_ARGV_OPTION,
    PROFILER_ARGV_PROFILER, "limit", "json", "than",
    "event\n"
    EVENT_HELP
    "  ATTR:\n"
    "      num=EXPR: the number to aggregate\n"
    "      groupby=EXPR: group by a number or a string. groupby, label, orderby and having\n"
    "        also take a space for '=', e.g. groupby comm, having sum>10\n"
    "      label=EXPR: a number or a string next to the group, of its first event\n"
    "      orderby=count|sum|min|avg|p50|p95|p99|max|group|label [asc|desc]: sort groups, Dflt: sum desc\n"
    "      having=EXPR: print the groups whose count, sum, ..., max, group, label make EXPR true\n"
    "      unit=str: the unit of num\n"
    "      batch=N: batch N events before processing, Dflt: use watermark\n"
    "      cpus=cpu[-cpu]: attach to a different cpu list.\n"
    EVENT_HELP_EXPR);
static profiler agg = {
    .name = "agg",
    .desc = agg_desc,
    .argv = agg_argv,
    .pages = 64,
    .help = agg_help,
    .init = agg_init,
    .filter = agg_filter,
    .deinit = agg_exit,
    .interval = agg_interval,
    .ftrace_filter = agg_ftrace_filter,
    .sample = agg_sample,
};
PROFILER_REGISTER(agg)
