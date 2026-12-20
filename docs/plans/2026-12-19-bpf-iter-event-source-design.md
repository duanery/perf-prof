# bpf_event：iterator 事件源（iter/task）

Status: Done — implemented in commits bc0fbf0 2da0cd6 58df347 aefe3dd 0709a4c d229b5a 92b3a5d 0536d81 (source), 4faf3cb (tests) and the commit of this file (docs)
Date: 2026-12-19（2026-12-20 修订：iter 全部收敛到 bpf_event.c；周期源改为事件 ATTR；iter 生命周期改为 prof_dev 钩子；iter_demo 去掉 state/cpu）
Base: main b2ed24a (perf-prof 1.13)
相关：[bpf_event_filter.md](../bpf_event_filter.md)、[kernel_dependencies.md](../kernel_dependencies.md)、
[modules.md](../modules.md)

## 0 需求摘要

把内核的 `iter/task`（BPF task iterator）实现为一个 `bpf_event` 事件源：

- 和现有 `bpf:xxx` 一样用 `-e bpf:xxx` 使用，字段、`/EXPR/` 内核态过滤、`help`、`list`、
  `trace`/`top`/`multi-trace`/`python`/`sql` 全部复用。
- 打开 event 默认读一遍所有进程，输出后通过主框架规则退出（one-shot）。
- 用 `bpf_perf_event_output` 输出，`perf_events` map 只有 1 项；evsel 是**单 per-task 事件**，
  绑定到 perf-prof 自己的线程（iter 读线程）。
- `.bpf.c` 仍按普通事件源写；用户态按 `bpf_program__expected_attach_type()` 识别 iter 源。
- 单次/周期是**每个 iter 事件源的配置**，来自 perf-prof 命令行的**事件 ATTR**，在
  `bpf_event_new()` 时确定；每个周期源每轮新建 iter fd。
- 读线程、任务提交、完成通知、排空后的续读、EOF 关闭决策、周期调度**全部在 `bpf_event.c`
  内实现**；iter 源只有一种实现，不再抽象回调接口：`bpf_event.c` 可以直接知道 `prof_dev`/`tp`/
  `evlist` 并调用框架提供的函数（排空 ring、关闭 evsel、启动/停止生命周期等）。
- 多 iter evsel 如何共享 ring（thread-bound mmap）由 libperf 自己决定，`bpf_event` 不介入。
- 周期性源本次先设计、后实现。
- 示例源是演示用，命名 `iter_demo`（不叫 `iter_task`）；其 `bpf_event_ops` 用户态源码与
  `.bpf.c` 一起放在 `src/bpf-skel/`。

## 1 目标与非目标

### 目标

- `bpf_event` 支持 iter 类源：attach 用 `bpf_program__attach_iter()`；输出绑到全局唯一读线程的
  per-task evsel；读节流、完成处理、关闭链全在 `bpf_event.c`。
- 演示源 `bpf:iter_demo`：`perf-prof trace -e bpf:iter_demo` 读一遍所有任务后自行退出。
- 每个 iter 源实例只用 1 个 perf_event fd、1 个 thread-bound ring（libperf 管理）、1 个 map 槽位。
- 全局 1 个 iter 读线程（`bpf_event.c` 内单例），无连接池/线程池。
- 普通 `bpf:xxx` 源行为不变；模块 ABI（`struct bpf_event_skel` / `struct bpf_event_ops` /
  `struct bpf_event_scope`，`BPF_EVENT_ABI` 1）不变；`bpf_event_new()` 等 perf-prof 内部接口
  可以调整。

### 非目标（本阶段）

- 其它 iterator（`task_file`、`task_vma`、`tcp` 等）只留框架。
- 周期源只定接口与语义，暂不实现。
- 参数化源、聚合事件、样本注入路径不在此。
- 不把 `comm.c` 的 `task_comm` 迁入本框架。
- 不让 iter EOF 直接决定 `prof_dev` 关闭（统一走 `dev->nr_pollfd`）。

## 2 现状

### 2.1 现有 bpf_event（推送模型）

```
挂载点 → BPF 程序调 bpf_event_output() → perf_events map（默认 possible cpus 项）
  → 每 cpu 一个 evsel fd/ring → main epoll 可读 → perf_event_handle_mmap() 排空
  → order → profiler::sample()
```

- `src/bpf_event.c`：`source_parse()`（open 不 load）、`bpf_event_new()`、`bpf_event_bind_outputs()`、
  `bpf_event_start()`、`bpf_event_free()`。
- `src/bpf-skel/bpf_event.bpf.h` / `perf_output.bpf.h`：`bpf_event_output()`、`perf_events` map、
  `perf_output()` 默认 `BPF_F_CURRENT_CPU`。
- `src/tep.c`：`tp_evsel_new()` 的 bpf 分支、`tp_bpf_start()`、`tp_bpf_scope()`、事件 ATTR 解析。
- `src/monitor.c`：`prof_dev_open_internal()`、`prof_dev_enable()`、`prof_dev_disable()`、
  `perf_event_handle()`、`prof_dev_hup()`（`nr_pollfd == 0` 时关 dev）、单 evsel 移除
  （`perf_evlist__del_evsel()` + `prof_dev_reap()`，`prof_dev_replace_evsel()` 已用）、
  `__poll_add/__poll_del` 维护 `dev->nr_pollfd`。

### 2.2 iterator（拉取模型）

```
bpf_iter_create(link_fd) → iter fd（无 poll、no_llseek）
read(iter_fd, buf, size) → bpf_seq_read() → 对每个 task 同步调 iter 程序 → 返回 / EOF
```

BPF 程序在调用 `read()` 的线程上下文里同步执行；没有事件可挂，必须用户态主动读。

## 3 设计

### 3.1 总览

