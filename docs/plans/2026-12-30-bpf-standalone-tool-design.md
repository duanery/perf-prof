# 外部 BPF：事件源与独立二进制分目录编译

Status: Done — implemented in commits fe302df (source), d2436ff (tests)
Date: 2026-12-30

## 0 背景与已确认

1. `make devel-install` 原先只装头文件和构建规则，不装 `libbpf.a`。事件模块加载时绑定 perf-prof 自己的 libbpf，不需要静态库。
2. 需要另一条路：同一套 devel 树把 BPF 程序编成可独立执行的二进制，静态链接 libbpf，运行不依赖 perf-prof。
3. 一个 `xxx.bpf.c` 只编成事件源，或只编成独立二进制。两者放在不同目录编译，安装路径也不同。
4. 编成二进制时不使用 `bpf_event.h` 的功能。
5. 二进制目录里每个 `xxx.bpf.c` 必须配带 `main()` 的 `xxx.c`。
6. 事件源仍用 `make M=dir`；二进制用开关 `make M=dir TOOL=1`。
7. 独立二进制装到 `/usr/local/bin`。

## 1 做法

- `make devel-install` 增加 `lib/bpf/libbpf.a` 与 `build/Makefile.bpf-tool`。
- 事件源规则 `build/Makefile.bpf-event` 不变：`make M=dir` 产出 `xxx.event.so`，装到 `/usr/lib64/perf-prof/bpf-events`，只由 perf-prof 加载。
- 新规则 `build/Makefile.bpf-tool`：
  - `make M=dir TOOL=1`：`xxx.bpf.c` + `xxx.c` → `xxx`
  - `make M=dir TOOL=1 install`：装到 `$(DESTDIR)$(BINDIR)`，默认 `/usr/local/bin`
  - `make M=dir TOOL=1 uninstall` / `clean`
- 二进制的 include 路径不含 `src/`，因此找不到 `bpf_event.h`。不编 `bpf_event.tmpl.c`，不注册 `bpf:xxx`。
- 链接：`$(CC) -o xxx xxx.o lib/bpf/libbpf.a -lelf -lz`。

## 2 实现与本稿的差异

原先用单独目标 `make M=dir tool` / `tool-install`。后改为开关 `TOOL=1`，安装、卸载、清理仍用 `install` / `uninstall` / `clean`。ext-bpf 仍只编事件源，这次不改。
