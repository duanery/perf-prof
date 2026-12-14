#ifndef __BPF_FLAGS_BPF_H
#define __BPF_FLAGS_BPF_H

#ifdef __BPF__
/*
 * Kernel constraint: vmlinux.h is dumped from the kernel BTF, which may not
 * include the anonymous enums of uapi/linux/bpf.h. Define the missing ones;
 * they are fixed uapi values, and the macro overrides the enum when present.
 *
 * Included by every BPF program of perf-prof, event source or not, so that
 * neither perf_output() (BPF_F_CURRENT_CPU) nor the map updates of a source
 * (BPF_ANY, ...) depend on the flag being in the vmlinux.h at hand.
 */
#ifndef BPF_ANY
#define BPF_ANY             0
#endif
#ifndef BPF_NOEXIST
#define BPF_NOEXIST         1
#endif
#ifndef BPF_EXIST
#define BPF_EXIST           2
#endif
#ifndef BPF_F_CURRENT_CPU
#define BPF_F_CURRENT_CPU   0xffffffffULL
#endif
#endif

#endif
