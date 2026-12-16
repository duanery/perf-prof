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
    # A group: the group, then the 8 aggregates.
    return len(fields) >= len(FUNCS) and all(f.isdigit() for f in fields[-len(FUNCS):])

def group_of(fields):
    # A group is padded with spaces to the width of the column.
    return ' '.join(fields[:len(fields) - len(FUNCS)])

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
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/unit=us/', '-i', '1000'],
           runtime, memleak_check)

def test_agg_unit(runtime, memleak_check):
    # unit=str is the unit of num: in the titles, but not of count, nor in the SQL.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/groupby=pid/unit=us/', '-i', '1000'])
    sql = header = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT pid AS group, agg(runtime/1000) FROM sched_stat_runtime ' \
                                   'GROUP BY pid ORDER BY sum DESC', line
            sql = True
        elif fields[:1] == ['pid']:
            assert fields == ['pid', 'count'] + ['%s(us)' % f for f in FUNCS[1:]], line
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
            assert line.strip() == 'SELECT comm AS group, agg(runtime) FROM sched_stat_runtime WHERE pid>0 ' \
                                   'GROUP BY comm ORDER BY sum DESC LIMIT 5', line
            event = True
        elif fields[:1] == ['comm']:
            assert fields == ['comm'] + FUNCS, line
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
        if fields[1:] == FUNCS:
            assert values == sorted(values, reverse=True)
            values = []
        elif is_row(fields):
            values.append(int(fields[1 + col]))
    assert values == sorted(values, reverse=True)

#
# orderby FUNC|group [asc|desc]: check the SQL line and the order of a column.
# col is an aggregate, or 'group', the last column.
#
def check_order(event, sql, col, asc, conv, runtime, memleak_check):
    prof = PerfProf(['agg', '-e', event, '-i', '1000'])
    values = []
    seen = False
    def check():
        assert values == sorted(values, reverse=not asc), values
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == sql, line
            seen = True
        elif fields[-len(FUNCS):] == FUNCS:
            # The header of a table, a new period: the group, then the aggregates.
            check()
            values = []
        elif is_row(fields):
            values.append(conv(group_of(fields) if col == 'group' else fields[1 + FUNCS.index(col)]))
    check()
    if not memleak_check:
        assert seen

def test_agg_orderby_asc(runtime, memleak_check):
    check_order('sched:sched_stat_runtime//num=runtime/groupby pid/orderby p99 asc/',
                'SELECT pid AS group, agg(runtime) FROM sched_stat_runtime GROUP BY pid ORDER BY p99 ASC',
                'p99', True, int, runtime, memleak_check)

def test_agg_orderby_group(runtime, memleak_check):
    # A histogram of 100us buckets, ascending without a direction.
    check_order('sched:sched_stat_runtime//num=runtime/groupby "runtime/100000"/orderby group/',
                'SELECT runtime/100000 AS group, agg(runtime) FROM sched_stat_runtime '
                'GROUP BY runtime/100000 ORDER BY group ASC',
                'group', True, int, runtime, memleak_check)

def test_agg_orderby_group_desc(runtime, memleak_check):
    check_order('sched:sched_stat_runtime//num=runtime/groupby=pid/orderby=group desc/',
                'SELECT pid AS group, agg(runtime) FROM sched_stat_runtime GROUP BY pid ORDER BY group DESC',
                'group', False, int, runtime, memleak_check)

def test_agg_orderby_group_string(runtime, memleak_check):
    # strcmp() order: compare the bytes.
    check_order('sched:sched_stat_runtime//num=runtime/groupby comm/orderby group/',
                'SELECT comm AS group, agg(runtime) FROM sched_stat_runtime GROUP BY comm ORDER BY group ASC',
                'group', True, lambda s: s.encode(), runtime, memleak_check)

