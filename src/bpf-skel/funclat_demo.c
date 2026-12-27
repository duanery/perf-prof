// SPDX-License-Identifier: GPL-2.0
/*
 * The userspace part of the demo parameterized source bpf:funclat_demo, see
 * funclat_demo.bpf.c: parse the function name and optional minimum latency,
 * write them into the skeleton, attach the bare kprobe programs, and print
 * the sample.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <bpf_event.h>
#include <bpf-skel/funclat_demo.h>
#include <bpf/libbpf.h>

/* Only the struct is used here; the skeleton is opened by funclat_demo.event.o. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include <bpf-skel/funclat_demo.skel.h>
#pragma GCC diagnostic pop

/*
 * Object returned by funclat_demo_new(). One struct funclat_demo corresponds
 * one-to-one with one struct bpf_event created for one bpf:funclat_demo(...)
 * selection. The function name stays here so print and print_row can read it.
 * The sample itself does not carry the function name.
 */
struct funclat_demo {
    char *func;
    uint64_t min_ns;
    struct bpf_link *entry;
    struct bpf_link *exit;
};

static void *funclat_demo_new(int argc, char **argv)
{
    struct funclat_demo *ev;

    if (argc < 1 || !argv[0][0]) {
        fprintf(stderr, "bpf:funclat_demo: need a function name\n");
        return NULL;
    }
    if (argc > 2) {
        fprintf(stderr, "bpf:funclat_demo: usage: func[,min_ns]\n");
        return NULL;
    }
    ev = calloc(1, sizeof(*ev));
    if (!ev)
        return NULL;
    ev->func = strdup(argv[0]);
    if (!ev->func) {
        free(ev);
        return NULL;
    }
    if (argc == 2)
        ev->min_ns = strtoull(argv[1], NULL, 0);
    return ev;
}

static int funclat_demo_prepare(void *ev, void *s,
                                const struct bpf_event_scope *scope)
{
    struct funclat_demo *demo = ev;
    struct funclat_demo_bpf *obj = s;

    (void)scope;
    obj->rodata->min_ns = demo->min_ns;
    return 0;
}

static void funclat_demo_print(void *ev, const void *data, int size)
{
    struct funclat_demo *demo = ev;
    const struct funclat_demo_sample *sample = data;

    if (size < (int)sizeof(*sample)) {
        printf("\n");
        return;
    }
    printf("func=%s lat=%llu pid=%u\n",
           demo->func, sample->lat, sample->pid);
}

static void funclat_demo_print_row(void *ev, const void *data, int size, uint64_t row)
{
    struct funclat_demo *demo = ev;
    const struct funclat_demo_sample *sample = data;

    if (size < (int)sizeof(*sample)) {
        printf("\n");
        return;
    }
    if (row == 0)
        printf("%-32s %-16s %s\n", "func", "lat", "pid");
    printf("%-32s %-16llu %u\n", demo->func, sample->lat, sample->pid);
}

static int funclat_demo_attach(void *ev, void *s)
{
    struct funclat_demo *demo = ev;
    struct funclat_demo_bpf *obj = s;

    /*
     * Kernel constraint: a BPF program can be attached to a kprobe,
     * bpf_prog_attach() / perf_event_open() with PERF_TYPE_TRACEPOINT or
     * the kprobe PMU. Since 2541517c32be ("tracing, perf: Implement BPF
     * programs attached to kprobes"), in v4.1. bpf_program__attach_kprobe()
     * prefers the perf kprobe PMU and falls back to tracefs kprobe_events.
     * Without this attach, SEC("kprobe") and SEC("kretprobe") stay unloaded
     * from any function: libbpf's attach_kprobe() returns 0 for those
     * sections and does not attach.
     */
    demo->entry = bpf_program__attach_kprobe(obj->progs.kprobe_entry, false, demo->func);
    if (!demo->entry)
        return -1;
    demo->exit = bpf_program__attach_kprobe(obj->progs.kret_exit, true, demo->func);
    if (!demo->exit) {
        bpf_link__destroy(demo->entry);
        demo->entry = NULL;
        return -1;
    }
    return 0;
}

static void funclat_demo_release(void *ev)
{
    struct funclat_demo *demo = ev;

    if (demo->entry)
        bpf_link__destroy(demo->entry);
    if (demo->exit)
        bpf_link__destroy(demo->exit);
    free(demo->func);
    free(demo);
}

static const struct bpf_event_ops funclat_demo_ops = {
    .args_help =
        "args: func[,min_ns]\n"
        "  func     kernel function to trace\n"
        "  min_ns   optional minimum latency in ns; default 0\n"
        "usage: bpf:funclat_demo(vfs_read) or bpf:funclat_demo(vfs_read, 10000)\n",
    .new = funclat_demo_new,
    .prepare = funclat_demo_prepare,
    .attach = funclat_demo_attach,
    .print = funclat_demo_print,
    .print_row = funclat_demo_print_row,
    .release = funclat_demo_release,
};
BPF_EVENT_OPS(funclat_demo, &funclat_demo_ops);
