# BPF 事件模块：在运行时加载外部的 `xxx.event.so`

Status: Done — implemented in commits 6160ca3 686da39 6cde1d8 8ee971d 04bbe2f 157c37f 2c27827 ccfd356 (source), 5ca2b83 68e462f (tests), a92c9e0 and the commit of this file, with the tutorial after it (docs)
Date: 2026-11-27
Base: main bd70e93

## 0 背景与已确认（用户，2026-11-26 / 27）

1. vmf 调度器在 6.6 内核上基于 sched_ext，并改了内核结构体（`task_struct::scx.vmf_en`）。perf-prof 内置的
   BPF 事件是按构建机的 `vmlinux.h` 编译、链接进二进制的，读不到 vmf 的调度类别，也就没法按类别统计调度延迟。
2. 让 BPF 事件成为一个**模块**：为 vmf 单独开发一个 BPF 事件，放进指定目录，perf-prof 运行时自动识别、加载，
   `perf-prof list` 能看到，其余用法与内置事件相同——类似 `.so` / `.ko`。
3. 采用方案 A：`xxx.event.o` 之外，同一份模板编译成 `xxx.event.so`，用 `dlopen()` 加载（`.event.o`
   是可重定位目标文件，`dlopen` 不能直接加载，自己写 ELF 链接器不划算）。

## 1 现状：BPF 事件源是怎么做的

### 1.1 构建：一个源就是 Build 里的一行 `xxx.event.o`

```
src/bpf-skel/xxx.bpf.c ──clang -target bpf──> xxx.bpf.o ──bpftool gen skeleton──> xxx.skel.h
                                                                                   │
src/bpf-skel/bpf_event.tmpl.c  -DBPF_EVENT_NAME=xxx -DBPF_EVENT_SKEL="xxx.skel.h"  │
                               [-DBPF_EVENT_TYPES="xxx.h"]  ──────────gcc -c───────┴──> xxx.event.o
```

- `src/bpf-skel/Build` 写 `perf-prof-$(CONFIG_LIBBPF) += xxx.event.o`；`build/Makefile.build` 的静态模式规则
  （`$(event-target): %.event.o: %.skel.h bpf_event.tmpl.c`）把 `.bpf.o` / `.skel.h` 也加进目标。
- `xxx.skel.h` 由 bpftool 生成：BPF ELF 以字节数组嵌在里面，并生成带类型的 `xxx_bpf__open/load/attach/destroy()`，
  内部调用 libbpf 的 `bpf_object__{open,load,attach,detach,destroy}_skeleton()`。
- `bpf_event.tmpl.c` 把 skeleton 包成与类型无关的 `struct bpf_event_skel`（open / obj / load / attach / destroy /
  desc / perf_events），用 `BPF_EVENT_REGISTER()` 生成一个 `__ctor` 构造函数注册它。缺 `BPF_EVENT_DESC()`
  或 `perf_events` map 的源在这里编译失败。
- 可选的用户态部分 `src/bpf_xxx.c`：`BPF_EVENT_OPS(xxx, &ops)` 也是构造函数，提供 `prepare`（load 前按 scope
  设置 rodata，如 `bpf:sched_rundelay` 的 `filter_tgid`）与 `print`。

### 1.2 注册表：`src/bpf_event.c`

- `bpf_event_register()` 把源按名字插进有序链表 `sources`；构造函数顺序不定，ops 先放进 `pending_ops`，
  第一次查询（`bpf_event_source_find/next()`）时由 `bind_pending_ops()` 按名字绑定。
- 两层接口：**源**（`bpf_event_source_*`：fields / size / desc / help / print）第一次用到时 open（不 load）skeleton，
  从 BTF 读出事件结构体与描述并缓存，所以 list / help 不需要 root；**实例**（`bpf_event_new / _start / _free`）
  每个 tp 一份：自己 open、注入过滤器、prepare、load、把 evsel 的 fd 填进 `perf_events` map、attach。

### 1.3 使用方：只经注册表

| 使用方 | 调用 |
|---|---|
| `-e bpf:xxx` 解析（`src/tep.c` `parse_event_head()` / `tp_list_new()`） | `bpf_event_source_find()`，字段、大小 |
| `tp_evsel_new()` / `tp_bpf_scope()` | `bpf_event_new()`，BPF_OUTPUT evsel |
| `prof_dev_bpf_start()`（`src/monitor.c`，evlist 打开后） → `tp_bpf_start()` | `bpf_event_start()` |
| `perf-prof list`（`src/list.c` `add_bpf_events()`） | `bpf_event_source_next()` |
| `-e bpf:xxx help`（`src/help.c`） | `bpf_event_source_help()` |
| 打印、python、sql、order | `bpf_event_source_print()`、`tep__event_fields()` |

