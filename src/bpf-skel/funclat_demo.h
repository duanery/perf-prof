#ifndef __FUNCLAT_DEMO_H
#define __FUNCLAT_DEMO_H

/*
 * The bpf:funclat_demo event, see funclat_demo.bpf.c. Shared with userspace,
 * where the skeleton names it. The function name stays on the userspace
 * event: each bpf:funclat_demo(...) is its own perf event.
 */
struct funclat_demo_sample {
    unsigned long long lat;
    unsigned int pid;
};

#endif
