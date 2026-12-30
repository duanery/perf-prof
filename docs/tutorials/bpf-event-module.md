# 编写、编译、安装和使用你自己的 BPF 事件模块

perf-prof 内置了几个 BPF 事件（`perf-prof list bpf`：`bpf:sched_rundelay` 等），用法和 tracepoint 一样：`-e bpf:name`。
它们随 perf-prof 一起编译，按构建机的内核类型（`vmlinux.h`）生成。当你需要：

- 观察内置事件看不到的内核数据（比如被改过结构体的内核、某个厂商的调度类别）；
- 在内核里把一段 BPF 程序的输出做成和 tracepoint 一样的事件，复用 perf-prof 的过滤、排序、`multi-trace`、`sql`、`python`；
- 不想改 perf-prof 本身、不想重新编译整个 perf-prof，

就把这个事件写成一个**模块**：一个 `xxx.event.so`，放进指定目录，perf-prof 第一次需要 BPF 事件时自动 `dlopen()` 它，
之后 `perf-prof list`、`-e bpf:xxx help`、`-e bpf:xxx/EXPR/` 与内置事件没有区别。类似内核的 `.ko`。

本文用一个完整的例子 `bpf:wakeup`（每次唤醒任务）走一遍：写 `.bpf.c` → 编译 → 安装 → 使用。
设计取舍见 [plans/2026-11-27-bpf-event-module-design.md](../plans/2026-11-27-bpf-event-module-design.md)，内置源的约定见 `src/bpf_event.c` 开头的注释。

## 1 前提

| 项 | 要求 |
|---|---|
| perf-prof | 编译时带 BPF（有内核 BTF：`/sys/kernel/btf/vmlinux`；`perf-prof list bpf` 有输出即可） |
| 编译模块 | `make`、`gcc`、`clang`、`llvm`（`llvm-strip`）、`bpftool`、kernel-headers；以及 perf-prof 的源码树，或安装了 `perf-prof-devel` |
| 内核 | 运行 BPF 程序（`raw_tp/` 需要 4.17+），能读 BTF；加载与运行需要 root |
| 版本 | 模块必须由**同一版本**的 perf-prof（`BPF_EVENT_ABI` 相同）编译，ABI 不同的模块被拒绝并提示重新编译 |

编译模块不需要 root，只有运行才需要。

## 2 一个模块有哪些文件

放在一个目录 `M` 里（下文用 `~/wakeup/`），每个 `xxx.bpf.c` 对应一个事件 `bpf:xxx`：

| 文件 | 必需 | 说明 |
|---|---|---|
| `xxx.bpf.c` | 是 | BPF 程序 |
| `xxx.h` | 否 | 事件结构体。事件放在 `.bss` 里时，skeleton 要引用这个类型；放在 map value 里时 skeleton 不引用，但习惯上仍单独成头文件，`xxx.c` 也能共用 |
| `xxx.c` | 否 | 用户态部分（`ops`）：`prepare`（`-p` 时给 BPF 程序设参数）、`print`（自定义打印），链接进同一个 `.so` |
| `vmlinux.h` | 否 | 编译 BPF 程序用的内核类型。没有就从运行内核的 BTF 自动生成；给了就用你给的（见 5.2） |

编译产物（`xxx.bpf.o`、`xxx.skel.h`、`xxx.event.o`、`xxx.event.so`）也生成在同一目录。

## 3 写 xxx.bpf.c

### 3.1 完整例子

```c
// wakeup.h
#ifndef __WAKEUP_H
#define __WAKEUP_H

/* The event bpf:wakeup. Shared with userspace, where the skeleton names it. */
struct wakeup_event {
    uint32_t pid, tgid;
    int32_t prio;
    int32_t waker_cpu;
    char comm[16];
};

#endif
```