**结论**：只要外部源在第一次查询之前完成 `bpf_event_register()`，list / help / `-e` / 过滤器 / python / sql
都不用改。

### 1.4 现状的问题

- 源只能随 perf-prof 一起编译：按构建机的 `vmlinux.h` 编，碰到改过结构体的内核（vmf），或者某个源在新内核上编不过
  （2026-11-26 在 6.6 tl4 上 `task_struct::cpu`、`cfs_rq::nr_running` 改名，整个 perf-prof 都编不过），只能改 perf-prof 本身。

## 2 目标

```
make -C <perf-prof> M=/path/to/vmf                # vmf/vmf_rundelay.bpf.c -> vmf/vmf_rundelay.event.so
cp vmf/vmf_rundelay.event.so /usr/lib64/perf-prof/bpf-events/     # 或 PERF_PROF_BPF_EVENT_PATH=/path/to/vmf
perf-prof list bpf                                  # bpf:vmf_rundelay
perf-prof trace -e bpf:vmf_rundelay help            # module: ... desc: ... 字段
perf-prof sql -e bpf:vmf_rundelay -i 1000 --query 'SELECT vmf_weight, AVG(rundelay) FROM vmf_rundelay GROUP BY vmf_weight'
```

## 3 设计

### 3.1 模块就是 `.event.o` 的位置无关版本

```
M/xxx.bpf.c ──clang──> xxx.bpf.o ──bpftool──> xxx.skel.h ──┐
                                                           ├─ tmpl.c  gcc -fPIC -c ─> xxx.event.o ─┐
M/xxx.c（可选，BPF_EVENT_OPS） ─────────── gcc -fPIC -c ─> xxx.o ─────────────────────────────────┴─ gcc -shared ─> xxx.event.so
```

- 源码约定与树内完全相同（见 `src/bpf_event.c` 开头），模板也是同一份 `bpf_event.tmpl.c`。
- `dlopen()` 时模块的构造函数照常执行，`bpf_event_register()` / `bpf_event_register_ops()` 就是注册入口，
  不需要新的接口。
- 模块**不链接 libbpf**：skeleton 用到的 `bpf_object__*_skeleton()`、ops 里可能用到的 `bpf_map__*` 等，在加载时绑定到
  perf-prof 自己静态链接的 libbpf，保证与 perf-prof 用的是同一份（结构体与行为一致）。

### 3.2 符号导出

perf-prof 以 `-fvisibility=hidden` 编译。链接时 `-Wl,--export-dynamic` 把可执行文件的全局符号都变成动态符号，再由三份
version script 决定导出哪些（不在任何版本节点 `global:` 里的符号被 `local: *` 隐藏）：

| version script | 版本节点 | 导出 |
|---|---|---|
| `perf-prof.map`（顶层，受版本控制，长期维护） | `PERF_PROF_1` | `bpf_event_register`、`bpf_event_register_ops`；`local: *` |
| `lib/bpf/libbpf.map`（libbpf 自带） | `LIBBPF_0.0.1` … | libbpf 的全部 API，**保留 libbpf 的符号版本**（`bpf_object__open@@LIBBPF_0.0.1`） |
| `lib/traceevent/plugins/libtraceevent.map`（构建时从插件的未定义符号生成） | `PERF_PROF_TRACEEVENT_1` | traceevent 插件用到的 `tep_*` / `trace_seq_*` 等 |

前两份在 `CONFIG_LIBBPF` 下由 `Build.bin` 传入，第三份一直传入。以后要给模块导出别的函数，加进 `perf-prof.map`
的**新版本节点**（`PERF_PROF_2 { ... } PERF_PROF_1;`），并评估是否纳入 `BPF_EVENT_ABI`。

实测（GNU ld 2.41；结论来自链接实验，不凭文档）：

- 只给 version script、不加 `--export-dynamic`：可执行文件只导出被共享库引用的符号，libbpf 与注册函数都不导出。
- `local: *` 必须出现在某个节点里，否则 libperf / libapi 等未列出的全局符号也被 `--export-dynamic` 导出。
- traceevent 插件原来用的是 `--dynamic-list`（匿名节点）。匿名节点不能与具名节点的 version script 并用，
  所以改为生成具名节点 `PERF_PROF_TRACEEVENT_1`，文件名由 `libtraceevent-dynamic-list` 改为 `libtraceevent.map`。
