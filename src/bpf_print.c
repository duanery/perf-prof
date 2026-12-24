// SPDX-License-Identifier: GPL-2.0
/*
 * bpf-print: the lightweight profiler for BPF events (bpf:xxx).
 *
 * Samples PERF_SAMPLE_RAW and PERF_SAMPLE_ID -- no TID, CPU, PERIOD or
 * callchain -- and prints each event with bpf_event_source_print(). With
 * --order the sample also carries PERF_SAMPLE_TIME so events on several CPUs
 * can be sorted by time.
 *
 * With one event, bpf_event_print_row() gives the source its row
 * number so it can print a header line, align columns and add columns; if
 * the source has no ops->print_row it falls back to the inline format. With
 * more than one event, the event name, without the bpf: prefix, is printed
 * before the inline fields.
 */
#include <stdio.h>
#include <stdlib.h>
#include <monitor.h>
#include <tep.h>
#include <bpf_event.h>

struct bpf_print_ctx {
    struct tp_list *tp_list;
    bool has_time;  // PERF_SAMPLE_TIME was added for --order
};

/* The raw data of a sample of [PERF_SAMPLE_TIME |] PERF_SAMPLE_ID | PERF_SAMPLE_RAW. */
static void bpf_print_raw(union perf_event *event, bool has_time, void **data, int *size)
{
    void *p = event->sample.array;

    if (has_time)
        p += sizeof(u64);
    p += sizeof(u64); // PERF_SAMPLE_ID
    *size = *(u32 *)p;
    *data = p + sizeof(u32);
}

static void monitor_ctx_exit(struct prof_dev *dev)
{
    struct bpf_print_ctx *ctx = dev->private;

    if (!ctx)
        return;
    tp_list_free(ctx->tp_list);
    free(ctx);
    dev->private = NULL;
}

static int bpf_print_init(struct prof_dev *dev)
{
    struct perf_evlist *evlist = dev->evlist;
    struct env *env = dev->env;
    struct perf_event_attr attr = {
        // type and config are set by bpf_event_new().
        .type          = PERF_TYPE_SOFTWARE,
        .size          = sizeof(struct perf_event_attr),
        .sample_period = 1,
        .sample_type   = PERF_SAMPLE_ID | PERF_SAMPLE_RAW,
        .read_format   = PERF_FORMAT_ID,
        .pinned        = 1,
        .disabled      = 1,
        .wakeup_events = 1,
    };
    struct bpf_print_ctx *ctx;
    struct tp *tp;
    int i;

    if (!env->event)
        return -1;

    ctx = zalloc(sizeof(*ctx));
    if (!ctx)
        return -1;
    dev->private = ctx;

    ctx->tp_list = tp_list_new(dev, env->event);
    if (!ctx->tp_list)
        goto failed;

    for_each_real_tp(ctx->tp_list, tp, i) {
        if (!tp_is_bpf(tp)) {
            fprintf(stderr, "%s:%s: bpf-print only traces bpf: events\n", tp->sys, tp->name);
            goto failed;
        }
        if (tp->stack) {
            fprintf(stderr, "%s:%s: the stack attribute is not supported\n", tp->sys, tp->name);
            goto failed;
        }
        /*
         * With -i, an iterator source without an explicit period= scans every
         * interval instead of once. An explicit period=, including 0, wins.
         */
        if (env->interval && !tp->period_set && bpf_event_source_is_iter(tp->bpf_src))
            tp->period = (u64)env->interval * NSEC_PER_MSEC;
    }

    /* --order needs PERF_SAMPLE_TIME to sort the events of all cpus. */
    if (env->order) {
        ctx->has_time = true;
        attr.sample_type |= PERF_SAMPLE_TIME;
    }
    prof_dev_env2attr(dev, &attr);

    for_each_real_tp(ctx->tp_list, tp, i) {
        struct perf_evsel *evsel = tp_evsel_new(tp, &attr);
        if (!evsel)
            goto failed;
        perf_evlist__add(evlist, evsel);
    }
    return 0;

failed:
    monitor_ctx_exit(dev);
    return -1;
}

static int bpf_print_filter(struct prof_dev *dev)
{
    struct bpf_print_ctx *ctx = dev->private;
    return tp_list_apply_filter(dev, ctx->tp_list);
}