```c
// wakeup.bpf.c
// SPDX-License-Identifier: GPL-2.0
/* bpf:wakeup, every task woken up, with the cpu of the waker. */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#include "wakeup.h"
#include "perf_output.bpf.h"
#include "expr_filter.bpf.h"
#include "bpf_event.bpf.h"

BPF_EVENT_DESC("Every task woken up, with the cpu of the waker.");

/* Set by prepare in wakeup.c: wake the tasks of this process only, 0 for all. */
const volatile __u32 filter_tgid = 0;

/* The event is built in a per-cpu map value: writable memory, as an expression may assign. */
struct {
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, u32);
    __type(value, struct wakeup_event);
} event SEC(".maps");

DEFINE_EXPR_FILTER(struct wakeup_event)

SEC("raw_tp/sched_wakeup")
int BPF_PROG(sched_wakeup, struct task_struct *p)
{
    struct wakeup_event *e;
    u32 zero = 0;

    e = bpf_map_lookup_elem(&event, &zero);
    if (!e)
        return 0;
    e->tgid = BPF_CORE_READ(p, tgid);
    if (filter_tgid && e->tgid != filter_tgid)
        return 0;
    e->pid = BPF_CORE_READ(p, pid);
    e->prio = BPF_CORE_READ(p, prio);
    e->waker_cpu = bpf_get_smp_processor_id();
    BPF_CORE_READ_STR_INTO(&e->comm, p, comm);

    if (expr_filter(e))
        perf_output(ctx, e, sizeof(*e));
    return 0;
}

char LICENSE[] SEC("license") = "GPL";
```

### 3.2 约定

BPF 事件源必须遵守下面几条，不遵守的在编译期或 `help` 时就报错，不会拖到跟踪中途：

1. **`BPF_EVENT_DESC("...")`**（`bpf_event.bpf.h`）：一行描述，显示在 `-e bpf:xxx help` 里。没有它 skeleton 编译失败。
2. **`perf_events` map 与 `perf_output(ctx, e, size)`**（`perf_output.bpf.h`）：事件通过它输出到用户态。
   **永远输出整个结构体**（`sizeof(*e)`）：用户态的过滤表达式按 BTF 偏移直接读原始数据，不做边界检查。
3. **`DEFINE_EXPR_FILTER(struct T)`**（`expr_filter.bpf.h`）：声明事件类型 `T`，在输出前 `if (expr_filter(e))`。
   用户写的 `-e 'bpf:xxx/EXPR/'` 会被编译成 eBPF 指令替换这个占位符，不满足的事件根本不会送到用户态。事件的布局也是从它读出来的。
4. **事件结构体**：定长 struct，成员是标量或标量数组（`char comm[16]` 可以）。位域、嵌套结构体、指针 `help` 会列出，但表达式用不了。
5. **事件放在可写内存里**：`.bss` 的全局变量，或 map value（本例用 `PERCPU_ARRAY`），因为表达式允许赋值。**不要放在 BPF 栈上**。
   放 per-cpu 内存，同一个 cpu 上不会被并发改写（本例的程序在 `raw_tp` 里，运行期间不可抢占迁移）。
6. **include 顺序**：`vmlinux.h` 在最前，随后是 `<bpf/bpf_helpers.h>`、`<bpf/bpf_core_read.h>`、`<bpf/bpf_tracing.h>`，再是你的头文件和
   `perf_output.bpf.h`、`expr_filter.bpf.h`、`bpf_event.bpf.h`。后三个来自 `src/bpf-skel/`，构建时自动加进 include 路径。
   iterator 源（3.5）要在 include 它们之前 `#define BPF_EVENT_ITER`，并改用 `bpf_event_output(ctx, e)` 输出。
7. **`tp/` 程序必须返回 1**，否则 tracepoint 不再到达其他 perf 使用者；优先用 `raw_tp/`（本例）。
8. **`LICENSE`**：用到 GPL 的 helper 需要 `"GPL"`。

### 3.3 读内核数据

- 用 `BPF_CORE_READ()` / `BPF_CORE_READ_STR_INTO()`（CO-RE）读内核结构体成员，同一个 `.bpf.o` 才能在成员偏移不同的内核上工作。
- 不同内核上成员改名或搬家（如 `task_struct::state` → `__state`），用 `bpf_core_field_exists()` 加 flavor 结构体
  （`struct task_struct___new`）选择，参考 `src/bpf-skel/sched_rundelay.bpf.c`。直接写 `t->cpu` 在 `vmlinux.h` 没有这个成员时是编译错误，`bpf_core_field_exists()` 救不了。
