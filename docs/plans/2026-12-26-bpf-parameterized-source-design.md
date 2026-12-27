# bpf_event：参数化源

Status: Done — implemented in commits a291db9/f9223b9/83aa08f/2631976, plus the docs commit that records this status
Date: 2026-12-26
修订：
- 同日：`ops` 表示事件源，回调参数改为 `ev`。
- 完整性审查后：`tp->name` 只保留括号前的名字；参数拆分后去掉前后空格；补全调用点、释放路径、打印路径和 demo 采样。
- 2026-12-27：`ops->new` 的返回值不再称作事件，只表述为与对应的那一个 `struct bpf_event` 一一对应。
- 2026-12-27：bpf事件对应 `struct bpf_event`，bpf事件源对应 `struct bpf_event_source`，二者都是 perf-prof 内部、对外不透明的结构体。事件模块对应 `.c` 文件，可以定义 `bpf_event_ops` 并注册。凡是涉及 `ops->new` 的返回值，都写成由事件模块自己管理的对象。
- 2026-12-28：术语简化。bpf事件后面都称为事件，bpf事件源都称为事件源。
Base: main 0c2bc7e
相关：[modules.md](../modules.md)、[kernel_dependencies.md](../kernel_dependencies.md)、
[2026-11-24-bpf-event-source-design.md](2026-11-24-bpf-event-source-design.md)、
[2026-12-19-bpf-iter-event-source-design.md](2026-12-19-bpf-iter-event-source-design.md)

## 术语

- **事件**：perf-prof 内部的 `struct bpf_event`。命令行每使用一次 `bpf:xxx` 或 `bpf:xxx(...)`，框架创建一个事件。这个结构体对外不透明。
- **事件源**：perf-prof 内部的 `struct bpf_event_source`。每个 `bpf:xxx` 名字在进程里对应一份事件源，随进程存在。这个结构体对外不透明。
- **事件模块**：实现用户态回调的 `.c` 文件，例如 `src/bpf-skel/funclat_demo.c`、`src/bpf-skel/sched_rundelay.c`。事件模块可以定义 `struct bpf_event_ops`，并用 `BPF_EVENT_OPS()` 注册。没有用户态回调的事件源可以没有事件模块。事件模块看不到 `struct bpf_event`，也看不到 `struct bpf_event_source`。
- **`ops->new` 的返回值**：由事件模块自己管理的对象。框架保存这个指针，并在后续回调里作为 `ev` 传回事件模块。这个返回值与对应的那一个事件一一对应。

树外的 `xxx.event.so` 按既有文档称为模块。本稿里的事件模块指 `.c` 文件。

## 0 已确认

1. 语法：`bpf:name(arg1,arg2)/filter/ATTR/`。现有 `next_sep()` 已跳过括号和引号，参数里的逗号不会拆开事件列表，括号里的 `/` 不会被当成过滤槽。
2. 源参数不进入通用 ATTR。`/filter/` 仍是事件过滤表达式。
3. 框架只把括号内的字符串 `arg1,arg2` 按逗号拆成 `argc`、`argv`，交给事件模块。`argv` 如何解析完全由事件模块决定。框架不维护参数表，不解释参数名、类型和必填。
4. 事件模块对应 `.c` 文件，可以定义 `bpf_event_ops` 并注册。事件源对应内部的 `struct bpf_event_source`。一个事件源在进程里只注册一份。同一个事件源可以在一条命令里使用多次，例如同时写 `bpf:funclat_demo(vfs_read)` 和 `bpf:funclat_demo(vfs_write)`。
5. 命令行每使用一次事件源，`bpf_event_new()` 就创建一个事件，也就是一个 `struct bpf_event`。这个对象保存事件源、scope、输出 evsel、启动后的 skeleton，以及 `ops->new` 的返回值。`struct bpf_event` 和 `struct bpf_event_source` 都是 perf-prof 内部的，对外不透明。事件模块看不到这两个结构体。
6. 有 `ops->new` 时，框架在创建这个事件的过程中调用一次 `ops->new(argc, argv)`。成功时，返回由事件模块自己管理的对象。这个返回值与该事件一一对应：框架把返回值存进这个 `struct bpf_event`，后续回调再把同一个指针作为 `ev` 传回事件模块。参数不够或不符合要求时返回 NULL，由事件模块报错。
7. `ops->new` 返回的对象，其结构体完全由事件模块自己管理。框架只保存这个指针，不解释它。
8. 后续回调把这个指针作为第一个参数传回事件模块，参数名为 `ev`。`prepare` 与 `attach` 另外传入 skeleton。没有 `ops->new` 的事件源，`ev` 为 NULL。
9. 不再提供 `bpf_event_skel()`、`bpf_event_set_priv()`、`bpf_event_priv()`。
10. 事件模块提供帮助，说明有哪些参数、如何使用。
11. 同一事件源、不同实参，框架会分别创建不同的事件。每一次 `ops->new` 的返回值只对应其中那一个事件。事件模块不能把这个返回值写进进程级全局变量。
12. 事件模块自己创建的对象由事件模块自己销毁，例如 `attach` 里手动挂上的 `bpf_link`。这些 link 放在 `ops->new` 返回的、由事件模块自己管理的对象里，在 `release` 时释放。
13. 第一期做通用框架，并用 `bpf:funclat_demo` 演示。
14. `tp->name` 只保留括号前的名字，例如 `funclat_demo`。python handler、sql 表名、打印前缀继续用今天的 `tp->name`，不必为括号另做合法化。同一命令里两个同名事件用 `alias=` 区分。
15. 参数按逗号拆开后，去掉每个 `argv` 前后的空格和制表符。引号内的空白保留。

