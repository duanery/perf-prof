# perf-prof 项目 — 编码指南

本文档面向 **改动 perf-prof 源码** 的场景（增加分析器、修改解析器、维护 lib/ 等）。
使用 perf-prof 工具做性能分析请看 [docs/tool_usage.md](docs/tool_usage.md) 与 [skills/perf-prof/SKILL.md](skills/perf-prof/SKILL.md)。

## 项目概述
**perf-prof**是一个linux系统级的分析工具，可以长期运行，且安全可靠，兼容性广，性能良好。

### 工具特色
- 基于`libperf`和`libtraceevent`、`libbpf`库。
- 采样事件不写文件，在内存中处理后直接丢弃。
- 兼容旧linux内核，需要支持perf_event。
- 用户态实现，安全，可以快速迭代。

### 工具定位

perf-prof的目标是为问题分析提供更多可能，在性能、灵活性、跟踪时效、兼容性之间权衡。

**Linux跟踪工具优先级**（类比编程语言）：

| 优先级 | 跟踪工具 | 类比语言 | 适用场景 |
|--------|----------|----------|----------|
| 1 | bcc/bpftrace/bpftime | C/C++/Rust | 性能影响最小，内核态聚合，高频事件 |
| 2 | perf-prof | JavaScript/TypeScript | 兼容3.10旧内核、延迟根因分析、紧急问题快速拼命令 |
| 3 | perf/ftrace | Python | 短时采样后离线分析，无长期运行需求 |
| 4 | 其他 | Shell | 特定场景 |

**perf-prof的核心优势**：
- **兼容性**：支持3.10等旧内核（仅需perf_event），bcc/bpftrace需要4.1+内核
- **延迟分析**：multi-trace提供延迟根因分析能力（--detail还原中间细节），bcc需要自行编写复杂逻辑
- **快速上手**：内建分析器覆盖常见场景，紧急问题可直接拼命令，无需编写代码
- **实时处理**：事件在内存中实时处理后丢弃，可长期运行

**python分析器的独特价值**：
- bcc需要掌握eBPF C代码（不同prog类型参数不同、可调用的bpf helper不同）、perf_event、tracepoint、kprobe、poll等底层细节
- bpftrace需要学习一套新的跟踪语言、大量新函数，且限制较大
- perf-prof python把采样事件转换为PerfEvent对象，用户不需要关注如何采样、不需要关注内核逻辑，只需了解事件成员即可开始分析（使用help生成模板后修改）


## 项目代码结构

**改动源码前先按此地图定位——修改分析器、事件解析、栈回溯、时间戳转换等常见任务都会来这里查。**

### 顶层目录

```
perf-prof/
├── src/                  # 项目源码：框架 + 所有分析器（52 个 .c 文件）
│   ├── bpf-skel/        # BPF skeleton 程序（bpf_kvm_exit 用）
│   ├── filter/          # 三层事件过滤器实现
│   └── sqlite/          # SQLite 引擎和扩展（sql profiler 用）
├── lib/                  # 第三方基础库（多来自 Linux 内核）
│   ├── perf/            # libperf：perf_event 封装、evlist、mmap、cpu_map、thread_map
│   ├── traceevent/      # libtraceevent：tracepoint 二进制格式解析
│   ├── bpf/             # libbpf：BPF 程序加载/卸载
│   ├── subcmd/          # 子命令解析、parse-options
│   ├── api/             # sysfs / debugfs / tracing_path 等 API 封装
│   ├── symbol/          # ELF 符号解析
│   └── lockdep/         # 锁依赖检查
├── arch/                 # 体系结构相关（x86, ARM, RISC-V, PowerPC 等）
├── include/              # 公共头文件（uapi 等）
├── build/                # 构建脚本、fixdep、Makefile 片段
├── tests/                # pytest 测试（每个分析器一个测试文件）
├── docs/                 # 项目文档
├── tools/                # 独立分析工具（脚本 + python 模块 + 设计文档）
├── packages/             # 打包脚本、standalone python 下载脚本
└── skills/               # AI 技能包：perf-prof/（问题分析）、refactor-design/（本项目重构流程）
```

### `src/` — 核心框架 + 分析器

下表按文件定位；按能力查可复用的模块及其使用注意事项见 [docs/modules.md](docs/modules.md)。

**核心框架文件（所有分析器都会用到）：**

| 文件 | 职责 |
|-----|-----|
| `src/monitor.c/h` | 核心监控框架：`profiler` 注册、`prof_dev` 生命周期、evlist 打开、事件分发 |
| `src/tep.c/h` | trace 事件解析器：解析 `-e` 事件字符串，识别 tracepoint / kprobe / uprobe / profiler 头部 |
| `src/trace_helpers.c/h` | trace 事件辅助工具：符号解析、栈回溯 |
| `src/stack_helpers.c/h` | 栈遍历、火焰图、键值栈聚合 |
| `src/latency_helpers.c/h` | 延迟统计（tdigest 分布） |
| `src/count_helpers.c/h` | 计数分析辅助 |
| `src/tp_struct.h` | tracepoint 结构体定义 |
| `src/order.c` | 多 CPU ringbuffer 事件时间序合并 |
| `src/two-event.c` | 两两事件配对分析（multi-trace 底层） |