```
事件 ATTR：-e bpf:iter_demo//period=100ms/     （缺省或 period=0：单次）

prof_dev_open:
  tp_evsel_new() → bpf_event_new(src, config, tmpl, dev)
    └─ bpf_event.c 确保全局读线程已启动，取 tid
       evsel: own_cpus={-1}, own_threads={iter_tid}（单 per-task evsel）
  perf_evlist__open: perf_event_open(pid=iter_tid, cpu=-1)
  bpf_event_start(): load → expr_filter → prepare → bind_outputs(key 0) → attach_iter
    └─ iter 源把内嵌的 prof_dev_hook（iter_start_hook/iter_stop_hook）挂到
       dev->enable_hooks / dev->disable_hooks
  perf_evlist__mmap: 1 个 thread-bound ring

prof_dev_enable:
  perf_evlist__enable()、prof->enabled() 后，若仍 ACTIVE → 执行 dev->enable_hooks
    → bpf_event_iter_start(): bpf_iter_create(link_fd) + 向读线程提交首批读任务（异步）

prof_dev_disable:
  perf_evlist__disable() 之前 → 执行 dev->disable_hooks → bpf_event_iter_stop()

读线程（bpf_event.c 单例，进程内一直保留）:
  read(iter_fd, tokbuf, K)
    └─ iter 程序: expr_filter → bpf_perf_event_output(index 0) → 绑定线程的 ring
                   输出成功后 bpf_seq_write(seq, &tok, 1)（令牌）
    → 完成结果入队 + 写 notify eventfd（主循环唤醒）

主线程（bpf_event.c 注册在 main_epoll 的回调）:
  ├─ 结果 > 0：prof_dev_drain_evsel() 排空 ring（主线程）→ 提交下一批读任务（全局至多 1 个在途）
  └─ 结果 == 0（EOF）：
       period == 0（单次）→ 关闭 bpf_event 资源 → prof_dev_close_evsel()
           → 框架移除/关闭 evsel → perf_mmap 引用归 0 → __poll_del → dev->nr_pollfd--
           → 主框架既有规则：nr_pollfd == 0 时 prof_dev_close()
       period > 0（周期，暂不实现）→ 只关本轮 iter_fd，bpf_event/evsel/ring 保留，
           周期到期后在 bpf_event.c 内开新一轮（新 iter_fd）
```

### 3.2 `.bpf.c` 中如何定义 iter 源：仍是普通事件源

源的结构与普通 `bpf_event` 一致：

- 包含 `vmlinux.h`、`bpf_helpers.h`、`bpf_core_read.h`、自己的事件头、`bpf_event.bpf.h`；
- `BPF_EVENT_DESC("...")`、`DEFINE_EXPR_FILTER(struct xxx_event)`；
- 事件变量放可写内存（单读线程顺序执行，普通 `.bss` struct 即可）；
- `char LICENSE[] SEC("license") = "GPL";`（`bpf_perf_event_output`、`bpf_seq_write` 都 `gpl_only`）。

iter 源在 include 前 `#define BPF_EVENT_ITER` 声明差别：

1. `SEC("iter/task")`，`int prog(struct bpf_iter__task *ctx)`；用 `ctx->task`、`ctx->meta->seq`。
2. **必须处理 `ctx->task == NULL`**（`task_seq_stop()` 以 NULL 调一次程序）：直接 `return 0`。
3. 永远 `return 0`（非 0 会让 `read()` 得到 `-EAGAIN`）。
4. `perf_events` map 显式 `__uint(max_entries, 1)`；`bpf_perf_event_output` flags 用 **0**（不能用
   `BPF_F_CURRENT_CPU`）；**仅输出成功（返回 0）后**写 1 字节令牌。

头文件改动草图：

```c
/* perf_output.bpf.h */
#ifndef BPF_EVENT_OUTPUT_FLAGS
#define BPF_EVENT_OUTPUT_FLAGS  BPF_F_CURRENT_CPU
#endif
#ifndef BPF_EVENT_PERF_EVENTS_MAX_ENTRIES
#define BPF_EVENT_PERF_EVENTS_MAX_ENTRIES 0   /* 0: load 时由 libbpf 填 possible cpus */
#endif
struct {
    __uint(type, BPF_MAP_TYPE_PERF_EVENT_ARRAY);
    __uint(key_size, sizeof(u32));
    __uint(value_size, sizeof(u32));
    __uint(max_entries, BPF_EVENT_PERF_EVENTS_MAX_ENTRIES);
} perf_events SEC(".maps");

#define perf_output(ctx, event, size) \
    bpf_perf_event_output(ctx, &perf_events, BPF_EVENT_OUTPUT_FLAGS, (event), (size))
```

```c
/* bpf_event.bpf.h，__BPF__ 下 */
#ifdef BPF_EVENT_ITER
#define BPF_EVENT_OUTPUT_FLAGS 0
#define BPF_EVENT_PERF_EVENTS_MAX_ENTRIES 1
#endif
#include "perf_output.bpf.h"
#include "expr_filter.bpf.h"

#ifdef BPF_EVENT_ITER
#define bpf_event_output(ctx, event) do {                         \
    typeof(event) __ev = (event);                                 \
    barrier_var(__ev);                                            \
    if (expr_filter(__ev)) {                                      \
        __u8 __tok = 0;                                           \
        if (perf_output((ctx), (__ev), sizeof(*(__ev))) == 0)     \
            bpf_seq_write((ctx)->meta->seq, &__tok, 1);           \
    }                                                             \
} while (0)
#else
#define bpf_event_output(ctx, event) do {                         \
    typeof(event) __ev = (event);                                 \
    barrier_var(__ev);                                            \
    if (expr_filter(__ev))                                        \
        perf_output((ctx), (__ev), sizeof(*(__ev)));              \
} while (0)
#endif
```

局部 `__ev` + `barrier_var()` 是必要的：事件是单个全局变量时，clang 会把 static
`expr_filter()` 按该常量地址特化，在占位符里留下 `ld_imm64` 重定位；占位符被替换成过滤器
指令后，libbpf 会把过期重定位套到新指令上，导致 verifier 报
`BPF_LDX uses reserved fields`。

令牌只在 filter 通过且输出成功后写：正的 `read()` 返回值 ⇒ 本次读已向 ring 写入事件。

perf sample 头里的 TID/comm/CPU 是执行 `read()` 的读线程，不是被遍历的任务；任务身份/CPU 等必须
由事件结构体字段携带（与 `sched_rundelay` 同理）。

### 3.3 源识别与事件 ATTR

**源识别**（`source_parse()`，open 后 / load 前，无 root 可做）：只按 program 的
`bpf_program__expected_attach_type(prog) == BPF_TRACE_ITER` 判定 `src->iter = true`（libbpf 在
open 解析 `iter+` sec_def 时已设好，`list`/`help` 也可用）。iter 源约定只有一个 iter 程序。
`src->iter` 时校验 `bpf_map__max_entries(perf_events) == 1`（未声明时 open 读到 0，load 才被
libbpf 填 possible cpus）；这只是输出绑定契约检查，不是判定 iter 的判据。

**周期配置是事件 ATTR**：

