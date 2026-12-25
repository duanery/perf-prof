#!/usr/bin/env python3

import os
import re

import pytest

from PerfProf import PerfProf
from conftest import result_check

# bpf-print prints BPF event sources, which are read from BTF.
pytestmark = pytest.mark.skipif(not PerfProf.btf_exists(), reason="no /sys/kernel/btf/vmlinux")


def kernel_release():
    import platform

    major, minor = platform.release().split('.')[:2]
    return int(major), int(minor)


def run_ok(args, runtime, memleak_check):
    prof = PerfProf(args)
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)


def run_lines(args, runtime, memleak_check):
    prof = PerfProf(args)
    lines = []
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            lines.append(line.rstrip('\n'))
    return lines


def expect_error(args, expected, stderr=True):
    prof = PerfProf(args)
    want = PerfProf.STDERR if stderr else PerfProf.STDOUT
    found = False
    for std, line in prof.run(3, False):
        if std == want and expected in line:
            found = True
    assert found, f"expected {expected!r} from {args!r}"


def test_help():
    found = []
    for std, line in PerfProf(['bpf-print', '-h']).run(3, False):
        if std == PerfProf.STDERR:
            found.append(line)
    out = ''.join(found)
    assert 'bpf-print' in out
    assert 'EXAMPLES' in out
    assert 'bpf:sched_rundelay' in out


def test_event_help():
    found = []
    for std, line in PerfProf(['bpf-print', '-e', 'bpf:sched_rundelay', 'help']).run(3, False):
        if std == PerfProf.STDOUT:
            found.append(line)
    out = ''.join(found)
    assert 'desc: Scheduling delay' in out
    assert 'struct sched_rundelay_event' in out


RUNDELAY_HEADER_PAT = re.compile(
    r'^tgid\s+pid\s+prio\s+policy\s+rundelay\s+target_cpu\s+comm\s*$')
RUNDELAY_ROW_PAT = re.compile(
    r'^(\d+)\s+(\d+)\s+(-?\d+)\s+(\d+)\s+(\d+)\s+(-?\d+)\s+(\S.*?)\s*$')


def test_single_event(runtime, memleak_check):
    # One event uses print_row(): a header once, then aligned columns,
    # without the event name.
    lines = run_lines(['bpf-print', '-e', 'bpf:sched_rundelay', '-C', '0', '-N', '10',
                       '-m', '64'], runtime, memleak_check)
    assert sum(1 for line in lines if RUNDELAY_HEADER_PAT.match(line)) == 1
    events = [m for m in (RUNDELAY_ROW_PAT.match(line) for line in lines) if m]
    assert events
    assert not any('sched_rundelay' in line for line in lines)


def test_multiple_events(runtime, memleak_check):
    # More than one event prints the event name (without the bpf: prefix).
    lines = run_lines(['bpf-print', '-e', 'bpf:sched_rundelay,bpf:sched_rundelay', '-C', '0',
                       '-N', '10', '-m', '64'], runtime, memleak_check)
    for line in lines:
        fields = line.split(None, 1)
        if len(fields) == 2:
            assert fields[0] == 'sched_rundelay:'
        else:
            # With some print formats the name and the first field may touch.
            assert line.startswith('sched_rundelay:')
        assert 'bpf:sched_rundelay' not in line
        if len(fields) == 2:
            assert 'tgid=' in fields[1] and 'rundelay=' in fields[1]
            assert 'target_cpu=' in fields[1]
            assert 'reason=WAKEUP' in fields[1] or 'reason=WAKEUP_NEW' in fields[1] or 'reason=PREEMPT' in fields[1]
            assert 'RUNDELAY_' not in fields[1]
            assert 'runnable_cpu=' not in fields[1]


def test_order(runtime, memleak_check):
    # --order samples PERF_SAMPLE_TIME to sort the events of all cpus.
    run_ok(['bpf-print', '-e', 'bpf:sched_rundelay', '-C', '0-1', '--order', '-N', '10',
            '-m', '64'], runtime, memleak_check)


def test_filter(runtime, memleak_check):
    run_ok(['bpf-print', '-e', 'bpf:sched_rundelay/rundelay>10000/', '-C', '0', '-N', '10',
            '-m', '64'], runtime, memleak_check)


def test_reject_non_bpf():
    expect_error(['bpf-print', '-e', 'sched:sched_switch', '-N', '1'],
                 'bpf-print only traces bpf: events')


def test_reject_stack():
    expect_error(['bpf-print', '-e', 'bpf:sched_rundelay//stack/', '-N', '1'],
                 'the stack attribute is not supported')


def test_not_found():
    expect_error(['bpf-print', '-e', 'bpf:nosuch', '-N', '1'], 'bpf:nosuch not found')


ITER_PAT = re.compile(r'^\s*tgid=(\d+) pid=(\d+) prio=(-?\d+) policy=(\d+) comm=(.*?)\s*$')
ITER_HEADER_PAT = re.compile(r'^tgid\s+pid\s+prio\s+policy\s+comm\s*$')
ITER_ROW_PAT = re.compile(r'^(\d+)\s+(\d+)\s+(-?\d+)\s+(\d+)\s+(\S.*?)\s*$')


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_single_event(runtime, memleak_check):
    # The iterator source runs once and exits by itself; its print_row()
    # prints a header once and aligns the fields in columns.
    lines = run_lines(['bpf-print', '-e', 'bpf:iter_demo', '-m', '64'], runtime, memleak_check)
    assert sum(1 for line in lines if ITER_HEADER_PAT.match(line)) == 1
    events = [m for m in (ITER_ROW_PAT.match(line) for line in lines) if m]
    assert events
    assert not any('iter_demo' in line for line in lines)


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_two_events(runtime, memleak_check):
    # Two events keep the inline format with the event name, without the bpf: prefix.
    lines = run_lines(['bpf-print', '-e', 'bpf:iter_demo,bpf:iter_demo', '-m', '64'],
                      runtime, memleak_check)
    hits = [line for line in lines if line.startswith('iter_demo:')]
    assert hits
    assert all('iter_demo:' in line and 'bpf:iter_demo' not in line for line in hits)
    events = [m for m in (ITER_PAT.match(line.split('iter_demo: ', 1)[1]) for line in hits) if m]
    assert events
    assert not any(ITER_HEADER_PAT.match(line) for line in lines)


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_interval_default_period(runtime, memleak_check):
    # With -i and no period= attribute, an iterator source scans every interval.
    lines = run_lines(['bpf-print', '-e', f'bpf:iter_demo/pid=={os.getpid()}/',
                       '-i', '100', '-N', '2', '-m', '64'], runtime, memleak_check)
    hits = [m for m in (ITER_ROW_PAT.match(line) for line in lines) if m]
    assert len(hits) >= 2


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_period_attr_overrides_interval(runtime, memleak_check):
    # An explicit period=0 stays one-shot even when -i is given.
    lines = run_lines(['bpf-print', '-e',
                       f'bpf:iter_demo/pid=={os.getpid()}//period=0/',
                       '-i', '100', '-N', '2', '-m', '64'], runtime, memleak_check)
    hits = [m for m in (ITER_ROW_PAT.match(line) for line in lines) if m]
    assert len(hits) == 1
