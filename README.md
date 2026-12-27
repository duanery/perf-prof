# perf-prof

**perf-prof** is a comprehensive Linux system-level analysis tool for long-term performance monitoring with low overhead, broad compatibility, and high reliability.

[![License](https://img.shields.io/badge/license-GPLv2-blue.svg)](LICENSE)
[![Build Status](https://img.shields.io/badge/build-passing-brightgreen.svg)](https://github.com/OpenCloudOS/perf-prof)

## Table of Contents

- [Overview](#overview)
- [Features](#features)
- [Installation](#installation)
- [Quick Start](#quick-start)
- [Profilers](#profilers)
- [Documentation](#documentation)
- [Development](#development)
- [Contributing](#contributing)
- [License](#license)

## Overview

perf-prof is a user-space performance profiling tool built on top of `libperf`, `libtraceevent`, and `libbpf`. It provides real-time analysis without writing event data to disk, processing everything in memory and discarding it immediately after use.

### Key Features

- **In-Memory Processing**: Events are processed in memory and discarded immediately - no persistent storage overhead
- **Broad Compatibility**: Works with older Linux kernels (requires perf_event support)
- **User-Space Implementation**: Safe execution with rapid iteration capability
- **Modular Architecture**: 30+ specialized profilers for different analysis scenarios
- **Low Overhead**: Kernel-level filtering reduces data transfer to user space
- **Real-Time Analysis**: Process events as they occur with immediate feedback

## Installation

### Prerequisites

```bash
# Install required dependencies
yum install -y xz-devel elfutils-libelf-devel

# Optional: Install eBPF dependencies
yum install -y llvm bpftool
```

### Build from Source

```bash
# Clone the repository
git clone https://github.com/OpenCloudOS/perf-prof.git
cd perf-prof

# Build the project
make

# Verbose build
make V=1

# Clean build artifacts
make clean

# Install (and uninstall) what the package installs
make install [DESTDIR=root] [BINDIR=/usr/bin]
make uninstall [DESTDIR=root] [BINDIR=/usr/bin]
```

`make install` puts the binary with flamegraph.pl and trace2heatmap.pl, the
traceevent plugins, the directory of the BPF event modules, the tools of
`tools/`, the bash completion and the user guide into place, as
[packages/perf-prof.spec](packages/perf-prof.spec) does. The directories of
the plugins (`/usr/lib64/perf-prof/traceevent/plugins`) and of the BPF event
modules (`/usr/lib64/perf-prof/bpf-events`) are where perf-prof loads them
from, so only `BINDIR` may be moved. `make uninstall` removes them, except
the BPF event modules of `make M=dir install`, which `make M=dir uninstall`
removes.

### Cross-Compilation

```bash
# Using CROSS_COMPILE
make CROSS_COMPILE=aarch64-linux-gnu-

# Using LLVM
make LLVM=1
```

### Build with Standalone Python

To enable the Python profiler without system python3-devel, use [python-build-standalone](https://github.com/astral-sh/python-build-standalone):

```bash
# Download (auto-detects arch, default Python 3.12)
packages/download-python-standalone.sh

# Extract
tar xzf cpython-*.tar.gz

# Build with standalone Python
make PYTHON=python/bin/python3
```

The `PYTHON=` option automatically detects the standalone Python prefix, sets `PYTHONHOME`, and adds `-Wl,-rpath` for the bundled libpython. You can override `PYTHON_HOME=` to set a different install path.

## Quick Start

### List Available Profilers

```bash
# List all profilers
./perf-prof -h

# List all tracepoint events
./perf-prof list
```

### CPU Performance Analysis

```bash
# Profile CPU usage at 997Hz with call graph
./perf-prof profile -F 997 -g

# Use DWARF unwind for user-space callchain (more reliable than frame pointers)
./perf-prof profile -F 997 -g --user-callchain=dwarf

# Generate flame graph
./perf-prof profile -F 997 -g --flame-graph cpu.folded

# Profile user-space only on specific CPU
./perf-prof profile -F 997 -C 0-3 --exclude-kernel --than 30
```

### Memory Leak Detection

```bash
# Detect kernel memory leaks
./perf-prof kmemleak --alloc "kmem:kmalloc//ptr=ptr/size=bytes_alloc/stack/" \
                     --free "kmem:kfree//ptr=ptr/" --order -m 128 -g
```

### Process Scheduling Analysis

```bash
# Monitor task states (R, S, D, T, I)
./perf-prof task-state -i 1000
```

### Event Tracing

```bash
# Trace specific events
./perf-prof trace -e sched:sched_wakeup,sched:sched_switch -i 1000

# Trace with filtering
./perf-prof trace -e "sched:sched_wakeup/prio<10/" -i 1000
```

## Profilers

![perf-prof框架](docs/images/perf-prof_framework.svg)

perf-prof provides 30+ specialized profilers organized by category:

### CPU Performance
- **profile** - CPU performance sampling analysis
- **oncpu** - Monitor processes running on CPU

### Memory Analysis
- **kmemleak** - Memory leak detection
- **kmemprof** - Memory allocation profiling
- **page-faults** - Page fault tracking

### Scheduling & Process
- **task-state** - Process state monitoring (R, S, D, T, I)
- **rundelay** - Scheduling run delay analysis

### I/O Performance
- **blktrace** - Block device I/O tracking

### Virtualization
- **kvm-exit** - KVM exit latency analysis
- **kvmmmu** - KVM MMU mapping observation

### Hardware Monitoring
- **hwstat** - Hardware state monitoring (cycles, IPC)
- **llcstat** - Last-level cache monitoring
- **tlbstat** - dTLB monitoring
- **ldlat-loads** - Intel load latency counting
- **ldlat-stores** - Intel store instruction counting
- **split-lock** - x86 split lock detection

### Interrupt & Timing
- **hrtimer** - High-resolution conditional sampling
- **irq-off** - Interrupt disabled detection
- **watchdog** - Hard/soft lock detection

### Data Analysis
- **sql** - SQL aggregation analysis with SQLite
- **top** - Key-value statistical analysis
- **agg** - Group by a field, aggregate count/sum/min/avg/p50/p95/p99/max of a number
- **multi-trace** - Multi-event relationship analysis
- **syscalls** - System call latency analysis
- **python** - Custom Python script event processing

### Utilities
- **trace** - Event tracking
- **bpf-print** - Lightweight BPF event tracing (no stacks)
- **list** - List tracepoint events
- **expr** - Expression-based test tool
- **usdt** - User Statically Defined Tracing
- **breakpoint** - Kernel/user space hardware breakpoints
- **kcore** - Read kernel memory
- **misc** - Miscellaneous tracking

## Event Selection

perf-prof follows a three-layer event selection specification:

### 1. Get System Events

```bash
# List all events
./perf-prof list

# Filter by category
./perf-prof list | grep -E "^(sched:|kmem:|timer:|irq:)"
```

### 2. View Event Help

```bash
# View event fields
./perf-prof trace -e sched:sched_wakeup help

# Multiple events
./perf-prof trace -e sched:sched_wakeup,sched:sched_switch help
```

### 3. Event Syntax

```
EVENT: sys:name[/filter/ATTR/ATTR/.../]
       kprobe[:module]:fn[+off][/filter/ATTR/ATTR/.../]
       kprobe:0xADDR[/filter/ATTR/ATTR/.../]
       kretprobe[:module]:fn[/filter/ATTR/ATTR/.../]
       kretprobe:0xADDR[/filter/ATTR/ATTR/.../]
       uprobe:BINARY:fn[+off][/filter/ATTR/ATTR/.../]
       uprobe:BINARY:offset[/filter/ATTR/ATTR/.../]
       uretprobe:BINARY:fn[/filter/ATTR/ATTR/.../]
       uretprobe:BINARY:offset[/filter/ATTR/ATTR/.../]
       bpf:name[(arg[,arg...])][/EXPR/ATTR/ATTR/.../]

       When `fn` maps to multiple offsets in BINARY (e.g. glibc versioned
       symbols, or duplicate static functions), the parser lists every
       candidate offset with its symbol names and rejects the event.
       Retry with `uprobe:BINARY:0x<offset>` to pick one.

       bpf:name is an event generated by a BPF program built into perf-prof,
       or into a module xxx.event.so (built by `make M=dir`, loaded
       from $PERF_PROF_BPF_EVENT_PATH and /usr/lib64/perf-prof/bpf-events)
       (see `perf-prof list bpf`, `perf-prof trace -e bpf:name help`).
       A source that takes arguments is written bpf:name(arg[,arg...]).
       The text in the parentheses is split on commas and each argument is
       trimmed; the source decides what the arguments mean. tp name, python
       handler and sql table stay bpf name without the parentheses; use
       alias= to tell two events of the same source apart.
       Example: bpf:funclat_demo(vfs_read) reports vfs_read latency.
       EXPR is
       a C expression of the event's fields, run in the kernel: events that
       do not match are never sent to userspace. Sampled only (no counting),
       `-p/-t` trace at most one process, --cgroups is not supported.
       An iterator source (BPF_TRACE_ITER, e.g. bpf:iter_demo with
       SEC("iter/task")) scans the tasks once when enabled and exits by
       itself; its event ATTR period=<time> (s/ms/us/ns) sets the scan
       period, unset or 0 for one-shot, >0 rescans every period.
```

#### Filter Syntax (in-kernel execution)

```bash
# Numeric comparison
./perf-prof trace -e "sched:sched_wakeup/pid>1000/"
./perf-prof trace -e "sched:sched_wakeup/prio<10/"

# String matching
./perf-prof trace -e 'sched:sched_wakeup/comm=="java"/'
./perf-prof trace -e 'sched:sched_wakeup/comm~"pyth*"/'

# Logical combinations
./perf-prof trace -e "sched:sched_wakeup/pid>1000 && prio<10/"
```

#### Attributes (user-space execution)

```bash
stack                    # Enable call stack
alias=str                # Event alias
max-stack=int            # Max stack depth
period=time              # BPF iterator events: scan period (s/ms/us/ns); unset/0: one-shot
key=EXPR                 # Event key for correlation
top-by=EXPR              # Sort field
comm=EXPR                # Process name display
ptr=EXPR                 # Pointer field
size=EXPR                # Size field
num=EXPR                 # Number to aggregate (agg)
groupby=EXPR             # Group by a number or a string (agg)
label=EXPR               # A column after the group: its first event's value (agg)
orderby=FUNC [asc|desc]  # Sort groups by an aggregate, desc; orderby group|label (agg)
having=EXPR              # Print the groups whose aggregates, group and label satisfy EXPR (agg)
unit=str                 # The unit of num, in the titles: sum(us) (agg)
```

## Help System

```bash
# profiler help with examples
./perf-prof trace -h
./perf-prof task-state -h

# Event help with field information
./perf-prof trace -e sched:sched_wakeup help
./perf-prof kmemleak --alloc kmem:kmalloc --free kmem:kfree help
```

## Documentation

### Main Documentation

- [Main Options Reference](docs/main_options.md) - Complete command-line options

### Profiler Documentation

- [profile](docs/profilers/profile.md) - CPU performance analysis
- [task-state](docs/profilers/task-state.md) - Process state monitoring
- [multi-trace](docs/profilers/multi-trace.md) - Multi-event analysis
- [sql](docs/profilers/sql.md) - SQL aggregation analysis
- [top](docs/profilers/top.md) - Key-value statistics
- [agg](docs/profilers/agg.md) - Group-by aggregation
- [kmemleak](docs/profilers/kmemleak.md) - Memory leak detection
- [kvm-exit](docs/profilers/kvm-exit.md) - KVM exit analysis
- [blktrace](docs/profilers/blktrace.md) - Block device I/O tracking
- [trace](docs/profilers/trace.md) - Event tracing
- [bpf-print](docs/profilers/bpf-print.md) - Lightweight BPF event tracing
- [python](docs/profilers/python.md) - Python script event processing

### Advanced Topics

- [Event Filtering](docs/Event_filtering.md) - Trace event filter syntax
- [Expressions](docs/expr.md) - Expression language reference

### Translations

- [README - 中文版](README_CN.md) - Chinese README

## Testing

```bash
# Run all tests
cd tests
pytest

# Run specific test file
pytest test_profile.py

# Run with custom runtime and memory leak check
pytest --runtime=20 --memleak-check=2000
```

## Development

### Project Structure

```
perf-prof/
├── src/                  # Project source code
│   ├── *.c              # Core framework and profiler modules (30+ profilers)
│   ├── bpf-skel/        # BPF skeleton programs
│   ├── filter/          # Event filters (BPF, tracepoint, PMU)
│   └── sqlite/          # SQLite amalgamation source code and extension modules
├── lib/                  # Base libraries (libperf, libtraceevent, libbpf)
├── arch/                 # Architecture-specific code
├── include/              # Included header files
├── tests/                # Test suite
├── docs/                 # Documentation
├── packages/             # Packaging scripts and patches
└── skills/               # AI-assisted analysis skill packages
```

### Core Components

**Monitoring Framework:**
- `src/monitor.c/h` - Core framework
- `src/tep.c/h` - Trace event parser
- `src/trace_helpers.c/h` - Trace event utilities
- `src/stack_helpers.c/h` - Stack traversal and symbol resolution

**Profiling Units:**
- Each profiler is an independent `.c` file in `src/`
- Registered via `PROFILER_REGISTER()` macro
- Supports `init`, `deinit`, `interval`, `read`, `sample` callbacks

### Event Processing Pipeline

```
Event Source → Filters → Ring Buffer → Sort → Profiler → Output
```

### Adding a New Profiler

1. Create source file `src/new_profiler.c`
2. Implement `profiler` structure with required callbacks
3. Define `name`, `desc`, `argc`, `option`
4. Register with `PROFILER_REGISTER()`
5. Add to `src/Build` file: `perf-prof-y += new_profiler.o`
6. Add test in `tests/` directory

## Contributing

We welcome contributions! Please follow these guidelines:

1. Fork the repository
2. Create a feature branch
3. Write tests for new functionality
4. Ensure all tests pass
5. Submit a pull request

## License

This project is licensed under GPLv2. See [LICENSE](LICENSE) for details.

## Code of Conduct

- Follow Linux kernel coding style
- Write clear, maintainable code
- Include tests for new features
- Document public APIs and interfaces

## Links

- [GitHub Repository](https://github.com/OpenCloudOS/perf-prof)
- [Issue Tracker](https://github.com/OpenCloudOS/perf-prof/issues)
- [Documentation](docs/)
- [中文文档](README_CN.md)

## Acknowledgments

Built with components from the Linux kernel:
- libperf
- libtraceevent
- libbpf
- Additional utility libraries