- 新增事件 ATTR `period=<时间>`（支持 s/ms/us/ns，缺省 ns），**只对 iter 源有效**；缺省或
  `period=0` 表示单次（one-shot），`period>0` 表示周期源（每 period 读一轮）。
  例：`-e bpf:iter_demo//period=100ms/`。
- `tep.c` 的 ATTR 解析：把值解析为纳秒存入 `struct tp` 新字段 `u64 period`（复用/抽出
  `--period` 的 `nsparse` 时间后缀解析）；对非 iter bpf 源或非 bpf 事件使用该 ATTR 报错。
- `tp_evsel_new()` 把它作为 `bpf_event_config.period` 经 `bpf_event_new()` 传入；
  `bpf_event_new()` 根据它设置 `ev->iter_period`，从而**确定单次还是周期**（是否周期的判断只在
  `bpf_event_new` 做一次，
  后续状态机按 `period` 走）。普通非 iter 源不涉及。

### 3.4 单 per-task evsel + 全局读线程（全部在 `bpf_event.c`）

**内核约束**（详见 §4）：

- `__bpf_perf_event_output()` 检查 `event->oncpu == smp_processor_id()`；per-task 事件的
  `oncpu` 只在它绑定的任务运行时由 `event_sched_in()` 设置。iter 程序在调用 `read()` 的线程
  上下文同步执行 ⇒ **evsel 必须绑定到实际执行 `read()` 的读线程**。
- 1 项 map 必须 `flags = 0`（index 0）；`BPF_F_CURRENT_CPU` 会在 cpu>0 时越界 `-E2BIG`。
- 事件必须 enabled/ACTIVE；首次读任务只能在 `perf_evlist__enable()` 之后提交，否则输出被
  `-EOPNOTSUPP` 丢弃。
- 写 map（`bpf_event_bind_outputs()`）在 `perf_event_fd_array_get_ptr()` 里调
  `perf_event_read_local()`，只拒绝 `-EOPNOTSUPP`（`inherit=1`）；per-task `hw.target != current`
  返回 `-EINVAL` 但不被拒绝（v5.8/v5.10/v6.1/当前主线）。因此 map 绑定可留在主线程做
  （`inherit=0` 已有）。

**读线程（`bpf_event.c` 内单例，模块持有）**：

```
struct bpf_iter_worker {
    pthread_t thread;          /* detached，创建后一直保留到进程结束 */
    pid_t tid;
    mutex / cond;              /* CLOCK_MONOTONIC 条件变量 */
    ready list;                /* 想要读的 iter source */
    in_flight;                 /* 全局至多 1 个在途读任务 */
    completion queue;
    bool release;              /* 主线程消费完完成项后放行读线程 */
    int notify_fd;             /* eventfd，注册到 main_epoll */
};
```

- **一个线程、无池**：每个 iter 源一次 `read(iter_fd, tokbuf, K)` 是有限、同步的扫描；串行处理即可。
  所有 dev、所有 iter 源共用同一个 `tid` 和 notify_fd。
- **创建时机**：第一次有 iter 源 `bpf_event_new()` 时创建（要拿 `tid` 在 `perf_evlist__open()` 换成
  `perf_event_open(pid=tid, cpu=-1)`，不能等到首次读任务才建）；此后一直保留，不随 dev 销毁。
- **任务内容**：读线程只做 `read(fd, buf, len)`（重试 `EINTR`/`EAGAIN`），完成后把
  `{ev, 结果}` 入完成队列、写 notify_fd，然后等主线程放行。不调用任何上层代码，不碰 evlist/prof_dev。
- **节流与排空**：全局同时至多 1 个在途读任务。读线程完成一次 `read()` 后把完成项入队、
  写 notify_fd，然后在 `release` 条件变量上等待；主线程消费完成项（`>0` 时先调用
  `prof_dev_drain_evsel()` 同步排空 ring、交付 profiler，然后提交下一批读任务）后才放行。
  这样即使同 dev 多个 iter evsel 在 libperf 中共享一个 thread-bound ring，也最多只有一批
  （K 条）在 ring 中。
- **notify eventfd 与主循环**：`bpf_event.c` 在第一次创建读线程时（首个 iter 源
  `bpf_event_new()` 调用 `iter_worker_ensure()`）创建 eventfd，并沿用 `timer.c` 的做法直接调用
  `monitor.h` 的 `main_epoll_add(notify_fd, EPOLLIN, NULL, bpf_event_iter_notify)`（`main_epoll`
  在 `main()` 一开始就建好）。**完成处理回调也在 `bpf_event.c` 内**：取完成队列 → 调用框架函数
  排空/关闭 → 放行下一任务或启动周期定时。停用后 eventfd 留在 epoll 无妨，主循环靠
  `running <= 0` 退出。
- **stop/free**：主线程把该源从 ready 队列摘除；若它有一个读任务在途，等读线程完成该 `read()`
  （有限，不等待新事件）后再关 `iter_fd`、释放内存；完成队列里属于它的项在锁内丢弃。调用框架
  函数时不持锁，且该调用可能是对这个 `bpf_event` 的最后一次使用（见 3.7）。`bpf_event_free()`
  还把内嵌的两个钩子从 `prof_dev` 链表摘除。

**iter 逻辑与框架调用**：状态和时机由 `bpf_event.c` 持有（何时排空、何时续读、何时关闭、何时
开新一轮）。iter 源只有一种实现，`bpf_event.c` 直接知道 `struct prof_dev`/`struct tp`/
`struct perf_evlist`（`bpf_event` 实例保存 `dev`，`tp` 由 `perf_evsel_tp(evsel)` 取），直接调用
框架提供的函数（`main_epoll_add`、`prof_dev_drain_evsel()`、`prof_dev_close_evsel()`）。
生命周期用 `prof_dev` 钩子接入：`prof_dev` 提供 `enable_hooks` / `disable_hooks` 两个链表，
`struct prof_dev_hook`（回调函数 + list node）内嵌在 `struct bpf_event`；`bpf_event_start()`
确认是 iter 源后挂接；`prof_dev_enable()` / `prof_dev_disable()` 在指定位置遍历链表执行回调，
回调通过 `container_of()` 从钩子找回 `bpf_event`（见 §5）。tep/monitor 中没有 iter 专用函数。

**evsel 绑定**：

- `bpf_event_new()` 对 `src->iter`：确保读线程存在 → `own_cpus = dummy(-1)`、
  `own_threads = {iter_tid}`；attr 强制 `watermark = 0; wakeup_events = 1`（保证每个事件都
  `perf_output_wakeup()`），`inherit = 0`。scope 不决定绑定（`-C` 被忽略，scope 仍传给
  `ops->prepare()`）。