**基础服务源码：**

| 文件 | 职责 |
|-----|-----|
| `src/comm.c` | pid → 进程名映射，跟踪进程创建/改名 |
| `src/convert.c` | 时间戳转换（perf → tsc / kvmclock / monotonic） |
| `src/expr.c` | 基于 c4 的表达式编译器（事件属性 EXPR、trace event 用户态过滤器 fallback）；`CONFIG_LIBBPF` 下还含 `expr_to_bpf()` 后端 |
| `src/bpf_expr_filter.c` | BPF 事件源的内核态过滤器：把编译好的表达式装进 BPF 程序 |
| `src/event-spread.c` | 事件传播：Guest → Host 联合分析 |
| `src/net.c` | 事件传播的 TCP 承载 |
| `src/pystack.c` | 持续跟踪 Python 堆栈 |
| `src/vcpu_info.c` | 基于 virsh 输出获取虚拟机 vcpu 信息 |
| `src/ptrace.c` | ptrace 跟踪目标进程新建的线程/子进程 |
| `src/dwarf_unwind.c` | DWARF 用户态栈回溯（需 `CONFIG_LIBUNWIND`） |
| `src/perfeval.c` | perf 事件 evaluation（辅助功能开销评估） |
| `src/help.c` `src/list.c` `src/misc.c` | 帮助、列出事件、杂项工具 |

**分析器源码（每个分析器一个 .c 文件，通过 `PROFILER_REGISTER()` / `MONITOR_REGISTER()` 注册）：**

| 分类 | 文件 |
|-----|-----|
| CPU 性能 | `profile.c`, `top.c`, `oncpu.c`, `cpu-util.c` |
| 内存 | `kmemleak.c`, `kmemprof.c`, `page-faults.c` |
| 调度进程 | `task-state.c`, `sched.c` |
| 延迟/多事件 | `multi-trace.c`, `nested-trace.c`（依赖 `two-event.c`） |
| 虚拟化 | `kvm-exit.c`, `kvmmmu.c`（`vcpu_info.c` 提供支撑） |
| I/O / 存储 | `blktrace.c`, `llcstat.c`, `tlbstat.c` |
| 硬件性能 | `hwstat.c`, `ldlat-loads.c`, `ldlat-stores.c`, `split-lock.c` |
| 中断/定时器 | `hrtimer.c`, `hrcount.c`, `irq-off.c`, `watchdog.c` |
| 事件跟踪 | `trace.c`, `event-care.c`, `stat.c`, `percpu-stat.c`, `agg.c` |
| 断点/内存读 | `breakpoint.c`, `kcore.c` |
| 探针管理 | `usdt.c` |
| 脚本/查询 | `python.c`（需 `CONFIG_LIBPYTHON`）, `sql.c`（+ `src/sqlite/`） |
| BPF 事件 | `bpf_kvm_exit.c`（+ `src/bpf-skel/kvm_exit.bpf.c`） |

### `src/filter/` — 三层过滤器

- `bpf_filter.c` + `perf_event.bpf.c`：eBPF 过滤器（内核态最强大）
- `tp_filter.c`：tracepoint（ftrace）事件过滤器
- PMU 过滤器散落在各分析器 attr 设置里（`--exclude-user/kernel/guest/host`）

改过滤器逻辑一定会碰这个目录。

### `src/bpf-skel/` — BPF Skeleton

- `kvm_exit.bpf.c`：目前唯一的 BPF 程序（`bpf_kvm_exit` 分析器用）
- `bpf_event.bpf.h`：每个 BPF 程序都包含它（且只包含它）：`BPF_EVENT_DESC()`、
  `bpf_event_output()`，以及它带入的 `perf_output()` 与 `DEFINE_EXPR_FILTER()`
- `expr_filter.bpf.h`：`DEFINE_EXPR_FILTER()` 占位符宏（见"BPF 事件源的内核态过滤"）
- `perf_output.bpf.h` / `bpf_flags.bpf.h`：事件输出与 vmlinux.h 可能缺的 uapi 标志
- `slot_check.bpf.c`：构建期寄存器自检的被测样本，不链接进 perf-prof
- `vmlinux.h`：内核类型定义（构建时通过 `bpftool btf dump` 生成）
- `kvm_exit.skel.h`：libbpf 生成的 skeleton 头文件（构建时生成）

### BPF 事件源的内核态过滤

BPF 程序生成的事件也能做**内核态**过滤：用户给的表达式被当作 `expr_filter()` 的函数体，编译成eBPF 指令后替换掉 BPF 程序里的占位符，不满足条件的事件根本不会输出到用户态。
涉及的文件、指令映射表、实例见 [docs/bpf_event_filter.md](docs/bpf_event_filter.md)。

改动时的硬约束：