- **依赖了内核的实现细节时**（tracepoint 的参数、成员的出处），按本项目惯例在代码里用 `Kernel constraint:` 注释写清楚（见 AGENTS.md），否则内核一变，别人不知道为什么坏。
- 想读被厂商改过的内核结构体（如 sched_ext 的 `task_struct::scx`），用那个内核的 `vmlinux.h` 编译（5.2）。

### 3.4 用户态部分 xxx.c（可选）

不写 `xxx.c` 时，事件只支持 `-C`（cpu 范围，默认所有 cpu），打印方式由 BTF 通用生成：`pid=1 tgid=1 ... comm=bash`。
需要下面两件事之一时写 `xxx.c`，用 `BPF_EVENT_OPS(xxx, &ops)` 注册（`bpf_event.h`），成员都可选：

| 回调 | 何时调用 | 用途 |
|---|---|---|
| `prepare(s, scope)` | 每个实例 open 之后、load 之前 | 按 `-p/-t` 给的进程设置 rodata（本例的 `filter_tgid`）。没有 `prepare` 的源只支持 `-C`。返回 `-EOPNOTSUPP` 表示不支持这个范围 |
| `print(data, size)` | 打印每个事件的字段 | 结构体里有通用 BTF 打印表达不了的内容（比如自己采的栈），以换行结尾 |

要点：

- `s` 是 skeleton（`struct wakeup_bpf *`），`xxx.skel.h` 由构建自动生成，只用结构体类型，所以用 `#pragma GCC diagnostic` 压掉未使用函数的警告；skeleton 本身由模板 `wakeup.event.o` 打开。
- 同名约束：`BPF_EVENT_OPS(wakeup, ...)` 的名字必须是**本模块**里某个源的名字，不会绑定到别的模块或内置源的名字上；绑不上会报 `BPF_EVENT_OPS(x) names no source of <path>`。
- `scope->tgids` 已去重。一个进程能放进 rodata；多个进程要用 map，自己实现，不支持时返回 `-EOPNOTSUPP`。
- `-C` 给出的 cpu 在 `scope->cpus[0 .. nr_cpus)`，是去重的 int 数组，模块不需要 libperf。源只想在这些 cpu 上干活时自己记下来，例如 `tests/bpf-event/ext_switch.c` 把它们写进 `.bss` 的 `work_cpus[]`，BPF 程序按 `bpf_get_smp_processor_id()` 查表跳过其他 cpu。
- 若需要自定义打印（例如 `tests/bpf-event/ext_switch.c`，`perf-prof-devel` 也会装到文档目录作范例），实现 `print` 并挂到 `ops` 上即可（事件头部的时间戳、进程、CPU 已由调用方打好，`print` 只打字段并以 `\n` 结尾）。
  如果源想在 `bpf-print` 简单格式下自己输出表头、对齐列或额外列，再实现 `print_row(data, size, row)`：它只在 `bpf-print` 跟踪单个事件时调用，不打印行首前缀，`row` 是该实例的行号（0 起，iter 源每轮开始重置），源可在 `row == 0` 时输出表头。`print` 仍用于 `trace` 等标准格式和 `bpf-print` 多事件的行内打印：

```c
// wakeup.c
// SPDX-License-Identifier: GPL-2.0
/* The userspace part of bpf:wakeup: -p PID sets filter_tgid. */
#include <errno.h>
#include <stdint.h>
#include <bpf_event.h>
#include "wakeup.h"

/* Only the struct wakeup_bpf is used; the skeleton is opened by wakeup.event.o. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "wakeup.skel.h"
#pragma GCC diagnostic pop

static int wakeup_prepare(void *ev, void *s, const struct bpf_event_scope *scope)
{
    struct wakeup_bpf *obj = s;

    (void)ev;
    if (scope->type == BPF_EVENT_SCOPE_CPU)
        return 0;
    if (scope->nr_tgids > 1)
        return -EOPNOTSUPP;
    obj->rodata->filter_tgid = scope->tgids[0];
    return 0;
}

static void wakeup_print(void *ev, const void *data, int size)
{
    const struct wakeup_event *e = data;

    (void)ev;

    printf(" wakeup: pid=%u tgid=%u prio=%d waker_cpu=%d comm=%.16s\n",
           e->pid, e->tgid, e->prio, e->waker_cpu, e->comm);
}

static const struct bpf_event_ops wakeup_ops = {
    .prepare = wakeup_prepare,
    .print = wakeup_print,
};
BPF_EVENT_OPS(wakeup, &wakeup_ops);
```