- `bpf_event_bind_outputs()`：iter 源把唯一 fd 写到 key 0；普通源仍按 cpu。
- 1 个 perf_event 是下界：`bpf_perf_event_output` 必须有目标事件，且各源样本 id 靠各自 evsel 区分。

### 3.5 attach 与 link fd

- 普通源：`bpf_event_start()` 最后 `skel->attach(ev->s)`。
- iter 源：不调 `skel->attach()`（模板拿不到 `obj->links.<prog名>`）；遍历 object program，
  找 `expected_attach_type == BPF_TRACE_ITER` 的程序，直接
  `bpf_program__attach_iter(prog, NULL)` 得到 `iter_link`，`bpf_link__fd(iter_link)` 用于
  `bpf_iter_create()`。
- 默认 `link_info` 全 0 = `BPF_TASK_ITER_ALL`，遍历读线程所在 pid namespace 的所有任务；
  未来 `-p/-t` 映射到 `bpf_iter_attach_opts.link_info.task`（§4 约束 11）。

### 3.6 读节流：`bpf_seq_read` 与令牌

- `read(iter_fd, buf, size)` 同步执行程序；`seq->count` 是 `bpf_seq_write()` 写入量，达到 `size`
  时 `bpf_seq_read()` break；下一次 read 从上次 `next()` 取到但未 show 的任务继续，不丢不重。
- 迭代结束会以 `ctx->task == NULL` 调一次程序；随后返回剩余字节，再下一次 read 返回 0（EOF）。
- 程序每成功输出一个事件写 1 字节令牌。用户 `read(fd, tokbuf, K)` 在 K 个事件后返回 K 字节。
- `K` 计算（在 `bpf_event.c` 内）：
  ```
  max_record = sizeof(struct perf_event_header) + perf_sample_max_size(evsel) + margin
  K = min(4096, dev->pages * page_size / max_record)   /* 至少 1 */
  ```
  `perf_sample_max_size()` 从 `order.c` 暴露。页数用 `prof_dev::pages`（`-m` 或 profiler
  默认）：evsel 挂在 evlist 的共享 ring 上时 `evsel->mmap_pages` 始终为 -1。上限 4096 兼容
  v5.8 的 4K seq 缓冲（v5.10+ 为 32K）。
- `-EAGAIN`（MAX_ITER_OBJECTS 100 万对象无输出）与 `-EINTR` 在读线程内重试；其它错误作为完成
  结果交给主线程报错并停该源。
- 多 iter evsel 共用 thread-bound ring 是 libperf 按 `(cpu=-1, tid, overwrite)` 的行为；
  `bpf_event` 不按数量分摊 `K`，靠“完成 → 排空 → 再读”保证同一时刻只一批。

### 3.7 EOF 与关闭链

EOF 只决定 iter 源自身；是否关闭 `bpf_event` 看 `period`（单次/周期）：

- **单次源**：EOF → `bpf_event.c` 关闭自身资源（关 `iter_fd`、`bpf_link__destroy`、
  `skel->destroy`，标记 closed；结构体留给 `tp_list_free()` 的 `bpf_event_free()`）→ 直接调用
  框架函数 `prof_dev_close_evsel(dev, evsel)`，它做：
  ```c
  perf_evlist__del_evsel(dev->evlist, evsel, &reap);
  prof_dev_reap(dev, reap);     /* 排空 ring；reap_done 摘 sample id、detach fd
                                   → __poll_del → dev->nr_pollfd-- */
  perf_evsel__close(evsel);
  perf_evsel__delete(evsel);
  tp->evsel = NULL;
  prof_dev_pollfd_check(dev);   /* 从 prof_dev_hup() 抽出的公共判断：
                                   nr_pollfd == 0 && !inclose && state != INACTIVE &&
                                   ptrace_list 空 → prof->hangup + prof_dev_close() */
  ```
  `perf_mmap` 引用随之归 0（unmap/free），主 epoll 上的 poll fd 移除；`nr_pollfd` 归 0 时走主框架
  既有规则关闭 `prof_dev`（`disable → flush(FINAL) → EXIT → 摘除 → put`），主循环退出。
- 同 dev 还有别的 poll fd（其它事件或其它 iter 源）时 `nr_pollfd > 0`，dev 不关闭；单次 iter 源
  只是自己消失。关闭由 `nr_pollfd` 决定，与 EOF 解耦。
- **周期源**：EOF 只结束本轮，**不关闭 `bpf_event`**，也不调 `prof_dev_close_evsel()`；
  evsel/ring 保留，`nr_pollfd` 不变。
- 空结果 / 全被过滤：首次 read 返回 0，走同一条完成路径（不在 `prof_dev_enable()` 内关闭 dev）。
- 生命周期约定：`prof_dev_close_evsel()` 是对该 event 的最后一次框架操作；它内部可能经
  `prof_dev_close` → `tp_list_free` → `bpf_event_free(ev)` 同步释放 `ev`，故 bpf_event 调用前须
  清好内部引用、不持锁，调用后不再碰 `ev`（`bpf_event_free()` 由 `tp_list_free()` 调一次，
  只对 NULL 安全，不重入）。调用前 worker 已完成这次 read（无在途任务），嵌套的 stop 不会等自己。

### 3.8 周期性 iter 源

- 配置来自事件 ATTR `period=<时间>`，在 `bpf_event_new()` 时确定为周期源（`ev->iter_period > 0`）；
  用户可用命令行为每个 iter 事件单独配置单次/周期。
- 首轮在 enable 后由 `bpf_event_iter_start()` 发起。每轮 EOF 后：关闭本轮 `iter_fd`，保留
  `bpf_event`/`evsel`/link/ring；在 `bpf_event.c` 内启动周期定时（`struct timer`，oneshot，period
  到期回调），到期后 `bpf_iter_create(link_fd)` 新建 iter fd 并提交读任务（新 seq 状态，
  fd 不可 llseek/poll 故每轮必须新建）。周期从上一轮 EOF 起算，不发生重叠。
- 定时器和状态机都在 `bpf_event.c` 内；`-i/--interval` 仍是 `prof_dev` 的语义，与 event ATTR 无关。
- disable/stop 时取消定时并停止读；重新 enable 时（未关闭的周期源）重新开始一轮。
- 读失败时报告错误并停止该源（不自动重试），disable/enable 可重新开始。

### 3.9 演示源 `bpf:iter_demo`