- **注入窗口**：必须在 `bpf_object__open()` 之后、`bpf_object__load()` 之前替换。subprog 是在 load 内部才被复制进各调用点的，所以替换后的指令数**可以**和占位符不同，不需要预留补丁区。
- **占位符不能随便改**：`__noinline` + `asm volatile` 消费 `event`、不引用任何全局变量，  这几条缺一不可（各自去掉后的失败方式见该文档第六节）。
- **给新 BPF 程序加过滤**：`.bpf.c` 里写 `DEFINE_EXPR_FILTER(struct 你的事件类型)`、输出时调
  `bpf_event_output(ctx, data)`（`bpf_event.bpf.h` 提供，内部就是 `if (expr_filter(data))
  perf_output(...)`；因为占位符的类型来自 `DEFINE_EXPR_FILTER()`，它只能是宏）。
  事件结构体须为定长 struct、成员是标量或标量数组，且位于可写内存（`.bss` 或 map value，因为表达式允许赋值）。
- **不支持的构造要在编译期报错**，别把问题留给 verifier 报晦涩信息。
- **内核版本判断放在生成指令之前**，且是运行时的（如有符号 `/` `%` 需 6.6+）—— perf-prof 编译一次、可能跑在任意内核上。

### `src/sqlite/` — SQL 引擎

- `sqlite3.c` + `perf_tp.c`：`sql` 分析器把事件流通过 SQLite 虚拟表暴露给 SQL 查询
- **amalgamation 完全独立、每 3 个月更新一次**：`sqlite3.c` 是 SQLite 官方发布的 amalgamation 单文件源码，与 perf-prof 其它代码零耦合。升级时整体替换 `sqlite3.c` / `sqlite3.h`（和 `shell.c`），**不要**在里面打补丁——本地补丁会在下次同步时全部丢失。仅项目自身的胶水层写在 `perf_tp.c`。

### 核心数据结构（记住这四个）

- **`struct env`**（`src/monitor.h`）— 全部命令行选项参数的落点
- **`profiler`（即 `struct monitor`）**（`src/monitor.h`）— 一个分析器的接口定义（`init` / `deinit` / `interval` / `read` / `sample` / `filter` / `reinit` 等回调）
- **`struct prof_dev`**（`src/monitor.h`）— 分析器**实例**：Attach 的 cpus/threads、`perf_evlist`、order、时间戳转换器、当前 profiler 指针
- **`struct tp`**（`src/tep.h`）— 单个事件（`sys:name` / kprobe / uprobe / profiler）解析后的表示，含 kprobe_func / uprobe_path / probe_offset / filter / attr 等

### 事件处理管道
```
事件源 → 内核过滤器 → perf ringbuffer → order 排序 → 分析器 sample() 回调 → 输出
```
- 三层过滤：eBPF、PMU、ftrace（trace event 过滤器）
- Attach 维度：CPU、PID、TID、workload、cgroups
- 栈处理模式：perf top 风格、火焰图、键值栈

### `lib/` — 基础库

大多数改动都是**读**这些库；很少改。

- `lib/perf/`：`perf_event_open` 封装、evlist、evsel、mmap ringbuffer、cpu_map、thread_map
- `lib/traceevent/`：tracepoint 事件二进制 → 字段名/类型 解析；plugins/ 是 kmem/kvm/sched 等特殊格式化
- `lib/bpf/`：libbpf（本仓库有本地补丁；见"未提交的历史修改"）
- `lib/subcmd/`：`parse-options`、`exec-cmd`、`run-command`
- `lib/api/`：`fs/`（sysfs/debugfs/tracing_path）、`fd/array`、`cpu/debug`
- `lib/symbol/`：ELF 符号、demangle
- 独立小工具：`rbtree.c` `rblist.c` `strlist.c` `thread_map.c` `cgroup.c` `epoll.c` `tdigest.c`（P99 分位）、`rpmalloc.c`、`demangle-cxx.cpp` `demangle-java.c` `demangle-rust.c`

### `tools/` — 独立工具集

基于 perf-prof 构建的独立分析工具，每个工具自包含（脚本 + 可选 python 模块 + 设计文档），不编译进主二进制。

**仓库现有工具**（git 跟踪的全部内容）：

| 工具 | 文件 | 说明 |
|-----|-----|-----|
| func_latency | `func_latency.sh` + `func_latency.py` + `func_latency_design.md` | uprobe/kprobe 函数调用路径延迟分析：shell 组装事件串，python 按完整调用路径聚合耗时 |
| exec_trace | `exec_trace.py` + `exec_trace_design.md` | 事件触发时的进程上下文快照：默认挂 `sched:sched_process_exec`，覆盖 `-e` 可用于任意事件 |
| kvm_userspace_exit_latency | `kvm_userspace_exit_latency.py` + `kvm_userspace_exit_latency_design.md` | QEMU 处理 KVM userspace exit 的耗时统计 |

**可以新增工具**，三种形态都接受：

| 形态 | 依赖 | 适用 |
|-----|-----|-----|
| `*.py`（基于 perf-prof python） | perf-prof 自身 | 首选。兼容 3.10 老内核，事件采集交给 perf-prof，脚本只写聚合与输出逻辑 |
| `*.bt`（bpftrace 脚本） | bpftrace，4.1+ 内核 | 高频事件、需要内核态聚合 |
| bcc 脚本 | bcc，4.1+ 内核 | 需要 eBPF 完整能力（map、栈聚合等） |

新增工具的约定：

