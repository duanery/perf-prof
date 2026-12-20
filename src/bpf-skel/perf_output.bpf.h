#ifndef __BPF_PERF_OUTPUT_H
#define __BPF_PERF_OUTPUT_H

#include <bpf/bpf_helpers.h>

#include "bpf_flags.bpf.h"

/*
 * A source may override these before including bpf_event.bpf.h: an iterator
 * source (BPF_EVENT_ITER) outputs through a one-entry map with flags 0.
 */
#ifndef BPF_EVENT_OUTPUT_FLAGS
#define BPF_EVENT_OUTPUT_FLAGS BPF_F_CURRENT_CPU
#endif
#ifndef BPF_EVENT_PERF_EVENTS_MAX_ENTRIES
#define BPF_EVENT_PERF_EVENTS_MAX_ENTRIES 0  /* 0: libbpf fills in the possible cpus */
#endif

struct {
    __uint(type, BPF_MAP_TYPE_PERF_EVENT_ARRAY);
    __uint(key_size, sizeof(u32));
    __uint(value_size, sizeof(u32));
    __uint(max_entries, BPF_EVENT_PERF_EVENTS_MAX_ENTRIES);
} perf_events SEC(".maps");


#define perf_output(ctx, event, size) \
        bpf_perf_event_output(ctx, &perf_events, BPF_EVENT_OUTPUT_FLAGS, \
                          (event), (size))

#endif