- version script 里列出、但二进制里没有定义的符号，GNU ld 不报错（不带 BPF 的构建不会因 `perf-prof.map` 失败）。
- 导出的符号集与原 dynamic list 方案相同（libbpf API + 两个注册函数 + 插件用的 traceevent 符号），libperf / libapi 不导出；
  不同的只是 libbpf 符号带了版本。

`-rdynamic` 单独使用时导出约 700 个符号（libperf、libtraceevent、libapi……），模块用不到。

> 实现与初稿的差异：初稿由顶层 Makefile 从 `libbpf.map` 用 awk 生成 `src/bpf_event-dynamic-list`，以 `--dynamic-list`
> 链接，libbpf 的符号没有版本，以后也没有地方加别的导出函数。review 后改为上面的 version script。
>
> 实现与本稿的差异（2026-12-12）：上面的 version script 方案在 rpmalloc 构建下崩溃（`perf-prof list bpf:`）。
> rpmalloc 静态链接进 perf-prof，`local: *` 把它的 `malloc` / `calloc` 隐藏，`free` / `realloc` 因列在
> `PERF_PROF_TRACEEVENT_1` 而带上版本，libc 对 `free@GLIBC_2.2.5` 的引用不绑定到它：libc（`scandir()`）用 glibc 分配，
> perf-prof 用 `rpfree()` 释放。tcmalloc 是共享库，不受可执行文件的 version script 影响，所以没有这个问题。
> 只有不带版本的全局符号才能 interpose，而可执行文件总会导出被共享库引用的符号，分配器不需要列出。
> 改为每个库一份 `--dynamic-list`、不再用 `--export-dynamic` 与 version script：
> `lib/traceevent/plugins/libtraceevent-dynamic-list`（恢复原样），顶层的 `perf-prof-dynamic-list`（取代 `perf-prof.map`），
> `libbpf-dynamic-list`（`Build.bin` 从 `lib/bpf/libbpf.map` 生成，libbpf 本身不改）。python-config 带的
> `-export-dynamic` 也被滤掉。符号版本本来就用不上：模块不链接 perf-prof，它的引用不带版本；静态 libbpf 没有 `.symver`
> （`COMPAT_VERSION` / `DEFAULT_VERSION` 只作用于 `libbpf.so`）。模块的接口版本仍由 `BPF_EVENT_ABI` 管。

### 3.3 加载：时机由注册表决定

`load_modules()` 在 `bpf_event_source_find/next()` 第一次被调用、`bind_pending_ops()` 之前执行一次，调用方不感知：

- 目录：先 `$PERF_PROF_BPF_EVENT_PATH`（`:` 分隔，按给出顺序），再 `BPF_EVENT_DIR`（默认
  `/usr/lib64/perf-prof/bpf-events`，可在编译时 `-DBPF_EVENT_DIR=` 改）。环境变量里的目录不存在要报错，默认目录不存在不报。
- 每个目录 `scandir()` 出 `*.event.so`，按文件名排序；`realpath()` 去重（同一目录给了两次、或经软链接）。
- `dlopen(RTLD_NOW | RTLD_LOCAL)`：缺符号在加载时就失败（打印 `dlerror()` 并跳过），不会在跟踪中途出错；
  `RTLD_LOCAL` 让各模块互不可见（它们都有模板里同名的 static 符号）。
- **不 `dlclose()`**：源的 name、skel、ops 都指向模块内存，进程退出时 `bpf_event_sources_free()` 还要调 `skel->destroy`。
- 加载期间全局 `loading` 指向模块路径，模块的构造函数注册的源、ops 都记下这个路径（`src->module`）。
- 一个模块加载后没有注册任何源（名字被占、ABI 不符、不是 BPF 事件模块），报告一次。
- 只在需要注册表时加载：`-e sched:xxx` 这类不涉及 `bpf:` 的命令不会 dlopen 任何东西。

### 3.4 安全

`dlopen()` 等于以 perf-prof 的身份（通常是 root）执行模块代码。模块文件及其所在目录必须：

- 属于**可信用户**：root、当前 euid，以及 `$SUDO_UID`（自己编的模块用 `sudo perf-prof` 加载时 euid 是 0，属主却是自己；
  能设置 perf-prof 环境变量的人本来就能用 `PERF_PROF_BPF_EVENT_PATH` 让它加载任何东西，所以信任 `SUDO_UID` 没有扩大攻击面）；