- **命名成套**：`<name>.py`（或 `.sh` + `.py`、`.bt`）+ `<name>_design.md`，同目录、独立自洽。
- **设计文档放 `tools/` 内**（不是 `docs/plans/`），与脚本同名加 `_design` 后缀；`docs/plans/` 只放框架/分析器的设计稿。
- **python 工具带 shebang**：`chmod +x` 后可直接执行。被别的脚本 import 的纯模块（如 `func_latency.py`）保持 0644、不加 shebang。
- **RPM 会自动打包**：`packages/perf-prof.spec` 内会把工具安装到 `/usr/share/perf-prof/tools/`，新增脚本无需改 spec；`*.md` 设计文档不打包。
- **同步 skill 文档**：新增/修改 tools 下的工具，需同步 `skills/perf-prof/references/tools.md` 和 `skills/perf-prof/SKILL.md` 的工具索引。

**提交规则**：每个工具的源码、脚本、设计文档作为一个整体一起提交（见"提交拆分"第 4 条）；配套的 `skills/` 文档更新按文档提交单独成 commit。

### `docs/` — 项目文档

改分析器/事件语法/选项时，同步修改文档。

- **`profilers/`**：每个分析器一份 `.md`（`profile` / `top` / `multi-trace` / `task-state` / `kmemleak` / `blktrace` / `kvm-exit` / `oncpu` / `python` / `sql` / `trace` 等），配 `template.md` 供新增分析器套用。
- **`images/`**：文档配图（`multi-trace-*.png`、`perf-prof_framework.svg`）
- **`images/make_framework.py`**：生成 `perf-prof_framework.svg` 的脚本。框架、事件源、
  内核过滤、BPF 事件模块、分析器分组有变化时，改脚本里的 `framework_svg()` 再重新生成，
  **不要手改 SVG**。用法：`./make_framework.py`（输出到同目录）或 `./make_framework.py OUTDIR`。
- **`plans/`**：设计计划稿，如 `2026-07-01-kprobe-uprobe-format-redesign.md`
- 站点资产：`index.html` / `style.css` / `.nojekyll`
- 权威文档：`perf-prof User Guide.pdf`

## 构建系统

perf-prof 使用类似 Linux 内核 kbuild 的构建框架。

### 构建项目
```bash
# 安装依赖包
yum install -y xz-devel elfutils-libelf-devel libunwind-devel python3-devel

# 安装ebpf依赖包
yum install llvm bpftool

# 构建整个项目
make

# 详细构建
make V=1

# 清理构建产物
make clean
```

关键依赖：
- `libelf` (必需)
- `liblzma` (可选，用于 MiniDebugInfo 解压缩)
- `zlib` (可选)
- `libunwind` (可选，用于 DWARF 用户态栈回溯 → `dwarf_unwind.o`)
- `libpython3-dev` (可选，用于 python 分析器 → `python.o`)
- BTF 支持 (可选，用于 BPF 功能)
- 符号反混淆支持 (可选)
- 内存分配器 (tcmalloc 或 rpmalloc，可选)