### 3.5 iterator 事件源（以 iter/task 为例）

上面是推送型事件源：程序挂在 hook 上，事件发生时主动输出。迭代器源是拉取型：程序挂在
某个 BPF iterator 目标上，perf-prof 的读线程 `read()` 时同步执行它、遍历该目标的对象。
`iter/task` 只是其中一种目标（遍历所有任务）；内核还提供 `iter/task_file`、`iter/task_vma`、
`iter/tcp`、`iter/bpf_map_elem` 等，perf-prof 不限定目标：程序写在哪类 `SEC("iter/<target>")`
下，就按对应的 `struct bpf_iter__<target>` 上下文执行。下面以 `iter/task` 为例，大部分写法与
3.1–3.4 相同，差别是下面几条：

1. 在 include `bpf_event.bpf.h` 之前 `#define BPF_EVENT_ITER`。它把输出 flags 设为 0、
   `perf_events` map 的 `max_entries` 设为 1（输出项只有一个，绑在读线程的 per-task evsel 上），
   并把输出宏换成 `bpf_event_output(ctx, e)`：过滤通过且输出成功后写 1 字节 seq 令牌，供读线程分批。
   注意 `perf_output.bpf.h` 由 `bpf_event.bpf.h` 带入，不要在 `#define BPF_EVENT_ITER` 之前单独 include 它。
2. 程序放在 `SEC("iter/<target>")`，签名用该目标的上下文（本例是 `SEC("iter/task")`、
   `int prog(struct bpf_iter__task *ctx)`；其它目标换成各自的 `SEC("iter/<target>")` 与
   `struct bpf_iter__<target>`）。以 iter/task 为例，`ctx->task == NULL` 时必须直接返回 0
   （`task_seq_stop()` 会这样调一次）；程序永远 `return 0`（非 0 会让 `read()` 得到 `-EAGAIN`）。
3. 事件结构体放可写内存即可；单读线程顺序执行，普通 `.bss` 全局 struct 就够，不需要 per-cpu map。
4. 用户态 `xxx.c` 仍是可选的（`prepare` / `print` 同 3.4，`print_row` 同 3.4，可用 `row` 每轮重新输出表头）；iter 源默认不需要 `prepare`。
5. 默认是单次源：enable 后读一遍所有对象，EOF 时关闭自身并移除 evsel。事件属性
   `period=<时间>`（s/ms/us/ns，仅 iter 源有效）缺省或 `period=0` 为单次；`> 0` 为周期源，
   每轮 EOF 后等 period 到期再新建 iter fd 读下一轮。
6. 需要内核支持所用的 iterator 目标（本例 `iter/task` 需要 5.8+）与内核 BTF；同样只能采样，
   不支持 `--cgroups`、`push=`/`pull=`；`-C` 不决定输出绑定（scope 仍传给 `ops->prepare()`），
   `-p/-t` 的遍历范围过滤暂未实现，`link_info` 默认遍历全部任务。

完整例子（模块名 `itertask`，事件 `bpf:itertask`，目标 `iter/task`）：

```c
// itertask.h
#ifndef __ITERTASK_H
#define __ITERTASK_H

/* The event bpf:itertask. Shared with userspace, where the skeleton names it. */
struct itertask_event {
    uint32_t tgid;
    uint32_t pid;
    int32_t prio;
    char comm[16];
};

#endif
```

```c
// itertask.bpf.c
// SPDX-License-Identifier: GPL-2.0
/* bpf:itertask, every task once through iter/task. */
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#define BPF_EVENT_ITER
#include "itertask.h"
#include "bpf_event.bpf.h"       /* perf_output() / expr_filter()，并设 iter 的 flags=0、1 项 map */

BPF_EVENT_DESC("Demo module iterator over all tasks (iter/task).");

/* The event is built here: an expression may write to it, which needs writable memory. */
struct itertask_event event = {};

DEFINE_EXPR_FILTER(struct itertask_event)

SEC("iter/task")
int iter_task(struct bpf_iter__task *ctx)
{
    struct task_struct *t = ctx->task;
    struct itertask_event *e = &event;

    if (!t)
        return 0;               /* task_seq_stop() calls once with NULL */

    e->tgid = BPF_CORE_READ(t, tgid);
    e->pid = BPF_CORE_READ(t, pid);
    e->prio = BPF_CORE_READ(t, prio);
    BPF_CORE_READ_STR_INTO(&e->comm, t, comm);

    bpf_event_output(ctx, e);   /* expr_filter + output + seq token */
    return 0;                   /* non-zero makes read() fail with -EAGAIN */
}

char LICENSE[] SEC("license") = "GPL";
```

