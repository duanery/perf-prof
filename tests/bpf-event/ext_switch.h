#ifndef __EXT_SWITCH_H
#define __EXT_SWITCH_H

/*
 * The event bpf:ext_switch of the test module ext_switch.bpf.c, built
 * outside the tree by test_bpf_event.py with make bpf-event M=dir.
 */
struct ext_switch_event {
    uint32_t prev_pid, next_pid;
    int32_t next_prio;
    uint32_t preempt;
    char next_comm[16];
};

#endif
