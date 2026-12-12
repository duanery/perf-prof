# agg：把 num-dist 改造成分组聚合

Status: Done — implemented in commits a5a0595 e0017cd e17988b 0258d20 (source), 5c1d107 (tests) and the commit of this file (docs)
Date: 2026-12-10
Base: main 1eed490

## 0 背景与已确认（用户，2026-12-10）

1. num-dist 只能按事件统计 `num=EXPR` 的分布（calls/total/min/avg/p99/max），不能分组。改造成按字段分组、
   分组统计 num 的分布，类似一条快速的 SQL 分组分析。
2. 去掉不易理解或不常用的：`--perins`、`--heatmap`、`-g/--call-graph`；`--than` 和 `stack` 属性也去掉
   （超过阈值的事件与栈用 `trace` 加过滤器代替）。功能聚焦于分组与分布。
3. 改名为 `agg`（aggregate），不保留 `num-dist` 别名。
4. 分组用新的事件属性 `groupby=EXPR`，只支持单键；加 `orderby=` 属性和 `--limit N` 选项。
5. 聚合列固定：count、sum、min、avg、p50、p95、p99、max（新增 p50、p95）。
6. 支持多个事件，各自聚合、各自输出。每个事件先输出一行类 SQL 的语句说明聚合参数，下面的表头只写聚合函数名。
   `alias=str` 作为 num 的单位：表头为 `sum(str)`、`p99(str)` 等，`count` 不带单位。
7. agg 的源码改动（改名 + 新功能）作为一个提交。

## 1 用法

```
perf-prof agg -e 'EVENT/filter/num=EXPR/[groupby=EXPR/][orderby=FUNC/][alias=str/]'[,EVENT...] [-i INT] [--limit N]

SELECT agg(num), groupby FROM EVENT WHERE filter GROUP BY groupby ORDER BY orderby DESC LIMIT N
```

- `agg(num)` 代表 8 个聚合函数，即输出的 8 列。`FROM` 后是事件名，不含 sys，与 sql 分析器的表名约定相同。
- `groupby=EXPR`：表达式的值是 `char *`（char 数组字段、字符串字面量、`ksymbol()` / `comm_get()` /
  `syscall_name()` / `exit_reason_str()`）时按字符串分组，否则按数值分组。由表达式编译器在编译期给出类型，
  不需要用户声明。
- `orderby=count|sum|min|avg|p50|p95|p99|max`，降序，默认 sum。不在列表里的值在 init 报错。
- `--limit N`：每个事件、每个周期只输出前 N 组。
- `alias=str`：num 的单位，见上；列宽随单位加宽。SQL 行不输出 `AS`，单位已在表头里。
- 每个 `-i` 周期输出后清零（与 num-dist 相同）。

输出：

```
SELECT agg(runtime/1000), comm FROM sched_stat_runtime WHERE pid>0 GROUP BY comm ORDER BY p99 DESC LIMIT 3
   count          sum(us)      min(us)      avg(us)      p50(us)      p95(us)      p99(us)      max(us) comm
-------- ---------------- ------------ ------------ ------------ ------------ ------------ ------------ ----
     172            44084            1          256           29         1000         1004         1006 claude
```

分组列放在最后：字符串长度不定（`ksymbol()` 可能很长），放在最后不破坏对齐（与 top 的 COMM 列同理）。

实现与本稿的差异：分组列改放在**最前**，与 `multi-trace`、`kvm-exit` 的键列一致；SQL 的 `SELECT` 里
也是 `group` 在前（`SELECT comm AS group, agg(delay)`）。列宽随之记录：初值 `strlen(groupby)`
（不足 20 按 20），每打印一个分组用 `printf()` 的返回值更新最大值，表头与后续各行都用这个宽度。

## 2 模块改动

| 模块 | 改动 | 理由 |
|------|------|------|
| `expr` | `expr_prog.ret_string`：表达式最终类型是否为 `char *` | 编译器已经跟踪 `ty`，只需保存；是通用能力，任何属性都可用 |
| `latency_helpers` | `latency_dist_print_cmp()`：按调用者的比较函数排序输出 | 原来的 `print_sorted()` 只按 sum；比较为相等时按 instance、key 兜底，保证 rblist 不因 `-EEXIST` 丢节点 |
| `tep` | 解析 `groupby=`（编译为 `tp->groupby_prog`）、`orderby=`（只保存字符串） | 与 num=、key= 一样是事件属性；orderby 的取值由 agg 校验，tep 不认识聚合函数 |
| `agg` | 改名、去掉选项、分组/排序/分位/limit | — |
| `monitor` | `env.limit` 与 `--limit` 选项、属性帮助 | — |

agg 内部：

- `latency_dist` 以 `(instance = tp->idx, key = 分组)` 为键，事件之间按 `-e` 顺序，组内按 orderby 降序。
- 字符串分组：值复制进一个 strlist，节点的 key 是 strlist 里字符串的地址；每个周期打印（节点被删除）后清空 strlist。
  表达式返回的字符串指向 prog 的 data 或函数的静态缓冲，下一次 run 就会被覆盖，所以必须复制。
- 分位数缓存在 `latency_node::extra`：排序时比较函数会对同一节点多次取分位，`tdigest_quantile()` 每次都要 merge 与遍历。
- 采样不带 `PERF_SAMPLE_CALLCHAIN`，`stack` 属性在 init 报错。

## 3 内核约束

无新增：只用 perf_event 与 tracepoint（及已有的 BPF 事件源），与 num-dist 相同，v3.10 起可用。

## 4 实现与本稿的差异

- 讨论过程中输出格式改过两次：最初每行带事件名、表头为 `count(num)` 形式；多事件时不直观，改为每个事件一行说明，
  再改为类 SQL 的语句；`alias` 先是 SQL 里的 `AS`，后改为表头里的单位。本稿记录的是最终格式。
- 内存检查：本机 tcmalloc 的固定开销约 7KB（`top` 同样超过 `--memleak-check=2000`），agg 与运行时长无关，不随周期增长。
