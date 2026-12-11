#!/usr/bin/env python3

from PerfProf import PerfProf
from conftest import result_check
import pytest

@pytest.fixture(autouse=True)
def sysctl_kernel_sched_schedstats():
    old = PerfProf.sysctl('kernel.sched_schedstats', '1')
    yield
    PerfProf.sysctl('kernel.sched_schedstats', old)

def run_ok(args, runtime, memleak_check):
    prof = PerfProf(args)
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)

FUNCS = ['count', 'sum', 'min', 'avg', 'p50', 'p95', 'p99', 'max']

def is_row(fields):
    # A group: the 8 aggregates, then the group.
    return len(fields) >= len(FUNCS) and all(f.isdigit() for f in fields[:len(FUNCS)])

def expect_error(args, expected):
    prof = PerfProf(args)
    found = False
    for std, line in prof.run(3, False):
        if std == PerfProf.STDERR and expected in line:
            found = True
    assert found, f"expected {expected!r} from {args!r}"

def test_agg_sched_stat_runtime(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_stat_runtime_us(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/alias=us/', '-i', '1000'],
           runtime, memleak_check)

def test_agg_alias_unit(runtime, memleak_check):
    # alias=str is the unit of num: in the titles, but not of count, nor in the SQL.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/groupby=pid/alias=us/', '-i', '1000'])
    sql = header = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT agg(runtime/1000), pid FROM sched_stat_runtime ' \
                                   'GROUP BY pid ORDER BY sum DESC', line
            sql = True
        elif fields[:1] == ['count']:
            assert fields == ['count'] + ['%s(us)' % f for f in FUNCS[1:]] + ['pid'], line
            header = True
    if not memleak_check:
        assert sql and header

def test_agg_userspace_ftrace_filter(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime/pid>runtime/num=runtime/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_stat_blocked(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_blocked//num=delay/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_stat_iowait(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_iowait//num=delay/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_stat_sleep(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_sleep//num=delay/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_stat_wait(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_wait//num=delay/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_vmf_rundelay(runtime, memleak_check):
    exist, _ = PerfProf.tracepoint_exists('sched:sched_vmf_rundelay')
    if not exist:
        pytest.skip("'sched:sched_vmf_rundelay' does not exist")

    run_ok(['agg', '-e', 'sched:sched_vmf_rundelay//num=rundelay/', '-i', '1000'], runtime, memleak_check)

def test_agg_sched_vmf_rundelay_us(runtime, memleak_check):
    exist, _ = PerfProf.tracepoint_exists('sched:sched_vmf_rundelay')
    if not exist:
        pytest.skip("'sched:sched_vmf_rundelay' does not exist")

    run_ok(['agg', '-e', 'sched:sched_vmf_rundelay//num="rundelay/1000"/alias=us/', '-i', '1000'],
           runtime, memleak_check)

#
# groupby=EXPR: a number, or a string when EXPR is a char *.
#
def test_agg_groupby_number(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/', '-i', '1000'], runtime, memleak_check)

def test_agg_groupby_cpu(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=_cpu/', '-i', '1000'], runtime, memleak_check)

def test_agg_groupby_string_field(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/', '-i', '1000'], runtime, memleak_check)

def test_agg_groupby_string_function(runtime, memleak_check):
    run_ok(['agg', '-e', 'kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/', '-i', '1000'],
           runtime, memleak_check)

def test_agg_groupby_comm_get(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm_get(pid)/', '-i', '1000'],
           runtime, memleak_check)

def test_agg_groupby_output(runtime, memleak_check):
    # The SQL of the event, the header naming the aggregates and the groupby,
    # the rows ending with the group.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime/pid>0/num=runtime/groupby=comm/', '-i', '1000',
                     '--limit', '5'])
    event = header = rows = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT agg(runtime), comm FROM sched_stat_runtime WHERE pid>0 ' \
                                   'GROUP BY comm ORDER BY sum DESC LIMIT 5', line
            event = True
        elif fields[:1] == ['count']:
            assert fields == FUNCS + ['comm'], line
            header = True
        elif is_row(fields):
            assert len(fields) > len(FUNCS), line
            rows = True
    if not memleak_check:
        assert event and header and rows

#
# orderby=FUNC, descending.
#
@pytest.mark.parametrize('func', FUNCS)
def test_agg_orderby(runtime, memleak_check, func):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/orderby=%s/' % func, '-i', '1000'],
           runtime, memleak_check)

def test_agg_orderby_sorted(runtime, memleak_check):
    col = FUNCS.index('p99')
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/orderby=p99/', '-i', '1000'])
    values = []
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['count']:
            assert values == sorted(values, reverse=True)
            values = []
        elif is_row(fields):
            values.append(int(fields[col]))
    assert values == sorted(values, reverse=True)

#
# --limit N: the first N groups of each event.
#
def test_agg_limit(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/', '-i', '1000', '--limit', '2'])
    nr = 0
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['count']:
            nr = 0
        elif is_row(fields):
            nr += 1
            assert nr <= 2, line

def test_agg_multiple_events(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p95/,'
                         'sched:sched_switch//num=prev_prio/groupby=prev_state/orderby=count/',
            '-i', '1000', '--limit', '5'], runtime, memleak_check)

#
# having=EXPR over the aggregates of a group.
#
def test_agg_having(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=count>=3&&p99>1000/',
                     '-i', '1000'])
    sql = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT agg(runtime), pid FROM sched_stat_runtime ' \
                                   'GROUP BY pid HAVING count>=3&&p99>1000 ORDER BY sum DESC', line
            sql = True
        elif is_row(fields):
            assert int(fields[FUNCS.index('count')]) >= 3, line
            assert int(fields[FUNCS.index('p99')]) > 1000, line
    if not memleak_check:
        assert sql

def test_agg_having_limit(runtime, memleak_check):
    # HAVING before LIMIT: the first 2 groups that have count>=2.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=count>=2/orderby=min/',
                     '-i', '1000', '--limit', '2'])
    nr = 0
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['count']:
            nr = 0
        elif is_row(fields):
            nr += 1
            assert nr <= 2, line
            assert int(fields[0]) >= 2, line

