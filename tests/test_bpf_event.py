#!/usr/bin/env python3

import grp
import os
import platform
import pwd
import re
import shutil
import subprocess
import tempfile
import time
import pytest

from PerfProf import PerfProf, DeadLoop
from conftest import result_check

# BPF event sources: bpf:xxx built from src/bpf-skel/xxx.bpf.c, used by -e like
# a tracepoint. The struct comes from BTF, so all of them need it.
pytestmark = pytest.mark.skipif(not PerfProf.btf_exists(), reason="no /sys/kernel/btf/vmlinux")

def kernel_release():
    major, minor = platform.release().split('.')[:2]
    return int(major), int(minor)

def write_script(content, suffix='.py'):
    """Write a Python script to a temporary file and return the path."""
    fd, path = tempfile.mkstemp(suffix=suffix, prefix='perf_prof_test_')
    with os.fdopen(fd, 'w') as f:
        f.write(content)
    return path

def run_ok(args, runtime, memleak_check):
    prof = PerfProf(args)
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)

def expect_error(args, expected, stderr=True):
    prof = PerfProf(args)
    want = PerfProf.STDERR if stderr else PerfProf.STDOUT
    found = False
    for std, line in prof.run(3, False):
        if std == want and expected in line:
            found = True
    assert found, f"expected {expected!r} from {args!r}"


#
# The registry: list, help, completion and wildcards see the sources.
#
def test_list():
    found = set()
    for std, line in PerfProf(['list']).run(3, False):
        if std == PerfProf.STDOUT:
            found.add(line.strip())
    assert 'bpf:sched_rundelay' in found
    assert 'bpf:iter_demo' in found
    assert 'bpf:funclat_demo' in found
    # bpf:kvm_exit is not built in, but it may come from an external module,
    # so its presence is not asserted either way.

def test_help():
    # help prints the description and the struct read from BTF.
    found = []
    for std, line in PerfProf(['trace', '-e', 'bpf:sched_rundelay', 'help']).run(3, False):
        if std == PerfProf.STDOUT:
            found.append(line)
    out = ''.join(found)
    assert 'desc: Scheduling delay' in out
    assert 'struct sched_rundelay_event' in out
    assert 'field:uint64_t rundelay;' in out

