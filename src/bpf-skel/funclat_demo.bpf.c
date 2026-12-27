// SPDX-License-Identifier: GPL-2.0
/*
 * bpf:funclat_demo, a demo parameterized source: the latency of one kernel
 * function, from a bare kprobe at entry to a kretprobe at return. The
 * function name and the minimum latency are set by funclat_demo.c before
 * load; the programs themselves are attached there, because SEC("kprobe")
 * and SEC("kretprobe") are not attached automatically.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

#include "funclat_demo.h"
#include "bpf_event.bpf.h"

BPF_EVENT_DESC("Demo: latency of one kernel function, in ns.");

/* Set by prepare: the floor. */
const volatile u64 min_ns = 0;

/* pid -> entry time; removed on return. Nested calls on one thread overwrite. */
struct {
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, 65536);
    __type(key, u32);
    __type(value, u64);
} start SEC(".maps");

/* The event is built here: an expression may write to it, which needs writable memory. */
struct funclat_demo_sample event = {};

DEFINE_EXPR_FILTER(struct funclat_demo_sample)

SEC("kprobe")
int kprobe_entry(struct pt_regs *ctx)
{
    u32 pid = bpf_get_current_pid_tgid();
    u64 ts = bpf_ktime_get_ns();

    bpf_map_update_elem(&start, &pid, &ts, BPF_ANY);
    return 0;
}

SEC("kretprobe")
int kret_exit(struct pt_regs *ctx)
{
    struct funclat_demo_sample *e = &event;
    u32 pid = bpf_get_current_pid_tgid();
    u64 *tsp, lat;

    tsp = bpf_map_lookup_elem(&start, &pid);
    if (!tsp)
        return 0;
    lat = bpf_ktime_get_ns() - *tsp;
    bpf_map_delete_elem(&start, &pid);
    if (lat < min_ns)
        return 0;

    e->lat = lat;
    e->pid = pid;
    bpf_event_output(ctx, e);
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
