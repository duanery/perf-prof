#!/usr/bin/env python3

import subprocess

from PerfProf import PerfProf
from conftest import result_check

def test_syscalls(runtime, memleak_check):
    #perf-prof syscalls -e raw_syscalls:sys_enter -e raw_syscalls:sys_exit -i 1000 -m 128 -C 1
    prof = PerfProf(["syscalls", '-e', 'raw_syscalls:sys_enter', '-e', 'raw_syscalls:sys_exit', '-i', '1000', '-m', '128', '-C', '1'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)

def test_syscalls_perins(runtime, memleak_check):
    #perf-prof syscalls -e raw_syscalls:sys_enter -e raw_syscalls:sys_exit -i 1000 -m 128 -C 1 --perins
    prof = PerfProf(["syscalls", '-e', 'raw_syscalls:sys_enter', '-e', 'raw_syscalls:sys_exit', '-i', '1000', '-m', '128', '-C', '1', '--perins'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)

def test_syscalls_reinit(runtime, memleak_check):
    # A thread exiting between the -p thread scan and perf_evlist__open() makes
    # prof_dev_open_internal() reinit. The second init/deinit must not unload
    # the traceevent plugins twice.
    churn = subprocess.Popen(['./thread-churn', '1'], stdout=subprocess.PIPE, universal_newlines=True)
    try:
        line = churn.stdout.readline()
        assert line.startswith('WORKLOAD '), line
        pid = int(line.split()[1])

        prof = PerfProf(["syscalls", '-e', 'raw_syscalls:sys_enter',
                         '-e', 'raw_syscalls:sys_exit', '-i', '1000', '-p', str(pid)])
        reinit = 0
        for std, line in prof.run(runtime, memleak_check):
            if std == PerfProf.STDERR and 'reinit.' in line:
                reinit += 1
                continue
            result_check(std, line, runtime, memleak_check)
        assert reinit > 0
        assert prof.perfprof.returncode >= 0
    finally:
        churn.kill()
        churn.wait()