- 其他人不可写（`o+w` 一律拒绝）；
- 组可写时，该组里只有可信用户（`group_trusted()`：`gr_mem` 加上以它为主组的 `getpwent()`）。这是 umask 002 加私有组
  （如 RHEL 的用户私有组）时自己编出的 `664` / `775` 文件，不能因此拒绝；组里有别人（如共用的 `users`、有系统账号的 root 组）则拒绝。

否则按原因报 "owned by uid N, not root or you (chown it)"、"writable by others (chmod o-w it)"、
"writable by group N, which has other users (chmod g-w it)" 并跳过。`/tmp` 这类全局可写目录因此不能直接放模块。

> 实现与初稿的差异：初稿是"属主 root 或 euid，且组和其他人都不可写"。实测自己用 umask 002 编的模块、以及 `sudo` 下
> 自己编的模块都被拒绝，改为上面的规则。

### 3.5 ABI

模块按某一版 `src/bpf_event.h` 编译。`BPF_EVENT_ABI` 是注册接口的版本号：覆盖 `struct bpf_event_skel`、
`struct bpf_event_ops`、`struct bpf_event_scope` 和两个注册函数。

- `BPF_EVENT_REGISTER()` / `BPF_EVENT_OPS()` 宏把编译时的 `BPF_EVENT_ABI` 作为参数传进注册函数，不同则拒绝并提示重新编译。
  放在宏的参数里而不是结构体里：不改两个结构体的布局，树内调用点不用改。
- 修改上述结构体或函数、已编译的模块无法兼容时，`BPF_EVENT_ABI` 加一（头文件注释写明）。
- 不在 ABI 里的约定：BPF 侧的 `perf_events` map、`bpf_event_desc`、`DEFINE_EXPR_FILTER()` 占位符。它们在打开/
  注入过滤器时就会检查，不符合时报错而不是崩溃。

### 3.6 重名与 ops 绑定

- 先注册者得名：perf-prof 自己的源在 `main()` 之前就注册了，所以模块**不能覆盖内置源**；之后按环境变量目录顺序、
  文件名顺序。后来的同名源报 "already registered by <模块或 perf-prof>, the one of <path> is ignored"。
  这样即使默认目录里被放进一个同名模块，也改变不了内置事件的行为；想替换内置源，应换个名字。
- ops 只绑定到**同一个模块**（或 perf-prof 自己）的源：避免一个模块用 `BPF_EVENT_OPS(sched_rundelay, ...)` 换掉内置源的
  prepare / print。绑定不上时报 "BPF_EVENT_OPS(x) names no source of <path>"。

### 3.7 list / help

- `perf-prof list` 遍历注册表，模块里的源自动出现，格式不变（`bpf:name`）。
- `-e bpf:xxx help` 多一行 `module: <path>`，标明来自哪个模块。

### 3.8 构建外部模块：`make M=dir [install|uninstall|clean]`

与内核的外部模块一样，顶层 Makefile 带 `M=` 时**默认目标就是外部模块**，不再是 perf-prof：

```
make M=dir                      dir/xxx.bpf.c -> dir/xxx.event.so
make M=dir install [DESTDIR=]   装进 $(DESTDIR)/usr/lib64/perf-prof/bpf-events（0755），依赖编译
make M=dir clean [DESTDIR=]     清理编译产物，并删除 install 装进 $(DESTDIR)/usr/lib64/perf-prof/bpf-events 的同名
                                xxx.event.so（只删本目录的模块，目录里其它文件不动；装进系统目录的要用 root 清）
```

- 带 `M=` 时顶层 Makefile 只 include 通用的 `scripts/Makefile.include`、`build/Makefile.include`、`scripts/Makefile.arch`，
  **不 include `Makefile.config`**（不做特性检测、不读 `.config-detected`），把 `all` / `install` / `clean` 转给
  `build/Makefile.bpf-event`。外部模块目前只有 BPF 事件一种，以后的新类型在同一处分派。
- 模块自带编译参数，不用 perf-prof 的 CFLAGS / INCLUDES：`-I$(srctree)/lib -I$(srctree)/src -I$(srctree)`
  （`<bpf/xxx.h>`、`<bpf_event.h>`、`<bpf-skel/...>`），C 侧 `-O2 -g -Wall -fPIC` 加环境的 CFLAGS，BPF 侧再加
  `-I src/bpf-skel -target bpf -D__TARGET_ARCH_$(SRCARCH)`；其余头文件（`<linux/bpf.h>` 等）取系统的 kernel-headers。
  不加 `-Werror`：模块的工具链不一定是编译 perf-prof 的那个。树内与 devel 树内参数、命令行因此完全相同。