def test_agg_having_no_groupby(runtime, memleak_check):
    # The single group of the event.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/having=count>0/', '-i', '1000'])
    sql = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT and line.startswith('SELECT'):
            assert line.strip() == 'SELECT agg(runtime) FROM sched_stat_runtime HAVING count>0', line
            sql = True
    if not memleak_check:
        assert sql

#
# --json: a JSON object per group, one per line.
#
def agg_json(args, runtime, memleak_check):
    import json
    prof = PerfProf(args)
    objs = []
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std == PerfProf.STDOUT and line.strip():
            objs.append(json.loads(line))
    return objs

def test_agg_json(runtime, memleak_check):
    objs = agg_json(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/groupby=comm/alias=us/,'
                                  'sched:sched_switch//num=prev_prio/groupby=prev_state/having=count>=2/',
                     '-i', '1000', '--limit', '3', '--json'], runtime, memleak_check)
    for o in objs:
        assert set(o) >= set(['time', 'event'] + FUNCS), o
        if o['event'] == 'sched_stat_runtime':
            assert isinstance(o['comm'], str) and o['unit'] == 'us', o
        else:
            assert o['event'] == 'sched_switch', o
            assert isinstance(o['prev_state'], int) and 'unit' not in o, o
            assert o['count'] >= 2, o
    if not memleak_check:
        assert {o['event'] for o in objs} == {'sched_stat_runtime', 'sched_switch'}
        # --limit 3 per event per interval
        for ev in ('sched_stat_runtime', 'sched_switch'):
            for t in {o['time'] for o in objs}:
                assert len([o for o in objs if o['event'] == ev and o['time'] == t]) <= 3

def test_agg_json_no_groupby(runtime, memleak_check):
    objs = agg_json(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/', '-i', '1000', '--json'],
                    runtime, memleak_check)
    for o in objs:
        assert set(o) == set(['time', 'event'] + FUNCS), o

#
# Errors.
#
def test_agg_no_num():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//groupby=pid/'], 'Each event needs num=EXPR')

def test_agg_some_event_no_num():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/,sched:sched_switch'], 'Each event needs num=EXPR')

def test_agg_bad_orderby():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/orderby=p90/'], 'orderby=p90: not one of')

def test_agg_no_stack():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/stack/'], 'the stack attribute is not supported')

def test_agg_having_field():
    # The fields of the event are for the filter, the WHERE.
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=runtime>1/'],
                 'having=runtime>1: failed to compile')

def test_agg_having_cpu():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=_cpu>1/'],
                 'having=_cpu>1: failed to compile')
