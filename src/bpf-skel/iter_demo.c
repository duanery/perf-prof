// SPDX-License-Identifier: GPL-2.0
/*
 * The userspace part of the demo BPF iterator source bpf:iter_demo, see
 * src/bpf-skel/iter_demo.bpf.c.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <bpf_event.h>
#include <bpf-skel/iter_demo.h>

/* Only the struct is used here; the skeleton is opened by iter_demo.event.o. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <bpf-skel/iter_demo.skel.h>
#pragma GCC diagnostic pop

static int iter_demo_prepare(void *s, const struct bpf_event_scope *scope)
{
    /* The demo accepts every scope; iter/task itself walks all tasks. */
    return 0;
}

static void iter_demo_print(const void *data, int size)
{
    const struct iter_demo_event *e = data;

    (void)size;
    printf(" tgid=%u pid=%u prio=%d policy=%u comm=%.*s\n",
           e->tgid, e->pid, e->prio, e->policy,
           (int)strnlen(e->comm, sizeof(e->comm)), e->comm);
}

static const struct bpf_event_ops iter_demo_ops = {
    .prepare = iter_demo_prepare,
    .print = iter_demo_print,
};
BPF_EVENT_OPS(iter_demo, &iter_demo_ops);
