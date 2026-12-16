# 从 linux-stable 更新内核工具目录

`lib/api`、`lib/bpf`、`include`、`arch`、`build/scripts` 都来自 Linux 内核的
`tools/` 树。本文记录一次完整更新的流程（以 v6.6.77 → v6.18.68 为例）和踩过的坑。

## 来源与目录映射

```bash
git -C /data/linux-stable archive v6.18.68 tools/<dir> | tar -x -C <tmp>
```

| 内核源码 | 本仓库 |
|---------|--------|
| `tools/lib/api` | `lib/api` |
| `tools/lib/bpf` | `lib/bpf` |
| `tools/include` | `include` |
| `tools/arch` | `arch` |
| `tools/build` | `build` |
| `tools/scripts` | `scripts` |

提交按 `lib/api` → `lib/bpf` → `include` → `arch` → `build` 顺序，一条提交一个目录，
消息为 `<dir>: update to Linux <tag>`。`scripts/` 的改动并入 `build` 提交。

## 更新步骤

1. **先看上一次更新提交**（`git log --grep='update to Linux'`），确认当时保留了哪些
   本地文件、改了哪些构建规则。
2. **覆盖目录**，再合入本地修复：
   - `include/`、`arch/` 里有本仓库自己的头文件和精简版本，**不要用 `rsync --delete`**；
     先列出两边文件清单，只覆盖上游存在的文件，再手工处理删除项。
   - `lib/api/`、`lib/bpf/` 基本是上游整目录，可以覆盖 + `git rm` 上游已删除的文件
     （如 libbpf 现在删掉了 `str_error.c`、`xsk.c` 等）。
3. **路径改写**：本仓库比内核 `tools/` 少一层，所有 `$(srctree)/tools/...` 改成
   `$(srctree)/...`，`srctree` 推导少一级；`include` 路径去掉 `tools/` 前缀。
4. **逐个编译验证**：只跑 `make V=1`，不要跑 `make clean`（见下文）。编译通过后用
   功能冒烟测试确认本地补丁还生效。
5. **提交**：用明确路径 `git add`，不要把 `.o`、`.o.cmd`、`libbpf.a/.so`、
   `sharedobjs/`、`staticobjs/`、生成的 `inat-tables.c`、`include/generated/` 加进去。
   上游树里有些是符号链接（如 `include/linux/pci_ids.h -> ../../../include/linux/pci_ids.h`），
   在本仓库是断链，不要提交，直接删掉。

## 必须重新合入的本地修复

### lib/api

- `fs/fs.c`：`fs__mount()` 找不到挂载点时 `mountpoint = NULL`；
  新增的 `filename__write_str`、`sysctl__write_int`、`sysfs__write_str`。
- `fs/fs.h`：上述三个写函数的原型（漏掉会报 undeclared）。
- `Makefile`：两级 `srctree`、`-I$(srctree)/lib/api -I$(srctree)/include`，
  并包含 `build/Makefile.include` 和 `scripts/Makefile.include`。

### lib/bpf

- `libbpf.h` / `libbpf.c`：私有的 `bpf_object__find_subprog_by_name()`，供
  `src/bpf_expr_filter.c` 查找 `expr_filter()`。
  **实现必须直接遍历 `obj->programs[0..nr_programs)`**，不能用
  `bpf_object__for_each_program()`：它内部走 `bpf_object__next_program()`，
  会跳过所有 subprog，结果永远找不到 `expr_filter()`，BPF 过滤器静默退化成用户态过滤。
- `elf.c`：`struct elf_fd elf_fd = {0};`（避免未初始化告警）。
- `netlink.c`：`bpf_xdp_query()` 中 `__u16 id = 0;`。
- `Makefile`：
  - `srctree := $(realpath $(srctree))`、两级路径、`INCLUDES` 增加
    `arch/$(SRCARCH)/include`；
  - `fixdep` 调用走 `$(srctree)/build`，`OUTPUT` 传给 `SHARED_OBJDIR`/`STATIC_OBJDIR`；
  - `BPF_HELPER_DEFS` 指向 `include/uapi`；
  - 顶层 `EXTRA_CFLAGS` 带 `-O3`，GCC 8 会在 `gen_probe_legacy_event_name()`
    的 `snprintf` 上报 `-Wformat-truncation`，追加 `-Wno-format-truncation`；
  - **`OUTPUT` 不能从空值直接拼成绝对路径**：如果写成
    `OUTPUT := $(abspath $(OUTPUT))/`，顶层 `export OUTPUT` 导出空值时
    `$(abspath )` 为空，末尾的 `/` 会把 `OUTPUT` 变成根目录 `/`，所有产物都落到
    `/` 下，后续 `make clean` 会删除系统文件。当前做法是不这样改写，保持相对目录
    （`sharedobjs/`、`staticobjs/`）。如需要绝对路径，必须先判断 `$(strip $(OUTPUT))`
    为空时回退到 `$(abspath .)/`。
