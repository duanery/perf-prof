# bpf-trace - BPF 事件轻量打印

专门用来打印 BPF 事件源（`bpf:xxx`）的轻量分析器：只采样 `PERF_SAMPLE_RAW | PERF_SAMPLE_ID`（加
`--order` 时再采 `PERF_SAMPLE_TIME`），不支持调用栈，用 `bpf_event_source_print()` 输出每条事件的字段。

## 概述
- **主要用途**: 以最小采样开销查看 BPF 事件源（`bpf:xxx`）产生的事件。
- **适用场景**: 调试新的 BPF 事件源、查看事件字段、验证 `/EXPR/` 内核态过滤。
- **功能分类**:
  - 按事件依赖程度：**自定义事件类** - 只接受 `bpf:xxx` 事件
  - 按分析技术：**追踪分析**
- **最低内核版本**: 需要内核支持 perf_event 与 BPF 事件源（`bpf:xxx` 需要 eBPF、内核 BTF；不同的事件源还有各自的要求）。
- **特殊限制**:
  - 只接受 `bpf:xxx` 事件，混入 tracepoint / kprobe / uprobe 会报错。
  - 不支持堆栈：`/stack/`、`/max-stack=.../` 会报错。
  - 不提供 `--tsc`、`--kvmclock` 等依赖时间转换的选项；`--order` 需要额外的 `PERF_SAMPLE_TIME`。

## 基础用法
```bash
perf-prof bpf-trace [OPTION...] -e bpf:EVENT[,bpf:EVENT...]
```

OPTION:
- `-C, --cpus <cpus>` - 监控指定 CPU，默认全部 CPU
- `-p, --pids <pids>` / `-t, --tids <tids>` - 按进程 / 线程跟踪
- `-N, --exit-N <N>` - 采样 N 个事件后退出
- `-m, --mmap-pages <pages>` - ring buffer 页数
- `-i, --interval <ms>` - 间隔刷新
- `--order` - 按时间戳排序事件；启用时样本会额外采集 `PERF_SAMPLE_TIME`
- `-o, --output <file>` - 输出到文件

PROFILER OPTION:
- `-e, --event <EVENT,...>` - BPF 事件选择器，`bpf:name[/EXPR/ATTR/.../]`；
  `EXPR` 是内核态过滤表达式，`help` 可查看字段（例如 `perf-prof bpf-trace -e bpf:sched_rundelay help`）。
  支持 `list bpf` 列出的内置与模块事件源、通配符与多个事件。

### 输出格式
- **单个事件**：每行只输出字段，字段由 `bpf_event_source_print()` 生成。
- **多个事件**：每行先输出事件名（去掉 `bpf:` 前缀）、冒号和空格，再输出字段，例如
  `sched_rundelay: tgid=... rundelay=...`。
- 字段之间以单个空格分隔，行首行尾没有多余空格。

### 示例
```bash
# 打印一个 BPF 事件
perf-prof bpf-trace -e bpf:sched_rundelay -C 0

# 内核态过滤
perf-prof bpf-trace -e 'bpf:sched_rundelay/rundelay>1000000/' -C 0

# 多个事件，输出带事件名前缀
perf-prof bpf-trace -e bpf:sched_rundelay,bpf:iter_demo

# 多 CPU 按时间排序
perf-prof bpf-trace -e bpf:sched_rundelay --order -C 0-1

# 查看事件字段
perf-prof bpf-trace -e bpf:sched_rundelay help
```

## 核心原理
- **采样**: 样本包含 `PERF_SAMPLE_RAW | PERF_SAMPLE_ID`（加 `--order` 时再加 `PERF_SAMPLE_TIME`），
  不采集 `PERF_SAMPLE_TID` / `PERF_SAMPLE_CPU` / `PERF_SAMPLE_PERIOD` 和调用栈。
- **事件分发**: 由 `PERF_SAMPLE_ID` 找到对应 evsel 与事件源，单个或多个事件一致。
- **过滤**: `bpf:xxx/EXPR/` 优先编译到 BPF 在内核态执行；BPF 后端无法表达时退到用户态过滤。
- **打印**: 调用 `bpf_event_source_print()`，事件源有 `ops->print` 时用源的打印函数，否则按 BTF 通用打印。

## 注意事项
- BPF 事件只能采样，不支持计数模式；`-p/-t` 最多一个进程，`--cgroups` 不支持（由事件源决定）。
- 事件源的部分能力依赖内核版本与 BTF，例如 `bpf:iter_demo` 需要 `iter/task`（5.8+）。
- 默认不采样时间；使用 `--order` 时会自动加入 `PERF_SAMPLE_TIME`。