## 1 问题

现有 `bpf:xxx` 的挂载点写死在 `.bpf.c` 的 `SEC()` 里。同一个分析形态要换一个函数，只能再写一个 `.bpf.c`。

现有 `ops->print` 只挂在事件源上。`tp_print_event()` 和 `bpf-print` 的多事件路径调用 `bpf_event_source_print(tp->bpf_src, ...)`，打印时只能拿到事件源，拿不到这一次使用的参数。同一事件源写两次、参数不同时，打印无法区分。

## 2 目标与非目标

### 目标

- 用法是 `-e bpf:name(...)`。字段、`/EXPR/`、`help`、`list`、`trace` / `top` / `multi-trace` / `python` / `sql` 继续把事件当作 tp。
- 框架把括号内容拆成 `argc`、`argv`，并去掉每个参数前后的空白，再调用事件模块的 `new`。
- 有 `ops->new` 时，事件模块返回自己管理的对象。这个返回值与即将创建的那一个事件一一对应。参数不合法时返回 NULL。
- 事件模块提供参数帮助。`help` 打印这段说明和事件字段。
- `tp->name` 保持括号前的名字，python 与 sql 按今天的规则处理。
- 框架保留现有默认挂载。事件模块用 `prepare` 设置目标，用可选的 `attach` 补挂 skeleton 不会自动挂上的程序。
- 用 `bpf:funclat_demo` 演示参数、`ops->new` 返回的由事件模块自己管理的对象、函数耗时、attach 与 release。

### 非目标

- 框架侧的参数表、参数类型检查、位置参数与具名参数的统一解释。
- 向事件模块暴露框架内部对象，或提供 skel / priv 访问函数。`struct bpf_event` 与 `struct bpf_event_source` 继续对外不透明。
- 用户态函数、一次挂一批函数、通配、`kprobe.multi`。
- 聚合事件、变长字段、样本注入。
- 把源参数做成通用 ATTR。
- 运行期改参数或重新挂载。
- iterator 事件源提供 `ops->new` 或 `ops->attach`。本期在 `bpf_event_new()` 拒绝。
- 把括号和参数写进 `tp->name`。

## 3 现状

### 3.1 事件语法

```
sys:name[/filter/ATTR/ATTR/.../]
bpf:name[/filter/ATTR/ATTR/.../]
```

`parse_event_head()` 用 `bpf:` 之后、第一个 `/` 之前的整段去 `bpf_event_source_find()`。`next_sep()` 跳过引号和成对括号。因此今天查找 `bpf:funclat_demo(vfs_read)` 会把括号算进名字，查找失败。

### 3.2 事件源与事件

- 事件模块的用户态配置只有 `ops->prepare(s, scope)`，在每次 open 之后、load 之前调用。过滤器回退会销毁 skeleton 再 open，并再次调用 `prepare`。
- `ops->print(data, size)` 与 `ops->print_row(data, size, row)` 只接收采样数据，拿不到这一次使用的参数。
- 普通事件源在 load 并绑定输出之后调用 `skel->attach()`。iterator 事件源走 `bpf_event_attach_iter()`。
- `help` 只调用 `tp_list_new()`，然后 `bpf_event_source_help()`，不调用 `bpf_event_new()`。
- `list` 只取事件源名字。
- 外部模块只包含 `src/bpf_event.h`。当前 `BPF_EVENT_ABI` 为 2。`struct bpf_event` 与 `struct bpf_event_source` 在这个头文件里只有不透明声明。
- 现有 `bpf_event_skel()` 返回框架保存在事件上的 skeleton。本次设计不再把它交给事件模块。
- `tp->name` 被打印前缀、help 首行、python handler、sql 表名使用。python 只把 `-`、`.`、`:` 换成 `_`。sql 直接把 `tp->alias ? : tp->name` 当作表名。

### 3.3 libbpf 挂载

已在本仓库 `lib/bpf/libbpf.c` 核对：

- `bpf_program__set_attach_target()` 在对象已 load 时返回 `-EINVAL`。
- 仅有 `SEC("fentry")`、没有 `/` 目标时，load 路径返回 `-EINVAL`。
- `attach_kprobe()` 在 section 恰好为 `kprobe` 或 `kretprobe` 时直接返回 0，不挂载。
- 手动 `bpf_program__attach_kprobe()` 得到的 link 不在 skeleton 的 `links` 里，`destroy` 不会拆除它。
- `bpf_program__attach_kprobe_opts()` 优先走 perf kprobe PMU；没有该 PMU 时退回 tracefs 的 `kprobe_events`。

## 4 使用者

| 使用者 | 用到什么 |
|---|---|
| `src/tep.c` | 解析事件串、保存括号原文、为这一次使用创建事件、打印 |
| `src/bpf_event.c` | 创建事件、拆 `argv`、去空白、调用事件模块的 ops、默认挂载、help、扫描裸 kprobe section |
| `src/help.c` | 打印事件源帮助，不调用 `ops->new`，也不创建事件 |
| `src/bpf_print.c` | 打印事件 |
| `src/list.c` | 列出 `bpf:name` |
| `src/python.c` / `src/sqlite/perf_tp.c` | 继续用 `tp->name` 或 `alias=` 生成 handler 名和表名 |
| 已有事件模块的 `.c` | `prepare` / `print` / `print_row` 改签名，行为不变 |

