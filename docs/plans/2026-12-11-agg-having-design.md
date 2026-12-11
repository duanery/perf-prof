# agg：having= 按聚合值过滤分组

Status: Done — implemented in commits 3c349d2 f62a8ca (source), 6e04186 (tests) and the commit of this file (docs)
Date: 2026-12-11
Base: main 08fe1f0（agg 见 [2026-12-10-agg-design.md](2026-12-10-agg-design.md)）

## 0 需求（用户，2026-12-11）

给 agg 实现一个类似 SQL `HAVING` 的功能。

## 1 用法

```
perf-prof agg -e 'EVENT/filter/num=EXPR/[groupby=EXPR/][having=EXPR/][orderby=FUNC/][alias=str/]' [--limit N]

SELECT agg(num), groupby FROM EVENT WHERE filter GROUP BY groupby HAVING having ORDER BY orderby DESC LIMIT N
```

- `having=EXPR`：C 表达式，变量是一个分组的 8 个聚合值 `count`、`sum`、`min`、`avg`、`p50`、`p95`、`p99`、`max`
  （u64），值为真的分组才输出。例：`having=count>10&&p99>1000`。
- 子句顺序同 SQL：先 HAVING 再 LIMIT，`--limit N` 输出满足 having 的前 N 组。
- 不写 `groupby=` 时，having 过滤整个事件这一组（SQL 允许没有 GROUP BY 的 HAVING）。
- SQL 行按 SQL 的子句顺序输出 `GROUP BY g HAVING h ORDER BY f DESC LIMIT n`。

取舍：

- **变量只有聚合值**。事件字段、`_cpu`、`_pid` 都不是变量（编译时报 undefined variable）：按字段过滤是 WHERE，
  已由 `/filter/` 提供；分组的值本身也是字段的函数，同样在 WHERE 里过滤。不给分组值起变量名，避免与字段名冲突。
- **表达式用现有的 expr 编译器**：声明 8 个 u64 变量（`global_var_declare`，与 `printkey=` 只声明 `key` 同理），
  用 `EXPR_F_NO_SAMPLE_GLO` 去掉 `_cpu`/`_pid`。可以写任意 C 表达式（`&&`、`||`、算术、`p99>avg*10`）。

## 2 模块改动

| 模块 | 改动 | 理由 |
|------|------|------|
| `tep` | 解析 `having=`，只保存字符串 | 变量是 agg 的聚合函数，不是事件字段，tep 不认识；与 `orderby=` 相同 |
| `monitor` | `-e` 帮助里的 `having=EXPR` | — |
| `agg` | init 时编译 having，打印节点前求值 | — |

agg 内部：

- `struct agg_values { u64 v[NR_AGG]; }` 是 having 的数据，变量名取自 `agg_funcs[].name`，与列名、`orderby=` 的取值一致。
- 打印节点时先算出 8 个值（分位缓存在 `latency_node::extra`），`expr_load_data()` + `expr_run()`，为假则跳过，
  不计入 `--limit`。
- 某个事件所有分组都被过滤时，仍输出它的 SQL 行与表头：说明事件有数据、被 HAVING 滤掉了。

## 3 内核约束

无：只在用户态打印时求值。