#
# groupby, orderby and having take a space for '='. A '=' in the value stays.
#
def test_agg_clause_space(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby pid/having count==1/orderby max/',
                     '-i', '1000'])
    sql = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT pid AS group, agg(runtime) FROM sched_stat_runtime ' \
                                   'GROUP BY pid HAVING count==1 ORDER BY max DESC', line
            sql = True
        elif is_row(fields):
            assert fields[1 + FUNCS.index('count')] == '1', line
    if not memleak_check:
        assert sql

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
        if fields[:1] == ['pid']:
            nr = 0
        elif is_row(fields):
            nr += 1
            assert nr <= 2, line

def test_agg_multiple_events(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p95/,'
                         'sched:sched_switch//num=prev_prio/groupby=prev_state/orderby=count/',
            '-i', '1000', '--limit', '5'], runtime, memleak_check)

def test_agg_than(runtime, memleak_check):
    # --than N prints each event whose num is greater than N, beside the table.
    def run(than, than_ns):
        nr = 0
        prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/', '-i', '1000', '--than', than])
        for std, line in prof.run(runtime, memleak_check):
            result_check(std, line, runtime, memleak_check)
            if std != PerfProf.STDOUT:
                continue
            fields = line.split()
            if 'sched:sched_stat_runtime:' in line:
                runtime_ns = [f for f in fields if f.startswith('runtime=')][0]
                assert int(runtime_ns[len('runtime='):]) > than_ns, line
                nr += 1
        return nr

    assert run('1ns', 1)
    # No sched_stat_runtime sample is longer than a second.
    assert not run('1s', 1000000000)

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
            assert line.strip() == 'SELECT pid AS group, agg(runtime) FROM sched_stat_runtime ' \
                                   'GROUP BY pid HAVING count>=3&&p99>1000 ORDER BY sum DESC', line
            sql = True
        elif is_row(fields):
            assert int(fields[1 + FUNCS.index('count')]) >= 3, line
            assert int(fields[1 + FUNCS.index('p99')]) > 1000, line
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
        if fields[:1] == ['pid']:
            nr = 0
        elif is_row(fields):
            nr += 1
            assert nr <= 2, line
            assert int(group_of(fields)) >= 2, line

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
    objs = agg_json(['agg', '-e', 'sched:sched_stat_runtime//num="runtime/1000"/groupby=comm/unit=us/,'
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
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/orderby=p90/'], 'orderby p90: not count|sum|min|avg|p50|p95|p99|max|group|label [asc|desc]')

def test_agg_no_stack():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/stack/'], 'the stack attribute is not supported')

def test_agg_having_group(runtime, memleak_check):
    # group is the value of groupby: a number, signed, or a string.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby "runtime/100000"/'
                                  'having group>=1&&group<3/orderby group/',
                     '-i', '1000'])
    sql = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT runtime/100000 AS group, agg(runtime) FROM sched_stat_runtime ' \
                                   'GROUP BY runtime/100000 HAVING group>=1&&group<3 ' \
                                   'ORDER BY group ASC', line
            sql = True
        elif is_row(fields):
            assert 1 <= int(group_of(fields)) < 3, line
    if not memleak_check:
        assert sql

def test_agg_having_group_string(runtime, memleak_check):
    # group is a char array of the string, for strncmp() and the like.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby comm/'
                                  'having strncmp(group,"kworker",7)==0/',
                     '-i', '1000', '--limit', '5'])
    rows = 0
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if is_row(fields):
            assert group_of(fields).startswith('kworker'), line
            rows += 1
    if not memleak_check:
        assert rows

#
# label=EXPR: a column next to the group, the value of its first event.
#
def test_agg_label_string(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime/pid>0/num=runtime/groupby=pid/label comm/', '-i', '1000',
                     '--limit', '5'])
    sql = header = rows = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT pid AS group, comm AS label, agg(runtime) FROM sched_stat_runtime ' \
                                   'WHERE pid>0 GROUP BY pid ORDER BY sum DESC LIMIT 5', line
            sql = True
        elif fields[:1] == ['pid']:
            assert fields == ['pid', 'comm'] + FUNCS, line
            header = True
        elif is_row(fields):
            # the pid, the comm, maybe with spaces, then the aggregates
            assert len(fields) > len(FUNCS) + 1 and int(fields[0]) > 0, line
            rows = True
    if not memleak_check:
        assert sql and header and rows

