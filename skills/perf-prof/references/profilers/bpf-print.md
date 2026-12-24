# bpf-print - BPF 事件轻量打印

采样 `PERF_SAMPLE_RAW | PERF_SAMPLE_ID`（`--order` 时加 `PERF_SAMPLE_TIME`）、不支持堆栈的轻量分析器，通过 `bpf_event_source_print()` / `bpf_event_print_row()` 打印 BPF 事件源（`bpf:xxx`）的事件。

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
perf-prof bpf-print -e bpf:EVENT[,bpf:EVENT...] [OPTION...]
```

### 示例
```bash
perf-prof bpf-print -e bpf:sched_rundelay -C 0
perf-prof bpf-print -e 'bpf:sched_rundelay/rundelay>1000000/' -C 0
perf-prof bpf-print -e bpf:sched_rundelay,bpf:iter_demo
perf-prof bpf-print -e bpf:sched_rundelay --order -C 0-1
perf-prof bpf-print -e bpf:sched_rundelay help
```

### 输出格式
- 单个事件：调用 `bpf_event_print_row()`，源的 `ops->print_row` 可按实例行号输出表头、对齐列和额外列（iter 源每轮行号重置）；否则回退 `ops->print` 或 BTF 通用 `field=value`。
- 多个事件：每行先输出事件名（去掉 `bpf:` 前缀）加冒号空格，再输出行内字段；字段间单空格分隔，行尾无空格。
- 默认采集 `PERF_SAMPLE_ID` 区分 evsel；`--order` 时额外采集 `PERF_SAMPLE_TIME`。
- `-i` 对未指定 `period=` 的 iterator 事件源作为默认扫描周期（ms）；显式 `period=`（含 0）优先。iter 源每轮行号重置，单事件表头随之每轮重新输出。
