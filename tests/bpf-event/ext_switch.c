// SPDX-License-Identifier: GPL-2.0
/*
 * The userspace part of the test module bpf:ext_switch, linked into
 * ext_switch.event.so: its own print, to tell that the ops of a module bind.
 */
#include <stdio.h>
#include <stdint.h>
#include <bpf_event.h>
#include "ext_switch.h"
#include "ext_switch.skel.h"

static int ext_switch_prepare(void *ev, void *s, const struct bpf_event_scope *scope)
{
    struct ext_switch_bpf *obj = s;
    int i;

    (void)ev;
    if (scope->type == BPF_EVENT_SCOPE_CPU) {
        for (i = 0; i < scope->nr_cpus; i++)
            obj->bss->work_cpus[scope->cpus[i]] = 1;
        return 0;
    }

    return 0;
}

static void ext_switch_print(void *ev, const void *data, int size)
{
    const struct ext_switch_event *e = data;

    (void)ev;
    printf(" ext_switch: %u => %u %.16s prio %d%s\n", e->prev_pid, e->next_pid,
           e->next_comm, e->next_prio, e->preempt ? " preempt" : "");
}

static const struct bpf_event_ops ext_switch_ops = {
    .prepare = ext_switch_prepare,
    .print = ext_switch_print,
};
BPF_EVENT_OPS(ext_switch, &ext_switch_ops);