- 演示用，名字 `iter_demo`，事件名 `bpf:iter_demo`。
- 文件全部在 `src/bpf-skel/`（与 `.bpf.c` 同目录）：
  - `iter_demo.bpf.c`：`#define BPF_EVENT_ITER`、`SEC("iter/task")`、CO-RE 读 task 字段、
    `bpf_event_output()`。
  - `iter_demo.h`：事件结构 `struct iter_demo_event`。
  - `iter_demo.c`：用户态部分，`BPF_EVENT_OPS(iter_demo, &iter_demo_ops)`，演示
    `prepare`/`print`（如 rodata 选项、自定义输出），与 `sched_rundelay` 的写法相同。
  - `src/bpf-skel/Build` 增加 `iter_demo.event.o` 与 `iter_demo.o`（构建规则已保证 `.o` 在
    skeleton 生成之后编译）。
- 事件结构：`tgid, pid, prio, policy, comm[16]`（演示从简，不输出 `state`/`cpu`，因此不需要
  相关 CO-RE flavor）；输出形如 `tgid=.. pid=.. prio=.. policy=.. comm=..`。
- 默认 `perf-prof trace -e bpf:iter_demo` 读一遍所有任务 → 输出 → EOF 关闭自身 → evsel 移除 →
  `nr_pollfd` 归 0 → dev 关闭 → 命令退出。

## 4 内核约束（已核实，仅按内核版本标注）

实现时按 CLAUDE.md 在依赖处加 `Kernel constraint:` 注释，并在 `docs/kernel_dependencies.md`
登记一节（"BPF iterator（iter/task）事件源"）。

| # | 约束 | 内核出处 | 引入 commit / 版本 | 依赖 |
|---|---|---|---|---|
| 1 | `iter/task` target 存在；`task_seq_stop` 在 `v==NULL` 时以 `task=NULL` 调一次程序 | `kernel/bpf/task_iter.c` | `eaaacd23910f` ("bpf: Add task and task/file iterator targets"), in v5.8 | 程序判 `ctx->task == NULL` |
| 2 | `bpf_iter_create(link_fd)` 创建匿名 iter fd；`bpf_iter_fops` 只有 open/read/release，无 poll，`no_llseek` | `kernel/bpf/bpf_iter.c`、`include/uapi/linux/bpf.h` | `ac51d99bf81c` ("bpf: Create anonymous bpf iterator"), in v5.8（`367ec3e4834c` in v5.8，非必需） | 一轮一 fd，不能复位；靠读线程 read 触发 |
| 3 | iter 程序可调 `bpf_perf_event_output`（`tracing_prog_func_proto()` default → `raw_tp_prog_func_proto()`，`gpl_only=true`） | `kernel/trace/bpf_trace.c` | v5.8 与当前主线一致 | 源用 GPL license；无需合成样本注入 |
| 4 | `__bpf_perf_event_output()`：`index = flags & BPF_F_INDEX_MASK`；`BPF_F_CURRENT_CPU`→当前 cpu；`index >= max_entries` → `-E2BIG`；flags 非法 → `-EINVAL`；类型须 `PERF_COUNT_SW_BPF_OUTPUT`；`event->oncpu != cpu` → `-EOPNOTSUPP` | `kernel/trace/bpf_trace.c` | `1e33759c788c` ("bpf, trace: add BPF_F_CURRENT_CPU flag..."), in v4.7；`d79313303181` ("bpf, trace: fetch current cpu only once"), in v4.8 | 1 项 map 必须 flags=0；输出必须由 evsel 绑定线程执行 |
| 5 | per-task perf 事件 `event->oncpu` 在任务运行时由 `event_sched_in()` 置为当前 cpu；OFF 时不进 sched_in，`oncpu=-1` | `kernel/events/core.c` | 已有（v3.10 前） | evsel 绑定读线程；首次读在 `perf_evlist__enable()` 之后 |
| 6 | `PERF_EVENT_ARRAY` 写入 fd：`perf_event_fd_array_get_ptr()` 调 `perf_event_read_local()`，仅 `inherit` 的 `-EOPNOTSUPP` 被拒绝；per-task `hw.target != current` 返回 `-EINVAL`，调用方只检查 `== -EOPNOTSUPP`，不拒绝 | `kernel/bpf/arraymap.c`、`kernel/events/core.c` | `62544ce8e01c` in v4.4；`f91840a32dee` ("perf, bpf: Add BPF support to all perf_event types"), in v4.13；v5.8/v5.10/v6.1/当前主线一致 | `inherit=0`；map 绑定可以在主线程做 |
| 7 | `bpf_seq_read()` 以 `seq->count >= size` break；100 万对象无输出返回 `-EAGAIN`；`seq->buf` 4K（v5.8）/32K（v5.10+），溢出 `-E2BIG`；break 后下次 read 续读不丢不重 | `kernel/bpf/bpf_iter.c` | `bpf_seq_read` v5.8；`MAX_ITER_OBJECTS` `e679654a704e`, in v5.9；32K `af65320948b8`, in v5.10 | 令牌节流；K ≤ 4096；重试 `-EAGAIN`/`-EINTR` |
| 8 | `bpf_iter_run_prog()` 返回非 0 变成 `-EAGAIN` | `kernel/bpf/bpf_iter.c` | v5.8/当前主线 | iter 程序永远 `return 0` |
| 9 | `bpf_seq_write` 仅 `BPF_TRACE_ITER` 可用，`gpl_only=true`，seq 溢出 `-EOVERFLOW` | `kernel/trace/bpf_trace.c` | v5.8 已有 | GPL license；chunk 限长 |
| 10 | task iterator 状态保存在 `seq->private`（`info->tid`）；`init_seq_pidns()` 用 `task_active_pid_ns(current)`（读线程的 pid ns） | `kernel/bpf/task_iter.c` | v5.8 | 跨 read 续读；遍历范围 = 读线程 ns（与主线程同进程同 ns） |
| 11 | `link_info.task.{tid,pid,pid_fd}` 支持单进程/线程范围（默认 `BPF_TASK_ITER_ALL`） | `kernel/bpf/task_iter.c`、`include/uapi/linux/bpf.h` | 随 `eaaacd23910f` in v5.8；后续字段按版本核实 | 未来把 `-p/-t` 映射到 `bpf_iter_attach_opts.link_info` |
| 12 | `perf_output_wakeup()` 置 `rb->poll`，`perf_poll()` 取走；`wakeup_events`/watermark 控制阈值 | `kernel/events/ring_buffer.c`、`kernel/events/core.c` | 已有 | iter evsel 强制 `wakeup_events=1, watermark=0` |
| 13 | libbpf open 时按 `iter+` sec_def 设 `expected_attach_type = BPF_TRACE_ITER`；`bpf_program__attach_iter()` 用 `BPF_LINK_CREATE(BPF_TRACE_ITER)`；skeleton 自动 attach 也会 attach iter 程序 | `lib/bpf/libbpf.c` | 本仓库 libbpf（本地补丁） | 只按 `expected_attach_type` 识别；iter 源自己 attach、跳过 `skel->attach()` |
| 14 | 未声明 `max_entries` 的 `PERF_EVENT_ARRAY` 在 load 建 map 时由 libbpf 填 possible cpus；open 读到 0 | `lib/bpf/libbpf.c` | 本仓库 libbpf | iter 源显式 `max_entries=1` 并在 open 校验 |
| 15 | `bpf_event_filter` 注入窗口与 BTF 要求不变（open 后 load 前替换；事件 struct 可写）；`PERF_EVENT_ARRAY` 对 perf 文件的引用在 map 释放时清理 | `src/bpf_expr_filter.c`、`kernel/bpf/arraymap.c` | `3b1efb196eee` in v4.8 等 | iter 源共用过滤/字段/help/print；BPF 对象与 evsel 关闭顺序可任选 |

