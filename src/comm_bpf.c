// SPDX-License-Identifier: GPL-2.0
#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <monitor.h>
#include <errno.h>
#include <bpf/libbpf.h>
#include <bpf/bpf.h>
#include "bpf-skel/task_comm.h"
#include "bpf-skel/task_comm.skel.h"

/* Where the attached iter/task link is pinned, so later runs can read the
 * iterator without loading the program again. */
#define COMM_BPF_PIN_PATH "/sys/fs/bpf/perf-prof/task_comm"

static int comm_bpf_print(enum libbpf_print_level level, const char *format,
                          va_list args)
{
    return 0;
}

static int comm_bpf_read(int iter_fd, int (*cb)(int tid, const char *comm, void *arg),
                         void *arg)
{
    unsigned char buf[4096 + sizeof(struct task_comm_rec)];
    size_t ncarry = 0;
    ssize_t n;

    while (1) {
        size_t total, off;

        n = read(iter_fd, buf + ncarry, sizeof(buf) - ncarry);
        if (n < 0) {
            if (errno == EINTR)
                continue;
            return -1;
        }
        if (n == 0)
            return 0;

        total = ncarry + n;
        for (off = 0; off + sizeof(struct task_comm_rec) <= total;
             off += sizeof(struct task_comm_rec)) {
            struct task_comm_rec rec;
            char name[TASK_COMM_NAME_LEN + 1] = {0};

            memcpy(&rec, buf + off, sizeof(rec));
            memcpy(name, rec.comm, TASK_COMM_NAME_LEN);
            cb(rec.tid, name, arg);
        }
        ncarry = total - off;
        if (ncarry)
            memmove(buf, buf + off, ncarry);
    }
}

/*
 * Read through the pinned link, if there is one. An iter link pinned in
 * bpffs has bpf_iter_fops (bpf_mklink() in kernel/bpf/inode.c), so the pin
 * path can be opened and read like any seq file.
 */
static int comm_bpf_read_pinned(int (*cb)(int tid, const char *comm, void *arg),
                                void *arg)
{
    int fd, ret;

    fd = open(COMM_BPF_PIN_PATH, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;

    ret = comm_bpf_read(fd, cb, arg);
    close(fd);
    return ret;
}

/*
 * Kernel constraint: the iter/task iterator, since eaaacd23910f ("bpf: Add
 * task and task/file iterator targets"), in v5.8, attached by libbpf as a
 * BPF_PROG_TYPE_TRACING program (BPF_TRACE_ITER). The pinned iter link is a
 * seq file with bpf_iter_fops, since 367ec3e4834c ("bpf: Create file bpf
 * iterator"), in v5.8; without a pin (bpffs unavailable) the run falls back to
 * BPF_ITER_CREATE (ac51d99bf81c, in v5.8). The program also uses CO-RE
 * (kernel BTF). On an older kernel or
 * without BTF the load or attach fails and comm_bpf_scan() returns -1, and
 * comm falls back to reading /proc. Kernels below v5.8 may backport the
 * iterator with a bug that misses tasks; comm_enabled() still walks /proc
 * there and only fills tids this scan did not return.
 *
 * The attached link is pinned to COMM_BPF_PIN_PATH; later calls read the
 * pinned link directly and never load the program again.
 */
int comm_bpf_scan(int (*cb)(int tid, const char *comm, void *arg), void *arg)
{
    struct task_comm_bpf *obj;
    libbpf_print_fn_t old;
    int iter_fd, ret = -1;

    old = libbpf_set_print(comm_bpf_print);

    if (comm_bpf_read_pinned(cb, arg) == 0) {
        ret = 0;
        goto out_print;
    }

    obj = task_comm_bpf__open();
    if (!obj)
        goto out_print;
    if (task_comm_bpf__load(obj) < 0)
        goto out_destroy;
    if (task_comm_bpf__attach(obj) < 0)
        goto out_destroy;

    /* A stale pin is replaced: attach succeeded, so this program works. */
    if (bpf_link__pin(obj->links.dump_task_comm, COMM_BPF_PIN_PATH) < 0) {
        unlink(COMM_BPF_PIN_PATH);
        bpf_link__pin(obj->links.dump_task_comm, COMM_BPF_PIN_PATH);
    }

    if (comm_bpf_read_pinned(cb, arg) == 0) {
        ret = 0;
        goto out_destroy;
    }

    /* No usable pin (e.g. bpffs is not mounted): read through this link. */
    iter_fd = bpf_iter_create(bpf_link__fd(obj->links.dump_task_comm));
    if (iter_fd < 0)
        goto out_destroy;

    if (comm_bpf_read(iter_fd, cb, arg) == 0)
        ret = 0;
    close(iter_fd);

out_destroy:
    task_comm_bpf__destroy(obj);
out_print:
    libbpf_set_print(old);
    return ret;
}