已有事件模块包括 `src/bpf-skel/sched_rundelay.c`、`src/bpf-skel/iter_demo.c`、`src/bpf_kvm_exit.c`、`tests/bpf-event/ext_switch.c`。

本期示例是 `bpf:funclat_demo`。

约束：

- 改 `bpf_event_ops` 后，`BPF_EVENT_ABI` 从 2 升到 3。
- `help` 不调用 `ops->new`，也不创建事件。因此参数帮助必须能在不调用 `new` 的情况下打印。
- 框架不替事件模块选择 fentry 还是 kprobe。
- demo 使用 kprobe，可在 5.4 开发机上运行。

## 5 分层

| 层 | 位置 | 职责 | 不管 |
|---|---|---|---|
| 事件源的 BPF 程序 | `xxx.bpf.c` | 按已经设置的目标产生采样 | 参数字符串、命令行语法 |
| 事件模块 | `xxx.c` | 定义并注册 `bpf_event_ops`；在 `new` 里解析 `argv` 并分配自己管理的对象；后续回调使用这个返回值；提供参数帮助；在 `release` 时销毁这个对象 | 何时调用这些回调；括号原文如何拆分和去空白；事件的创建 |
| bpf_event 框架 | `src/bpf_event.c/h` | 持有事件源和事件；把括号原文拆成 `argc`、`argv` 并去掉前后空白；调用 `ops->new`；把返回值存进对应的事件；在固定时机把该指针和 skeleton 传给回调；`help` 时打印参数说明；扫描需要手动挂载的程序 | `struct tp`、`-e` 整串的切分、`argv` 的含义、`ops->new` 返回对象的结构 |
| tep 适配 | `src/tep.c` | 拆出事件源名字和括号原文；`tp->name` 只保留括号前的名字；打印时把这一次使用对应的事件交给打印接口 | `argv` 如何解析、`ops->new` 返回对象的结构 |
| 分析器 | trace / top / bpf-print / python / sql 等 | 经 tp 打印或按 `tp->name` 访问 | BPF 参数 |

对应关系：

- 事件对应 `struct bpf_event`。事件源对应 `struct bpf_event_source`。这两个结构体都是 perf-prof 内部的，对外不透明。
- 事件模块对应 `.c` 文件，可以定义 `bpf_event_ops` 并注册。一个事件源在进程里只有一份。
- 命令行每使用一次事件源，框架就创建一个事件。它保存事件源、scope、输出 evsel、启动后的 skeleton，以及 `ops->new` 的返回值。事件模块看不到 `struct bpf_event`，也看不到 `struct bpf_event_source`。本稿不改这两个内部类型名，`src/tep.c` 已经按这些名字使用它们。
- 有 `ops->new` 时，返回值是由事件模块自己管理的对象，并与这一个事件一一对应。返回对象的结构体由事件模块定义。框架只把该指针存进对应的事件，并在回调时作为 `void *ev` 传回事件模块。
- 没有 `ops->new` 时，框架不调用 `new`。这时事件上保存的指针为 NULL，回调收到的 `ev` 也是 NULL。
- 事件模块回调里的 `void *ev` 是 `ops->new` 的返回值，也就是事件模块自己管理的对象。框架打印接口里的 `struct bpf_event *` 是框架为这一次使用创建的事件。

## 6 原则

1. 框架只拆 `argc`、`argv`，并去掉每个参数前后的空白，不解释参数。
2. 有 `ops->new` 时，事件模块的 `new` 分配自己管理的对象并返回。该返回值与即将创建的那一个事件一一对应。
3. 后续回调的第一个参数就是这个返回值，名为 `ev`。
4. skeleton 由框架在 `prepare` 和 `attach` 时直接传入。
5. 参数帮助由事件模块提供。
6. 框架保留默认挂载。
7. 谁创建，谁销毁。事件模块在 `release` 里销毁 `ops->new` 返回的、由事件模块自己管理的对象，以及该对象里自己创建的 link。
8. `tp->name` 只保留括号前的名字，python 与 sql 沿用今天的规则。

## 7 设计

### 7.1 语法

```
bpf:name[(arg[,arg...])][/filter[/ATTR...]/]
```

- 没有 `ops->new` 的事件源保持今天的 `bpf:name`。给它加括号，在 `tp_list_new()` 报错。
- 有 `ops->new` 的事件源可以写 `bpf:name`、`bpf:name()` 或 `bpf:name(arg,...)`。是否接受空参数，由事件模块在 `new` 里决定。`help` 不调用 `new`，因此 `bpf:name help` 与 `bpf:name() help` 都能打印帮助。
- 括号不配对、未知事件源：在 `tp_list_new()` 报错。
- 参数不合法：`ops->new` 返回 NULL，`bpf_event_new()` 失败。
- 值含逗号时加引号。框架按逗号拆分时跳过引号，但不剥掉引号，也不解释 `=`。
- 查找事件源和 matcher 只用括号前的名字。
- `tp->name` 只保留括号前的名字，例如 `funclat_demo`。括号原文另存在 tp 上，只交给 `bpf_event_new()`。
- python handler 名与 sql 表名继续用 `tp->alias ? : tp->name`。同一命令里两个同名事件用 `alias=` 区分。
- `list` 与补全仍列出 `bpf:name`。