版本以对应内核源码的 `git describe --contains` 核实；提交说明按
`<12位SHA> ("<subject>"), in v<版本>` 写。

## 5 接口改动与实现步骤

按「源码 → 测试 → 文档」提交拆分。模块边界按 CLAUDE.md 的 `### 模块边界设计准则`：
bpf_event 结构体不透明；状态和时机全部由 `bpf_event.c` 持有；接口按生命周期排列；通知是边沿
回调；读线程和共享队列由模块持有；`bpf_event.c` 直接知道 `prof_dev`/`tp`/`evlist` 并调用框架
提供的函数（生命周期用 `prof_dev` 的钩子链表，见 Step 4）。

`src/bpf_event.c` 源码按六段组织：结构体、`bpf_event` 注册、模块、`bpf_event_source`、
`bpf_event_iter`、`bpf_event`；iter worker 和 iter 生命周期函数统一放在 `bpf_event_new()` 之前。

### Step 1：BPF 侧头文件

- `src/bpf-skel/perf_output.bpf.h`：`BPF_EVENT_OUTPUT_FLAGS`（默认 `BPF_F_CURRENT_CPU`）、
  `BPF_EVENT_PERF_EVENTS_MAX_ENTRIES`（默认 0）两个可覆盖宏；map 加 `__uint(max_entries, ...)`。
- `src/bpf-skel/bpf_event.bpf.h`：`BPF_EVENT_ITER` 下设上述宏，定义带成功才写令牌的
  `bpf_event_output()`。

### Step 2：`bpf_event.c` 读线程与 iter 状态机（核心，都在此文件）

`src/bpf_event.h` 接口调整：

```c
/* 一次 bpf_event 实例的配置：跟踪范围 + iter 源的事件 ATTR 周期。 */
struct bpf_event_config {
    struct bpf_event_scope scope;   /* 要跟踪什么，原 bpf_event_new 的 scope 参数 */
    u64 period;                     /* iter 源：ns；0 = 单次（默认），>0 = 周期 */
};

/* dev 为事件所属设备；bpf_event 保存它，供调用框架函数（drain/close）及挂接生命周期钩子使用。 */
struct bpf_event *bpf_event_new(struct bpf_event_source *src,
                                const struct bpf_event_config *config,
                                const struct perf_event_attr *tmpl,
                                struct prof_dev *dev);
/* iter 源的生命周期钩子在 bpf_event_start() 成功后自动挂到 dev，无额外公开接口。 */
```

`struct bpf_event_scope` 本身不变（模块 ABI 1 不变）；`bpf_event_config` 是 perf-prof 内部接口
的配置结构，`scope` 由 `bpf_event_new()` 拷贝保存，并仍按原样传给源自己的 `ops->prepare()`。

`src/bpf_event.c` 实现：

- `source_parse()`：只按 `bpf_program__expected_attach_type() == BPF_TRACE_ITER` 判 `iter`；
  校验唯一 iter 程序、`max_entries == 1`。
- 读线程单例（线程、队列、完成队列、notify eventfd、主循环回调、`main_epoll_add`）：
  首次 iter `bpf_event_new()` 时创建；`bpf_event_iter_notify()` 在主线程处理完成；
  全局至多 1 个在途读任务；`stop/free` 等读完成、清队列、取消周期定时。
- `bpf_event_new()`：iter 源取读线程 `tid`，`own_cpus=dummy(-1)`、`own_threads={tid}`，
  强制 `watermark=0; wakeup_events=1`；记录 `iter_period`（0 单次 / >0 周期）与 `dev`。
- `bpf_event_bind_outputs()`：iter 源 key=0；普通源按 cpu。
- `bpf_event_start()`：iter 源遍历 program 找 `BPF_TRACE_ITER`，`bpf_program__attach_iter()`，
  不调 `skel->attach()`；成功后把内嵌的 `iter_start_hook` / `iter_stop_hook` 挂到
  `dev->enable_hooks` / `dev->disable_hooks`。
- `bpf_event_iter_start()`（static）：若未关闭，`bpf_iter_create(link_fd)` 建 iter fd，计算 chunk K
  （用 `dev->pages`），提交首批读任务（加入 ready 队列并唤醒读线程）。
- `bpf_event_iter_stop()`（static）：撤 ready、等在途读、关 `iter_fd`、取消周期定时（link/skel 留给 free）。
- 钩子回调 `bpf_event_iter_start_hook()` / `bpf_event_iter_stop_hook()` 用 `container_of()`
  从 `struct prof_dev_hook` 找回 `bpf_event` 并调用上述函数。
- 完成处理：按 §3.4/§3.6/§3.7/§3.8 执行 `prof_dev_drain_evsel()`→续读 / EOF→(单次
  `prof_dev_close_evsel()` | 周期定时)；调用框架函数时不持锁，`prof_dev_close_evsel()` 后不再
  访问 `ev`。
- `bpf_event_free()`：NULL 安全；从 `prof_dev` 链表摘除钩子、停读、清队列、销毁 link/skel、释放。
- 周期定时用 `struct timer`（`timer.h`）放在 `bpf_event` 内（仅 `period>0` 时初始化），
  回调在 `bpf_event.c` 内开新一轮。

