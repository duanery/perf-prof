// SPDX-License-Identifier: GPL-2.0
/*
 * agg: aggregate a number of events, grouped by a number or a string.
 *
 *   SELECT agg(num), groupby FROM event WHERE filter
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
    enum agg_func orderby;      // NR_AGG: by the group
    bool asc;
    struct expr_prog *having;   // over struct agg_values
    int width[NR_AGG];  // of the column, wider for the unit
    int group_width;    // of the group column, the widest group printed
};

/*
 * latency_node::extra: the quantiles, computed once per node. Sorting asks
 * for them many times, and printing again.
 */
struct agg_quantile {
    bool done;
    u64 q[AGG_P99 - AGG_P50 + 1];
};

// The variables of having=EXPR: count, sum, ..., max of a group.
// and group, the value of groupby: a number, or a string truncated to 255 bytes.
struct agg_values {
    u64 v[NR_AGG];
    union {
        long group;
        char str[256];
    };
};

struct agg_ctx {
    struct tp_list *tp_list;
    struct agg_event *events;   // indexed by tp->idx, the instance of the nodes
    struct latency_dist *dist;  // key: the group
    struct strlist *strings;    // the values of string groups, the key of their nodes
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
 * orderby FUNC|group [asc|desc]
 *
 * Dflt: sum desc. Without a direction, the aggregates are descending, for
 * the top groups, and the group is ascending, a histogram of its values.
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
        ev->orderby = NR_AGG;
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
    fprintf(stderr, "%s:%s: orderby %s: not count|sum|min|avg|p50|p95|p99|max|group [asc|desc]\n",
                    tp->sys, tp->name, tp->orderby);
    return -1;
}

static struct expr_prog *agg_having(struct tp *tp)
{
    struct global_var_declare declare[NR_AGG + 2] = {};
    struct expr_prog *prog;
    int i;