### 使用 Standalone Python 构建
无需安装系统 python3-devel，可使用 [python-build-standalone](https://github.com/astral-sh/python-build-standalone) 启用 Python 分析器：

```bash
# 下载（自动检测架构，默认 Python 3.12）
packages/download-python-standalone.sh

# 解压
tar xzf cpython-*.tar.gz

# 使用 standalone Python 构建
make PYTHON=python/bin/python3
```

- `PYTHON=` 选项自动检测 standalone Python 路径，设置 `PYTHONHOME`，添加 `-Wl,-rpath`
- `PYTHON_HOME=` 可覆盖安装路径（RPM 打包时使用，如 `PYTHON_HOME=/usr/lib64/perf-prof/python`）
- 下载源：https://github.com/astral-sh/python-build-standalone/releases
- 包格式：`cpython-{ver}+{tag}-{arch}-unknown-linux-gnu-install_only_stripped.tar.gz`

### 构建文件层次

```
Makefile (主入口)
├── Build (定义顶层目标: lib/ arch/ src/)
├── src/Build (定义perf-prof源文件和子目录)
├── build/Makefile.bin (处理二进制目标构建)
├── build/Makefile.build (处理源文件编译和链接)
├── build/Makefile.include (通用构建规则)
└── scripts/Makefile.include (脚本和工具)
```

**关键规则：**
- 主 Makefile 包含 `build/Makefile.include` 和 `scripts/Makefile.include`
- 功能检测在 `Makefile.config` 中，包含 `build/Makefile.feature`
- 功能检测定义 `HAVE_feature` 用于源码文件，`CONFIG_feature` 用于 `Build` 文件
- 功能检测输出到 `.config-detected`
- 通过 `CROSS_COMPILE` / `LLVM` 变量支持交叉编译
- 可以使用 `O=path` 指定输出目录
- `Build` 文件语法：
  - `bin-y` 指定构建的二进制
  - `perf-prof-y` 指定 perf-prof 二进制链接的 .o 文件与目录
  - `CFLAGS_xx.o` 指定 .o 文件追加的编译选项

**目录 Build 文件机制：**
- 根目录 `Build`：定义主二进制 perf-prof，引用 lib/ arch/ src/
- `src/Build`：定义所有分析器源文件，引用 filter/ bpf-skel/ sqlite/ 子目录
- `lib/*/Build`、`arch/*/Build` 定义各自的源文件

### 构建时配置

**作用于 Build 文件（决定链接哪些 .o）：**
- `CONFIG_LIBELF`：elf 支持（必需）
- `CONFIG_LIBBPF`：启用 ebpf 支持
- `CONFIG_LZMA`：启用 MiniDebugInfo 支持
- `CONFIG_LIBTCMALLOC`：使用 tcmalloc 内存分配器
- `CONFIG_RPMALLOC`：使用 rpmalloc 内存分配器
- `CONFIG_LIBUNWIND`：链接 `src/dwarf_unwind.o`，启用 DWARF 用户态栈回溯
- `CONFIG_LIBPYTHON`：链接 `src/python.o`，启用 python 分析器

**作用于源码文件（决定编译哪些代码分支）：**
- `CONFIG_LIBBPF`：启用 ebpf 相关代码
- `HAVE_LZMA_SUPPORT`：MiniDebugInfo 相关代码
- `HAVE_LIBTCMALLOC`：tcmalloc hook
- `HAVE_RPMALLOC`：rpmalloc hook
- `HAVE_LIBUNWIND`：DWARF 栈回溯代码分支（`src/monitor.c`、`src/trace_helpers.c` 里可见）
- `HAVE_LIBPYTHON`：python 分析器代码
- `HAVE_CXA_DEMANGLE_SUPPORT`：C++ 符号 demangle
- `BPF_SLOT_FIRST_R6`：BPF 表达式过滤器的栈槽基址从 r2 降级到 r6，见下

**`BPF_SLOT_FIRST_R6` — 构建期的寄存器自检：**

BPF 过滤器的表达式栈槽默认映射到 r2–r9（8 个槽），其中 r2–r5 那半只靠 clang 守 BPF 调用约定，
所以每次 configure 实测一遍。不通过、或任何"没法确认"都追加 `-DBPF_SLOT_FIRST_R6`，把槽位降到
只依赖内核机制的 r6–r9（4 个）。这个检查**只降级、不报错**，不要改成 build failure。
细节见 [docs/bpf_event_filter.md](docs/bpf_event_filter.md) 5.2。

## 测试

```bash
# 使用pytest运行所有测试
cd tests
pytest

# 运行特定测试文件
pytest test_profile.py

# 使用自定义运行时和内存泄漏检查运行
pytest --runtime=20 --memleak-check=2000
```

**必须先 `cd tests` 再跑 pytest。** `tests/conftest.py` 在测试前后分别执行`make` 和 `make clean`，靠的是当前目录里的 `tests/Makefile`（只构建测试所需的辅助程序）。
若在项目根目录执行 pytest，命中的是顶层 Makefile：测试前重新编译整个 perf-prof，测试结束时 `make clean` 把 perf-prof 二进制和全部编译产物清掉。

- 使用 pytest 和自定义 fixture 进行运行时和内存泄漏检查
- 测试在运行前自动构建项目
- 每个分析器都有对应的测试文件
- 测试验证输出正确性和内存管理

**测试用例约定**（写新测试时必须遵守，参考 `tests/test_trace.py`、`tests/test_kmemleak.py`）：

1. 顶部固定 imports：
   ```python
   from PerfProf import PerfProf
   from conftest import result_check
   ```
2. 正向用例的模板一律是：
   ```python
   prof = PerfProf([...])
   for std, line in prof.run(runtime, memleak_check):
       result_check(std, line, runtime, memleak_check)
   ```
   **不能**只写 `prof.run(runtime, memleak_check)` 单行——那样不会消费 stdout/stderr，也不会让 `result_check` 触发失败。
3. **不要**直接 `subprocess.run(['./perf-prof', ...], capture_output=True)`。反证测试同样应通过 `PerfProf.run()` 迭代 + 扫 stderr 是否含预期关键字。

## 开发指南

### 开发新分析器

实现任何新功能前先查 [docs/modules.md](docs/modules.md)：已有的能力直接复用，缺的扩展模块，
不要在分析器里另写一份。新增公共模块、或公共头文件的接口变化时，同步该文档。

1. 创建分析器源文件（如 `src/new_profiler.c`）
2. 实现 `profiler` 结构体定义的 `init`、`deinit`、`interval`、`read`、`sample` 等回调
3. 定义分析器的 `name`、`desc` 描述、`argc` 支持的选项
4. 使用 `PROFILER_REGISTER()`（或 `MONITOR_REGISTER()`）注册
5. 在 `src/Build` 中添加 .o 文件（如：`perf-prof-y += new_profiler.o`）
6. 编译、自测：`-h` 查看帮助是否带 EXAMPLES 示例；测试各选项参数
7. 在 `tests/` 中添加对应的自动化测试文件（遵守上文"测试用例约定"）
8. 若涉及事件格式扩展，同步更新：
   - `src/monitor.c` 中 `-e/--event` 帮助字符串
   - `docs/main_options.md`、`docs/tool_usage.md`
   - `README.md`、`README_CN.md`
   - `skills/perf-prof/SKILL.md` 及 `skills/perf-prof/references/profilers/*.md`
   - `docs/profilers/<相关分析器>.md`

### 编码规范
- 遵循 Linux 内核编码风格
- 使用 SPDX 许可证标识符
- 内存管理：使用具有泄漏检测的自定义分配器
- 符号解析支持内核和用户空间符号
- 火焰图生成需要外部 `flamegraph.pl` 脚本

### 设计文档（plan）
- **位置固定**：所有 plan / spec / 设计文档一律放在 `docs/plans/`，
  文件名 `YYYY-MM-DD-<topic>-design.md`。不要放到 `docs/superpowers/`
  或临时目录。
- **完成后回填状态**：一个 plan 落地（源码 + 测试 + 文档三个 commit
  都进仓）后，在 plan 文件顶部把 `Status:` 更新为
  `Done — implemented in commits <src>/<tests>/<docs>`，方便后续查
  阅时区分"设计中"与"已实现"。
- **plan 入库**：plan 记录功能的背景、取舍与审查结论，对后续改动有指引作用，随功能一起提交
  （文档提交，见"提交拆分"第 3 条），`Status:` 回填后再提交最终版。入库的 plan 当作历史记录：
  实现与设计有差异时在 plan 里写"实现与本稿的差异"，不要悄悄改写设计。

### 模块边界设计准则

抽取公共模块、重构分层时，**先按这些准则审接口稿，再写实现**。流程见
[skills/refactor-design/SKILL.md](skills/refactor-design/SKILL.md)。
示例取自 `src/filter/event_filter.c`（event_filter / pid_filter，被 task-state、rundelay 共用）。

1. **结构体不可见**：头文件只放不透明类型 + 接口，调用者不读任何内部字段。
   反例：调用者直接读 `pf->ef.filter`、`pf->dropped` 决定下一步。
2. **依赖只朝下**：底层模块不认识上层类型，上层的数据由上层的适配函数喂进来。
   例：`event_filter` 不见 evsel、prof_dev、raw、`perf_thread_map`；初始线程由
   `pid_filter_add_threads()` 加入。
3. **向上依赖用回调反转**：模块需要上层执行动作（替换 evsel、开关 ftrace_filter）就是向上依赖，
   通过 `ops->xxx()` 回调反转，接口只依赖回调签名；回调的返回值决定模块自己的状态是否生效。
   不要把向上依赖拆成调用者必须遵守的两阶段协议（build → 调用者执行 → commit）。
   反例：`event_filter_build()` 产出 pending、调用者替换 evsel 后再 `event_filter_commit()`；
   正例：`pid_filter_ops.set()`。
4. **状态归谁，时机归谁**：哪个模块持有决定"何时做"的状态，就由它自己决定何时做，
   不把判断甩给调用者；要做的动作若在上层，按第 3 条回调。
   反例：profiler 轮询 `pid_filter_due()` 再去重建；正例：`pid_filter` 自带定时器、到期调 `ops->set()`。
5. **接口按生命周期排列**：new → 加入初始值 → start → 运行期增删/查询 → free，并且必须回答
   "初始值从哪来、第一次的结果怎么拿到"。例：`pid_filter_new()` → `pid_filter_add_threads()` →
   `pid_filter_start()`（`ops->set(initial)`）→ `pid_filter_add/del/match()` → `pid_filter_free()`。
6. **含义不同的状态分开命名**：同一类数据承担两种含义时拆成两个，各自写明何时变化、谁查询。
   例：跟踪集合（match 用，增删立即生效）与内核集合（内核过滤器的副本，`ops->set()` 成功才变）。
7. **通知用边沿触发的回调，不提供查询函数**：也是向上依赖（第 3 条），状态变化时回调一次，
   调用者自己记数，而不是每次去查。例：`ops->ftrace_filter(need)`。
8. **调用方出现两份相似代码，说明边界画错了**：把重复部分下沉到模块。
   反例：task-state、rundelay 各写一份 `*_follow_threads()`。
9. **通用层不带策略**：通用层只做机制，与值的类型相关的策略（时间、阈值）放在派生层。
   例：`event_filter` 没有时间，`pid_filter` 才有增删延迟与丢弃计数。
10. **共享数据由模块持有、带引用计数**：多个实例共用的数据放进模块内部共享，调用方不另存副本。
    例：`value_set` 取代 profiler 自己的 `tid_set`。
11. **接口里不出现具体使用者的概念**：角色、follow 下标、sched 字段名等留在使用者内部；
    至少一个"未来使用者"能不改接口地接上，才算给未来留了可能性。
12. **框架给默认，个体差异按个体预留回调**：一类对象（事件源、分析器）的个体会有框架预见不到的配置与输出，
    框架做通用的默认，并在每个会因个体而异的环节留一个可选的 `ops` 回调，而不是等出现第一个特例再改接口。
    例：BPF 事件源的 `ops->prepare`（源自己的配置）与 `ops->print`（结构体里自带采样栈时，通用的 BTF 打印表达不了）。
13. **只需要现有模块的一个子集时，不要为接上它去扩展那个模块**：按真实需要给最小接口。
    反例：为让 BPF 事件源跟踪多个进程，给 `pid_filter` 加"输出取值集合"；正例：scope 直接给出去重后的 tgid 列表，
    一个静态的 map 就够——用不到 `pid_filter` 的跟随、增删延迟与丢弃计数。
14. **写接口前先核实调用顺序与生命周期**：模块什么时候被创建、由谁持有、能否重载，都在代码里查得到；
    先回答"我依赖的那个结果，在调用我这个接口时是否已经成立"，接口往往就只剩一个动作。
    没查就给"可能不存在 / 可能被替换"加一层兜底，代价是模块里和模块外各存一份同样的数据：
    加时两处写、删时两处删、重载时还要回放，一致性问题全由调用方承担，而兜底不会被触发。
    判断标准：为兜底新增的那份状态，能不能由模块自己持有（见第 10 条）；能，就说明不该另建。

新的返工如果暴露了这里没有的判断，提炼成一条追加到本节（附正例/反例）。

## 常见陷阱与经验教训

本节记录改动 perf-prof 时容易踩到的坑。

### 内核依赖：代码注释 + 登记

perf-prof 使用内核的功能（perf_event、tracepoint、ptrace、eBPF……），于是依赖了这些功能的实现：
功能的实现原理（ring buffer 与 poll、ptrace 的 stop 状态、verifier 与 JIT），某个具体的取值或限制
（过滤器不超过一页、抢占时 prev_state 的取值），或 tracepoint 的格式（事件被合并/删除、字段增删）。
代码对这些实现的每一处依赖，称为一条内核约束（Kernel constraint）。

代码依赖了某条内核约束，**必须做两件事**：

1. **在依赖处注释**，以 `Kernel constraint:` 开头（便于 `grep -rn "Kernel constraint"`），写清：
   约束本身、内核出处（文件 / 函数）、perf-prof 依赖它做了什么、不成立时的后果；
   约束由某个内核 commit 引入或改变的，写出 commit 与版本：

   ```c
   /*
    * Kernel constraint: <约束>, <内核函数>() in <内核文件>. Since <12位SHA>
    * ("<内核 commit subject>"), in v<版本>, <内核的行为变化>. <perf-prof 依赖它做了什么，不成立会怎样>.
    */
   ```

   约束是一整个内核功能（如 ptrace 跟踪新线程）时，注释写清依赖的那部分原理，不必是某个 commit；
   早于 v3.10（perf-prof 支持的最旧内核）就存在的写 `already in v3.10`。
   commit 与版本必须到内核源码（`git describe --contains <SHA>`）核实，不要凭记忆填写；
   提交说明里同样列出，格式为 `<12位SHA> ("<内核 commit subject>"), in v<版本>`。
2. **登记到 [docs/kernel_dependencies.md](docs/kernel_dependencies.md)**：按 perf-prof 使用的内核功能
   分节，每节写用途（perf-prof 用它做什么）、原理（相关的内核实现）、依赖（约束与依赖它的代码位置）。
   使用新的内核功能时先新增一节。新增、修改、删除依赖时同步该文档（随文档提交）。

**兼容优先运行时探测，不比较内核版本号**：事件/字段是否存在用 `tep__event_has_field()` 等探测，
取值从 format 读出（如 `tep__sched_switch_preempt_state()`）——改动可能被发行版 backport 或回退。
无法探测、只能比较 `KERNEL_VERSION` 的，注释里说明为什么探测不了。

新内核上"找不到事件 / 未定义变量"、旧内核上行为异常，先怀疑内核变更，而不是 perf-prof 的 bug：
查到对应的内核 commit，按上面两条处理。

设计阶段（plan）就要列出方案依赖的内核约束，并标明是否已在 v3.10 及最新内核源码上核实。

### 文档同步范围
- 事件语法或选项字符串一旦变更，**必须同步更新的地方**：
  - `src/monitor.c` 帮助字符串
  - `docs/main_options.md`
  - `docs/tool_usage.md`
  - `README.md` / `README_CN.md`
  - `docs/profilers/*.md` 里所有涉及该语法的示例
  - `skills/perf-prof/SKILL.md` 及 `skills/perf-prof/references/profilers/*.md`
- 拆过一次范围就要习惯性检查 `skills/`——它容易被忘掉。
- **站点和框架图一起更新**：`docs/index.html`（含 BPF 事件源、分析器清单、按症状查找等区块）
  与 `docs/images/perf-prof_framework.svg` 讲的是同一套能力。
  - 新增/删除分析器、修改事件源或内核过滤层、BPF 事件源或模块的用法有变化时，两处都要改：
    网页改对应的列表与说明，框架图改 `docs/images/make_framework.py` 后重新生成。
  - 只改网页、图还停在旧能力（或反过来），比两处都旧更糟——读者会以为其中一处是准的。
  - 站点样式在 `docs/style.css`，logo 是 `docs/perf-prof-logo.svg`；英文文案与中文同段并列，
    改一处要改另一处。

### AI 协作提交标签政策

用 `git commit -s` 提交，自动追加人类的 `Signed-off-by:`；AI 参与了编写（无论比例多少）时，
手工追加 `Co-Authored-By:`，模型名称跟随实际使用的模型：

```
Co-Authored-By: Claude Opus 4.7 (1M context) <noreply@anthropic.com>
Signed-off-by: 你的姓名 <邮箱>
```

### 提交拆分
按"变更种类"分成三类独立提交，顺序上通常是 **源码 → 测试 → 文档**：

1. **源码提交** — C 源文件（`src/*.c`、`src/*.h`、`lib/**`）+ **同一 patch 内**必须包含：
   - `src/monitor.c` 的选项帮助字符串更新（帮助与代码语义强绑定，不可分开提交）
   - `src/Build` 里的 .o 增删
   - 若涉及构建时配置，同步 `build/` 与 `Makefile.config`
   - **源码提交始终按最小粒度拆，一个提交只做一件事**：一个大的实现拆成多个小提交（如先抽取公共模块、
     再迁移使用者、最后加新功能），加一层接口是一个提交，把接口接进某个模块是另一个，各自可编译、
     行为正确，便于 review 与 bisect。能独立使用的改动（如给 `lib/` 或公共模块加的新接口，不依赖本次功能、
     别处也能直接用）单独成一个提交，放在使用它的提交之前。宁可多几个提交，也不要把两个模块的改动
     塞进同一个。

2. **测试提交** — `tests/**` 独立成一个 commit：
   - 新增 `tests/test_*.py`
   - 迁移已有测试到新语法/新参数
   - **不要**把测试塞进源码 commit；review 时通常需要单独看测试是否覆盖到位

3. **文档提交** — 所有 `.md` 独立成一个 commit：
   - `README.md`、`README_CN.md`
   - `docs/**`（`main_options.md`、`profilers/*.md`、设计文档等）
   - `skills/perf-prof/**`（SKILL.md、`references/profilers/*.md`、`references/tools.md`）
   - **一次改动的文档合并成一个提交**，不按文件拆（`modules.md`、教程、plan 的差异记录都在同一个提交里）；
     源码拆得再细，文档也只跟一个

4. **tools/ 提交** — `tools/` 下每个独立工具的源码、文档、配套脚本作为一个整体一起提交，不按上面三类拆分：
   - 例如 `tools/func_latency.sh` + `tools/func_latency.py` + `tools/func_latency_design.md` 合为一个 commit
   - 原因：tools/ 里的工具相互独立、自包含，拆开提交反而割裂了工具的完整性
   - `tools/` 下未跟踪的本地实验脚本不要顺手带进 commit，只 `git add` 属于本工具的文件

**其他约定：**
- **提交首行用被改动模块的名字，不用笼统的功能名**：`trace_helpers:` / `stack_helpers:` / `tep:` / `bpf_event:` /
  `build:` / `tests:` / `docs:` 等，取实际改的模块或文件；`perf-prof:` 与 `bpf:` 这类大帽子只在确实跨模块时用。
  改动服务于某个功能、但改的是通用模块，仍按通用模块命名（`bpf_event: ...` 而不是 `bpf: ...`）。
- **测试暴露源码 bug 时，修补源码要合入到原源码 patch 里，不要另开一个"fix xxx"的补丁**：
  - 若原 patch 是**当前分支最近**的一次源码提交：修改源码 → `git add <文件>` → `git commit --fixup=<原源码 SHA>` → `git rebase -i --autosquash <原源码 SHA>^`。
  - 若原 patch 中间隔了测试或文档 commit：先 stash 掉不相关的工作树改动，再 rebase autosquash。
  - 目的：源码 patch 应始终自洽（可编译、可跑通配套测试），任何后续发现的 bug 都算作原实现不完整，回填到原 commit 才能保证 bisect / review 的语义清晰。
- 已推送到远端的 commit 不要用 `--amend` / `rebase --autosquash`；本地未推送的可按用户指示合并（参考本仓库 `db231e3` / `475b4a4` 的整理过程）。
- 用户在 review 时会要求按上面三类拆开，回炉重排比一开始就拆干净成本高。
- 一个功能往往涉及多次源码/测试/文档提交轮换：实现推进中新发现的问题回填到源码提交、补测试、再补文档，
  按功能推进的自然节奏来，不是硬性一次三 commit 就结束。

## 相关文档

- [docs/tool_usage.md](docs/tool_usage.md) — perf-prof 工具使用指南（帮助、选项、功能分类、事件格式、过滤器、表达式、分析器概览、工作流程）
- [docs/main_options.md](docs/main_options.md) — 完整选项参数字典
- [docs/expr.md](docs/expr.md) — 表达式系统
- [docs/Event_filtering.md](docs/Event_filtering.md) — trace event 过滤器语法
- [docs/bpf_event_filter.md](docs/bpf_event_filter.md) — BPF 事件源的内核态过滤（表达式 → eBPF 指令）
- [docs/modules.md](docs/modules.md) — perf-prof 的内部模块：能力、源码位置、使用注意事项
- [docs/kernel_dependencies.md](docs/kernel_dependencies.md) — perf-prof 使用的内核功能、实现原理及代码对其实现的依赖
- [docs/profilers/](docs/profilers/) — 各分析器详细说明
- [skills/perf-prof/SKILL.md](skills/perf-prof/SKILL.md) — 面向问题分析的工作流程

## 重要注意事项

- 所有分析器都支持实时处理，事件不会存储，处理完即丢弃
- 框架专为高性能监控场景设计，具有低开销和实时数据处理能力
- **`-vv` 选项警告**：使用 `-vv` 会显示原始事件，输出量极大，禁止使用