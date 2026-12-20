#ifndef __BPF_EVENT_BPF_H
#define __BPF_EVENT_BPF_H

/*
 * Conventions of a BPF event source, shared by the BPF program and by
 * userspace (bpf_event.tmpl.c). See src/bpf_event.c for the whole contract.
 *
 * BPF_EVENT_DESC("...") gives the source its one-line description, shown by
 * `-e bpf:xxx help'; every source must have one. It is an ordinary .rodata
 * variable the program never reads, so it is a member of the skeleton's
 * rodata, and bpf_event.tmpl.c takes it from the opened, not loaded, object.
 * A section of its own would not be in the skeleton, and libbpf logs every
 * data section it does not recognise.
 */
#define BPF_EVENT_DESC_VAR  bpf_event_desc

#ifdef __BPF__
#define BPF_EVENT_DESC(desc) \
    const volatile char BPF_EVENT_DESC_VAR[] = desc
#endif

/*
 * Every BPF program of perf-prof produces events, and every event goes the
 * same way: verdict of the user's expression, then out to userspace. Both are
 * pulled in here, so a program includes bpf_event.bpf.h and nothing else, and
 * with them the uapi flags a vmlinux.h may lack (bpf_flags.bpf.h), which
 * perf_output() and a source's own map updates both need.
 *
 * Only on the BPF side: userspace includes this header too, and the helpers
 * these two define are a BPF-only concept.
 */
#ifdef __BPF__
#ifdef BPF_EVENT_ITER
#define BPF_EVENT_OUTPUT_FLAGS          0
#define BPF_EVENT_PERF_EVENTS_MAX_ENTRIES 1
#endif
#include "perf_output.bpf.h"
#include "expr_filter.bpf.h"

/*
 * Output one event, if the kernel-side expression filter lets it through:
 *
 *     bpf_event_output(ctx, e);
 *
 * A macro, not a function, because expr_filter() is declared by
 * DEFINE_EXPR_FILTER() against the event type of this program, which is not
 * known here; a function would have to take a void *, and the generated code
 * would have no struct layout to resolve field names against. Read it as an
 * inline function of the event, so pass a plain pointer, as the call sites do.
 *
 * The pointer is held in a local and passed through barrier_var() before the
 * call: with a constant event address (a single global event), the compiler
 * specializes the static expr_filter() for that address, emitting the
 * address's ld_imm64 relocation in the placeholder. The placeholder is then
 * replaced with the filter's instructions, and libbpf applies that stale
 * relocation to the first of them, corrupting it.
 *
 * An iterator source also writes one token byte to its seq file after each
 * successful output, so read() of the iter fd returns once that many events
 * were produced; the token is only written when the output succeeded.
 */
#ifdef BPF_EVENT_ITER
#define bpf_event_output(ctx, event)                                    \
    do {                                                                \
        typeof(event) __ev = (event);                                   \
        barrier_var(__ev);                                              \
        if (expr_filter(__ev)) {                                        \
            __u8 __tok = 0;                                             \
            if (perf_output((ctx), (__ev), sizeof(*(__ev))) == 0)       \
                bpf_seq_write((ctx)->meta->seq, &__tok, 1);             \
        }                                                               \
    } while (0)
#else
#define bpf_event_output(ctx, event)                                    \
    do {                                                                \
        typeof(event) __ev = (event);                                   \
        barrier_var(__ev);                                              \
        if (expr_filter(__ev))                                          \
            perf_output((ctx), (__ev), sizeof(*(__ev)));                \
    } while (0)
#endif
#endif

#endif