```
perf-prof trace -e 'bpf:funclat_demo(vfs_read)/'
perf-prof trace -e 'bpf:funclat_demo(vfs_read, 10000)/lat>10000/'
perf-prof trace -e bpf:funclat_demo help
perf-prof sql -e 'bpf:funclat_demo(vfs_read)//alias=readlat/' ...
```

### 7.2 解析与拆参数

`parse_event_head()` 在 `bpf:` 之后：

1. 用 `next_sep()` 找到过滤槽的 `/`。
2. 若名字后紧跟 `(`，名字是 `(` 之前的部分，括号原文是配对 `)` 之内的部分；`)` 必须落在过滤槽之前。
3. 用括号前的名字调用 `bpf_event_source_find()`。

`tp_list_new()` 把括号前的名字写入 `tp->name`，把括号原文复制到 tp。没有括号时原文为 NULL。`help` 停在这一步。

`bpf_event_new()` 才拆参数并调用 `ops->new`：

1. 把括号原文复制一份。没有括号，或原文为空，`argc` 为 0。
2. 用 `next_sep()` 按逗号切开。`next_sep()` 跳过引号，所以 `"a,b"` 仍是一个参数。
3. 去掉每个参数前后的空格和制表符。引号内的空白保留。`" a,b "` 去掉外侧空白后仍是 `" a,b "`。
4. 调用 `ops->new(argc, argv)`。切开后的字符串只在这次调用期间有效。事件模块要保留的内容自己复制进 `ops->new` 返回的、由事件模块自己管理的对象。

`bpf:name( vfs_read , 10000 )` 得到 `argc` 为 2，`argv` 为 `vfs_read` 与 `10000`。
`bpf:name( )` 得到 `argc` 为 1，`argv[0]` 为空串。

### 7.3 ops->new

```c
void *(*new)(int argc, char **argv);
```

- 在 `bpf_event_new()` 里调用，早于 open、load 和 attach。此时还没有 skeleton。`tp_list_new()` 与 `help` 不调用它。
- 成功时返回由事件模块自己管理的对象。该返回值与这个事件一一对应。框架只把这个指针存进该 `struct bpf_event`。
- 失败时返回 NULL。事件模块自己打印原因。框架不调用 `release`，因为没有返回值可释放，这时也还没有创建事件。事件模块若在失败前已经分配了内存，自己释放。
- 没有 `ops->new` 却带了括号：`tp_list_new()` 报错。
- 有 `ops->new`：无论有没有括号都调用它。
- 有 `ops->new` 的事件模块必须同时提供 `release` 和 `args_help`。缺任一，`bpf_event_new()` 失败并报错。
- iterator 事件源若提供了 `ops->new` 或 `ops->attach`，`bpf_event_new()` 失败并报错。

### 7.4 参数帮助

```c
const char *args_help;
```

`bpf_event_source_help()` 在描述和字段之前打印这段文字。没有 `ops->new` 且 `args_help` 为 NULL 时不打印。

### 7.5 后续回调

```c
int (*prepare)(void *ev, void *s, const struct bpf_event_scope *scope);
int (*attach)(void *ev, void *s);
void (*print)(void *ev, const void *data, int size);
void (*print_row)(void *ev, const void *data, int size, uint64_t row);
void (*release)(void *ev);
```

- `ev` 是 `ops->new` 为当前事件返回的指针，也就是由事件模块自己管理的对象。该指针与这个事件一一对应。没有 `ops->new` 的事件源，`ev` 为 NULL。已有事件模块忽略这个参数。
- `s` 是这次 open 得到的 skeleton，事件模块转为 `struct xxx_bpf *`。
- `prepare`：每次 open 之后、load 之前调用。返回 0 继续；`-EOPNOTSUPP` 表示不能服务这个 scope；其它负值失败。过滤器回退会再次 open，并用同一个 `ev` 再调用一次。
- `attach`：默认挂载成功之后调用。`s` 仍是当前 skeleton。返回 0 成功，负值失败。
- `print` / `print_row`：运行期调用。此时不传 skeleton。打印需要的内容已经在 `ops->new` 返回的、由事件模块自己管理的对象里，或已经写进采样。
- `release`：销毁 `ops->new` 返回的、由事件模块自己管理的对象，以及该对象里的 link。框架每个成功的 `new` 只调用一次 `release`。`release` 必须能处理 link 从未创建的情况。`release` 之后框架不再使用这个指针。

### 7.6 挂载

框架在 load 并绑定输出之后，仍先走现有默认挂载。`ops->attach` 只补挂 skeleton 不会自动挂上的程序。

load 成功之后，框架扫描该对象的程序。若存在 section 恰好为 `kprobe` 或 `kretprobe` 的程序，而事件模块没有 `ops->attach`，启动失败并报错。

`attach` 中途失败时，事件模块在返回负值之前销毁这次已经创建的 link。`ops->new` 返回的、由事件模块自己管理的对象本身留到 `release` 再销毁。

fentry/fexit 的目标由 `prepare` 在 load 前设置。函数名从 `ops->new` 返回的、由事件模块自己管理的对象读取。

### 7.7 打印

三处调用都改到带事件的接口：

- `tp_print_event()`：`bpf_event_print(tp->bpf, data, size)`。
- `bpf-print` 多事件路径：先打印 `tp->name` 前缀，再 `bpf_event_print(tp->bpf, data, size)`。
- `bpf-print` 单事件路径：继续 `bpf_event_print_row(tp->bpf, data, size)`。

