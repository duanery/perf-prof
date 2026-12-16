# agg - 分组聚合分析
按事件的一个字段分组，统计另一个数值字段的 count/sum/min/avg/p50/p95/p99/max，相当于一条快速的 SQL `GROUP BY`。

## 概述
- **主要用途**: 按某个维度（进程、CPU、调用点、IO 类型……）看数值的分布与长尾，如每个进程运行时长的 p99、每个调用点的 kmalloc 大小
- **适用场景**: 需要分位数（p50/p95/p99）的分组统计；紧急问题直接拼命令，不写 SQL
- **功能分类**: 自定义事件类，聚合分析
- **最低内核版本**: 3.10 (支持perf_event)
- **特殊限制**:
  - 需要root权限或CAP_SYS_ADMIN权限
  - 不采样调用栈（`stack` 属性报错），要看具体事件或栈用 `trace` 加过滤器
  - 通用属性只支持 `batch=`、`cpus=`；`exec=`、`vm=`、`push=`、`pull=` 目前不支持
- **参与联合分析**: 不支持作为联合分析的事件源

### 与 top / sql 的选择
| 需求 | 选择 |
|------|------|
| 按键计数、累加字段之和，实时 top 显示 | top |
| 按键看数值的分布（分位、最大值） | **agg** |
| 复杂查询：多表、多条件聚合、HAVING、JOIN | sql |

## 基础用法
```bash
perf-prof agg [OPTION...] -e 'EVENT/filter/num=EXPR/[groupby EXPR/][label EXPR/][having EXPR/][orderby FUNC [asc|desc]/][unit=str/]'[,EVENT...] [-i INT] [--limit N] [--json] [--than N]
```

等价的 SQL：
```sql
SELECT groupby AS group, label AS label, agg(num) FROM EVENT WHERE filter
GROUP BY groupby HAVING having ORDER BY orderby [ASC|DESC] LIMIT N
-- agg(num) = count(num), sum(num), min(num), avg(num), p50(num), p95(num), p99(num), max(num)
```

### OPTION
- `-i, --interval <ms>`: 每个周期输出并清零；不指定时只在退出时输出
- `-C/-p/-t/--cgroups`: 观测范围

### FILTER OPTION
- `/filter/`: 内核态trace event过滤器（SQL 的 WHERE），失败时自动降级为用户态过滤

### PROFILER OPTION
- `-e, --event <EVENT,...>`: 事件选择器，多个事件用','分隔，每个事件各自聚合、各自输出
- `--limit <N>`: 每个事件只输出排序后的前N组
- `--than <N>`: `num` 超过 N（s/ms/us/ns，默认 ns）的事件单独打印一行原始事件，在表格之外；`num` 聚合后就看不出单条长事件，用它可以还原
- `--json`: 每个分组输出一行 JSON（JSON Lines），键为 `time`、`event`、分组（键名是 `groupby=` 的表达式）、`count`…`max`、`unit`（有 `unit=` 时），便于 jq/脚本处理

### 事件属性
- `/num=EXPR/`: 要聚合的数值，**必填**。可在表达式里换算单位，如 `num=runtime/1000`
- `/groupby=EXPR/`: 分组键，可选，不写时整个事件为一组。表达式的值是 `char *` 时按字符串分组
  （char 数组字段如 `comm`/`rwbs`，`ksymbol(addr)`、`comm_get(pid)`、`syscall_name(id)` 等函数），否则按数值分组（`pid`、`_cpu`、`(a<<32)|b`）。只支持单键
- `/label=EXPR/`: 紧跟在分组列后的一列，**不是**分组维度，每组取第一个事件的值（字符串或数值），
  如 `groupby=pid/label comm`、`groupby comm/label=pid`。有 `groupby` 才能用
- `/having EXPR/`: 只输出满足 EXPR 的分组（SQL 的 HAVING），变量是 8 个聚合值 `count`/`sum`/`min`/`avg`/`p50`/`p95`/`p99`/`max`、
  `group`（分组键的值）和 `label`（label 列的值），如 `having count>10&&p99>1000`、`having group>=10`、
  `having strncmp(group,"kworker",7)==0`。事件字段不能用（按字段过滤用 `/filter/`）。先 HAVING 再 `--limit`
