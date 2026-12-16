# agg - 分组聚合

按事件的某个字段分组，统计另一个数值字段的分布，相当于一条快速的 SQL `GROUP BY`，不需要写 SQL。

## 概述

- **主要用途**：回答"按 X 分组，Y 的次数、总量、分位、最大值各是多少"，比如按进程看运行时间的 p99、
  按调用点看 kmalloc 的大小分布、按读写类型看 IO 扇区数。
- **与相近分析器的区别**：
  - `top`：按键累加计数或字段之和，只有 SUM，没有分布。
  - `sql`：完整的 SQL，表达力最强，但要写查询；没有分位函数。
  - `agg`：固定的一组聚合函数（含 p50/p95/p99），用事件属性拼出分组与排序，适合紧急时直接拼命令。
- **最低内核版本**：3.10（perf_event）。BPF 事件源（`bpf:xxx`）需要对应内核功能。
- **特殊限制**：需要 root 或 CAP_SYS_ADMIN；不采样调用栈。

## 基础用法

```bash
perf-prof agg [OPTION...] -e 'EVENT/filter/num=EXPR/[groupby EXPR/][label EXPR/][having EXPR/][orderby FUNC [asc|desc]/][unit=str/]'[,EVENT...] [-i INT] [--limit N] [--json] [--than N]
```

对应的 SQL：

```sql
SELECT groupby AS group, label AS label, agg(num) FROM EVENT WHERE filter
GROUP BY groupby HAVING having ORDER BY orderby [ASC|DESC] LIMIT N
```

`agg(num)` 是下面 8 个聚合函数的简写，也就是输出的 8 列：

| 列 | 含义 |
|----|------|
| `count` | 事件次数，`count(num)` |
| `sum` | `num` 之和 |
| `min` / `max` | 最小 / 最大值 |
| `avg` | `sum / count` |
| `p50` / `p95` / `p99` | 分位数（tdigest 估算） |

### 事件属性

| 属性 | 说明 |
|------|------|
| `num=EXPR` | 要聚合的数值，必填。EXPR 是 C 表达式，可做单位换算，如 `num=runtime/1000` |
| `groupby EXPR` | 分组键，可选，不写时整个事件是一组。表达式的值是 `char *` 时按**字符串**分组，否则按**数值**分组 |
| `label EXPR` | 紧跟在分组列后面的一列，**不是**分组维度：每组取**第一个事件**的值，可以是字符串或数值，如 `groupby=pid/label=comm`、`groupby=comm/label=pid`。有 `groupby` 才能用。每个周期重新取，进程改名后下一周期就显示新名字 |
| `having EXPR` | 只输出满足 EXPR 的分组（SQL 的 HAVING）。EXPR 的变量是上表的 8 个聚合值，以及 `label`（`label` 列的值），如 `count>10&&p99>1000` |
| `orderby FUNC [asc\|desc]` | 分组按哪个聚合函数排列：`count\|sum\|min\|avg\|p50\|p95\|p99\|max`，不写方向时**降序**（看长尾、看总量）；`group` 按分组键的值排列，`label` 按 `label` 列的值排列，不写方向时都**升序**（直方图）。默认 `sum desc` |
| `unit=str` | `num` 的单位，写进表头：`sum(str)`、`p99(str)` 等，`count` 不带单位 |
| `/filter/` | trace event 过滤器（SQL 的 WHERE），内核拒绝时自动退到用户态过滤 |

`groupby` 的字符串表达式包括：char 数组字段（如 `comm`、`prev_comm`、`rwbs`）、字符串字面量、
返回字符串的函数（`ksymbol(addr)`、`comm_get(pid)`、`syscall_name(id)`、`exit_reason_str(isa, val)`）。
数值表达式可以是任意计算，如 `pid`、`_cpu`、`(a<<32)|b`。只支持一个分组键，多个维度用位运算拼成一个数值。

`label` 的表达式和 `groupby` 一样，可以是字符串或数值表达式，但只支持一个分组键，`label` 不是第二个维度：
用它把 `groupby=pid` 的分组补上 comm（`label=comm` 或 `label=comm_get(pid)`），或者把 `groupby=comm` 的分组补上 pid。
没有 `groupby` 时 `label` 报错。