`bpf_event_print()` 与 `bpf_event_print_row()` 取出保存在该事件上的 `ops->new` 返回值，再调用 `ops->print` 或 `ops->print_row`。没有自定义打印时，仍按 BTF 通用打印。

`bpf_event_source_print()` 留给只持有事件源、没有事件的路径。这时没有调用过 `ops->new`，传给 `ops->print` 的 `ev` 为 NULL。采样打印不再走它。

打印前缀里的事件名仍是 `tp->name`，即括号前的名字。两个不同参数的事件若要在前缀上区分，使用 `alias=`。函数名由事件模块自己的 `print` 打出，或写进采样字段。

### 7.8 释放

- `ops->new` 失败：没有返回值，不调用 `release`，也不创建事件。
- `ops->new` 成功之后，若分配事件失败，调用 `release` 销毁该返回值，也就是销毁事件模块自己管理的那个对象。
- 若事件已经分配、后续步骤失败，先调用 `release` 销毁该返回值，再释放这个事件。
- 计数模式等检查发生在调用 `ops->new` 之前。这些检查失败时不会调用 `new`，也不会调用 `release`。
- `bpf_event_start()` 在 load、默认挂载或 `ops->attach` 失败：销毁当前 skeleton。`ops->new` 的返回值留到 `bpf_event_free()`。
- `bpf_event_free()`：若该事件上存有 `ops->new` 的返回值，先调用 `release`；再销毁仍在的 skeleton；再释放这个事件。从未 start 成功、skeleton 为空时，仍然 `release`。
- 过滤器回退只销毁并重新 open skeleton，不调用 `release`。同一个 `ops->new` 返回值再次进入 `prepare`，因为它仍然对应这一个事件。

## 8 接口稿

```c
struct bpf_event_ops {
    /*
     * Allocate the object that the event module manages for one
     * struct bpf_event. The framework creates one struct bpf_event
     * for each selection of this source. If this member is set, the
     * framework calls new() once while creating that struct bpf_event.
     * The returned pointer corresponds one-to-one with that
     * struct bpf_event. The framework stores the pointer on the
     * struct bpf_event and passes the same pointer back as @ev.
     * The event module defines the structure of the returned object
     * and manages that object itself. struct bpf_event and
     * struct bpf_event_source stay internal to perf-prof.
     * @argv is valid only during this call; each argument has had leading
     * and trailing blanks removed. Success returns that object. Failure
     * returns NULL; the event module prints why.
     * NULL: this source does not take parenthesized arguments.
     */
    void *(*new)(int argc, char **argv);
    /*
     * Configure the opened skeleton for @scope, after every open and before
     * load. @ev is the pointer that new() returned for the struct bpf_event
     * now being started, or NULL if the source has no new(). @s is what
     * open() returned. Return 0 to go on; -EOPNOTSUPP when this scope
     * cannot be served; any other negative value on failure.
     */
    int (*prepare)(void *ev, void *s, const struct bpf_event_scope *scope);
    /*
     * Attach programs that skeleton auto-attach leaves alone, after the
     * default attach. @ev is the pointer that new() returned for the
     * struct bpf_event now being started, or NULL if the source has no
     * new(). Return 0 or a negative value. On failure, destroy links
     * created in this call before returning.
     */
    int (*attach)(void *ev, void *s);
    /*
     * Print one sample on a line the caller has already prefixed, ending
     * with a newline. @ev is the pointer that new() returned for the
     * struct bpf_event that produced this sample, or NULL if the source
     * has no new(). NULL callback: print from BTF.
     */
    void (*print)(void *ev, const void *data, int size);
    /*
     * Print one sample in the simple format. @ev is the pointer that
     * new() returned for the struct bpf_event that produced this sample,
     * or NULL if the source has no new(). @row is the 0-based row.
     * NULL: fall back to print() or BTF printing.
     */
    void (*print_row)(void *ev, const void *data, int size, uint64_t row);
    /*
     * Destroy @ev and the objects it owns. @ev is the pointer that new()
     * returned for the struct bpf_event now being freed. Called once for
     * each successful new(). Must tolerate links that were never created.
     * The framework destroys the skeleton afterwards.
     */
    void (*release)(void *ev);
    /* Parameter help. Required when new is set. */
    const char *args_help;
};

struct bpf_event_config {
    struct bpf_event_scope scope;
    uint64_t period;
    const char *arg_text;   /* text inside the parentheses; NULL if none */
};

/* Framework-internal. @ev is the struct bpf_event for this selection,
 * not the pointer returned by ops->new(). These functions take that
 * returned pointer from the struct bpf_event and pass it to the event
 * module callbacks. */
void bpf_event_print(struct bpf_event *ev, const void *data, int size);
void bpf_event_print_row(struct bpf_event *ev, const void *data, int size);
```

`CONFIG_LIBBPF` 关闭时，头文件里这些接口继续提供桩。`bpf_event_print()` 的桩与现有 `bpf_event_print_row()` 一样为空操作。

不再提供：

```c
bpf_event_skel();
bpf_event_set_priv();
bpf_event_priv();
```

已有的 `prepare` / `print` / `print_row` 全部改成上面的签名。`src/bpf_event.h` 仍是外部模块唯一包含的头文件。

### 生命周期

