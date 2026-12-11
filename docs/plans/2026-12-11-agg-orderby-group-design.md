# agg：orderby 的方向与按分组值排序、SQL 子句的空格写法、having 的 group

Status: Done — implemented in commits 6811de2 (source: tep), 53bbd61 (source: agg), 2fa0e82 (tests) and the commit of this file (docs)
Date: 2026-12-11
Base: main 97c99b3（agg 见 [2026-12-10-agg-design.md](2026-12-10-agg-design.md)）

## 0 需求（用户，2026-12-11）

1. 指定排序方向，并支持按分组值排序。
2. groupby、orderby、having 这 3 个 SQL 子句支持空格，也支持 `=`；`num` 只支持 `=`。
   如 `-e 'sys:name//num=a/groupby=b/orderby group asc/having sum>10/'`。
3. 输出的 SQL 语句写 group 的别名 `b AS group`（讨论中确认：`AS` 在 SELECT 列表，`GROUP BY b` 里不写）。
4. 这 3 个子句使用前缀匹配（否则 `having sum==10` 会被第一个 `=` 拆开）。

加固（讨论中追加）：having 也能用 `group`。

## 1 用法

```
-e 'sys:name//num=EXPR/groupby EXPR/having EXPR/orderby FUNC|group [asc|desc]/'

SELECT agg(num), groupby AS group FROM EVENT WHERE filter
GROUP BY groupby HAVING having ORDER BY orderby [ASC|DESC] LIMIT N
```

- **空格或 `=`**：`groupby=comm`、`groupby comm` 等价；值里可以有 `=`（`having sum==10`）。
- **前缀匹配**：先按关键字（groupby/orderby/having）匹配，再取其后的 `=` 或空格作分隔符，然后才走通用的
  `attr=value` 拆分。其它属性（包括 `num=`）只认 `=`。
- **orderby FUNC [asc|desc]**：FUNC 是 8 个聚合函数之一或 `group`。不写方向时，聚合函数降序（看长尾、看总量），
  `group` 升序（直方图）。`orderby group` 没有 `groupby` 时报错。
- **`groupby AS group` 写在 SELECT 列表**：`AS` 只能给选择列表的列起别名，`GROUP BY b AS group` 不是合法的 SQL；
  别名让 `orderby group`、`having group` 有对应的列，NULL 表示没有 groupby 时的整组。
- **having 的 group**：数值分组键是有符号 `long`；字符串分组键是 char 数组（截断到 255 字节），用
  `strncmp(group,"kworker",7)==0` 等比较。没有 `groupby` 时 `group` 未定义。

取舍：

- **方向默认按 FUNC 区分**：聚合值的默认仍是降序，保持之前的行为；分组值默认升序，直方图从最小的桶读起。
  显式写 `asc`/`desc` 时不区分。
- **having 加 group，而不是让用户改用 `/filter/`**：按 `ksymbol()`、`comm_get()` 分组的键不是事件字段，
  内核过滤器写不出来；直方图按桶范围过滤也只有这里能写。
- **字符串 group 用 char 数组而非指针**：expr 的变量只有声明好的数据区，不允许让用户拿指针解引用；
  定长截断够用，代价是超过 255 字节的键只比较前 255 字节。

## 2 模块改动

| 模块 | 改动 | 理由 |
|------|------|------|
| `tep` | `sql_clause()`：前缀匹配 3 个关键字，空格或 `=` 都可作分隔 | 解析属性，归 tep |
| `monitor` | `-e` 帮助里 3 个属性的写法与 orderby 的取值 | — |
| `agg` | `agg_orderby()` 解析方向与 group；比较函数支持按 group；having 多声明 `group`；SQL 行给分组列加 `AS group` | — |

agg 内部：

- `agg_event.asc` 记录方向，`orderby == NR_AGG` 表示按 group。
- 按 group 排序：字符串 `strcmp()`，数字按有符号比较（与输出一致）。
- `struct agg_values` 末尾加 `group` 联合：`long` 或 `char str[256]`，having 编译时按分组键的类型声明其一，打印前载入。

## 3 内核约束

无。