- 前提从 `CONFIG_LIBBPF` 改为 `lib/bpf/bpf_helper_defs.h` 存在（libbpf 构建时生成，BPF 侧需要），不在则报
  `has no lib/bpf/bpf_helper_defs.h: build perf-prof with BPF there first`。
- `fixdep` 只在源码树里构建；devel 树里装的是二进制，目录属 root 不可写。
- `M` 目录下：

| 文件 | 说明 |
|---|---|
| `xxx.bpf.c` | BPF 程序，约定同树内；`#include "perf_output.bpf.h"` 等从 `src/bpf-skel/` 找 |
| `xxx.h` | 可选，skeleton 引用的类型（`.bss` 里的事件结构体），同树内的 `BPF_EVENT_TYPES` |
| `xxx.c` | 可选，用户态 ops，链接进同一个 `.so` |
| `vmlinux.h` | 给了就用；没给就从 `VMLINUX_BTF`（默认运行内核的 `/sys/kernel/btf/vmlinux`）dump，并记 `.cmd`，clean 时才删 |

- 编译步骤与 `Makefile.build` 的 `cmd_bpf_o_c` / `cmd_cc_o_event` 一致；`xxx.h`、skeleton 用绝对路径传给模板，
  避免被 `src/bpf-skel/` 里的同名头文件抢先。`$(c_flags)` 里的 `-D"BUILD_STR(s)=#s"` 不传给模块（只有树内源用它）。
- 依赖走 `if_changed(_dep)` 与 fixdep，重复执行无动作。
- 为 vmf 编译：在 vmf 母机上直接 `make M=dir`；或在别处 `VMLINUX_BTF=<从 vmf 母机拷来的 btf>`，或直接放一份 vmf 的 `vmlinux.h`。

> 实现与本稿的差异：本稿让 `make M=dir clean` 顺手删掉 `install` 装进 `$(DESTDIR)$(BPF_EVENT_DIR)` 的同名
> `xxx.event.so`，因为当时没有别的目标能卸。后来补了 `make M=dir uninstall`（与顶层 `make install` /
> `make uninstall` 对称，只删本目录装进去的 `.event.so`，不依赖编译），`clean` 就只管编译产物了。

> 实现与初稿的差异：初稿是顶层的 `bpf-event` / `bpf-event-clean` 目标，复用 perf-prof 的 CFLAGS、INCLUDES 与
> `.config-detected`，没有 install。review 后改为 kbuild 式的 `M=`，模块不再依赖 perf-prof 的配置。

### 3.9 没有源码时构建：`perf-prof-devel`

目标与内核模块的 `/lib/modules/$(uname -r)/build` 一样：RPM 带上构建所需的文件，没有 perf-prof 源码也能
`make -C /usr/lib64/perf-prof/build M=$PWD [install|uninstall|clean]`。

- **`make devel-install DESTDIR=root [DEVEL_DIR=...]`**（`build/Makefile.devel`，顶层 Makefile 转发，需要先编好带 BPF 的
  perf-prof）：按**源码树同样的相对路径**、按文件清单装进 `DEVEL_DIR`（默认 `/usr/lib64/perf-prof/build`）：

  | 类别 | 文件 |
  |---|---|
  | 构建规则 | 根目录 `Makefile`（原样）、`scripts/Makefile.include`、`scripts/Makefile.arch`、`build/Makefile.include`、`build/Build.include`、`build/Makefile.bpf-event`、`build/fixdep`（二进制） |
  | perf-prof 头文件 | `src/bpf_event.h`，`src/bpf-skel/` 的 `bpf_event.tmpl.c`、`bpf_event.bpf.h`、`perf_output.bpf.h`、`expr_filter.bpf.h` |
  | libbpf | 公开头文件（`lib/bpf/Makefile` 的 `SRC_HDRS`，去掉 `skel_internal.h`）与生成的 `bpf_helper_defs.h` |

  共 24 个文件（484K）。不装 `include/`、`arch/`、`.config-detected`：`bpf_event.h` 自己定义 `__PASTE` / `__stringify`（第 4 节），
  内核 UAPI 头（`<linux/bpf.h>`、`<linux/types.h>`……）取系统的 kernel-headers（`Requires: kernel-headers`）。
