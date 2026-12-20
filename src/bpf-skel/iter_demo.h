#ifndef __ITER_DEMO_H
#define __ITER_DEMO_H

/*
 * The bpf:iter_demo event, see iter_demo.bpf.c. Shared with userspace, where
 * the skeleton names it.
 */
struct iter_demo_event {
    uint32_t tgid;
    uint32_t pid;
    int32_t prio;
    uint32_t policy;
    char comm[16];
};

#endif