def test_agg_label_number(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/label=pid/', '-i', '1000', '--limit', '5'],
           runtime, memleak_check)

def test_agg_label_comm_get(runtime, memleak_check):
    run_ok(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/label=comm_get(pid)/', '-i', '1000'],
           runtime, memleak_check)

def test_agg_orderby_label(runtime, memleak_check):
    # The label, a pid, is the column before the aggregates.
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/label=pid/orderby label desc/',
                     '-i', '1000'])
    values = []
    sql = False
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if fields[:1] == ['SELECT']:
            assert line.strip() == 'SELECT comm AS group, pid AS label, agg(runtime) FROM sched_stat_runtime ' \
                                   'GROUP BY comm ORDER BY label DESC', line
            sql = True
        elif fields[-len(FUNCS):] == FUNCS:
            assert values == sorted(values, reverse=True), values
            values = []
        elif is_row(fields):
            values.append(int(fields[-len(FUNCS) - 1]))
    assert values == sorted(values, reverse=True), values
    if not memleak_check:
        assert sql

def test_agg_having_label(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby pid/label comm_get(pid)/'
                                  'having strncmp(label,"kworker",7)==0/',
                     '-i', '1000', '--limit', '5'])
    rows = 0
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if is_row(fields):
            assert fields[1].startswith('kworker'), line
            rows += 1
    if not memleak_check:
        assert rows

def test_agg_having_label_number(runtime, memleak_check):
    prof = PerfProf(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=comm/label=pid/having label>1/',
                     '-i', '1000'])
    for std, line in prof.run(runtime, memleak_check):
        result_check(std, line, runtime, memleak_check)
        if std != PerfProf.STDOUT:
            continue
        fields = line.split()
        if is_row(fields):
            assert int(fields[-len(FUNCS) - 1]) > 1, line

def test_agg_json_label(runtime, memleak_check):
    objs = agg_json(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/label=comm/,'
                                  'sched:sched_switch//num=prev_prio/groupby=prev_comm/label=prev_pid/',
                     '-i', '1000', '--limit', '3', '--json'], runtime, memleak_check)
    for o in objs:
        if o['event'] == 'sched_stat_runtime':
            assert isinstance(o['pid'], int) and isinstance(o['comm'], str), o
        else:
            assert isinstance(o['prev_comm'], str) and isinstance(o['prev_pid'], int), o
    if not memleak_check:
        assert {o['event'] for o in objs} == {'sched_stat_runtime', 'sched_switch'}

def test_agg_label_no_groupby():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/label=comm/'], 'label=comm: label needs groupby')

def test_agg_orderby_label_no_label():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/orderby label/'],
                 'orderby label: label needs label=')

def test_agg_having_label_no_label():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having label>1/'],
                 'having=label>1: failed to compile')

def test_agg_having_group_no_groupby():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/having group>1/'],
                 'having=group>1: failed to compile')

def test_agg_having_field():
    # The fields of the event are for the filter, the WHERE.
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=runtime>1/'],
                 'having=runtime>1: failed to compile')

def test_agg_having_cpu():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby=pid/having=_cpu>1/'],
                 'having=_cpu>1: failed to compile')

def test_agg_orderby_group_no_groupby():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/orderby group/'], 'group needs groupby')

def test_agg_orderby_bad_direction():
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num=runtime/groupby pid/orderby sum up/'],
                 'orderby sum up: not count|sum|min|avg|p50|p95|p99|max|group|label [asc|desc]')

def test_agg_num_no_space():
    # num takes '=' only.
    expect_error(['agg', '-e', 'sched:sched_stat_runtime//num runtime/'], 'Unknown attr')
