// SPDX-License-Identifier: GPL-2.0
/*
 * bpf:ext_switch, a BPF event source built as a module: every sched_switch,
 * with the task switched in. The event is built in a per-cpu map value, not
 * in .bss, so the skeleton never names its type.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#include "ext_switch.h"
#include "perf_output.bpf.h"
#include "expr_filter.bpf.h"
#include "bpf_event.bpf.h"

BPF_EVENT_DESC("Test module: every sched_switch, with the task switched in.");

struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct ext_switch_event);
} event SEC(".maps");

DEFINE_EXPR_FILTER(struct ext_switch_event)

SEC("raw_tp/sched_switch")
int BPF_PROG(sched_switch, bool preempt, struct task_struct *prev, struct task_struct *next)
{
    struct ext_switch_event *e;
    u32 zero = 0;

    e = bpf_map_lookup_elem(&event, &zero);
    if (!e)
        return 0;
    e->prev_pid = BPF_CORE_READ(prev, pid);
    e->next_pid = BPF_CORE_READ(next, pid);
    e->next_prio = BPF_CORE_READ(next, prio);
    e->preempt = preempt;
    BPF_CORE_READ_STR_INTO(&e->next_comm, next, comm);

    if (expr_filter(e))
        perf_output(ctx, e, sizeof(*e));
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
