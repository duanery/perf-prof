#ifndef __TASK_COMM_H
#define __TASK_COMM_H

/*
 * One task (thread) as reported by the iter/task program: tid (the kernel
 * pid of the thread) and its comm, NUL padded but not necessarily NUL
 * terminated when the name fills all 16 bytes.
 */
#define TASK_COMM_NAME_LEN 16

struct task_comm_rec {
    int tid;
    char comm[TASK_COMM_NAME_LEN];
};

#endif