用户态部分（可选，`itertask.c`）：

```c
// itertask.c
// SPDX-License-Identifier: GPL-2.0
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <bpf_event.h>
#include "itertask.h"

/* Only the struct is used here; the skeleton is opened by itertask.event.o. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "itertask.skel.h"
#pragma GCC diagnostic pop

static int itertask_prepare(void *ev, void *s, const struct bpf_event_scope *scope)
{
    (void)ev;
    return 0;   /* 演示：不按 scope 过滤，iter/task 遍历所有任务 */
}

static void itertask_print(void *ev, const void *data, int size)
{
    const struct itertask_event *e = data;

    (void)ev;
    (void)size;
    printf(" tgid=%u pid=%u prio=%d comm=%.*s\n",
           e->tgid, e->pid, e->prio,
           (int)strnlen(e->comm, sizeof(e->comm)), e->comm);
}

static const struct bpf_event_ops itertask_ops = {
    .prepare = itertask_prepare,
    .print = itertask_print,
};
BPF_EVENT_OPS(itertask, &itertask_ops);
```

编译、安装、加载与普通模块相同（第 4、6 节），`make M=...` 会自动把目录里的 `itertask.bpf.c`
编成 `itertask.event.so`。使用：

```bash
sudo -E perf-prof trace -e bpf:itertask                # 读一遍所有任务后自行退出
sudo -E perf-prof trace -e 'bpf:itertask/pid<10/'      # 内核态过滤
sudo -E perf-prof trace -e 'bpf:itertask//period=10ms/' # 每 10ms 读一轮
```

本例所用的 `iter/task` 需要 5.8+ 内核和内核 BTF：旧内核上加载失败会提示
`may need a newer kernel or kernel BTF`。

## 4 编译

### 4.1 有 perf-prof 源码树（先编好 perf-prof）

```bash
cd /path/to/perf-prof && make                       # 需要它生成的 lib/bpf/bpf_helper_defs.h
make M=$HOME/wakeup                                 # M 是 .bpf.c 所在的目录
```

输出：

```
  VMLINUX /home/me/wakeup/vmlinux.h
  BPF     /home/me/wakeup/wakeup.bpf.o
  GEN-SKL /home/me/wakeup/wakeup.skel.h
  CC      /home/me/wakeup/wakeup.event.o
  CC      /home/me/wakeup/wakeup.o
  LD-SO   /home/me/wakeup/wakeup.event.so
```

流程：`clang -target bpf` 把 `.bpf.c` 编成 `.bpf.o` → `bpftool gen skeleton` 生成 `.skel.h` →
把 `src/bpf-skel/bpf_event.tmpl.c`（与内置源同一份模板，生成注册代码）和 `.skel.h` 编成 `.event.o` → 与 `xxx.o` 链接成 `.event.so`。

- 目录里有多个 `*.bpf.c` 就一次编出多个 `.event.so`。
- 重复执行没有改动就什么也不做；`V=1` 显示完整命令。
- 安装：`make M=$HOME/wakeup install`，装进 `/usr/lib64/perf-prof/bpf-events`（第 6 节），`DESTDIR=` 可加前缀。
- 卸载：`make M=$HOME/wakeup uninstall`，删掉 `install` 装进 `$(DESTDIR)$(BPF_EVENT_DIR)` 的同名 `xxx.event.so`，目录里其它文件不动；反向操作，不依赖编译。装过系统目录时要和 `install` 一样用 root。
- 清理：`make M=$HOME/wakeup clean`，删掉目录里的编译产物（自动生成的 `vmlinux.h` 也删，自己放的不删），已安装的 `.event.so` 不动。
- 带 `M=` 时只编模块，不读 perf-prof 的配置（`Makefile.config`）；编译参数只有头文件目录（树内的 `lib/`、`src/`）与 `-O2 -g -Wall -fPIC`，
  其余头文件（`<linux/bpf.h>` 等）取系统的 kernel-headers。所以在源码树里编与用 perf-prof-devel 编，命令行完全一样。

