// SPDX-License-Identifier: GPL-2.0
/*
 * A standalone BPF program: count sched_switch. Built with make M=dir TOOL=1,
 * not as a bpf: event source, so it has no BPF_EVENT_DESC() and no
 * perf_events map.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_tracing.h>

volatile __u64 count = 0;

SEC("raw_tp/sched_switch")
int on_switch(void)
{
	count++;
	return 0;
}

char LICENSE[] SEC("license") = "GPL";
