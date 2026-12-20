// SPDX-License-Identifier: GPL-2.0
/*
 * bpf:iter_demo, a demo BPF iterator source: reads every task once through
 * iter/task and outputs it through the one-entry perf_events map. See
 * src/bpf_event.c for the iterator source conventions.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#define BPF_EVENT_ITER
#include "iter_demo.h"
#include "bpf_event.bpf.h"

BPF_EVENT_DESC("Demo BPF iterator over all tasks (iter/task).");

/* The event is built here: an expression may write to it, which needs writable memory. */
struct iter_demo_event event = {};

DEFINE_EXPR_FILTER(struct iter_demo_event)

/*
 * task_seq_stop() calls the program once with ctx->task == NULL; return 0
 * (a non-zero return would make read() fail with -EAGAIN). Every task is
 * output through bpf_event_output(), which also writes a token byte to the
 * seq file after a successful output, so the reader can stop after a batch.
 */
SEC("iter/task")
int iter_task(struct bpf_iter__task *ctx)
{
    struct task_struct *t = ctx->task;
    struct iter_demo_event *e = &event;

    if (!t)
        return 0;

    e->tgid = BPF_CORE_READ(t, tgid);
    e->pid = BPF_CORE_READ(t, pid);
    e->prio = BPF_CORE_READ(t, prio);
    e->policy = BPF_CORE_READ(t, policy);
    BPF_CORE_READ_STR_INTO(&e->comm, t, comm);

    bpf_event_output(ctx, e);
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