```
help: tp_list_new 拆出名字和括号原文 → 打印 args_help 和字段。不调用 new
解析: parse_event_head 用括号前的名字查找事件源
      tp->name = 括号前的名字
      tp 保存括号原文
创建: bpf_event_new
      按逗号拆成 argc/argv，去掉前后空白
      src_ev = ops->new(argc, argv)
      new 返回 NULL 则创建失败
      分配 struct bpf_event；失败则 release(src_ev)
      把 src_ev 存进这个 struct bpf_event
      src_ev 是事件模块自己管理的对象，与这个 struct bpf_event 一一对应
      其后步骤失败则 release(src_ev)，再释放这个 struct bpf_event
启动: open → filter → prepare(src_ev, s, scope) → load
      → 扫描裸 kprobe/kretprobe section
      → bind outputs → 默认挂载 → attach(src_ev, s)
      启动失败则销毁 skeleton，src_ev 留到 free
运行: bpf_event_print(struct bpf_event) → print(src_ev, data, size)
      或 bpf_event_print_row(struct bpf_event) → print_row(src_ev, ...)
释放: release(src_ev) → 框架销毁 skeleton → 释放 struct bpf_event
```

参数原文来自命令行括号。`bpf_event_new()` 调用 `ops->new` 后，把返回值存进对应的事件。`help` 不调用 `new`，也不需要这个结果。

### 状态表

| 状态 | 内部表示 | 含义 | 何时变化 | 谁查询 |
|---|---|---|---|---|
| 括号原文 | tp 上的字符串 | 尚未拆分的参数原文 | `tp_list_new` 写入，`tp_list_free` 释放 | 仅 `bpf_event_new` |
| argc/argv | 创建过程中的临时数组 | 按逗号拆开并去掉前后空白的参数 | 只在 `new` 期间存在 | 仅 `ops->new` |
| 事件 | 框架为这一次使用创建的 `struct bpf_event` | 保存事件源、scope、evsel、skeleton，以及 `ops->new` 的返回值 | `bpf_event_new()` 创建，`bpf_event_free()` 释放 | 框架与 tep；事件模块看不到 |
| 事件源 | 框架注册的 `struct bpf_event_source` | 一个 `bpf:xxx` 名字对应的源，随进程存在 | 注册时创建，进程退出时释放 | 框架与 tep；事件模块看不到 |
| `ops->new` 的返回值 | 框架保存在该事件上的指针 | 由事件模块自己管理的对象，与这一个事件一一对应 | new 成功时写入，release 之后不再使用 | 框架在调用回调时作为 `ev` 传回事件模块 |
| 返回对象的内容 | 事件模块自己的结构体 | 解析后的参数、link 等 | 由事件模块在 new、attach、release 中维护 | 仅事件模块 |
| `tp->name` | 括号前的名字 | python、sql、打印前缀使用的事件名 | `tp_list_new` 写入 | tep、分析器、python、sql |

### 调用方伪代码

`tp_list_new()`：

```
parse_event_head: 名字 = 括号前，原文 = 括号内
src = bpf_event_source_find(名字)
tp->name = 名字
tp 保存原文
若有括号且源没有 ops->new：报错
```

`help`：

```
tp_list_new
bpf_event_source_help(tp->bpf_src)   // 打印 args_help，不调用 new
```

`tp_evsel_new()`：

```
config.arg_text = tp 上的括号原文
tp->bpf = bpf_event_new(tp->bpf_src, &config, ...)
```

`tp_print_event()` / `bpf-print`：

```
bpf_event_print(tp->bpf, data, size)
或 bpf_event_print_row(tp->bpf, data, size)
```

已有事件模块：

```
prepare(ev, s, scope) { 忽略 ev；按今天的方式设置 skeleton }
print(ev, data, size) { 忽略 ev；按今天的方式打印 }
```

未来使用者 `bpf:funclat_demo` 换成 uprobe 时，仍用同一套 `new` / `prepare` / `attach` / `release`，接口不用改。uprobe 的 link 放进 `ops->new` 返回的、由事件模块自己管理的对象，在 `release` 里销毁。

### funclat_demo

`bpf:funclat_demo` 测量一个内核函数的调用耗时。

- `argv[0]`：函数名，必填。
- `argv[1]`：可选，最小耗时，单位 ns。省略时为 0。

采样结构和 `ops->new` 返回的、由事件模块自己管理的对象使用不同的结构体名：

```c
struct funclat_demo_sample {
    char func[32];
    unsigned long long lat;
    unsigned int pid;
};

struct funclat_demo_event {
    char *func;
    uint64_t min_ns;
    struct bpf_link *entry;
    struct bpf_link *exit;
};
```

配对：入口按当前 pid 把开始时间写入 hash map；返回时取出并删除，计算耗时。小于 `min_ns` 的调用不输出。输出时把函数名从 rodata 拷进 `sample.func`。同一线程上的嵌套调用会覆盖入口时间，demo 接受这个限制。

`prepare` 把 `min_ns` 和函数名写入 rodata。`print` 从采样里打印 `func` 与 `lat`。因此即使 `tp->name` 都是 `funclat_demo`，两次参数不同的使用仍能打出各自的函数名。