static void bpf_print_exit(struct prof_dev *dev)
{
    monitor_ctx_exit(dev);
}

static long bpf_print_ftrace_filter(struct prof_dev *dev, union perf_event *event, int cpu, int tid)
{
    struct bpf_print_ctx *ctx = dev->private;
    void *data;
    int size;

    bpf_print_raw(event, ctx->has_time, &data, &size);
    return tp_list_ftrace_filter(dev, ctx->tp_list, event, GLOBAL(cpu, tid, data, size));
}

static void bpf_print_sample(struct prof_dev *dev, union perf_event *event, int cpu, int tid)
{
    struct bpf_print_ctx *ctx = dev->private;
    struct perf_evsel *evsel = perf_event_evsel(dev, event);
    struct tp *tp = tp_from_evsel(evsel, ctx->tp_list);
    void *data;
    int size;

    if (!tp)
        return;
    bpf_print_raw(event, ctx->has_time, &data, &size);
    if (ctx->tp_list->nr_real_tp > 1) {
        printf("%s: ", tp->name);
        bpf_event_source_print(tp->bpf_src, data, size);
    } else if (tp->bpf) {
        bpf_event_print_row(tp->bpf, data, size);
    } else {
        bpf_event_source_print(tp->bpf_src, data, size);
    }
}

static void bpf_print_help(struct help_ctx *hctx)
{
    int i, j;

    printf(PROGRAME " bpf-print ");
    printf("-e \"");
    for (i = 0; i < hctx->nr_list; i++) {
        struct tp *tp;
        for_each_real_tp(hctx->tp_list[i], tp, j) {
            printf("bpf:%s/%s/", tp->name, tp->filter && tp->filter[0] ? tp->filter : ".");
            if (i != hctx->nr_list - 1 || j != hctx->tp_list[i]->nr_tp - 1)
                printf(",");
        }
    }
    printf("\" ");
    common_help(hctx, true, true, true, true, true, true, true);
    common_help(hctx, false, true, true, true, true, true, true);
    printf("\n");
}

static const char *bpf_print_desc[] = PROFILER_DESC("bpf-print",
    "[OPTION...] -e bpf:EVENT[,bpf:EVENT...]",
    "Print BPF events with PERF_SAMPLE_RAW sampled, no stacks.",
    "",
    "SYNOPSIS",
    "    A lightweight profiler for BPF event sources (bpf:xxx, see 'list bpf').",
    "    It samples PERF_SAMPLE_RAW and PERF_SAMPLE_ID, does not support stacks,",
    "    then prints each event with bpf_event_source_print(). With --order it",
    "    also samples PERF_SAMPLE_TIME to sort events by time.",
    "",
    "    With one event, the event source's print_row() callback, when it has",
    "    one, prints the whole row: it knows the row number (reset at every",
    "    iterator round) and may print a header line, align or add columns.",
    "    Otherwise the fields are printed generically from BTF. With more than",
    "    one event, the event name without the bpf: prefix is printed before",
    "    the inline fields, e.g. 'sched_rundelay: rundelay=... comm=...'.",
    "",
    "EXAMPLES",
    "    "PROGRAME" bpf-print -e bpf:iter_demo",
    "    "PROGRAME" bpf-print -e bpf:sched_rundelay -C 0",
    "    "PROGRAME" bpf-print -e bpf:sched_rundelay,bpf:iter_demo",
    "    "PROGRAME" bpf-print -e bpf:sched_rundelay --order -C 0-1",
    "    "PROGRAME" bpf-print -e 'bpf:sched_rundelay/rundelay>1000000/'");
static const char *bpf_print_argv[] = PROFILER_ARGV("bpf-print",
    "OPTION:",
    "cpus", "pids", "tids", "interval", "output", "order", "mmap-pages", "exit-N",
    "version", "verbose", "quiet", "help",
    PROFILER_ARGV_PROFILER, "event");
static profiler bpf_print = {
    .name = "bpf-print",
    .desc = bpf_print_desc,
    .argv = bpf_print_argv,
    .pages = 4,
    .help = bpf_print_help,
    .init = bpf_print_init,
    .filter = bpf_print_filter,
    .deinit = bpf_print_exit,
    .ftrace_filter = bpf_print_ftrace_filter,
    .sample = bpf_print_sample,
};
PROFILER_REGISTER(bpf_print);