- **装的就是根目录的 `Makefile`**，不另外生成：带 `M=` 的那一支不读 perf-prof 的配置（3.8），所以树内的 `make M=dir`
  与树外的 `make -C DEVEL_DIR M=dir` 是同一个文件、同一套规则。devel 树里没有 `Makefile.config`，不带 `M=` 时报
  `is the build tree of perf-prof-devel: make M=dir [install|uninstall|clean]`。
- **最小集的验证**：装到临时目录（改为不可写），用它编 `tests/bpf-event` 的模块，收集 `.*.cmd` 里的全部依赖：
  都在 devel 树、`M` 或 `/usr/`、`/sys/kernel/btf` 之下，不含源码树路径；devel 树里 perf-prof 自己的头文件都出现在依赖里
  （libbpf 公开头作为整套 API 提供）。RPM 装出的（属 root 的）devel 树见 9.1。
- **RPM**：`perf-prof-devel`（仅在构建机有 BTF、即 perf-prof 带 BPF 时生成），`Requires` 同版本的 perf-prof 与
  make / gcc / clang / llvm / bpftool / kernel-headers；文档目录带 `ext_switch` 范例。版本绑定是因为模块要与 perf-prof 的
  `BPF_EVENT_ABI` 一致。
- `M` 是相对 `-C` 之后的目录，要写绝对路径（`M=$PWD`），与内核的 kbuild 一致。

> 实现与初稿的差异：初稿把 `include/`、`arch/$(SRCARCH)/include/`、`lib/bpf/*.h` 等按目录拷贝（约 2.4MB、237 个文件），
> 外加 `.config-detected`，并由 `build/Makefile.devel.in` 与安装时的 `SRCARCH` / `INCLUDES` / `CFLAGS` 生成一个 Makefile。
> review 后删掉 `Makefile.devel.in`，装根目录的 `Makefile`，头文件按清单只取必要的，内核头文件用系统的。
>
> `DESTDIR` 实现为可选（`[DESTDIR=root]`），不设时直接装进本机的 `DEVEL_DIR`；本稿的命令行里写作必填。

## 4 接口变化

```c
#define BPF_EVENT_ABI 1
#define BPF_EVENT_API __attribute__((visibility("default")))
BPF_EVENT_API void bpf_event_register(const char *name, const struct bpf_event_skel *skel, int abi);
BPF_EVENT_API void bpf_event_register_ops(const char *name, const struct bpf_event_ops *ops, int abi);
/* BPF_EVENT_REGISTER() / BPF_EVENT_OPS() 传入 BPF_EVENT_ABI，用法不变 */
```

其余接口（源、实例）不变；`struct bpf_event_source` 内部多 `module`。

`bpf_event.h` 是模块的公开头文件，自包含：不再 include perf-prof `include/` 下的 `<linux/compiler.h>`、`<linux/stringify.h>`，
`__PASTE`、`__stringify`、`__ctor` 都在头文件里 `#ifndef` 定义。

## 5 内核约束

无新增：加载模块是纯用户态（`dlopen`）。模块里 BPF 程序自身的内核依赖由模块负责，与树内源相同
（`src/bpf_event.c` 已列出的 K1–K17 照样适用）。

## 6 非目标与限制

- 不卸载、不热加载：模块在进程第一次查询注册表时加载一次。
- 模块不能替换内置源（3.6）。
- 模块与 perf-prof 的 glibc：模块用到的 libc 符号在加载时按符号版本绑定。在高版本 glibc 上编出的模块拿到低版本 glibc 上加载，
  可能因 `__isoc23_strtol@GLIBC_2.38` 这类符号失败（`dlopen` 报错，不会崩溃）。模板与 skeleton 只用 `calloc` / `free`
  等老符号；模块自己的 `xxx.c` 用到新符号时，应在不高于目标 glibc 的机器上编。
- 模块不能读 perf-prof 的其它内部函数（只导出 libbpf 与注册函数）。需要时加进 `perf-prof-dynamic-list`（3.2 末尾的差异说明），并纳入 ABI。
- `-p` 跟踪进程、自定义打印仍要模块自己的 `xxx.c`（ops），与树内源相同。

## 7 改动清单