### 4.2 没有源码树：perf-prof-devel

装 `perf-prof-devel`（与 perf-prof 同版本，依赖 make、gcc、clang、llvm、bpftool、kernel-headers）。它把构建需要的文件放在
`/usr/lib64/perf-prof/build`，用法和内核模块的 `/lib/modules/$(uname -r)/build` 一样：

```bash
make -C /usr/lib64/perf-prof/build M=$HOME/wakeup           # M 要写绝对路径，与 kbuild 一致
make -C /usr/lib64/perf-prof/build M=$HOME/wakeup install   # 装进 /usr/lib64/perf-prof/bpf-events
make -C /usr/lib64/perf-prof/build M=$HOME/wakeup uninstall # 删掉装进去的模块
make -C /usr/lib64/perf-prof/build M=$HOME/wakeup clean     # 清理编译产物
```

这个目录里的 `Makefile` 就是源码树根目录的 `Makefile`，只能带 `M=` 用；另有 libbpf 的公开头文件、静态库 `libbpf.a`、
`bpf_event.h`、`src/bpf-skel/` 的头文件与模板、构建规则和 `fixdep`，没有内核头文件。
自己从源码树生成：`make devel-install [DESTDIR=<root>] [DEVEL_DIR=/usr/lib64/perf-prof/build]`。
`libbpf.a` 只给独立二进制链接（第 10 节），事件模块加载时仍绑定 perf-prof 自己的 libbpf。

## 5 编译选项

### 5.1 `VMLINUX_BTF`：按哪个内核的类型编译

没有 `M/vmlinux.h` 时，从 `VMLINUX_BTF`（默认 `/sys/kernel/btf/vmlinux`，即**运行内核**）dump 一份。
所以默认是在要跟踪的机器上编。为别的内核编，把那台机器的 BTF 拷过来：

```bash
scp target:/sys/kernel/btf/vmlinux /tmp/target.btf
make M=$HOME/wakeup VMLINUX_BTF=/tmp/target.btf
```

### 5.2 自己的 `vmlinux.h`

`M/vmlinux.h` 存在且不是构建生成的，就原样使用，永远不会被覆盖或被 `make M=dir clean` 删除。
被厂商改过结构体的内核（比如 sched_ext 里的 `task_struct::scx`）：在那台机器上 `bpftool btf dump file /sys/kernel/btf/vmlinux format c > vmlinux.h`，
放进 `M`，BPF 程序里就能直接读新成员。

### 5.3 构建时的限制

- 模块不链接 libbpf：加载时绑定到 perf-prof 自己的 libbpf，所以两边行为一致；但模块**只能用 libbpf 和两个注册函数**，不能调 perf-prof 的其他内部函数。
- glibc：在高版本 glibc 机器上编的 `xxx.c` 若用到新符号（如 `__isoc23_strtol`），拿到低版本 glibc 机器上加载会失败（`dlopen` 报错，不会崩溃）。
  需要跨机器分发时，在目标 glibc 不高于的机器上编。模板与 skeleton 本身只用老符号。

## 6 安装

把 `.event.so` 放进下面任一目录，perf-prof 第一次需要 BPF 事件时加载**所有** `*.event.so`（按文件名排序）：

| 目录 | 说明 |
|---|---|
| `$PERF_PROF_BPF_EVENT_PATH` | 一个或多个目录，`:` 分隔，按给出顺序；**不存在的目录报错**。开发调试用，不用拷贝 |
| `/usr/lib64/perf-prof/bpf-events` | 默认目录，系统安装；不存在不报错 |

```bash
# 调试：直接指向编译目录
export PERF_PROF_BPF_EVENT_PATH=$HOME/wakeup

# 安装（以 root 执行，文件属 root、0755）
sudo make M=$HOME/wakeup install                    # 或 make -C /usr/lib64/perf-prof/build M=$HOME/wakeup install
```

**安全检查**：加载 `.so` 等于以 perf-prof 的身份（通常 root）执行其中的代码，所以模块文件**及所在目录**必须：