### Step 3：`tep.c` 适配

- `struct tp` 增加 `u64 period`；事件 ATTR 解析增加 `period=`（时间后缀 -> ns；缺省/0 单次；
  非 iter 源报错）。`period` 解析可复用/抽出 `monitor.c` 的 `nsparse`。
- `tp_evsel_new()` 的 bpf 分支构造 `bpf_event_config`（跟踪范围 + 事件 ATTR 的 period），
  连同 `tp->dev` 传给 `bpf_event_new()`。
- 不新增生命周期包装函数，生命周期完全由 `bpf_event.c` 通过 `prof_dev` 钩子接入。

### Step 4：`monitor.c` 最小接入

- 导出两个框架函数（monitor.h），由 `bpf_event.c` 直接调用：
  - `void prof_dev_drain_evsel(struct prof_dev *dev, struct perf_evsel *evsel);`
    （主线程，排空该 evsel 写入的 mmap：`prof_dev_drain_mmap()` / `order_drain()`）
  - `void prof_dev_close_evsel(struct prof_dev *dev, struct perf_evsel *evsel);`
    （主线程：`perf_evlist__del_evsel()` + `prof_dev_reap()` + `perf_evsel__close/delete()` +
    `tp = perf_evsel_tp(evsel)`、`tp->evsel = NULL`；`prof_dev_get/put` 保护；再调
    `prof_dev_pollfd_check(dev)`）
- 把 `prof_dev_hup()` 末尾的 `nr_pollfd == 0 && ...` 判断抽成 `prof_dev_pollfd_check(dev)`，
  EPOLLHUP 与 iter close 共用。
- 生命周期钩子：`struct prof_dev` 增加 `enable_hooks` / `disable_hooks` 两个链表，
  `struct prof_dev_hook { struct list_head node; void (*fn)(struct prof_dev_hook *hook); }`。
  链表由 `bpf_event.c` 直接操作（`list_add_tail` 挂接、`list_del_init` 摘除），框架只提供
  链表头并在生命周期位置执行回调：
  - `prof_dev_enable()`：`perf_evlist__enable()` 且 `prof->enabled()` 后、状态仍 ACTIVE 时，
    遍历 `enable_hooks` 执行每个 `hook->fn(hook)`；
  - `prof_dev_disable()`：在 `perf_evlist__disable()` 之前，遍历 `disable_hooks` 执行回调。
- 其余（notify fd、完成队列、drain→续读、EOF 事件移除、周期定时）都不在 monitor.c。

### Step 5：演示源 `bpf:iter_demo`

- 新增 `src/bpf-skel/iter_demo.bpf.c`、`src/bpf-skel/iter_demo.h`、`src/bpf-skel/iter_demo.c`
  （`BPF_EVENT_ITER`、`SEC("iter/task")`、`BPF_EVENT_OPS(iter_demo, ...)` 演示 prepare/print）。
- `src/bpf-skel/Build` 增加 `iter_demo.event.o`、`iter_demo.o`。
- `trace -e bpf:iter_demo` 即「读一遍所有进程、输出、退出」。

## 6 测试

`tests/test_bpf_event.py`（遵守约定：`PerfProf.run()` 迭代 + `result_check`）：

1. `list`/`help`：出现 `bpf:iter_demo`，显示 desc 与字段。
2. `trace -e bpf:iter_demo` 自行退出（无需 `-N`/timeout），stdout 有任务行且字段正确，
   退出码 0、无 memleak。
3. `/EXPR/` 过滤少量命中与全部过滤（不存在条件）都能正常退出不挂起。
4. `--order` 下完成并退出。
5. 混合事件 `trace -e bpf:iter_demo,sched:sched_switch`：iter EOF 只移除自己的 evsel，
   `nr_pollfd > 0` dev 不关闭，命令继续；`-N` 结束，sched 事件正常（验证 EOF 不直接关 dev）。
6. 两个 iter 源同命令 `trace -e bpf:iter_demo,bpf:iter_demo`：各自独立 EOF/关闭，全部移除后 dev 退出。
7. ATTR：`period=` 缺省/`=0` 为单次行为；`period=...` 语法解析；对非 iter 事件使用报错
   （周期行为本身暂不实现，测试按实现进度补）。
8. 内核 < 5.8 或无 BTF：skip 或报清晰错误（含 "may need a newer kernel or kernel BTF"）。

## 7 文档同步

- `docs/kernel_dependencies.md`：新增「BPF iterator（iter/task）事件源」一节（§4 约束与出处）。
- `docs/modules.md`：bpf_event 一节补 iter 源（识别、读线程与框架调用、prof_dev 钩子、
  单 per-task evsel、令牌节流、EOF 关闭链、事件 ATTR `period=`）。
- `docs/bpf_event_filter.md`：iter 源同样支持 `/EXPR/`，事件 struct 须可写。
- `docs/main_options.md` 及事件语法相关文档（`README*.md`、`docs/profilers/*.md`、
  `skills/perf-prof/`）：补充 `period=` 事件 ATTR（仅 iter 源）、`bpf:iter_demo` 示例。
- `docs/images/make_framework.py`（重新生成 `perf-prof_framework.svg`）/ `docs/index.html`：
  如果列出事件源形态，补 iterator 源。
- 本 plan 在 `docs/plans/`。

## 8 未来扩展

1. 更多 iterator 源（`task_file`、`task_vma`、`tcp`、`udp`、`bpf_map_elem` 等），框架不变。
2. ~~完成 `period=` 周期源（§3.8 定时/轮次状态机）。~~（已实现）
3. `-p/-t` → `link_info.task` 范围过滤；cgroup 等目标的自有 link_info。
4. open-coded iterator（BPF 程序内 `bpf_for_each`，v6.7+）：与 iter fd 模型是两条路。
5. 栈/变长数据：iter 程序里 `bpf_get_task_stack()`；`iter/task_vma` 取 maps。
6. 初始状态注入：`multi-trace`/`task-state` 用快照做起点。
7. 聚合事件：`iter/bpf_map_elem` 周期读 map，同样走 perf_event_output。
8. 外部模块（`.event.so`）：iter 源应自动工作，补模块测试。

## 9 未决问题 / 风险

- **示例源**：`bpf:iter_demo` 的字段最终为 `tgid, pid, prio, policy, comm[16]`
  （演示从简，去掉 state/cpu）。