`having` 的变量是 8 个聚合值、`group` 和 `label`，事件字段和 `_cpu`、`_pid` 都不能用：按字段过滤是 WHERE，写在 `/filter/`。
按分组键的值过滤则用 `group`，按 `label` 列的值过滤用 `label`：数值是有符号整数；字符串是 char 数组，只能用字符串函数比较，
如 `strncmp(group,"kworker",7)==0`、`strncmp(label,"kworker",7)==0`（最多看前 255 字节）。不写 `groupby` 时，`having` 过滤整个事件这一组，`group` 和 `label` 都不可用；不写 `label` 时 `label` 不可用。

`groupby`、`label`、`orderby`、`having` 后面可以用空格代替 `=`（更接近 SQL），如 `groupby comm/having count>10/orderby p99/`；
`=` 也照旧可用，两者的值里都可以有 `=`（如 `having count==1`）。`num=` 只接受 `=`。

`stack` 属性不支持（直接报错）。需要看超过阈值的事件及其栈，用 `trace` 加过滤器，如
`perf-prof trace -e 'sched:sched_stat_runtime/runtime>1000000/stack/'`。

通用属性里只支持 `batch=N`、`cpus=cpu[-cpu]`；`exec=`、`vm=`、`push=`、`pull=` 目前不支持。

### 选项

- `-i, --interval <ms>`：每个周期输出一次并清零；不指定时只在退出时输出一次。
- `--limit <N>`：每个事件只输出排序后的前 N 组。有 `having` 时是满足 `having` 的前 N 组。
- `--json`：以 JSON 输出，见下文"JSON 输出"。
- `--than <N>`：`num` 超过 N（单位 s/ms/us/ns，默认 ns）的事件单独打印一行原始事件，在表格之外。
  `num` 聚合后就消失了，单条长事件会被总和淹没，用它可以看清是哪些事件长。
- `-C`、`-p`、`-t`、`--cgroups` 等公共选项照常使用。

### 多个事件

多个事件用 `,` 分隔，各自写自己的 `num`、`groupby`、`label`、`orderby`，分别聚合、分别输出，`--limit` 对每个事件分别生效。

## 输出

每个事件先输出一行它的 SQL（`FROM` 后是事件名，不含 sys，与 `sql` 分析器的表名相同），再输出分组表；分组列（如果有）在最前面，和 `multi-trace`、`kvm-exit` 的键列一致，`label` 列紧随其后。
列宽从标题 `strlen(groupby)`、`strlen(label)` 起，取打印过的最宽值；字符串列的标题不足 20 按 20，数值列没有 20 的下限，
长字符串不会打乱对齐。

```
$ perf-prof agg -e 'sched:sched_stat_wait//num=delay/groupby=comm/orderby=max/' --limit 5
2026-12-10 22:49:13.328357
SELECT comm AS group, agg(delay) FROM sched_stat_wait GROUP BY comm ORDER BY max DESC LIMIT 5
comm                    count              sum          min          avg          p50          p95          p99          max
-------------------- -------- ---------------- ------------ ------------ ------------ ------------ ------------ ------------
mi-scavenger               31            39812            0         1284            0            0        39812        39812
kworker/7:2                 2            30930         5296        15465        25634        25634        25634        25634
kworker/4:1                 4             8741            0         2185            0         8741         8741         8741
kworker/10:2                5            10494            0         2098            0         8071         8071         8071
kworker/5:0                 2             8788         1344         4394         7444         7444         7444         7444
```

- 数值都是 `num` 的原始单位（上例 `delay` 为 ns），需要换算就写在 `num=` 里，并用 `unit=` 标出单位：
  `num="delay/1000"/unit=us/` 的表头是 `count sum(us) min(us) avg(us) p50(us) p95(us) p99(us) max(us)`。
- 数值按无符号输出；数值分组键按有符号输出（便于看负的返回值）。
- 分位数是 tdigest 的估算值，样本少时接近原值，样本多时有误差。
- 表达式出错时，数值记为 0，字符串分组记为 `Error`。

### JSON 输出