- 属于 root、当前用户（euid）或 `$SUDO_UID`（你自己编的模块用 `sudo perf-prof` 运行时可以加载）；
- 其他人不可写；
- 组可写时，该组里只能有上面这些可信用户（用户私有组下 umask 002 编出来的 664 / 775 可以，共用组如 `users` 里有别人就拒绝）。

不满足时跳过并按原因提示：`owned by uid N, not root or you (chown it)`、`writable by others (chmod o-w it)`、
`writable by group N, which has other users (chmod g-w it)`。`/tmp` 这类全局可写目录不能直接放模块。

**名字规则**：先注册者得名。perf-prof 自己的源在 `main()` 之前就注册了，所以模块**不能覆盖内置源**，同名的会报
`already registered by ..., the one of <path> is ignored`；想改内置源的行为，换个名字。模块不卸载、不热加载，加载一次到进程退出。

## 7 使用

模块加载后，用法与内置 BPF 事件、tracepoint 一致。下面都用 `PERF_PROF_BPF_EVENT_PATH=$HOME/wakeup`（或已装进默认目录）。

```bash
perf-prof list bpf                          # 看到 bpf:wakeup（list/help 不需要 root）
perf-prof trace -e bpf:wakeup help          # 来自哪个模块、描述、字段
```

```
bpf:wakeup
name: bpf:wakeup
module: /home/me/wakeup/wakeup.event.so
desc: Every task woken up, with the cpu of the waker.
format: struct wakeup_event, size 32
	field:uint32_t pid;	offset:0;	size:4;	signed:0;
	field:uint32_t tgid;	offset:4;	size:4;	signed:0;
	field:int32_t prio;	offset:8;	size:4;	signed:1;
	field:int32_t waker_cpu;	offset:12;	size:4;	signed:1;
	field:char comm[16];	offset:16;	size:16;	signed:1;
```

跟踪（需要 root）：

```bash
sudo -E perf-prof trace -e bpf:wakeup -C 0-3                 # 指定 cpu；默认所有 cpu
sudo -E perf-prof trace -e bpf:wakeup -p 1234                # 一个进程：由 prepare 设 filter_tgid
```

```
2026-12-02 17:10:15.887994 swapper 0 .... [001] 71053.429763: bpf:wakeup: pid=17 tgid=17 prio=120 waker_cpu=1 comm=rcu_sched
```

（`sudo` 默认会清掉环境变量，`-E` 保留 `PERF_PROF_BPF_EVENT_PATH`，或写 `sudo env PERF_PROF_BPF_EVENT_PATH=... perf-prof ...`。）

**内核态过滤**：`/EXPR/` 是以事件字段为变量的 C 表达式，在内核里执行，不满足的事件不会送到用户态：

```bash
sudo -E perf-prof trace -e 'bpf:wakeup/prio<120/' -C 0-3                      # 只要实时/高优先级
sudo -E perf-prof trace -e 'bpf:wakeup/pid==tgid && waker_cpu==1/' -C 0-3
```

**组合其他分析器**：事件是普通事件，能用在 `sql`、`python`、`agg`、`multi-trace` 里，也可以和 tracepoint 混用，配 `--order` 按时间排序：

```bash
sudo -E perf-prof sql -e bpf:wakeup -C 0-3 -i 3000 \
     --query 'SELECT comm, COUNT(*) AS n FROM wakeup GROUP BY comm ORDER BY n DESC LIMIT 3'
sudo -E perf-prof trace -e bpf:wakeup,sched:sched_switch -C 0-3 --order
```

```
comm         | n
-------------+-----
sap1008      | 1470
tdsp-cmdlog  | 1339
libuv-worker | 1022
```

**限制**（与内置 BPF 事件相同）：只能采样，计数模式（`stat`、`hrcount`）被拒绝；`-p/-t` 要求模块有 `prepare`，多进程要 `prepare` 自己支持
（本例只支持一个，多个报 `cannot trace these processes`）；不支持 `--cgroups`、`push=`/`pull=`。

## 8 常见问题

