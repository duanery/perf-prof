#!/usr/bin/env python3

import re

import pytest

from PerfProf import PerfProf
from conftest import result_check

# bpf-trace prints BPF event sources, which are read from BTF.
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
    for std, line in PerfProf(['bpf-trace', '-h']).run(3, False):
        if std == PerfProf.STDERR:
            found.append(line)
    out = ''.join(found)
    assert 'bpf-trace' in out
    assert 'EXAMPLES' in out
    assert 'bpf:sched_rundelay' in out


def test_event_help():
    found = []
    for std, line in PerfProf(['bpf-trace', '-e', 'bpf:sched_rundelay', 'help']).run(3, False):
        if std == PerfProf.STDOUT:
            found.append(line)
    out = ''.join(found)
    assert 'desc: Scheduling delay' in out
    assert 'struct sched_rundelay_event' in out


def test_single_event(runtime, memleak_check):
    # One event prints its fields only, without the event name. Fields are
    # separated by single spaces, without leading or trailing spaces.
    lines = run_lines(['bpf-trace', '-e', 'bpf:sched_rundelay', '-C', '0', '-N', '10',
                       '-m', '64'], runtime, memleak_check)
    for line in lines:
        assert 'sched_rundelay' not in line
        assert 'tgid=' in line and 'rundelay=' in line
        assert line == line.strip()
        assert '  ' not in line


def test_multiple_events(runtime, memleak_check):
    # More than one event prints the event name (without the bpf: prefix).
    lines = run_lines(['bpf-trace', '-e', 'bpf:sched_rundelay,bpf:sched_rundelay', '-C', '0',
                       '-N', '10', '-m', '64'], runtime, memleak_check)
    for line in lines:
        fields = line.split(None, 1)
        if len(fields) == 2:
            assert fields[0] == 'sched_rundelay:'
        else:
            # With some print formats the name and the first field may touch.
            assert line.startswith('sched_rundelay:')
        assert 'bpf:sched_rundelay' not in line


def test_order(runtime, memleak_check):
    # --order samples PERF_SAMPLE_TIME to sort the events of all cpus.
    run_ok(['bpf-trace', '-e', 'bpf:sched_rundelay', '-C', '0-1', '--order', '-N', '10',
            '-m', '64'], runtime, memleak_check)


def test_filter(runtime, memleak_check):
    run_ok(['bpf-trace', '-e', 'bpf:sched_rundelay/rundelay>10000/', '-C', '0', '-N', '10',
            '-m', '64'], runtime, memleak_check)


def test_reject_non_bpf():
    expect_error(['bpf-trace', '-e', 'sched:sched_switch', '-N', '1'],
                 'bpf-trace only traces bpf: events')


def test_reject_stack():
    expect_error(['bpf-trace', '-e', 'bpf:sched_rundelay//stack/', '-N', '1'],
                 'the stack attribute is not supported')


def test_not_found():
    expect_error(['bpf-trace', '-e', 'bpf:nosuch', '-N', '1'], 'bpf:nosuch not found')


ITER_PAT = re.compile(r'^\s*tgid=(\d+) pid=(\d+) prio=(-?\d+) policy=(\d+) comm=(.*?)\s*$')


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_single_event(runtime, memleak_check):
    # The iterator source runs once and exits by itself; output has fields only.
    lines = run_lines(['bpf-trace', '-e', 'bpf:iter_demo', '-m', '64'], runtime, memleak_check)
    events = [m for m in (ITER_PAT.match(line) for line in lines) if m]
    assert events
    assert not any('iter_demo' in line for line in lines)


@pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")
def test_iter_two_events(runtime, memleak_check):
    # Two events add the event name, without the bpf: prefix.
    lines = run_lines(['bpf-trace', '-e', 'bpf:iter_demo,bpf:iter_demo', '-m', '64'],
                      runtime, memleak_check)
    hits = [line for line in lines if line.startswith('iter_demo:')]
    assert hits
    assert all('iter_demo:' in line and 'bpf:iter_demo' not in line for line in hits)