| 文件 | 内容 |
|---|---|
| `src/bpf_event.h` | `BPF_EVENT_ABI` / `BPF_EVENT_API`，注册函数加 `abi`，宏传入 |
| `src/bpf_event.c` | `load_modules()` / `load_dir()` / `load_module()` / `module_trusted()`；重名、ABI 检查；ops 同模块绑定；help 显示 module |
| `src/bpf-skel/bpf_event.tmpl.c` | 注释 |
| `perf-prof.map` | 新增：导出给模块的函数（`PERF_PROF_1`）（3.2） |
| `Build.bin` | `--export-dynamic` 与 `perf-prof.map`、`lib/bpf/libbpf.map`、`libtraceevent.map` 三份 version script |
| `lib/traceevent/plugins/Makefile`、`lib/traceevent/.gitignore` | 插件的符号表改为具名版本节点 `libtraceevent.map` |
| `Makefile` | `M=` 分支：外部模块的 `all` / `install` / `clean`，不读 `Makefile.config`（3.8） |
| `build/Makefile.bpf-event` | 新增：外部模块构建与安装 |
| `src/list.c` | list 帮助文字 |
| `tests/bpf-event/`、`tests/test_bpf_event.py`、`tests/PerfProf/PerfProf.py` | 测试模块与用例；memleak 模式透传 `PERF_PROF_*` 环境变量 |
| 文档 | `docs/modules.md`、`docs/profilers/trace.md`、`docs/profilers/python.md`、README、`skills/perf-prof/SKILL.md` |
| `build/Makefile.devel`、`Makefile` | `make devel-install`：按清单装出不依赖源码的模块构建树（3.9） |
| `packages/perf-prof.spec` | 打包空目录 `/usr/lib64/perf-prof/bpf-events`；子包 `perf-prof-devel`（`Requires: kernel-headers`） |
| `src/monitor.c`、`src/oncpu.c` | 检查 `asprintf()` / `write()` 的返回值（rpm 的 `_FORTIFY_SOURCE` 加 `-Werror`） |
| `Makefile` | 过滤环境变量里的 LTO 参数（rpm 的 `-flto`） |
| `build/Makefile.feature` | 特性检测加 `-fPIE`（rpm 的 hardened 链接参数要求 PIE） |

## 8 测试（`tests/test_bpf_event.py` 末尾 "Modules" 一节）

fixture 把 `tests/bpf-event/` 拷到临时目录，用 `make M=` 编两个模块：

- good：`ext_switch.event.so`（`bpf:ext_switch`，每次 sched_switch；事件在 per-cpu map 里，自带 `print` ops）。
- bad：`sched_rundelay.event.so`（与内置源重名），其 `.c` 再以 `BPF_EVENT_ABI + 1` 注册 `ext_abi_mismatch`。

| 用例 | 验证 |
|---|---|
| `test_module_list` | 无环境变量时不出现；有时出现 `bpf:ext_switch`；内置 `sched_rundelay` 只一个、报重名；ABI 不符被拒 |
| `test_module_help` | `module:` 路径、desc、BTF 字段 |
| `test_module_trace` | 跟踪运行；模块的 `ops->print` 生效 |
| `test_module_filter` | `/EXPR/` 内核态过滤（事件在 map value 里） |
| `test_module_with_tracepoint` | 与 tracepoint 混合、`--order` |
| `test_module_install` | `make M=dir install DESTDIR=tmp`：装到 `tmp/usr/lib64/perf-prof/bpf-events/`、`0755`，从那里能加载 |
| `test_module_untrusted` | 其他人可写的模块不加载 |
| `test_module_group_writable` | 组可写（umask 002 自己编的）：组里只有可信用户时加载，有别人时拒绝 |
| `test_module_devel` | `make devel-install` 装出的构建树：不带 `M=` 报错提示；编模块的依赖不含源码树路径；模块能加载；`make M=dir install DESTDIR=tmp` 后 `make M=dir clean DESTDIR=tmp` 只清编译产物、`make M=dir uninstall DESTDIR=tmp` 删掉装进去的 `.event.so` |
| `test_module_missing_dir` | 环境变量里的目录不存在时报错 |

sched_switch 类的用例（trace / filter / with_tracepoint）放过 `<...> 4294967295` 行：采样时任务已退出、查不到 comm，
`sched:sched_switch` 本身也会出现，不是模块的问题。

## 9 验证记录（2026-11-27，vmf 母机，6.6.117-0.50602.virt.tl4，`scx_vmf_0_0_1_00004` enabled）

- `test_bpf_event.py` 36 项：模块的 7 项中 list / help / trace / untrusted / missing_dir 通过；filter、with_tracepoint 与
  内置源的 sched_rundelay / filter / kvm_exit 用例一样，失败在 `<...>`（512 核、负载 ~145 的母机上短命任务的 comm 查不到）
  与 "lost events"，是环境问题；`--memleak-check` 下模块用例与内置源用例泄漏的对象数相同（基线已有的泄漏），模块加载不增加泄漏。