| 现象 | 原因与处理 |
|---|---|
| `make M=dir`：`has no lib/bpf/bpf_helper_defs.h` | 源码树里还没编过带 BPF 的 perf-prof（构建机没有内核 BTF 时不编 BPF），先 `make`，或换有 BTF 的机器 |
| `make M=dir`：`no *.bpf.c` / `no such directory` | `M` 写错；用 `-C .../build` 时 `M` 要写绝对路径 |
| `make -C .../build`：`is the build tree of perf-prof-devel` | devel 树只能编模块，要带 `M=dir` |
| 编译：找不到 `linux/bpf.h` | 没装 kernel-headers |
| 编译：`bpf_event_desc` 或 `perf_events` 未定义 | 缺 `BPF_EVENT_DESC()` 或没 include `perf_output.bpf.h` |
| 编译：找不到 `xxx.skel.h`、`vmlinux.h` 缺成员 | `vmlinux.h` 是按运行内核生成的，成员在这个内核上不存在；换 `VMLINUX_BTF` 或用 `bpf_core_field_exists()` 与 flavor 结构体 |
| `list bpf` 看不到模块 | 没设 `PERF_PROF_BPF_EVENT_PATH`（`sudo` 清了环境变量，用 `-E`）；文件名不是 `*.event.so`；被安全检查跳过（看提示） |
| `BPF_EVENT_ABI` 不符 | 模块是别的版本的 perf-prof 编的，用当前版本重新编译 |
| `already registered by ...` | 名字被内置源或先加载的模块占了，换个名字 |
| `-e bpf:xxx` 运行时 verifier 报错 | BPF 程序本身的问题；用 `-v` 看 verifier 日志（不要用 `-vv`，会输出全部原始事件）。带 `/EXPR/` 时 verifier 拒绝，perf-prof 会提示 |
| 加载 `dlopen` 报 `GLIBC_2.xx not found` | 模块的 `xxx.c` 在更高版本的 glibc 上编（5.3） |

## 9 速查

```bash
make M=$PWD                                            # 有源码树；产出 $PWD/*.event.so
make -C /usr/lib64/perf-prof/build M=$PWD              # 装了 perf-prof-devel
make M=$PWD install                                    # 装进 /usr/lib64/perf-prof/bpf-events
make M=$PWD uninstall                                  # 删掉装进 bpf-events 的同名 .event.so
make M=$PWD clean                                      # 清理编译产物
export PERF_PROF_BPF_EVENT_PATH=$PWD                   # 调试时加载
perf-prof list bpf; perf-prof trace -e bpf:xxx help    # 确认加载
sudo -E perf-prof trace -e 'bpf:xxx/EXPR/' -C 0-3      # 使用
```

## 10 独立二进制

一个 `xxx.bpf.c` 只走一条路：事件源，或独立二进制。两者放在**不同目录**编译，安装路径也不同。
独立二进制是普通的 libbpf 程序，自己 `open` / `load` / `attach`、读 map 或 buffer、打印；
不使用 `bpf_event.h`，不注册 `bpf:xxx`，也不由 perf-prof 加载。运行不依赖 perf-prof。

目录 `M` 里每个 `xxx.bpf.c` 对应一个程序 `xxx`：

| 文件 | 必需 | 说明 |
|---|---|---|
| `xxx.bpf.c` | 是 | 普通 libbpf 程序，不要求 `BPF_EVENT_DESC()`、`perf_events` 或表达式过滤 |
| `xxx.c` | 是 | 带 `main()` 的用户态。缺文件则 make 报错；没有 `main()` 则链接失败 |
| `xxx.h` | 否 | BPF 与用户态共用的类型 |
| `vmlinux.h` | 否 | 与事件源相同 |

```bash
make M=$HOME/wakeup-tool TOOL=1              # 产出 $HOME/wakeup-tool/xxx
make M=$HOME/wakeup-tool TOOL=1 install      # 装进 /usr/local/bin，BINDIR= 可改
make M=$HOME/wakeup-tool TOOL=1 uninstall    # 删掉装进去的同名二进制
make M=$HOME/wakeup-tool TOOL=1 clean        # 清理编译产物
```

装了 `perf-prof-devel` 时把上面的 `make` 换成 `make -C /usr/lib64/perf-prof/build`。
链接的是 devel 树里的 `lib/bpf/libbpf.a`，以及系统的 libelf、zlib；`ldd xxx` 不应出现 `libbpf.so`。
编译用户态时的头文件路径不含 `src/`，因此 `#include <bpf_event.h>` 会失败。
链接还需要 `elfutils-libelf-devel` 与 `zlib-devel`。