```c
static void *funclat_demo_new(int argc, char **argv)
{
    struct funclat_demo_event *ev;

    if (argc < 1 || !argv[0][0]) {
        fprintf(stderr, "bpf:funclat_demo: need a function name\n");
        return NULL;
    }
    if (argc > 2) {
        fprintf(stderr, "bpf:funclat_demo: usage: func[,min_ns]\n");
        return NULL;
    }
    ev = calloc(1, sizeof(*ev));
    if (!ev)
        return NULL;
    ev->func = strdup(argv[0]);
    if (!ev->func) {
        free(ev);
        return NULL;
    }
    if (argc == 2)
        ev->min_ns = strtoull(argv[1], NULL, 0);
    return ev;
}

static int funclat_demo_prepare(void *ev, void *s,
                                const struct bpf_event_scope *scope)
{
    struct funclat_demo_event *demo = ev;
    struct funclat_demo_bpf *obj = s;

    obj->rodata->min_ns = demo->min_ns;
    strncpy((char *)obj->rodata->func, demo->func, sizeof(obj->rodata->func) - 1);
    return 0;
}

static void funclat_demo_print(void *ev, const void *data, int size)
{
    const struct funclat_demo_sample *sample = data;

    (void)ev;
    if (size < (int)sizeof(*sample)) {
        printf("\n");
        return;
    }
    printf("func=%.*s lat=%llu pid=%u\n",
           (int)strnlen(sample->func, sizeof(sample->func)), sample->func,
           sample->lat, sample->pid);
}

static int funclat_demo_attach(void *ev, void *s)
{
    struct funclat_demo_event *demo = ev;
    struct funclat_demo_bpf *obj = s;

    demo->entry = bpf_program__attach_kprobe(obj->progs.entry, false, demo->func);
    if (!demo->entry)
        return -1;
    demo->exit = bpf_program__attach_kprobe(obj->progs.exit, true, demo->func);
    if (!demo->exit) {
        bpf_link__destroy(demo->entry);
        demo->entry = NULL;
        return -1;
    }
    return 0;
}

static void funclat_demo_release(void *ev)
{
    struct funclat_demo_event *demo = ev;

    if (demo->entry)
        bpf_link__destroy(demo->entry);
    if (demo->exit)
        bpf_link__destroy(demo->exit);
    free(demo->func);
    free(demo);
}
```

帮助文字：

```
args: func[,min_ns]
  func     kernel function to trace
  min_ns   optional minimum latency in ns; default 0
usage: bpf:funclat_demo(vfs_read) or bpf:funclat_demo(vfs_read, 10000)
```

```
perf-prof trace -e 'bpf:funclat_demo(vfs_read)/' -N 5
perf-prof trace -e 'bpf:funclat_demo(vfs_read, 10000)/'
perf-prof trace -e 'bpf:funclat_demo(vfs_read),bpf:funclat_demo(vfs_write)/' -N 6
```

第三条命令的打印前缀都是 `bpf:funclat_demo`，行内的 `func=` 分别是 `vfs_read` 与 `vfs_write`。

## 9 内核与 libbpf 约束

| 约束 | 出处 | 核实 | 不成立时 |
|---|---|---|---|
| `SEC("kprobe")` / `SEC("kretprobe")` 不自动挂载，且返回 0 | 本仓库 `lib/bpf/libbpf.c` `attach_kprobe()` | 已核对本仓库源码 | 必须由 `ops->attach` 补挂；没有 `ops->attach` 时框架启动失败 |
| 手动 attach 的 link 不在 skeleton 的 `links` 里 | `bpf_object__destroy_skeleton()` | 已核对本仓库源码 | 事件模块不在 `release` 里销毁就会泄漏 |
| 过滤器回退会销毁 skeleton 再 open | `bpf_event_load()` | 已核对本仓库源码 | `prepare` 必须用同一个 `ops->new` 返回值重做，因为该返回值仍对应这一个事件 |
| `next_sep()` 跳过引号和括号 | `src/tep.c` | 已核对本仓库源码 | 参数里的逗号会拆开事件列表 |
| BPF 程序可以挂到 kprobe | `2541517c32be` ("tracing, perf: Implement BPF programs attached to kprobes"), in v4.1 | 已在 `/root/linux` 用 `git tag --contains` 核实；v3.10 没有该能力 | attach 失败。事件源本身还要求 v5.2 与内核 BTF，v3.10 上本来就不能用 |
| perf kprobe PMU | `e12f03d7031a` ("perf/core: Implement the 'perf_kprobe' PMU"), in v4.17 | 已登记在 [kernel_dependencies.md](../kernel_dependencies.md) | libbpf 退回 tracefs `kprobe_events` |

实现 demo 时，在 attach 处写 `Kernel constraint:` 注释，并登记到 `docs/kernel_dependencies.md`。

## 10 测试要点

1. 无 `ops->new` 的事件源继续接受 `bpf:name`，拒绝 `bpf:name()`。
2. `help` 打印 `args_help`，不要求参数合法。`bpf:funclat_demo help` 与带括号的 help 都能打印。
3. `funclat_demo` 缺函数名、参数过多时创建失败，并看到事件模块给出的原因。
4. 同一命令里两个事件参数不同，打印前缀可以同为 `bpf:funclat_demo`，行内函数名分别是各自的参数。
5. 带引号的逗号不会被拆成两个参数。
6. 参数前后的空格被去掉：`bpf:funclat_demo( vfs_read , 10000 )` 能创建成功。
7. 已有事件模块在改签名后行为不变。
8. `funclat_demo` 能输出耗时。命令退出后没有残留的 kprobe。
9. 外部模块按新 ABI 编译后能加载；旧 ABI 模块被拒绝。
10. `tp->name` 为 `funclat_demo`。python handler 与 sql 表名按这个名字生成；需要区分时使用 `alias=`。

