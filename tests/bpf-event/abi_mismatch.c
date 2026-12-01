// SPDX-License-Identifier: GPL-2.0
/*
 * Linked into a test module by test_bpf_event.py: a source registered for a
 * BPF event ABI perf-prof does not have, which must be refused.
 */
#include <stddef.h>
#include <bpf_event.h>

static void __attribute__((constructor)) register_abi_mismatch(void)
{
    bpf_event_register("ext_abi_mismatch", NULL, BPF_EVENT_ABI + 1);
}