def test_wildcard(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched*', '-C', '0', '-m', '64'], runtime, memleak_check)

def test_not_found():
    expect_error(['trace', '-e', 'bpf:nosuch', '-N', '1'], 'bpf:nosuch not found')


#
# bpf:sched_rundelay
#
def test_sched_rundelay(runtime, memleak_check):
    #perf-prof trace -e bpf:sched_rundelay -C 0
    run_ok(['trace', '-e', 'bpf:sched_rundelay', '-C', '0', '-m', '64'], runtime, memleak_check)

def test_sched_rundelay_all_cpus(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched_rundelay', '-m', '64'], runtime, memleak_check)

def test_sched_rundelay_stack(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched_rundelay//stack/', '-C', '0', '-m', '64'], runtime, memleak_check)

def test_sched_rundelay_pid(runtime, memleak_check):
    # Process scope: the tgid goes to the BPF program through ops->prepare.
    loop = DeadLoop(lambda: time.sleep(0.001))
    try:
        run_ok(['trace', '-e', 'bpf:sched_rundelay', '-p', str(loop.tid), '-m', '64'], runtime, memleak_check)
    finally:
        loop.stop()

def test_sched_rundelay_tid(runtime, memleak_check):
    loop = DeadLoop(lambda: time.sleep(0.001))
    try:
        run_ok(['trace', '-e', 'bpf:sched_rundelay', '-t', str(loop.tid), '-m', '64'], runtime, memleak_check)
    finally:
        loop.stop()

def test_sched_rundelay_order(runtime, memleak_check):
    # Mixed with a tracepoint, ordered on one timeline.
    run_ok(['trace', '-e', 'bpf:sched_rundelay,sched:sched_switch', '-C', '0', '-m', '64', '--order'],
           runtime, memleak_check)

def test_sched_rundelay_order_pid(runtime, memleak_check):
    loop = DeadLoop(lambda: time.sleep(0.001))
    try:
        run_ok(['trace', '-e', 'bpf:sched_rundelay,sched:sched_switch', '-p', str(loop.tid),
                '-m', '64', '--order'], runtime, memleak_check)
    finally:
        loop.stop()

def test_sched_rundelay_top(runtime, memleak_check):
    run_ok(['top', '-e', 'bpf:sched_rundelay//key=pid/comm=comm/top-by=rundelay/', '-i', '1000', '-m', '64'],
           runtime, memleak_check)

def test_sched_rundelay_agg(runtime, memleak_check):
    run_ok(['agg', '-e', 'bpf:sched_rundelay//num=rundelay/groupby=comm/orderby=p99/', '-i', '1000', '-m', '64'],
           runtime, memleak_check)

def test_sched_rundelay_multi_trace(runtime, memleak_check):
    run_ok(['multi-trace', '-e', 'sched:sched_wakeup', '-e', 'bpf:sched_rundelay//key=pid/', '-k', 'pid', '--order',
            '-i', '1000', '-m', '64'], runtime, memleak_check)


#
# BPF iterator sources: bpf:iter_demo reads every task once through iter/task.
# They need iter/task (Linux 5.8+) and kernel BTF (pytestmark above).
#
iter_skip = pytest.mark.skipif(kernel_release() < (5, 8), reason="iter/task needs Linux 5.8+")

ITER_PAT = re.compile(r' bpf:iter_demo: tgid=(\d+) pid=(\d+) prio=(-?\d+) policy=(\d+) comm=(.*)$')

def run_iter(args, runtime, memleak_check):
    """Run a one-shot command, result_check its output, and check it exited by itself."""
    prof = PerfProf(args)
    lines = []
    start = time.monotonic()
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            lines.append(line.rstrip('\n'))
    elapsed = time.monotonic() - start
    if memleak_check != "valgrind" and runtime >= 3:
        assert elapsed < runtime, f"{args!r} did not exit by itself ({elapsed:.1f}s)"
    assert prof.perfprof.returncode == 0, f"{args!r} exited with {prof.perfprof.returncode}"
    return lines

@iter_skip
def test_iter_help():
    found = []
    for std, line in PerfProf(['trace', '-e', 'bpf:iter_demo', 'help']).run(3, False):
        if std == PerfProf.STDOUT:
            found.append(line)
    out = ''.join(found)
    assert 'desc: Demo BPF iterator over all tasks (iter/task).' in out
    assert 'struct iter_demo_event' in out
    assert 'field:uint32_t tgid;' in out
    assert 'field:char comm[16];' in out

@iter_skip
def test_iter_trace(runtime, memleak_check):
    # One scan of all tasks, then it exits by itself.
    lines = run_iter(['trace', '-e', 'bpf:iter_demo', '-m', '64'], runtime, memleak_check)
    events = {}
    for line in lines:
        m = ITER_PAT.search(line)
        if m:
            tgid, pid, prio, policy, comm = m.groups()
            events[int(pid)] = (int(tgid), int(prio), int(policy), comm)
    assert events
    # This test process is alive during the scan; its main thread has tgid == pid.
    me = events.get(os.getpid())
    assert me is not None, f"pid {os.getpid()} not in the iterated tasks"
    assert me[0] == os.getpid()
    assert me[3]

@iter_skip
def test_iter_filter(runtime, memleak_check):
    lines = run_iter(['trace', '-e', 'bpf:iter_demo/pid<10/', '-m', '64'], runtime, memleak_check)
    matches = [m for m in (ITER_PAT.search(line) for line in lines) if m]
    assert matches
    assert all(int(m.group(2)) < 10 for m in matches)

@iter_skip
def test_iter_filter_all(runtime, memleak_check):
    # Nothing matches: the read returns 0 at EOF and the command still exits.
    lines = run_iter(['trace', '-e', 'bpf:iter_demo/pid==4294967290/', '-m', '64'], runtime, memleak_check)
    assert not [m for m in (ITER_PAT.search(line) for line in lines) if m]

@iter_skip
def test_iter_order(runtime, memleak_check):
    lines = run_iter(['trace', '-e', 'bpf:iter_demo', '--order', '-m', '64'], runtime, memleak_check)
    assert any(ITER_PAT.search(line) for line in lines)

@iter_skip
def test_iter_with_tracepoint(runtime, memleak_check):
    # The iter source reaches EOF and only its evsel is removed; the device
    # stays open for sched_switch until -N ends the command.
    loop = DeadLoop(lambda: time.sleep(0.001))
    try:
        lines = run_iter(['trace', '-e', 'bpf:iter_demo,sched:sched_switch', '--order',
                          '-N', '1000', '-m', '64'], runtime, memleak_check)
    finally:
        loop.stop()
    iter_idx = [i for i, line in enumerate(lines) if ' bpf:iter_demo: ' in line]
    sched_idx = [i for i, line in enumerate(lines) if ' sched:sched_switch: ' in line]
    assert iter_idx and sched_idx
    # Ordered by time: sched_switch events still arrive after iter EOF.
    assert max(iter_idx) < max(sched_idx)

@iter_skip
def test_iter_two_sources(runtime, memleak_check):
    # Two instances scan independently and both are removed before the device exits.
    lines = run_iter(['trace', '-e', 'bpf:iter_demo,bpf:iter_demo', '-m', '64'], runtime, memleak_check)
    seen = {}
    for line in lines:
        m = ITER_PAT.search(line)
        if m:
            pid = int(m.group(2))
            seen[pid] = seen.get(pid, 0) + 1
    assert seen.get(os.getpid()) == 2

@iter_skip
def test_iter_period_zero(runtime, memleak_check):
    # period=0 is a one-shot source, like the default.
    lines = run_iter(['trace', '-e', 'bpf:iter_demo//period=0/', '-m', '64'], runtime, memleak_check)
    assert any(ITER_PAT.search(line) for line in lines)

@iter_skip
@pytest.mark.parametrize('period', ['1', '100ms', '1s'])
def test_iter_period(period, runtime, memleak_check):
    # A periodic source scans again after each period. Filter to this process
    # so each round emits one event, then -N ends it after a few rounds.
    lines = run_iter(['trace', '-e', f'bpf:iter_demo/pid=={os.getpid()}//period={period}/',
                      '-N', '2', '-m', '64'], runtime, memleak_check)
    hits = [line for line in lines if ITER_PAT.search(line)]
    assert len(hits) >= 2

def test_iter_period_syntax():
    expect_error(['trace', '-e', 'bpf:iter_demo//period=/', '-m', '64'],
                 'Syntax error: period= needs a time value')
    expect_error(['trace', '-e', 'bpf:iter_demo//period=10x/', '-m', '64'],
                 'Syntax error: invalid period value: 10x')

def test_iter_period_only_iter():
    expect_error(['trace', '-e', 'sched:sched_switch//period=10ms/', '-N', '1'],
                 'period= is only supported by BPF iterator events')

def test_iter_old_kernel():
    # Without iter/task the load fails with a hint, not just the verifier log.
    if kernel_release() >= (5, 8) and PerfProf.btf_exists():
        pytest.skip("iter/task is available on this kernel")
    expect_error(['trace', '-e', 'bpf:iter_demo', '-m', '64'],
                 'may need a newer kernel or kernel BTF')


#
# /EXPR/: compiled to BPF and run in the kernel, or in userspace when the BPF
# backend cannot express it.
#
def test_filter(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched_rundelay/rundelay>10000/', '-m', '64'], runtime, memleak_check)

def test_filter_fields(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched_rundelay/reason==0&&target_cpu!=_cpu||prio<100/', '-m', '64'],
           runtime, memleak_check)

def test_filter_comm(runtime, memleak_check):
    run_ok(['trace', '-e', 'bpf:sched_rundelay/comm[0]==\'p\'/', '-m', '64'], runtime, memleak_check)

def run_kernel_filter(expr, runtime, memleak_check):
    """Run a bpf:sched_rundelay filter and assert it stayed in the kernel."""
    prof = PerfProf(['trace', '-e', f'bpf:sched_rundelay/{expr}/', '-m', '64'])
    comms = []
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            assert 'in userspace' not in line, f"unexpected userspace fallback: {line}"
            m = re.search(r' comm=(\S+)$', line)
            if m:
                comms.append(m.group(1))
    return comms

def test_filter_comm_eq(runtime, memleak_check):
    # Aligned 8+2 byte comparison (len 9, + NUL = 10 bytes at offset 32).
    comms = run_kernel_filter('comm == "perf-prof"', runtime, memleak_check)
    assert all(c == 'perf-prof' for c in comms)

def test_filter_comm_ne(runtime, memleak_check):
    comms = run_kernel_filter('comm != "perf-prof"', runtime, memleak_check)
    assert all(c != 'perf-prof' for c in comms)

def test_filter_comm_eq_reversed(runtime, memleak_check):
    comms = run_kernel_filter('"perf-prof" == comm', runtime, memleak_check)
    assert all(c == 'perf-prof' for c in comms)

def test_filter_comm_eq_unaligned(runtime, memleak_check):
    # Unaligned offset (32 + 1 = 33) steps through 1/2/4/2 aligned loads.
    comms = run_kernel_filter('comm + 1 == "erf-prof"', runtime, memleak_check)
    assert all(c == 'perf-prof' for c in comms)

def test_filter_comm_eq_edge_lengths(runtime, memleak_check):
    # Empty (1B), 4-byte (u32), 8-byte (u64), and max 15-char (u64+u64) literals.
    run_kernel_filter('comm == "" || comm == "abc" || comm == "systemd" || comm == "123456789012345"',
                      runtime, memleak_check)

def test_filter_comm_eq_ternary(runtime, memleak_check):
    # Merged pointer has unknown alignment and falls back to byte loads in BPF.
    comms = run_kernel_filter('(pid > 0 ? comm : comm) == "perf-prof"', runtime, memleak_check)
    assert all(c == 'perf-prof' for c in comms)

def test_filter_comm_too_long_userspace():
    # Literal length == field size (16) cannot match a NUL-terminated comm[16]
    # without reading past the field, so the BPF backend refuses it and falls
    # back to userspace.
    expect_error(['trace', '-e', 'bpf:sched_rundelay/comm=="1234567890123456"/', '-N', '1'],
                 'in userspace', stderr=False)

def test_filter_comm_two_fields_userspace():
    # Comparing two runtime strings falls back to userspace, like ftrace filter.
    expect_error(['trace', '-e', 'bpf:sched_rundelay/comm==comm/', '-N', '1'],
                 'in userspace', stderr=False)
    expect_error(['trace', '-e', 'bpf:sched_rundelay/comm!=comm/', '-N', '1'],
                 'in userspace', stderr=False)

def test_filter_comm_match_star(runtime, memleak_check):
    # Trailing '*' prefix match: single aligned u32 load for "perf*".
    comms = run_kernel_filter('comm ~ "perf*"', runtime, memleak_check)
    assert all(c.startswith('perf') for c in comms)

def test_filter_comm_match_qmark(runtime, memleak_check):
    # '?' matches one non-NUL byte and checks trailing NUL.
    comms = run_kernel_filter('comm ~ "perf-pro?"', runtime, memleak_check)
    assert all(len(c) == 9 and c.startswith('perf-pro') for c in comms)
    comms = run_kernel_filter('comm ~ "p?rf-prof"', runtime, memleak_check)
    assert all(len(c) == 9 and c[0] == 'p' and c[2:] == 'rf-prof' for c in comms)

def test_filter_comm_match_qmark_star(runtime, memleak_check):
    # Combined '?' and trailing '*', plus wildcard-only and empty patterns.
    comms = run_kernel_filter('comm ~ "perf-pro?*"', runtime, memleak_check)
    assert all(len(c) >= 9 and c.startswith('perf-pro') for c in comms)
    run_kernel_filter('comm ~ "*"', runtime, memleak_check)
    run_kernel_filter('comm ~ "" || comm ~ "1234567890123456*" || comm ~ "12345678901234?"',
                      runtime, memleak_check)

def test_filter_comm_match_negated(runtime, memleak_check):
    comms = run_kernel_filter('!(comm ~ "perf*")', runtime, memleak_check)
    assert all(not c.startswith('perf') for c in comms)

def test_filter_comm_match_userspace():
    # Non-trailing '*', character classes '[...]', non-literal patterns and
    # patterns exceeding the field size fall back to userspace.
    for expr in ['comm~"*prof"', 'comm~"p*f"', 'comm~"perf*?"',
                 'comm~"perf[0-9]"', 'comm~comm', '"perf"~comm',
                 'comm~"12345678901234567*"', 'comm~"123456789012345?"']:
        expect_error(['trace', '-e', f'bpf:sched_rundelay/{expr}/', '-N', '1'],
                     'in userspace', stderr=False)

def test_filter_userspace():
    # Signed division needs a 6.6+ kernel; below that the event is restarted
    # without the BPF filter and the same expression runs in userspace.
    if kernel_release() >= (6, 6):
        pytest.skip("signed division compiles to BPF on 6.6+")
    expect_error(['trace', '-e', 'bpf:sched_rundelay/(prio/2)>0/', '-N', '1'],
                 "filters '(prio/2)>0' in userspace", stderr=False)

def test_filter_undefined():
    expect_error(['trace', '-e', 'bpf:sched_rundelay/nosuch>1/', '-N', '1'], 'undefined variable', stderr=False)

def test_filter_sample_glo():
    # _cpu and _pid only exist in userspace; the kernel filter must not see them.
    expect_error(['trace', '-e', 'bpf:sched_rundelay/_cpu==0/', '-N', '1'], 'undefined variable', stderr=False)


#
# What BPF events do not support is rejected at startup.
#
def test_reject_push():
    expect_error(['trace', '-e', 'bpf:sched_rundelay//push=1/', '-N', '1'], 'push= is not supported')

def test_reject_cgroups():
    expect_error(['trace', '-e', 'bpf:sched_rundelay', '--cgroups', '.', '-N', '1'], '--cgroups is not supported')

def test_reject_counting():
    expect_error(['stat', '-e', 'bpf:sched_rundelay', '-N', '1'], 'can only be sampled')

def test_reject_processes():
    # A source takes one process at most.
    expect_error(['trace', '-e', 'bpf:sched_rundelay', '-p', '1,2', '-N', '1'], 'cannot trace these processes')


#
# python / sql read the fields of a BPF event: char[] as str, other arrays
# bytes, the rest int. No common_* columns: the raw is the struct alone.
#
def test_python(runtime, memleak_check):
    if 'python' not in PerfProf.profilers():
        pytest.skip("perf-prof is built without python")
    script = write_script('''
n = 0
def bpf__sched_rundelay(event):
    global n
    n += 1
    assert 'common_pid' not in event, event.keys()
    assert event.rundelay >= 0, event.to_dict()
    assert isinstance(event.comm, str), type(event.comm)
    assert event._period == 0
def __exit__():
    print("events", n)
''')
    prof = PerfProf(['python', '-e', 'bpf:sched_rundelay', '-C', '0', '-m', '64', script])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
    os.unlink(script)

def test_sql(runtime, memleak_check):
    #perf-prof sql -e bpf:sched_rundelay -i 1000 --query ...
    prof = PerfProf(['sql', '-e', 'bpf:sched_rundelay', '-i', '1000', '-m', '64',
                     '--query', 'SELECT comm, COUNT(*) AS n FROM sched_rundelay '
                                'WHERE rundelay > 0 AND prio >= 100 GROUP BY comm ORDER BY n DESC LIMIT 3'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)


#
# Modules: a source built outside the tree by 'make M=dir' into
# dir/xxx.event.so, loaded from $PERF_PROF_BPF_EVENT_PATH.
#
SRCTREE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MODULE_SRC = os.path.join(SRCTREE, 'tests', 'bpf-event')

def skip_if_installed():
    # A bpf:ext_switch already in the default module directory is loaded
    # without the environment, and keeps the name.
    out, err = output(['list', 'bpf'])
    if 'bpf:ext_switch' in out.split():
        pytest.skip("bpf:ext_switch is loaded from the default module directory, remove it")

@pytest.fixture(scope='module')
def modules():
    """
    good/ext_switch.event.so: bpf:ext_switch with its own print.
    bad/sched_rundelay.event.so: takes the name of a built-in source, and
    registers another source for an ABI perf-prof does not have.
    """
    skip_if_installed()
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_event_')
    good, bad = os.path.join(top, 'good'), os.path.join(top, 'bad')
    os.mkdir(good, 0o755)
    os.mkdir(bad, 0o755)
    for f in ('ext_switch.bpf.c', 'ext_switch.h', 'ext_switch.c'):
        shutil.copy(os.path.join(MODULE_SRC, f), good)
    shutil.copy(os.path.join(MODULE_SRC, 'ext_switch.bpf.c'), os.path.join(bad, 'sched_rundelay.bpf.c'))
    shutil.copy(os.path.join(MODULE_SRC, 'ext_switch.h'), bad)
    shutil.copy(os.path.join(MODULE_SRC, 'abi_mismatch.c'), os.path.join(bad, 'sched_rundelay.c'))
    for d in (good, bad):
        r = subprocess.run(['make', '-C', SRCTREE, 'M=' + d],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
    yield good, bad
    shutil.rmtree(top)

def output(args):
    out, err = [], []
    for std, line in PerfProf(args).run(3, False):
        (out if std == PerfProf.STDOUT else err).append(line)
    return ''.join(out), ''.join(err)

def test_module_list(modules, monkeypatch):
    good, bad = modules
    out, err = output(['list', 'bpf'])
    assert 'bpf:ext_switch' not in out

    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', good + ':' + bad)
    out, err = output(['list', 'bpf'])
    found = out.split()
    assert 'bpf:ext_switch' in found
    # The built-in one keeps its name, the module's is refused.
    assert found.count('bpf:sched_rundelay') == 1
    assert 'already registered by perf-prof' in err
    assert 'bpf:ext_abi_mismatch' not in found
    assert 'is built for BPF event ABI' in err

def test_module_help(modules, monkeypatch):
    good, bad = modules
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', good)
    out, err = output(['trace', '-e', 'bpf:ext_switch', 'help'])
    assert 'module: ' + os.path.join(good, 'ext_switch.event.so') in out
    assert 'desc: Test module' in out
    assert 'struct ext_switch_event' in out
    assert 'field:char next_comm[16];' in out
    assert not err, err

def result_check_switch(std, line, runtime, memleak_check):
    # sched_switch events are sampled for the task on the CPU, which may have
    # exited by the time the sample is read: perf-prof then has no comm for its
    # tid (-1) and prints "<...>". That is not an error, and sched:sched_switch
    # shows it too.
    if std == PerfProf.STDOUT and ' <...> 4294967295 ' in line:
        return
    result_check(std, line, runtime, memleak_check)

def test_module_trace(modules, monkeypatch, runtime, memleak_check):
    # The module's ops->print is used.
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', modules[0])
    printed = False
    prof = PerfProf(['trace', '-e', 'bpf:ext_switch', '-C', '0', '-m', '64'])
    for std, line in prof.run(runtime, memleak_check):
        result_check_switch(std, line, runtime, memleak_check)
        printed = printed or (std == PerfProf.STDOUT and ' ext_switch: ' in line)
    if not memleak_check:
        assert printed

def test_module_filter(modules, monkeypatch, runtime, memleak_check):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', modules[0])
    prof = PerfProf(['trace', '-e', 'bpf:ext_switch/next_pid>0&&next_comm[0]!=0/', '-C', '0', '-m', '64'])
    for std, line in prof.run(runtime, memleak_check):
        result_check_switch(std, line, runtime, memleak_check)

def test_module_with_tracepoint(modules, monkeypatch, runtime, memleak_check):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', modules[0])
    prof = PerfProf(['trace', '-e', 'bpf:ext_switch,sched:sched_switch', '-C', '0', '-m', '64', '--order'])
    for std, line in prof.run(runtime, memleak_check):
        result_check_switch(std, line, runtime, memleak_check)

def test_module_install(modules, monkeypatch):
    # 'make M=dir install' puts the module where perf-prof loads it from, under
    # the root given by DESTDIR.
    good, bad = modules
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_event_')
    try:
        r = subprocess.run(['make', '-C', SRCTREE, 'M=' + good, 'install', 'DESTDIR=' + top],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        so = os.path.join(top, 'usr/lib64/perf-prof/bpf-events/ext_switch.event.so')
        assert os.path.isfile(so)
        assert os.stat(so).st_mode & 0o777 == 0o755
        monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', os.path.dirname(so))
        out, err = output(['list', 'bpf'])
        assert 'bpf:ext_switch' in out.split()
        # 'make M=dir uninstall' removes it, and only it.
        other = os.path.join(os.path.dirname(so), 'other.event.so')
        open(other, 'w').close()
        r = subprocess.run(['make', '-C', SRCTREE, 'M=' + good, 'uninstall', 'DESTDIR=' + top],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        assert not os.path.exists(so)
        assert os.path.exists(other)
        assert os.path.isfile(os.path.join(good, 'ext_switch.event.so'))
    finally:
        shutil.rmtree(top)

def test_module_untrusted(modules, monkeypatch):
    # A module others can write to is not loaded.
    d = tempfile.mkdtemp(prefix='perf_prof_bpf_event_')
    try:
        so = os.path.join(d, 'ext_switch.event.so')
        shutil.copy(os.path.join(modules[0], 'ext_switch.event.so'), so)
        os.chmod(d, 0o755)
        os.chmod(so, 0o757)
        monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', d)
        out, err = output(['list', 'bpf'])
        assert 'bpf:ext_switch' not in out.split()
        assert 'writable by others, not loaded' in err
    finally:
        shutil.rmtree(d)

def test_module_devel(monkeypatch):
    # The build tree of perf-prof-devel builds a module without the source tree.
    skip_if_installed()
    top = tempfile.mkdtemp(prefix='perf_prof_bpf_event_')
    try:
        r = subprocess.run(['make', '-C', SRCTREE, 'devel-install', 'DESTDIR=' + top, 'DEVEL_DIR=/build'],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        build = top + '/build'
        # Nothing in it names the source tree.
        flags = open(build + '/Makefile').read()
        assert SRCTREE not in flags
        assert os.path.isfile(build + '/lib/bpf/libbpf.a')
        assert os.path.isfile(build + '/build/Makefile.bpf-tool')
        mod = os.path.join(top, 'mod')
        os.mkdir(mod, 0o755)
        for f in ('ext_switch.bpf.c', 'ext_switch.h', 'ext_switch.c'):
            shutil.copy(os.path.join(MODULE_SRC, f), mod)
        # Without M=, the tree has nothing to build: it says so.
        r = subprocess.run(['make', '-C', build],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode != 0
        assert 'make M=dir' in r.stdout
        r = subprocess.run(['make', '-C', build, 'M=' + mod],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        assert SRCTREE not in r.stdout
        # The headers come from the build tree of perf-prof-devel or from the
        # system (/usr, and the BTF of the kernel under /sys): nothing is read
        # from the source tree.
        deps = set()
        for f in os.listdir(mod):
            if not f.endswith('.cmd'):
                continue
            with open(os.path.join(mod, f)) as cmd:
                for line in cmd:
                    for tok in line.split():
                        if tok.startswith(SRCTREE):
                            deps.add(tok.rstrip('\\'))
        assert not deps, deps
        monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', mod)
        out, err = output(['trace', '-e', 'bpf:ext_switch', 'help'])
        assert 'module: ' + os.path.join(mod, 'ext_switch.event.so') in out
        assert not err, err
        r = subprocess.run(['make', '-C', build, 'M=' + mod, 'install', 'DESTDIR=' + top],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        installed = os.path.join(top, 'usr/lib64/perf-prof/bpf-events/ext_switch.event.so')
        assert os.path.isfile(installed)
        # clean removes the build only, uninstall the copy install placed under
        # DESTDIR, and neither needs the other.
        r = subprocess.run(['make', '-C', build, 'M=' + mod, 'clean', 'DESTDIR=' + top],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        assert not os.path.exists(os.path.join(mod, 'ext_switch.event.so'))
        assert os.path.isfile(installed)
        r = subprocess.run(['make', '-C', build, 'M=' + mod, 'uninstall', 'DESTDIR=' + top],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, universal_newlines=True)
        assert r.returncode == 0, r.stdout
        assert not os.path.exists(installed)
        assert os.path.isdir(os.path.dirname(installed))
    finally:
        shutil.rmtree(top)

def group_has_others(gid):
    """Does the group have a user besides this one?"""
    me = os.geteuid()
    try:
        names = grp.getgrgid(gid).gr_mem
    except KeyError:
        names = []
    return any(p.pw_uid not in (0, me) and (p.pw_gid == gid or p.pw_name in names)
               for p in pwd.getpwall())

def test_module_group_writable(modules, monkeypatch):
    # A module of one's own built with a umask of 002 is group writable. That
    # is fine when the group is a private one, and refused when it has other
    # users (who could replace it).
    d = tempfile.mkdtemp(prefix='perf_prof_bpf_event_')
    try:
        so = os.path.join(d, 'ext_switch.event.so')
        shutil.copy(os.path.join(modules[0], 'ext_switch.event.so'), so)
        os.chmod(d, 0o775)
        os.chmod(so, 0o775)
        monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', d)
        out, err = output(['list', 'bpf'])
        if group_has_others(os.stat(so).st_gid):
            assert 'bpf:ext_switch' not in out.split()
            assert 'has other users, not loaded' in err
        else:
            assert 'bpf:ext_switch' in out.split()
            assert not err, err
    finally:
        shutil.rmtree(d)

def test_module_missing_dir(monkeypatch):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', '/nonexistent/perf-prof-bpf-events')
    expect_error(['list', 'bpf'], 'cannot read /nonexistent/perf-prof-bpf-events')


#
# Parameterized sources: bpf:name(arg,...). funclat_demo is the built-in demo.
#
def test_param_rejects_parens_without_new():
    expect_error(['trace', '-e', 'bpf:sched_rundelay()', '-N', '1'],
                 'this source does not take arguments')

def test_param_help():
    for event in ('bpf:funclat_demo', 'bpf:funclat_demo(vfs_read)'):
        found = []
        for std, line in PerfProf(['trace', '-e', event, 'help']).run(3, False):
            if std == PerfProf.STDOUT:
                found.append(line)
        out = ''.join(found)
        assert any(line.strip() == 'bpf:funclat_demo' for line in found)
        assert 'args: func[,min_ns]' in out
        assert 'field:unsigned long long lat;' in out

def test_param_bad_args():
    expect_error(['trace', '-e', 'bpf:funclat_demo', '-N', '1'],
                 'need a function name')
    expect_error(['trace', '-e', 'bpf:funclat_demo()', '-N', '1'],
                 'need a function name')
    expect_error(['trace', '-e', 'bpf:funclat_demo(vfs_read,1,2)', '-N', '1'],
                 'usage: func[,min_ns]')
    expect_error(['trace', '-e', 'bpf:funclat_demo(vfs_read', '-N', '1'],
                 'unmatched parentheses')

def test_param_quoted_comma():
    # The comma stays inside one argument; quotes are not stripped, so attach
    # looks up that literal name and fails.
    expect_error(['trace', '-e', 'bpf:funclat_demo("vfs_read,vfs_write")', '-N', '1'],
                 'vfs_read,vfs_write')

def kprobe_leftover(name):
    for path in ('/sys/kernel/debug/kprobes/list',
                 '/sys/kernel/tracing/kprobe_events'):
        try:
            with open(path) as f:
                if name in f.read():
                    return True
        except OSError:
            pass
    return False

def test_param_latency(runtime, memleak_check, monkeypatch, tmp_path):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', str(tmp_path))
    lines = []
    prof = PerfProf(['trace', '-e', 'bpf:funclat_demo( vfs_read , 0 )', '-N', '3', '-m', '64'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            lines.append(line)
    assert any('bpf:funclat_demo: func=vfs_read lat=' in line for line in lines)
    assert not kprobe_leftover('vfs_read')

def test_param_two_funcs(runtime, memleak_check, monkeypatch, tmp_path):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', str(tmp_path))
    seen = set()
    prof = PerfProf(['trace', '-e',
                     'bpf:funclat_demo(vfs_read),bpf:funclat_demo(vfs_write)',
                     '-N', '40', '-m', '64'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT and 'bpf:funclat_demo: func=' in line:
            if 'func=vfs_read ' in line:
                seen.add('vfs_read')
            if 'func=vfs_write ' in line:
                seen.add('vfs_write')
    assert seen == {'vfs_read', 'vfs_write'}

def test_param_print_row(runtime, memleak_check, monkeypatch, tmp_path):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', str(tmp_path))
    lines = []
    prof = PerfProf(['bpf-print', '-e', 'bpf:funclat_demo(vfs_read)', '-N', '2', '-m', '64'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            lines.append(line)
    assert any(line.startswith('func') and 'lat' in line and 'pid' in line for line in lines)
    assert any(line.startswith('vfs_read') for line in lines)

def test_param_python_handler():
    found = []
    for std, line in PerfProf(['python', '-e', 'bpf:funclat_demo(vfs_read)', 'help']).run(3, False):
        if std == PerfProf.STDOUT:
            found.append(line)
    out = ''.join(found)
    assert 'def bpf__funclat_demo(event):' in out

def test_param_sql_table(runtime, memleak_check, monkeypatch, tmp_path):
    monkeypatch.setenv('PERF_PROF_BPF_EVENT_PATH', str(tmp_path))
    lines = []
    prof = PerfProf(['sql', '-e', 'bpf:funclat_demo(vfs_read)', '-i', '1000',
                     '--query', 'select lat, pid from funclat_demo limit 1'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT:
            lines.append(line)
    assert any('funclat_demo' in line for line in lines)
    assert any('lat' in line and 'pid' in line for line in lines)