## 11 文档同步

框架落地时，文档单独提交。本次只改本稿。落地时至少同步：

- `src/monitor.h` 的 `EVENT_HELP`
- `docs/main_options.md`、`docs/tool_usage.md`
- `docs/modules.md`
- `docs/kernel_dependencies.md`
- `README.md`、`README_CN.md`
- `skills/perf-prof/SKILL.md` 及事件相关说明
- `docs/index.html` 与框架图（若事件语法对外可见）

## 12 扩展点

- 事件模块可以自行决定 `argv` 的写法。框架不增加解析规则。
- uprobe、`kprobe.multi` 由事件模块在 `attach` 里补挂。创建的 link 放进 `ops->new` 返回的、由事件模块自己管理的对象，并在 `release` 里释放。

## 13 用户审查意见

1. 语法用括号传递参数。已收入。
2. 框架只拆 `argc`、`argv`，解析由事件源决定。已收入。其中“事件源”的写法已由第 12 条改正为事件模块。
3. 解析结果放进事件源自己的结构，供后续使用。已收入。其中“事件源自己的结构”的写法已由第 12 条改正为事件模块自己管理的对象。
4. 事件源提供参数帮助。已收入：`ops->args_help`。其中“事件源”的写法已由第 12 条改正为事件模块。
5. 示例改为 `bpf:funclat_demo`。已收入。
6. 去掉 `bpf_event_skel()`、`bpf_event_set_priv()`、`bpf_event_priv()`。`ops->new(argc, argv)` 返回事件。其后的回调接收这个事件。已收入。其中“返回事件”的写法已由第 11 条改正。
7. 模块提供的 ops 是事件源，对应 `bpf_event_source`。`new` 返回的是事件，对应 `bpf_event`。回调参数定为 `ev`。已收入。其中“返回的是事件，对应 `bpf_event`”的写法已由第 11 条改正。其中“模块提供的 ops 是事件源”的写法已由第 12 条改正。
8. 完整性审查指出的缺口全部补进本稿。已收入。
9. `tp->name` 只保留括号前的名字，保证 python 与 sql 能按今天的规则处理。已收入。
10. 参数按逗号拆分后，去掉前后空格。已收入。
11. `ops->new` 的返回值不能写成“事件源对应的事件”，也不能写成“对应 `bpf_event`”。只能写成：该返回值与框架创建的那一个 `struct bpf_event` 一一对应。已收入。源码注释和本稿正文已按这个完整写法改正。
12. bpf事件对应 `bpf_event` 结构体，bpf事件源对应 `bpf_event_source` 结构体，这 2 个结构体都是 perf-prof 内部的，对外不透明的。事件模块对应 `.c` 文件，其可以定义 `bpf_event_ops` 并注册。凡是涉及 `ops->new` 的返回值，需要使用事件模块来引用，由事件模块自己管理的对象。已收入。
13. 把术语简化下，bpf事件，后面都称为事件。bpf事件源，都称为事件源。已收入。

## 14 未决问题

无。框架为这一次使用创建的对象继续叫 `struct bpf_event`，也就是事件。框架注册的源继续叫 `struct bpf_event_source`，也就是事件源。这两个结构体都是 perf-prof 内部的，对外不透明。事件模块回调继续用 `void *ev`。`ev` 是 `ops->new` 的返回值，由事件模块自己管理，并与当前这个事件一一对应。

## 实现与本稿的差异

- `funclat_demo` 只用 kprobe/kretprobe。fentry/fexit 在这台开发机上会导致节点异常，本期不采用。
- 采样结构不保存函数名。函数名留在 `ops->new` 返回的、由事件模块自己管理的对象里，由 `print` / `print_row` 从 `ev` 取出。同一事件源的不同参数仍由框架分别创建不同的事件，因此仍是不同的 perf 事件。
- 本稿原先把 `ops->new` 的返回值写成事件，并写成对应 `bpf_event`。2026-12-27 按第 11 条审查意见改正：返回值只与框架创建的那一个 `struct bpf_event` 一一对应。
- 本稿原先把模块提供的 `ops` 写成事件源，并把 `ops->new` 的返回值写成事件源自己的对象。2026-12-27 按第 12 条审查意见改正：事件对应 `struct bpf_event`，事件源对应 `struct bpf_event_source`，二者对外不透明；事件模块对应 `.c` 文件；`ops->new` 的返回值是由事件模块自己管理的对象。
- iterator 源允许提供 `ops->new`，仍然不能提供 `ops->attach`。
- 已有事件模块的回调签名必须和 `BPF_EVENT_ABI` 一起改，否则这一提交无法编译，所以签名更新合进了 `bpf_event` 源码提交。
- `docs/tool_usage.md` 在当前树中不存在，事件语法改在 `README`、`docs/main_options.md`、`docs/profilers/trace.md` 和 skill 文档里同步。

## 15 提交拆分

落地时按源码、测试、文档分开提交：

1. `bpf_event`：`argc`/`argv`、去空白、`ops->new`、回调签名、`args_help`、裸 kprobe 检查、ABI。
2. `tep`：拆事件源名字与括号原文，`tp->name` 只保留括号前的名字，打印改走这一次使用对应的事件。
3. 已有事件模块的回调签名，包括内置源、`bpf_kvm_exit`、与测试模块。
4. `bpf:funclat_demo`。
5. 测试。
6. 文档。

本次只改设计文档，不改源码。
