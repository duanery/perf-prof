# SPDX-License-Identifier: GPL-2.0
# # Some of the tools (perf) use same make variables
# # as in kernel build.
export srctree=$(CURDIR)
export objtree=$(CURDIR)

ifeq ("$(origin V)", "command line")
  VERBOSE = $(V)
endif
ifndef VERBOSE
  VERBOSE = 0
endif

ifeq ($(VERBOSE),1)
  Q =
else
  Q = @
endif

MAKEFLAGS += --no-print-directory

include $(srctree)/scripts/Makefile.include
include $(srctree)/build/Makefile.include
include $(srctree)/scripts/Makefile.arch

# The included files declare targets of their own (fixdep), and make would
# otherwise take the first of them as the goal.
.DEFAULT_GOAL := all

# External modules: make M=dir [install|uninstall|clean] builds the event
# sources of a directory outside the tree, as the kernel does for its
# modules. TOOL=1 builds standalone binaries of another directory instead.
# The configuration of perf-prof is not read: neither needs it. The targets
# are those of build/Makefile.bpf-event and build/Makefile.bpf-tool, and the
# files are the same in the source tree and in the build tree of
# perf-prof-devel.
#
#     make M=dir              dir/xxx.bpf.c -> dir/xxx.event.so (bpf:xxx)
#     make M=dir install      to $(DESTDIR)$(BPF_EVENT_DIR), where perf-prof
#                             loads them from
#     make M=dir uninstall    its *.event.so from $(DESTDIR)$(BPF_EVENT_DIR)
#     make M=dir clean        the build in dir
#     make M=dir TOOL=1       dir/xxx.bpf.c + dir/xxx.c -> dir/xxx
#     make M=dir TOOL=1 install    to $(DESTDIR)$(BINDIR), default /usr/local/bin
#     make M=dir TOOL=1 uninstall  its binaries from $(DESTDIR)$(BINDIR)
#     make M=dir TOOL=1 clean      the tool build in dir
#
# fixdep is built only in the source tree. The one of perf-prof-devel is a
# binary installed by the package, and its directory is not writable.
ifneq ($(M),)
ifeq ($(TOOL),1)
ext-module := $(srctree)/build/Makefile.bpf-tool
else
ext-module := $(srctree)/build/Makefile.bpf-event
endif
ext-deps   := $(if $(wildcard $(srctree)/build/fixdep.c),fixdep)

all install clean: $(ext-deps)
	+$(Q)$(MAKE) -f $(ext-module) $@

uninstall:
	+$(Q)$(MAKE) -f $(ext-module) $@

else ifeq ($(wildcard $(srctree)/Makefile.config),)

$(error $(srctree) is the build tree of perf-prof-devel: make M=dir [TOOL=1] [install|uninstall|clean])

else

all: __build

INCLUDES = \
-I$(srctree)/lib/perf/include \
-I$(srctree)/lib/traceevent \
-I$(srctree)/lib/subcmd \
-I$(srctree)/lib/ \
-I$(srctree)/include \
-I$(srctree)/include/uapi \
-I$(srctree)/arch/$(SRCARCH)/include \
-I$(srctree)/arch/$(SRCARCH)/include/uapi \
-I$(srctree)/ \
-I$(srctree)/src/


EXTRA_CFLAGS := -O3 -g

# The build is not LTO-compatible: src/sqlite/sqlite3.o is built with flags of
# its own (src/sqlite/Build), so it is no LTO object while its callers are, and
# the objects are combined with ld -r. An LTO link (rpmbuild adds -flto) then
# reports the sqlite3_* functions as undefined. A plain make never sets these
# flags, so this changes nothing for it.
CFLAGS   := $(filter-out -flto% -ffat-lto-objects,$(CFLAGS))
CXXFLAGS := $(filter-out -flto% -ffat-lto-objects,$(CXXFLAGS))

# Append required CFLAGS
override CFLAGS += $(EXTRA_WARNINGS) $(EXTRA_CFLAGS)
override CFLAGS += -Werror -Wall -Wno-shadow
override CFLAGS += $(INCLUDES)
override CFLAGS += -fvisibility=hidden
override CXXFLAGS += $(EXTRA_CFLAGS) $(INCLUDES)

export srctree OUTPUT CFLAGS CXXFLAGS V EXTRA_CFLAGS SRCARCH INCLUDES EXTRA_WARNINGS

ifeq ($(filter clean uninstall devel-uninstall,$(MAKECMDGOALS)),)
include $(srctree)/Makefile.config
endif

bin = $(Q)$(MAKE) -f $(srctree)/build/Makefile.bin dir=. $@

# The sub-make is hidden inside $(bin), so make cannot spot the literal
# $(MAKE) in the recipe and will not pass the jobserver down ("warning:
# jobserver unavailable: using -j1"). The '+' prefix marks the line as a
# recursive make invocation explicitly.
#
# Build fixdep serially first: every lib/*/Makefile declares 'all: fixdep',
# so under -j they would otherwise race each other writing the same
# build/fixdep.o and build/fixdep binary.
__build: fixdep
	+$(bin)

clean: fixdep-clean
	+$(bin)
	$(Q)rm -f $(OUTPUT)FEATURE-DUMP $(OUTPUT).config-detected

# Install perf-prof, as the package does (build/Makefile.install), and remove
# it, with the same DESTDIR and BINDIR:
#     make install [DESTDIR=root] [BINDIR=/usr/bin]
#     make uninstall [DESTDIR=root] [BINDIR=/usr/bin]
.PHONY: install uninstall
install: __build
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.install $@

uninstall:
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.install $@

# Install the files that building a BPF event module or a standalone BPF
# binary needs, so that it can be built on a machine without the source of
# perf-prof (perf-prof-devel):
#     make devel-install [DESTDIR=root] [DEVEL_DIR=/usr/lib64/perf-prof/build]
#     make -C $(DEVEL_DIR) M=dir
#     make -C $(DEVEL_DIR) M=dir TOOL=1
# and remove them, with the same DESTDIR and DEVEL_DIR:
#     make devel-uninstall [DESTDIR=root] [DEVEL_DIR=/usr/lib64/perf-prof/build]
.PHONY: devel-install devel-uninstall
devel-install: fixdep
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.devel $@

devel-uninstall:
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.devel $@

endif # !M