    for (i = 0; i < NR_AGG; i++) {
        declare[i].name = agg_funcs[i].name;
        declare[i].offset = offsetof(struct agg_values, v[i]);
        declare[i].size = declare[i].elementsize = sizeof(u64);
        declare[i].is_unsigned = true;
    }
    // Without groupby, group is undefined.
    if (tp->groupby_prog) {
        declare[i].name = "group";
        declare[i].offset = offsetof(struct agg_values, group);
        if (tp->groupby_prog->ret_string) {
            // char group[256], e.g. strncmp(group, "kworker", 7) == 0
            declare[i].size = sizeof(((struct agg_values *)0)->str);
            declare[i].elementsize = 1;
        } else
            declare[i].size = declare[i].elementsize = sizeof(long);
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
    ctx->dist = latency_dist_new_quantile(true, true, sizeof(struct agg_quantile));
    ctx->strings = strlist__new(NULL, NULL);
    if (!ctx->events || !ctx->dist || !ctx->strings)
        goto failed;

    for_each_real_tp(ctx->tp_list, tp, i) {
        struct agg_event *ev = &ctx->events[i];

        if (tp->stack) {
            fprintf(stderr, "%s:%s: the stack attribute is not supported\n", tp->sys, tp->name);
            goto failed;
        }
        if (agg_orderby(tp, ev) < 0)
            goto failed;
        // The title of the column, groupby=EXPR, until a wider group is printed.
        if (tp->groupby) {
            ev->group_width = strlen(tp->groupby);
            if (ev->group_width < 20)
                ev->group_width = 20;
        }
        if (tp->having) {
            ev->having = agg_having(tp);
            if (!ev->having)
                goto failed;
        }

        ev->tp = tp;
        for (j = 0; j < NR_AGG; j++) {
            // "sum(us)": alias=str is the unit of num, but not of count.
            int len = strlen(agg_funcs[j].name);

            if (tp->alias && j != AGG_COUNT)
                len += strlen(tp->alias) + 2;
            ev->width[j] = len > agg_funcs[j].width ? len : agg_funcs[j].width;
        }

        if (env->verbose)
            printf("name %s id %d filter %s num %s groupby %s having %s orderby %s\n", tp->name,
                   tp->id, tp->filter, tp->num, tp->groupby, tp->having, tp->orderby);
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
    struct agg_quantile *quantile = (void *)node->extra;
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
    return ev->orderby == NR_AGG ? "group" : agg_funcs[ev->orderby].name;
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
    if (ev->orderby == NR_AGG) {
        if (ev->tp->groupby_prog->ret_string)
            cmp = strcmp((const char *)(unsigned long)a->key, (const char *)(unsigned long)b->key);
        else
            cmp = (long)a->key < (long)b->key ? -1 : (long)a->key > (long)b->key;
    } else {
        u64 va = agg_value(a, ev->orderby);
        u64 vb = agg_value(b, ev->orderby);

        cmp = va < vb ? -1 : va > vb;
    }
    return ev->asc ? cmp : -cmp;
}

/*
 * SELECT agg(runtime/1000), comm FROM sched_stat_runtime GROUP BY comm ORDER BY p99 DESC LIMIT 10
 * comm       count          sum(us)      min(us) ...      max(us)
 * ----    -------- ---------------- ------------ ... ------------
 *
 * The group comes first, as the key of the aggregates, and the key column of
 * multi-trace and kvm-exit.
 *
 * agg(num) stands for the columns, count(num) ... max(num), with the unit
 * of alias=us.
 */
static void agg_print_header(struct prof_dev *dev, struct agg_event *ev)
{
    struct env *env = dev->env;
    struct tp *tp = ev->tp;
    int i, j;

    if (tp->groupby)
        printf("SELECT %s AS group, ", tp->groupby);
    else
        printf("SELECT ");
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
    for (i = 0; i < NR_AGG; i++) {
        char title[64];

        if (tp->alias && i != AGG_COUNT)
            snprintf(title, sizeof(title), "%s(%s)", agg_funcs[i].name, tp->alias);
        else
            snprintf(title, sizeof(title), "%s", agg_funcs[i].name);
        printf("%s%*s", i ? " " : "", ev->width[i], title);
    }
    printf("\n");

    if (tp->groupby) {
        for (j = 0; j < ev->group_width; j++) printf("-");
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
 * {"time":"2026-12-11 10:33:09.070549","event":"sched_stat_runtime","comm":"sap1009",
 *  "count":273,"sum":121812,"min":9,"avg":446,"p50":443,"p95":848,"p99":892,"max":894,"unit":"us"}
 *
 * The key of the group is groupby=EXPR, as its title in the table.
 */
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
        if (tp->groupby_prog->ret_string)
            agg_print_json_string((const char *)(unsigned long)node->key);
        else
            printf("%ld", (long)node->key);
    }
    for (i = 0; i < NR_AGG; i++)
        printf(",\"%s\":%lu", agg_funcs[i].name, values->v[i]);
    if (tp->alias) {
        printf(",\"unit\":");
        agg_print_json_string(tp->alias);
    }
    printf("}\n");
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
        int size = offsetof(struct agg_values, group);

        if (tp->groupby_prog && tp->groupby_prog->ret_string) {
            snprintf(values.str, sizeof(values.str), "%s", (const char *)(unsigned long)node->key);
            size = sizeof(values);
        } else if (tp->groupby_prog) {
            values.group = (long)node->key;
            size += sizeof(values.group);
        }
        if (expr_load_data(ev->having, &values, size) < 0 ||
            !expr_run(ev->having))
            return;
    }
    ctx->nr_printed++;

    if (env->json) {
        agg_print_json(ctx, ev, node, &values);
        return;
    }
    if (tp->groupby_prog) {
        int width;

        if (tp->groupby_prog->ret_string)
            width = printf("%-*s ", ev->group_width, (const char *)(unsigned long)node->key);
        else
            width = printf("%-*ld ", ev->group_width, (long)node->key);
        if (width - 1 > ev->group_width)
            ev->group_width = width - 1;
    }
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

static void agg_sample(struct prof_dev *dev, union perf_event *event, int cpu, int tid)
{
    struct agg_ctx *ctx = dev->private;
    struct env *env = dev->env;
    struct sample_type_raw *data = (void *)event->sample.array;
    struct expr_global *glo;
    struct perf_evsel *evsel;
    struct tp *tp;
    u64 num, key = 0;

    evsel = perf_evlist__id_to_evsel(dev->evlist, data->id, NULL);
    tp = tp_from_evsel(evsel, ctx->tp_list);
    if (!tp)
        return;

    glo = GLOBAL(data->cpu_entry.cpu, data->tid_entry.pid, data->raw.data, data->raw.size);
    num = tp_get_num(tp, glo);
    if (tp->groupby_prog) {
        long value = tp_prog_run(tp, tp->groupby_prog, glo);

        if (tp->groupby_prog->ret_string) {
            const char *str = value == -1 ? "Error" : (value ? (const char *)value : "(null)");
            struct rb_node *rbn = rblist__findnew(&ctx->strings->rblist, str);

            if (!rbn)
                return;
            key = (u64)(unsigned long)rb_entry(rbn, struct str_node, rb_node)->s;
        } else
            key = value;
    }
    latency_dist_input(ctx->dist, tp->idx, key, num, 0);

    if (env->verbose >= VERBOSE_EVENT) {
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
            printf("%s:%s/%s/num=%s/groupby=%s/having=%s/orderby=%s/alias=%s/", tp->sys, tp->name,
                   tp->filter&&tp->filter[0]?tp->filter:".", tp->num?:".", tp->groupby?:".",
                   tp->having?:".", tp->orderby?:".", tp->alias?:".");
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
    "        SELECT groupby AS group, agg(num) FROM EVENT WHERE filter",
    "        GROUP BY groupby HAVING having ORDER BY orderby LIMIT N",
    "",
    "    agg(num) stands for count(num), sum(num), min(num), avg(num), p50(num),",
    "    p95(num), p99(num) and max(num), the columns of the output. Each event",
    "    is printed as this SQL, followed by the table of its groups.",
    "",
    "    ATTR of each event, groupby, orderby and having take a space or '=':",
    "        num=EXPR      The number to aggregate. Required.",
    "        groupby EXPR  Group by a number, or by a string if EXPR is a char *,",
    "                      e.g. comm, ksymbol(call_site). Dflt: one group.",
    "        orderby FUNC [asc|desc]",
    "                      Sort the groups by FUNC: count|sum|min|avg|p50|p95|",
    "                      p99|max, desc if no direction, or by group, the value",
    "                      of groupby, asc if no direction. Dflt: sum desc.",
    "        having EXPR   Print the groups whose count, sum, min, avg, p50, p95,",
    "                      p99, max and group make EXPR true, e.g. count>10&&",
    "                      p99>1000, group>=10, strncmp(group,\"kworker\",7)==0.",
    "        alias=str     The unit of num, shown in the titles: sum(str), ...",
    "",
    "    --limit N prints the first N groups of each event. The groups are printed",
    "    and cleared every interval, or once at exit without -i.",
    "",
    "    --json prints a JSON object per group, one per line, instead of the SQL",
    "    and the table: time, event, the group keyed by groupby=EXPR, count, sum,",
    "    ..., max, and unit if alias= is set.",
    "",
    "EXAMPLES",
    "    "PROGRAME" agg -e sched:sched_stat_runtime help",
    "    "PROGRAME" agg -e sched:sched_stat_runtime//num=runtime/ -C 0 -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=\"runtime/1000\"/alias=us/' -C 0 -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p99/' -i 1000 --limit 10",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby comm/having count>100/' -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby \"runtime/1000000\"/orderby group/' -i 1000",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/' -i 1000 --limit 10 --json",
    "    "PROGRAME" agg -e 'kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/orderby=count/' -i 1000 --limit 10",
    "    "PROGRAME" agg -e 'sched:sched_stat_runtime//num=runtime/groupby=pid/,sched:sched_stat_wait//num=delay/groupby=pid/' -i 1000");
static const char *agg_argv[] = PROFILER_ARGV("agg",
    PROFILER_ARGV_OPTION,
    PROFILER_ARGV_PROFILER, "limit", "json",
    "event\n"
    EVENT_HELP
    "  ATTR:\n"
    "      num=EXPR: the number to aggregate\n"
    "      groupby=EXPR: group by a number or a string. groupby, orderby and having\n"
    "        also take a space for '=', e.g. groupby comm, having sum>10\n"
    "      orderby=count|sum|min|avg|p50|p95|p99|max|group [asc|desc]: sort groups, Dflt: sum desc\n"
    "      having=EXPR: print the groups whose count, sum, ..., max, group make EXPR true\n"
    "      alias=str: the unit of num\n"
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