- vmf 模块 `bpf:vmf_rundelay`（不在仓库，sched_rundelay 加 `scx.vmf_en.weight` / `on_vrq`，按 vmf 内核的
  `vmlinux.h` 编译，自带 prepare 与 print）：list、help、trace、内核态过滤 `vmf_weight==1024`、`-p <qemu>`（模块的
  prepare）、`-p a,b` 被拒、num-dist、multi-trace、sql 按类别分组：

  ```
  vmf_weight | n    | avg_ns | max_ns
  512 (bg)   | 6847 | 16350  | 16989055
  768 (ll)   | 3007 | 8378   | 2213350
  1024 (vm)  | 2772 | 2022   | 1073325
  ```

### 9.1 review 返工后（2026-12-04）

- 链接：`readelf --dyn-syms` 确认 `bpf_event_register@@PERF_PROF_1`、`bpf_object__open@@LIBBPF_0.0.1` 导出，
  traceevent 插件正常（`kvm`/`sched`/`kmem` 事件格式化），libperf / libapi 不导出。
- RPM：在 5.4 内核（5.4.241-1-tlinux4，glibc 2.28，clang 22）上 `packages/rpm.sh --compat` 出包 `1.10.1-1.virt`，
  在该机与 6.6 内核（6.6.119-49.27.tl4）上都能安装；两边都用 devel 包 `make -C /usr/lib64/perf-prof/build M=dir` 编出
  `ext_switch`、`install` 进默认目录，`list` / `trace` / 内核态过滤正常，`clean` 正常。不带 `--compat` 的包依赖构建机的
  `libpython3.6m`，装不到 6.6 机器上。
- `test_bpf_event.py`（5.4 与 6.6）：模块用例全部通过；失败的是 kvm_exit（两台都没有 kvm）与偶发的 `<...>`
  （任务退出后查不到 comm，改动前的代码同样出现，另行处理）。

## 10 提交拆分

先是五个与模块无关的修复：

- 按旧内核的 BTF 编译：5.4 等内核的 BTF 里可能没有 uapi `bpf.h` 的匿名枚举（`BPF_ANY`、`BPF_F_CURRENT_CPU`），
  按它的 `vmlinux.h` 编译的源（包括模块）编不过。
- 用 rpm 的默认编译参数（`-D_FORTIFY_SOURCE=2`、`-flto=auto`、hardened 的 PIE 链接）`rpmbuild -bb` 才能编过，
  `perf-prof-devel` 包依赖它们。

1. `bpf-skel: define the BPF flags a vmlinux.h may lack`：`src/bpf-skel/bpf_event.bpf.h`。
2. `docs: register the BPF flags vmlinux.h may lack in kernel_dependencies`：`docs/kernel_dependencies.md`。
3. `perf-prof: check the result of asprintf() and write()`：`src/monitor.c`、`src/oncpu.c`。
4. `build: drop the LTO flags of the environment`：`Makefile`。
5. `build: build the feature checks as PIE`：`build/Makefile.feature`。
6. `bpf_event: pass the registry ABI version to the register functions`：`BPF_EVENT_ABI`、注册函数加 `abi`。
7. `bpf_event: load BPF event modules at run time`：`load_modules()`、`perf-prof.map` 与 version script（3.2）、`bpf_event.h` 自包含、重名与 ops 绑定、属主与权限检查（3.4）、
   `module:`、`list` 帮助、`BPF_EVENT_DIR`，spec 里的默认模块目录。检查与加载在同一个提交：加载器不能有一段不检查属主的历史。
8. `build: add make M=dir to build external modules`：顶层 Makefile 的 `M=` 分支、`build/Makefile.bpf-event`（3.8）。
9. `tests: BPF event modules`：`tests/bpf-event/`、`tests/test_bpf_event.py`、`tests/PerfProf/PerfProf.py`（仅 `PERF_PROF_*` 透传）。
10. `build: add make devel-install and the perf-prof-devel package`：`build/Makefile.devel`（3.9），spec 的 devel 子包。
11. `tests: build a BPF event module from the perf-prof-devel tree`：`test_module_devel`。
12. `docs: BPF event modules`：本稿与第 7 节列出的文档。
13. `docs: tutorial on BPF event modules`：`docs/tutorials/bpf-event-module.md`。

测试排在 devel 之前：devel 子包把 `tests/bpf-event/ext_switch.*` 当范例装进文档目录，这些文件要先在树里。
每个源码提交都可编译、行为自洽；落地后按"设计文档"约定把 `Status:` 回填为实际的提交。