- **事件 ATTR 名**：已确定为 `period=`（与全局 `--period` 采样周期概念区分）。
- **读线程创建时机**：per-task evsel 在 `perf_evlist__open()` 就需要读线程 tid，因此线程在第一个
  iter 源 `bpf_event_new()` 时创建（不是首次读任务），之后一直保留。
- **chunk 公式**：`perf_sample_max_size` 依赖 `sample_type` 与事件 struct 大小，需在真实内核上
  验证加 header 与余量后不 overflow（否则出现 lost）；`dev->pages`/`-m` 的影响要测。
  `perf_sample_max_size()` 已从 `order.c` 导出；页数取 `dev->pages`（evsel 的 `mmap_pages`
  始终为 -1）。
- **stop 等待在途读**：Ctrl-C/disable 时若正读到一半（大量被过滤任务），需等该 read 返回；
  有限但有可感知延迟，需实测确认。
- **prof_dev_close_evsel 重入**：它内部可能经 `prof_dev_close` → `tp_list_free` →
  `bpf_event_free(ev)` 同步释放 ev；实现中按此处理：调用前清好 `ev->evsel` 与自身资源、不持锁，
  调用后不再访问 ev。
- **evsel 移除失败**（`perf_evlist__del_evsel()` 返回 `-EBUSY` 等）的处理路径。
- **`period=` 周期源**已实现：从上一轮 EOF 起算、无重叠、每轮新 iter fd。
- **多 iter evsel 共享 map/ring** 由 libperf 决定（同 dev 绑同一读线程 tid）；bpf_event 不介入。
- **`-i` 语义**仍归 `prof_dev`，与 iter 的 `period=` 独立。
- **老内核**：< 5.8 无 iter/task，load/attach 失败给出清晰提示。
- **sleepable iter 程序**（`iter.s/`）：暂不考虑。

## 10 提交拆分

已提交的源码（8 个，按顺序）：

1. `bc0fbf0 order: export perf_sample_max_size()`
2. `2da0cd6 monitor: add evsel drain/close helpers and pollfd check`
3. `58df347 bpf-skel: iter source output flags, one-entry map and seq token`
4. `aefe3dd bpf-skel: keep expr_filter() from specializing on a constant event address`
5. `0709a4c bpf_event: dump program instructions when loading fails`
6. `d229b5a bpf_event: iterator sources, reader thread and lifecycle`
7. `92b3a5d monitor: start and stop iterator sources with the device`
8. `0536d81 bpf-skel: add bpf:iter_demo demo source`

2026-12-20 review 后的调整（`prof_dev` 钩子、`bpf_event.c` 分区、`dev->pages`、`iter_demo`
去掉 state/cpu）已折回上述源码提交；`period=` 的 `-e` 帮助文本（`monitor.c`）与
`struct bpf_event_config` 前向声明（`bpf_event.h`，避免外部模块编译告警）也随相关源码提交。

已提交的测试与文档：

- 测试：`4faf3cb tests: bpf:iter_demo iterator source`（`tests/test_bpf_event.py`）。
- 文档：§7 全部 + 本 plan 的最终版（`Status:` 回填为 Done），见本文件所在提交。

## 11 实现与设计的差异

1. **框架生命周期改为 `prof_dev` 钩子**：原设计用 `tp_bpf_iter_start()` / `tp_bpf_iter_stop()`
   由 monitor 遍历 evsel 调用。实现改为 `prof_dev` 提供 `enable_hooks` / `disable_hooks` 两个
   链表；`struct prof_dev_hook`（`fn` + list node）内嵌在 `struct bpf_event`；`bpf_event_start()`
   确认 iter 源后挂接，`prof_dev_enable()` / `prof_dev_disable()` 在指定位置执行链表回调，回调经
   `container_of()` 找回 `bpf_event`。tep 中不再有 iter 专用函数，monitor 不知道 iter。
2. **`bpf_event_output()` 防常量地址特化**：宏内先取局部 `__ev = (event)` 再
   `barrier_var(__ev)`，避免 clang 对单个全局事件地址特化 static `expr_filter()` 并留下
   `ld_imm64` 重定位，替换占位符后被 libbpf 套到新指令上导致 verifier 报告
   `BPF_LDX uses reserved fields`。设计稿原直接传 `event`。
3. **chunk 页数取 `dev->pages`**：`bpf_event_iter_chunk()` 不再读 `evsel->mmap_pages`（evsel
   挂在 evlist 共享 ring 上时它始终为 -1），改为 `dev->pages`，公式同 §3.6。
4. **读线程 `release` 门控**：读线程完成一次 `read()` 后等在 `release` 条件变量上，主线程消费
   完成项（先排空 ring，必要时提交下一批）后才放行下一次 read。设计稿只要求“全局至多 1 个
   在途读任务”，实现用显式条件变量保证。
5. **`bpf_event.c` 分区**：按 结构体 → `bpf_event` 注册 → 模块 → `bpf_event_source` →
   `bpf_event_iter` → `bpf_event` 重新排列；iter worker 与 iter 生命周期函数（含钩子）全部
   移到 `bpf_event_new()` 之前。设计稿没有规定文件内顺序。
6. **`iter_demo` 字段精简**：去掉 `state` 和 `cpu`，只保留 `tgid, pid, prio, policy, comm[16]`；
   因此删除了 `task_struct::state` / `task_struct::cpu` 的 CO-RE flavor 和对应内核约束注释
   （§4 表格中的约束仍适用于其他 iter 源）。
7. **新增加载失败调试输出**：`-v` 下 BPF 对象加载失败时，用 `bpf_event_dump_progs()` 通过
   `print_bpf_insn()` 打印每个程序待加载的指令，用于排查 verifier 拒绝。设计稿没有此功能。
8. **`period>0` 的实现**：初版在 `bpf_event_new()` 直接报错
   `periodic iterator sources are not supported yet`；后续按 §3.8 补上周期定时与轮次状态机
   （`iter_timer` + `bpf_event_iter_round_start()`，读失败停止该源）。
9. **实际提交拆分**与 §10 原预计的 6 个不同：实际按最小粒度拆成 8 个源码提交，
   `order` 导出、`monitor` 助手、加载失败指令打印、`expr_filter` 常量地址修正各自独立成提交
   （见 §10）。
10. **`bpf_event_start()` 内的顺序**：实现为先 `bpf_event_bind_outputs()` 再
    `bpf_event_attach_iter()`（设计稿原顺序写反）。
11. **`bpf_event_free()` 不重入**：只由 `tp_list_free()` 调用一次（NULL 安全）；设计稿原写
    “幂等，可安全被重入调用”不成立，已按实现修正 §3.7。
