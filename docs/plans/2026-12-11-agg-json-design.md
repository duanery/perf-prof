# agg：--json 输出

Status: Done — implemented in commits 6d89a72 72b6028 (source), ad2fb44 (tests) and the commit of this file (docs)
Date: 2026-12-11
Base: main 4b117d8（agg 见 [2026-12-10-agg-design.md](2026-12-10-agg-design.md)）

## 0 需求（用户，2026-12-11）

1. 加 `--json`，让 agg 可以按 JSON 格式输出。
2. JSON 不仅 agg 会用，`--json` 是通用选项，帮助不能写成 agg 特有的。

## 1 格式

JSON Lines：每个分组一行一个对象，不输出 SQL 行和表格。

```
{"time":"2026-12-11 10:47:52.763356","event":"sched_stat_runtime","comm":"cpptools","count":506,"sum":11452,"min":4,"avg":22,"p50":22,"p95":29,"p99":44,"max":792,"unit":"us"}
```

| 键 | 值 |
|----|----|
| `time` | 本周期的输出时间（与文本输出的时间行同一格式），同一周期的分组相同 |
| `event` | 事件名，不含 sys，即 SQL 的 `FROM` |
| `groupby=` 的表达式 | 分组值：字符串（转义 `"`、`\`、控制字符）或有符号整数；没有 `groupby=` 时不出现 |
| `count` … `max` | 8 个聚合值，无符号整数 |
| `unit` | `alias=`，没有时不出现 |

取舍：

- **每组一行，而不是每周期一个大对象**：agg 可长期运行、按周期输出，按行流式输出可以直接 `| jq`、`| grep`，
  不必等一个周期结束才能解析；每行自带 `time`、`event`，不依赖上下文。
- **分组的键名用 `groupby=` 的表达式**，与表头的分组列标题相同；固定叫 `group` 会丢掉它是什么。
- **单位单独成键 `unit`**，聚合值的键保持 `sum`、`p99` 等不变，脚本不用随 `alias=` 改键名。
- `having=`、`--limit`、`orderby=` 与文本输出相同（行的顺序即排序）。

## 2 模块改动

| 模块 | 改动 | 理由 |
|------|------|------|
| `monitor` | `time_str()`：把 `print_time()` 的时间格式化进缓冲区，`print_time()` 改用它 | JSON 要把时间嵌在值里；同一格式只写一份 |
| `monitor` | 通用的 `env.json` 与 `--json` 选项，帮助不写分析器名 | 其它分析器以后也会输出 JSON；分析器在 argv 里列出 `"json"` 即可使用 |
| `agg` | `--json` 时按行输出对象，argv 加 `"json"` | — |

## 3 内核约束

无。