- `Makefile.config`：构建期寄存器自检先执行
  `$(MAKE) -C $(srctree)/lib/bpf bpf_helper_defs.h`，保证 `slot_check.bpf.c`
  能包含生成的 `bpf_helper_defs.h`。

### include

- `linux/compiler-gcc.h`：`__has_attribute` 的 `#if` 保护（fallthrough、
  `__compiletime_error`），兼容老版本 GCC。
- `linux/string.h`：`#include <stdarg.h>` 以及 `strsize`、`stradd`、`straddv`、
  `straddf`（本仓库自己加的辅助函数）。
- `linux/math64.h`：`mul_u64_u64_shr()` 在 `__SIZEOF_INT128__` 分支和 32 位分支都要
  保留（`src/convert.c` 使用）。
- 本仓库自有头文件（`div64.h`、`bpf_disasm.h`、`cgroup.h`、`circ_buf.h`、`epoll.h`、
  `min_heap.h`、`ordered-events.h`、`rblist.h`、`sdt_arg.h`、`stacktrace.h`、
  `strlist.h`、`tdigest.h`、`thread_map.h` 等）不能被上游覆盖删除。

### arch

- `arch/x86/include/uapi/asm/unistd_32.h`、`unistd_64.h`：保留本仓库的完整
  系统调用表（需要 `__NR_bpf`、`memfd_create` 等）。
- `arch/x86/include/asm/pvclock-abi.h`：两个结构体的 `__attribute__((packed))`
  必须保持注释掉。它们本身自然对齐，生效后 `-Wpacked`（配合 `-Werror`）报
  "packed attribute is unnecessary"。上游同时把 `__ASSEMBLY__` 改成了
  `__ASSEMBLER__`，这个保留上游写法。
- 上游已删除的文件（arm 的 `kvm.h`、ia64、s390/ x86 的 `kvm_perf.h`、x86 的
  `disabled-features.h`、`required-features.h`、`irq_vectors.h`、`prctl.h` 等）
  用 `git rm` 删除。

### build / scripts

- `build/` 和 `scripts/` 本地改动多，不能整目录覆盖后直接提交：先和 HEAD 逐文件
  对比，再合入以下内容：
  - `build/Makefile`：`fixdep` 直接用 `$(srctree)/build/fixdep.c` 编译，
    `find` 使用 `$(OUTPUT)` 缺省为当前目录；
  - `build/Makefile.build`：`build-dir := $(srctree)/build`、`$(OUTPUT)/fixdep`
    路径、额外的本地规则（事件对象、`vmlinux.h`、`ld_multi` 只链接 `obj-y` 等）；
  - `build/Makefile.feature` / `build/feature/Makefile`：上游新特性列表之外，
    追加本仓库需要的 `libunwind`（各架构）、`libtcmalloc`、`rpmalloc`、
    `btf-vmlinux` 检查及对应测试源码和规则；
  - `build/Makefile.include`：`fixdep` 调用使用 `SILENT_MAKE`；
  - `scripts/Makefile.include`：注释掉 `OUTDIR` 检查、保留 `BPFTOOL ?= bpftool`
    的本地注释，`V`/`quiet`/`Q` 在这里统一导出；
  - `scripts/bpf_doc.py`：直接同步上游版本。

## 验证清单

1. `make V=1` 通过（不要执行 `make clean`：历史上错误的 `OUTPUT` 会导致它清理 `/`）。
2. 确认根目录没有新增产物：`ls /` 不应出现 `sharedobjs`、`staticobjs`、`libbpf.a` 等。
3. 检查 `git status`，确认只有预期目录的改动，没有生成文件混入。
4. 冒烟测试 BPF 表达式过滤（验证 `find_subprog_by_name` 与 libbpf 更新正常）：

   ```bash
   ./perf-prof trace -e 'bpf:irq_time/duration>1000/' -N 10
   ```

   不应出现 `event source does not define expr_filter()` 或
   `filters '...' in userspace` 的提示。
