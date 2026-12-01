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

all: __build
include $(srctree)/scripts/Makefile.include
include $(srctree)/build/Makefile.include
include $(srctree)/scripts/Makefile.arch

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

ifeq ($(filter clean,$(MAKECMDGOALS)),)
include $(srctree)/Makefile.config
endif

bin = $(Q)$(MAKE) -f $(srctree)/build/Makefile.bin dir=. $@

# What perf-prof exports to the BPF event modules (xxx.event.so, see
# src/bpf_event.c), which bind to perf-prof's own static libbpf and register
# functions instead of linking any: the API of libbpf.map and the two
# functions. Linked with by Build.bin.
BPF_EVENT_DYNLIST := $(OUTPUT)src/bpf_event-dynamic-list
$(BPF_EVENT_DYNLIST): $(srctree)/lib/bpf/libbpf.map $(srctree)/Makefile
	$(Q)mkdir -p $(dir $@)
	$(Q)awk 'BEGIN { print "{"; print "\tbpf_event_register;"; print "\tbpf_event_register_ops;" } \
	         /^[ \t]+[A-Za-z_][A-Za-z0-9_]*;$$/ { print "\t" $$1 } \
	         END { print "};" }' $< > $@

# The sub-make is hidden inside $(bin), so make cannot spot the literal
# $(MAKE) in the recipe and will not pass the jobserver down ("warning:
# jobserver unavailable: using -j1"). The '+' prefix marks the line as a
# recursive make invocation explicitly.
#
# Build fixdep serially first: every lib/*/Makefile declares 'all: fixdep',
# so under -j they would otherwise race each other writing the same
# build/fixdep.o and build/fixdep binary.
__build: fixdep $(BPF_EVENT_DYNLIST)
	+$(bin)

clean: fixdep-clean
	+$(bin)
	$(Q)rm -f $(OUTPUT)FEATURE-DUMP $(OUTPUT).config-detected $(BPF_EVENT_DYNLIST)

# Build the BPF event sources of an external directory into modules:
#     make bpf-event M=dir          dir/xxx.bpf.c -> dir/xxx.event.so
#     make bpf-event-clean M=dir
PHONY_BPF_EVENT := bpf-event bpf-event-clean
.PHONY: $(PHONY_BPF_EVENT)
$(PHONY_BPF_EVENT): fixdep
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.bpf-event $@

# The same without the source tree, from the files of perf-prof-devel:
#     make devel-install DESTDIR=root [DEVEL_DIR=/usr/lib64/perf-prof/build]
#     make -C $(DEVEL_DIR) M=dir
.PHONY: devel-install
devel-install: fixdep
	+$(Q)$(MAKE) -f $(srctree)/build/Makefile.devel $@
