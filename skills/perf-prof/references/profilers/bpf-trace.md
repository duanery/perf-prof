# bpf-trace - BPF 事件轻量打印

采样 `PERF_SAMPLE_RAW | PERF_SAMPLE_ID`（`--order` 时加 `PERF_SAMPLE_TIME`）、不支持堆栈的轻量分析器，通过 `bpf_event_source_print()` 打印 BPF 事件源（`bpf:xxx`）的字段。

## 概述
- **主要用途**: 以最小采样开销查看 BPF 事件源产生的事件。
- **适用场景**: 调试新的 BPF 事件源、查看事件字段、验证内核态 `/EXPR/` 过滤。
- **功能分类**: 自定义事件类，追踪分析。
- **最低内核版本**: 依赖具体 BPF 事件源（eBPF + 内核 BTF；iterator 源需要 5.8+）。
- **特殊限制**:
  - 只接受 `bpf:xxx` 事件。
  - 不支持堆栈（`/stack/`、`/max-stack=.../` 会报错）。
  - `--order` 需要额外采集 `PERF_SAMPLE_TIME`。

## 基础用法
```bash
perf-prof bpf-trace -e bpf:EVENT[,bpf:EVENT...] [OPTION...]
```

### 示例
```bash
perf-prof bpf-trace -e bpf:sched_rundelay -C 0
perf-prof bpf-trace -e 'bpf:sched_rundelay/rundelay>1000000/' -C 0
perf-prof bpf-trace -e bpf:sched_rundelay,bpf:iter_demo
perf-prof bpf-trace -e bpf:sched_rundelay --order -C 0-1
perf-prof bpf-trace -e bpf:sched_rundelay help
```

### 输出格式
- 单个事件：每行只输出字段。
- 多个事件：每行先输出事件名（去掉 `bpf:` 前缀）加冒号空格，再输出字段；字段间单空格分隔，行尾无空格。
- 默认采集 `PERF_SAMPLE_ID` 区分 evsel；`--order` 时额外采集 `PERF_SAMPLE_TIME`。
