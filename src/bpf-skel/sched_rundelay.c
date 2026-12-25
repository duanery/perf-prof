// SPDX-License-Identifier: GPL-2.0
/*
 * The userspace part of the BPF event source bpf:sched_rundelay, see
 * src/bpf-skel/sched_rundelay.bpf.c: what to set for tracing a process,
 * and how an event is printed.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <bpf_event.h>
#include <bpf-skel/sched_rundelay.h>

/* Only the struct is used here; the skeleton is opened by sched_rundelay.event.o. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <bpf-skel/sched_rundelay.skel.h>
#pragma GCC diagnostic pop

static int sched_rundelay_prepare(void *s, const struct bpf_event_scope *scope)
{
    struct sched_rundelay_bpf *obj = s;

    if (scope->type == BPF_EVENT_SCOPE_CPU)
        return 0;
    // One process fits the rodata; more would take a map.
    if (scope->nr_tgids > 1)
        return -EOPNOTSUPP;
    obj->rodata->filter_tgid = scope->tgids[0];
    return 0;
}

/* The names BTF prints for enum sched_rundelay_reason. */
static const char *sched_rundelay_reason_name(enum sched_rundelay_reason reason)
{
    static char unknown[16];

    switch (reason) {
    case RUNDELAY_WAKEUP: return "RUNDELAY_WAKEUP";
    case RUNDELAY_WAKEUP_NEW: return "RUNDELAY_WAKEUP_NEW";
    case RUNDELAY_PREEMPT: return "RUNDELAY_PREEMPT";
    default:
        snprintf(unknown, sizeof(unknown), "%d", (int)reason);
        return unknown;
    }
}

static void sched_rundelay_print(const void *data, int size)
{
    const struct sched_rundelay_event *e = data;

    (void)size;
    printf("tgid=%u pid=%u prio=%d policy=%u rundelay=%llu reason=%s runnable_cpu=%d comm=%.*s\n",
           e->tgid, e->pid, e->prio, e->policy,
           (unsigned long long)e->rundelay,
           sched_rundelay_reason_name(e->reason),
           e->runnable_cpu,
           (int)strnlen(e->comm, sizeof(e->comm)), e->comm);
}

static void sched_rundelay_print_row(const void *data, int size, uint64_t row)
{
    const struct sched_rundelay_event *e = data;

    if (size < (int)sizeof(*e)) {
        printf("\n");
        return;
    }
    if (row == 0)
        printf("%-10s %-10s %-11s %-10s %-16s %-20s %-13s %s\n",
               "tgid", "pid", "prio", "policy", "rundelay", "reason",
               "runnable_cpu", "comm");
    printf("%-10u %-10u %-11d %-10u %-16llu %-20s %-13d %.*s\n",
           e->tgid, e->pid, e->prio, e->policy,
           (unsigned long long)e->rundelay,
           sched_rundelay_reason_name(e->reason),
           e->runnable_cpu,
           (int)strnlen(e->comm, sizeof(e->comm)), e->comm);
}

static const struct bpf_event_ops sched_rundelay_ops = {
    .prepare = sched_rundelay_prepare,
    .print = sched_rundelay_print,
    .print_row = sched_rundelay_print_row,
};
BPF_EVENT_OPS(sched_rundelay, &sched_rundelay_ops);
