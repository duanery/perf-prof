// SPDX-License-Identifier: GPL-2.0
/*
 * Userspace of the standalone tool wakeup: load the program, wait for
 * sched_switch, print the count. Does not include bpf_event.h.
 */
#include <stdio.h>
#include <unistd.h>
#include <bpf/libbpf.h>
#include "wakeup.skel.h"

int main(void)
{
	struct wakeup_bpf *skel;
	int err;

	skel = wakeup_bpf__open_and_load();
	if (!skel) {
		fprintf(stderr, "wakeup: open_and_load failed\n");
		return 1;
	}

	err = wakeup_bpf__attach(skel);
	if (err) {
		fprintf(stderr, "wakeup: attach failed: %d\n", err);
		wakeup_bpf__destroy(skel);
		return 1;
	}

	sleep(1);
	printf("count %llu\n", (unsigned long long)skel->bss->count);
	wakeup_bpf__destroy(skel);
	return 0;
}
