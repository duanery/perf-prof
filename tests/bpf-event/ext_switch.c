// SPDX-License-Identifier: GPL-2.0
/*
 * The userspace part of the test module bpf:ext_switch, linked into
 * ext_switch.event.so: its own print, to tell that the ops of a module bind.
 */
#include <stdio.h>
#include <stdint.h>
#include <bpf_event.h>
#include "ext_switch.h"

static void ext_switch_print(const void *data, int size)
{
    const struct ext_switch_event *e = data;

    printf(" ext_switch: %u => %u %.16s prio %d%s\n", e->prev_pid, e->next_pid,
           e->next_comm, e->next_prio, e->preempt ? " preempt" : "");
}

static const struct bpf_event_ops ext_switch_ops = {
    .print = ext_switch_print,
};
BPF_EVENT_OPS(ext_switch, &ext_switch_ops);