`--json` 不输出 SQL 行和表格，改为每个分组一行 JSON 对象（JSON Lines），`having` 与 `--limit` 照常生效：

```
$ perf-prof agg -e 'sched:sched_stat_runtime//num="runtime/1000"/groupby=comm/unit=us/,kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/' --limit 1 -i 1000 --json
{"time":"2026-12-11 10:47:52.763356","event":"sched_stat_runtime","comm":"cpptools-srv2","count":375,"sum":15714,"min":6,"avg":41,"p50":31,"p95":83,"p99":436,"max":1001,"unit":"us"}
{"time":"2026-12-11 10:47:52.763356","event":"kmalloc","ksymbol(call_site)":"single_open","count":605,"sum":19360,"min":32,"avg":32,"p50":32,"p95":32,"p99":32,"max":32}
```

| 键 | 含义 |
|----|------|
| `time` | 本周期的输出时间，同一周期的所有分组相同 |
| `event` | 事件名，即 SQL 的 `FROM` |
| `groupby` 表达式 | 分组值，键名就是 `groupby=` 的表达式（同表头）；字符串或有符号整数。不写 `groupby=` 时没有这个键 |
| `label` 表达式 | `label` 列的值，键名就是 `label=` 的表达式（同表头）；字符串或有符号整数。不写 `label=` 时没有这个键 |
| `count` … `max` | 8 个聚合值 |
| `unit` | `unit=` 的单位，没写时没有这个键 |

例如用 jq 取每个进程的 p99：`perf-prof agg ... --json | jq -r '[.comm, .p99] | @tsv'`。

## 示例

```bash
# 事件格式与字段
perf-prof agg -e sched:sched_stat_runtime help

# 不分组：CPU 0 上进程运行时长的分布
perf-prof agg -e sched:sched_stat_runtime//num=runtime/ -C 0 -i 1000

# 按进程名分组，按 p99 排序，只看前 10
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p99/' -i 1000 --limit 10

# 只看次数超过 100、p99 超过 1ms 的进程，按 p99 排序
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/having=count>100&&p99>1000000/orderby=p99/' -i 1000

# JSON 输出，交给 jq 或脚本
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/' -i 1000 --limit 10 --json

# 单位换算，unit 给出单位：表头为 count sum(us) min(us) ... max(us)
perf-prof agg -e 'sched:sched_stat_runtime//num="runtime/1000"/groupby=pid/unit=us/' -i 1000

# 直方图：运行时长按 100us 分桶，按桶升序；只看 1ms 以下的桶
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby "runtime/100000"/orderby group/' -i 1000
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby "runtime/100000"/having group<10/orderby group/' -i 1000

# 只看 kworker 线程（分组是字符串，用 strncmp）
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby comm/having strncmp(group,"kworker",7)==0/' -i 1000

# 按 CPU 分组
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=_cpu/' -C 0-3 -i 1000

# 按调用点分组看 kmalloc 大小，按次数排序
perf-prof agg -e 'kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/orderby=count/' -i 1000 --limit 10

# 按读写类型看 IO 大小（扇区）
perf-prof agg -e 'block:block_rq_complete//num=nr_sector/groupby=rwbs/orderby=count/' -i 1000

# 多个事件：每个进程的运行时长与等待时长
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=pid/,sched:sched_stat_wait//num=delay/groupby=pid/' -i 1000 --limit 10

# BPF 事件源：按进程名看调度延迟
perf-prof agg -e 'bpf:sched_rundelay//num=rundelay/groupby=comm/orderby=p99/' -i 1000 --limit 10
```

`sched:sched_stat_*` 需要 `sysctl kernel.sched_schedstats=1`。

## 从 num-dist 迁移

`agg` 由 `num-dist` 改名而来：

| num-dist | agg |
|----------|-----|
| `num-dist -e 'EVENT//num=X/'` | `agg -e 'EVENT//num=X/'`，多了 p50、p95 两列 |
| `--perins` | `groupby=_cpu`（按 CPU）或 `groupby=_pid`（按进程） |
| `--heatmap` | 去掉 |
| `-g` / `stack` | 用 `trace` 加过滤器 |
| `--than` | 保留，打印 `num` 超过阈值的事件 |
