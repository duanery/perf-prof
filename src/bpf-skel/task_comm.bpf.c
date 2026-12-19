// SPDX-License-Identifier: GPL-2.0
/*
 * The initial scan of comm (src/comm.c): every task's tid and comm, as a
 * BPF iterator over tasks instead of reading /proc/<pid>/task/<tid>/comm.
 *
 * Not a BPF event source -- nothing is sampled or filtered in the kernel.
 * The userspace side opens, loads and attaches the program, reads the
 * records from the iterator fd, then destroys the object.
 */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>

#include "task_comm.h"

char LICENSE[] SEC("license") = "GPL";

SEC("iter/task")
int dump_task_comm(struct bpf_iter__task *ctx)
{
    struct seq_file *seq = ctx->meta->seq;
    struct task_struct *task = ctx->task;
    struct task_comm_rec rec;

    if (!task)
        return 0;

    rec.tid = BPF_CORE_READ(task, pid);
    BPF_CORE_READ_STR_INTO(&rec.comm, task, comm);
    bpf_seq_write(seq, &rec, sizeof(rec));
    return 0;
}