- `/orderby FUNC [asc|desc]/`: 分组按聚合函数排序，不写方向时降序，默认 `sum`；`orderby group` 按分组键的值排、
  `orderby label` 按 label 列的值排，不写方向时升序，配合数值分组键就是直方图
- `/unit=str/`: `num` 的单位，写进表头（`sum(us)`、`p99(us)`…，`count` 不带单位）

## 输出

每个事件一块：先一行该事件的 SQL（`FROM` 后是事件名，不含 sys，同 `sql` 的表名），再是分组表，分组列在最前（和 `multi-trace`、`kvm-exit` 的键列一致），`label` 列紧随其后；字符串列标题不足 20 按 20 起宽度。

```
SELECT comm AS group, agg(delay) FROM sched_stat_wait GROUP BY comm ORDER BY max DESC LIMIT 5
comm                    count              sum          min          avg          p50          p95          p99          max
-------------------- -------- ---------------- ------------ ------------ ------------ ------------ ------------ ------------
mi-scavenger               31            39812            0         1284            0            0        39812        39812
kworker/7:2                 2            30930         5296        15465        25634        25634        25634        25634
kworker/4:1                 4             8741            0         2185            0         8741         8741         8741
```

### 关键指标
- `count`: 该组事件次数
- `sum`/`avg`: 总量与均值，判断谁贡献最多
- `p95`/`p99`/`max`: 长尾，`p99` 远大于 `p50` 说明有偶发的大值
- 单位与 `num` 表达式相同（`delay`、`runtime` 为 ns）；换算后用 `unit=` 标出单位，如 `num="delay/1000"/unit=us/`

### 解读要点
- 分位数是 tdigest 估算值，`count` 小时分位接近离散的原值
- 按长尾找问题用 `orderby=p99` 或 `orderby=max`；按总量找问题用默认的 `sum`
- 分组很多（按 pid、按调用点）时加 `--limit`；只看长尾的组用 `having=p99>N`，次数太少的组用 `having=count>N` 去掉

## 应用示例
```bash
# 查看事件字段
perf-prof agg -e sched:sched_stat_runtime help

# 不分组：运行时长分布
perf-prof agg -e sched:sched_stat_runtime//num=runtime/ -C 0 -i 1000

# 按进程名，按 p99 排序，前10
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/orderby=p99/' -i 1000 --limit 10

# 只看次数超过100、p99 超过 1ms 的进程
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/having=count>100&&p99>1000000/orderby=p99/' -i 1000

# JSON 输出，交给 jq：每个进程的 p99
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=comm/' -i 1000 --limit 10 --json | jq -r '[.comm, .p99] | @tsv'

# 直方图：运行时长按 100us 分桶，按桶升序
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby "runtime/100000"/orderby group/' -i 1000

# 按 CPU 分组
perf-prof agg -e 'sched:sched_stat_runtime//num=runtime/groupby=_cpu/' -C 0-3 -i 1000

# 按调用点看 kmalloc 大小分布，按次数排序
perf-prof agg -e 'kmem:kmalloc//num=bytes_alloc/groupby=ksymbol(call_site)/orderby=count/' -i 1000 --limit 10

# 按读写类型看 IO 扇区数
perf-prof agg -e 'block:block_rq_complete//num=nr_sector/groupby=rwbs/orderby=count/' -i 1000

# 多事件：每个进程的运行时长和等待时长（us）
perf-prof agg -e 'sched:sched_stat_runtime//num="runtime/1000"/groupby=pid/unit=us/,sched:sched_stat_wait//num="delay/1000"/groupby=pid/unit=us/' -i 1000 --limit 10

# BPF 事件源：按进程名看调度延迟长尾
perf-prof agg -e 'bpf:sched_rundelay//num=rundelay/groupby=comm/orderby=p99/' -i 1000 --limit 10
```

注意：`sched:sched_stat_*` 需要 `sysctl kernel.sched_schedstats=1`。

## 相关资源
- [top.md](top.md) - 键值聚合统计
- [sql.md](sql.md) - SQL聚合分析
- [trace.md](trace.md) - 打印超过阈值的事件与调用栈（过滤器 + `stack`）
