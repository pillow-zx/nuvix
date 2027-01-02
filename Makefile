# nuvix build entry point.

# nuvix kernel version
VERSION       := 0
PATCHLEVEL    := 0
SUBLEVEL      := 0
EXTRAVERSION  :=
KERNELVERSION := $(VERSION).$(PATCHLEVEL).$(SUBLEVEL)$(EXTRAVERSION)

srctree := $(CURDIR)
V       ?= 0

.DEFAULT_GOAL := all

# Architecture-independent workflows, configuration-free goals, and goals
# that need no target toolchain.
NO_ARCH_GOALS      := clean distclean help tags gtags kernelversion
NO_CONFIG_GOALS    := $(NO_ARCH_GOALS)
NO_TOOLCHAIN_GOALS := $(NO_CONFIG_GOALS) defconfig savedefconfig menuconfig syncconfig

GOALS          := $(if $(MAKECMDGOALS),$(MAKECMDGOALS),all)
NEED_ARCH      := $(filter-out $(NO_ARCH_GOALS),$(GOALS))
NEED_CONFIG    := $(filter-out $(NO_CONFIG_GOALS),$(GOALS))
NEED_TOOLCHAIN := $(filter-out $(NO_TOOLCHAIN_GOALS),$(GOALS))

PHONY := kernelversion

kernelversion:
	@printf '%s\n' '$(KERNELVERSION)'

# V=1 prints the full command lines; the default is one line per action.
ifeq ($(V),1)
Q             :=
quiet_cc      :=
quiet_as      :=
quiet_ld      :=
quiet_objdump :=
else
Q             := @
quiet_cc      = @printf '  %-7s %s\n' CC $@
quiet_as      = @printf '  %-7s %s\n' AS $@
quiet_ld      = @printf '  %-7s %s\n' LD $@
quiet_objdump = @printf '  %-7s %s\n' OBJDUMP $@
endif

# ARCH selects the configuration, the arch directory, and the clang triple.
export ARCH srctree

ifneq ($(NEED_ARCH),)
ifeq ($(strip $(ARCH)),)
$(error ARCH is required, e.g. make ARCH=riscv CROSS_COMPILE=riscv64-linux-gnu-)
endif
ifeq ($(wildcard arch/$(ARCH)/$(ARCH).mk),)
$(error Unsupported ARCH '$(ARCH)')
endif

# Kconfig front end: configuration generation and the generated header.
#
# The build system does not parse Kconfig and does not re-derive configuration
# dependencies.  It consumes the symbols Kconfig already evaluated, and keeps
# exactly one prerequisite list of its own: the Kconfig sources, so that editing
# a configuration file re-syncs the generated output.

KCONFIG         := Kconfig
KCONFIG_SOURCES := Kconfig
KCONFIG_SOURCES += kernel/Kconfig
KCONFIG_SOURCES += arch/$(ARCH)/Kconfig
KCONFIG_SOURCES += mm/Kconfig
KCONFIG_SOURCES += drivers/Kconfig
KCONFIG_SOURCES += fs/Kconfig
KCONFIG_SOURCES += net/Kconfig

DEFCONFIG       ?= defconfig
KCONFIG_CONFIG  := .config
AUTO_CONF       := include/config/auto.conf
AUTOCONF_H      := include/generated/autoconf.h
VERSION_H       := include/generated/version.h
OFFSETS_H   		:= include/generated/offsets.h
OFFSETS_S   		:= include/generated/offsets.s
CC_STAMP        := include/generated/compiler

KCONFIG_DIR     := scripts/kconfig
CONF            := $(KCONFIG_DIR)/build/conf
MCONF           := $(KCONFIG_DIR)/build/mconf
KCONFIG_SILENT  := -s

# The Kconfig front end is a host tool and keeps its own Makefile.
$(CONF):
	$(Q)$(MAKE) -s -C $(KCONFIG_DIR) NAME=conf

$(MCONF):
	$(Q)$(MAKE) -s -C $(KCONFIG_DIR) NAME=mconf

# Only defined while .config is absent, so a later defconfig edit can never
# silently overwrite a configuration the user has been tuning.
ifeq ($(wildcard $(KCONFIG_CONFIG)),)
$(KCONFIG_CONFIG): $(CONF) arch/$(ARCH)/configs/$(DEFCONFIG)
	$(Q)$(CONF) $(KCONFIG_SILENT) --defconfig=arch/$(ARCH)/configs/$(DEFCONFIG) $(KCONFIG)
endif

# A single conf run emits both files; the grouped target keeps it to one run.
$(AUTO_CONF) $(AUTOCONF_H) &: $(KCONFIG_CONFIG) $(CONF) $(KCONFIG_SOURCES)
	$(Q)$(CONF) $(KCONFIG_SILENT) --syncconfig $(KCONFIG)

ifneq ($(NEED_CONFIG),)
-include $(AUTO_CONF)
endif

PHONY += syncconfig defconfig savedefconfig menuconfig

syncconfig: $(AUTO_CONF) ;

defconfig: $(CONF)
	$(Q)$(CONF) $(KCONFIG_SILENT) --defconfig=arch/$(ARCH)/configs/$(DEFCONFIG) $(KCONFIG)
	$(Q)$(CONF) $(KCONFIG_SILENT) --syncconfig $(KCONFIG)

savedefconfig: $(CONF) $(KCONFIG_CONFIG)
	$(Q)$(CONF) $(KCONFIG_SILENT) \
		--savedefconfig=arch/$(ARCH)/configs/$(DEFCONFIG) $(KCONFIG)

menuconfig: $(MCONF) $(CONF) $(KCONFIG_CONFIG)
	$(Q)$(MCONF) $(KCONFIG)
	$(Q)$(CONF) $(KCONFIG_SILENT) --syncconfig $(KCONFIG)

include arch/$(ARCH)/$(ARCH).mk

# Toolchain selection.

CROSS_COMPILE ?=
LLVM          ?= 0

ifneq ($(NEED_TOOLCHAIN),)
ifeq ($(LLVM),1)
ifneq ($(CROSS_COMPILE),)
$(error LLVM=1 and CROSS_COMPILE are mutually exclusive; drop CROSS_COMPILE)
endif
else
ifeq ($(CROSS_COMPILE),)
$(error CROSS_COMPILE is required, e.g. make ARCH=$(ARCH) CROSS_COMPILE=riscv64-linux-gnu-)
endif
endif
endif

ifeq ($(LLVM),1)
CC      := clang
LD      := ld.lld
OBJCOPY := llvm-objcopy
OBJDUMP := llvm-objdump

# clang needs the target spelled out, for C and assembly alike; the arch file
# owns the triple.
TOOLCHAIN_COMMON_FLAGS := --target=$(ARCH_CC_TARGET)
TOOLCHAIN_CFLAGS       :=
else
CC      := $(CROSS_COMPILE)gcc
LD      := $(CROSS_COMPILE)ld
OBJCOPY := $(CROSS_COMPILE)objcopy
OBJDUMP := $(CROSS_COMPILE)objdump

TOOLCHAIN_COMMON_FLAGS :=
TOOLCHAIN_CFLAGS       := -no-pie -fno-allow-store-data-races
endif

# Compile, assemble, and link flags.
#
# Three layers: COMMON_FLAGS is the arch, include, and generated-header base
# shared by C and assembly; CFLAGS adds C-only policy; ASFLAGS adds the
# assembly-only parts.  Configuration-controlled additions land in the -y
# accumulators, so a disabled option contributes nothing at all.

# Kconfig string options arrive quoted ("-O2"); strip the quotes for direct use.
remove_quote = $(patsubst "%",%,$(1))

COMMON_FLAGS := $(ARCH_FLAGS)
COMMON_FLAGS += $(TOOLCHAIN_COMMON_FLAGS)
COMMON_FLAGS += -I include
COMMON_FLAGS += -include $(AUTOCONF_H)

CFLAGS := -Wall -Wextra -Werror -Wformat=2
CFLAGS += -Wstrict-prototypes -Wmissing-prototypes -Wundef
CFLAGS += -Wframe-larger-than=2048
CFLAGS += -Wno-unknown-attributes
CFLAGS += -Wno-main
CFLAGS += -std=gnu17
CFLAGS += -ffreestanding -fno-common -nostdlib -nostdinc
CFLAGS += -fno-stack-protector
CFLAGS += -fno-delete-null-pointer-checks
CFLAGS += -fno-strict-aliasing
CFLAGS += -fno-strict-overflow
CFLAGS += -fno-asynchronous-unwind-tables -fno-unwind-tables
CFLAGS += -fno-pic -fno-pie
CFLAGS += $(TOOLCHAIN_CFLAGS)
CFLAGS += -MD
CFLAGS += $(COMMON_FLAGS)

CFLAGS-y += $(call remove_quote,$(CONFIG_CC_OPT))
CFLAGS-$(CONFIG_DEBUG_INFO) += -g3 -ggdb -gdwarf-4
CFLAGS += $(CFLAGS-y)

ASFLAGS := -MD
ASFLAGS += $(COMMON_FLAGS)

ASFLAGS-$(CONFIG_DEBUG_INFO) += -g
ASFLAGS += $(ASFLAGS-y)

LDSCRIPT := arch/$(ARCH)/kernel.lds

LDFLAGS := -m $(ARCH_LD_EMULATION)
LDFLAGS += -z max-page-size=4096
LDFLAGS += --no-relax

# Subsystems.  Declaration order is link order, and a subsystem may pull in the
# .mk files of the directories under it.
include kernel/kernel.mk
include mm/mm.mk
include lib/lib.mk
include drivers/drivers.mk
include fs/fs.mk
include net/net.mk

# Object collection, generic rules, and the kernel image.
#
# Every subsystem .mk appends to obj-y (enabled) or to a config-gated variant of
# it (disabled), and the sweep below turns whichever lists exist into build
# inputs.  Nothing here knows what a subsystem is.

KERNEL := nuvix

# obj-y preserves the selected sources' declaration and link order.
OBJS = $(patsubst %.S,%.o,$(patsubst %.c,%.o,$(obj-y)))

PHONY += all FORCE

all: $(KERNEL) $(KERNEL).bin

FORCE:

$(CC_STAMP): FORCE | $(AUTOCONF_H)
	$(Q)set -e; tmp=$@.tmp; trap 'rm -f "$$tmp"' EXIT; \
		$(CC) --version > "$$tmp"; \
		if ! cmp -s "$$tmp" $@; then mv "$$tmp" $@; fi

$(VERSION_H): scripts/gen-version.sh FORCE | $(AUTOCONF_H)
	$(Q)set -e; tmp=$@.tmp; trap 'rm -f "$$tmp"' EXIT; \
		sh $< "$(KERNELVERSION)" "$(CC)" > "$$tmp"; \
		if ! cmp -s "$$tmp" $@; then mv "$$tmp" $@; fi

kernel/version.o: $(VERSION_H)

# The target C compiler emits layout constants into assembly text only.
$(OFFSETS_S): arch/$(ARCH)/offsets.c $(AUTOCONF_H) $(CC_STAMP) Makefile arch/$(ARCH)/$(ARCH).mk
	$(quiet_cc)
	$(Q)$(CC) $(CFLAGS) -MP -MF $@.d -MT $@ -S -o $@ $<

# Keep the header timestamp when unrelated layout changes leave offsets intact.
$(OFFSETS_H): $(OFFSETS_S) scripts/gen-offsets.awk
	$(Q)set -e; tmp=$@.tmp; trap 'rm -f "$$tmp"' EXIT; \
		awk -f scripts/gen-offsets.awk $< > "$$tmp"; \
		if ! cmp -s "$$tmp" $@; then mv "$$tmp" $@; fi

$(LDSCRIPT): arch/$(ARCH)/kernel.ld.S $(AUTOCONF_H) $(CC_STAMP)
	$(quiet_cc)
	$(Q)$(CC) $(COMMON_FLAGS) -MD -MP -MF $@.d -MT $@ \
		-E -P -x assembler-with-cpp -o $@ $<

$(KERNEL): $(OBJS) $(LDSCRIPT)
	$(quiet_ld)
	$(Q)$(LD) $(LDFLAGS) -T $(LDSCRIPT) -o $@ $(OBJS)
	$(quiet_objdump)
	$(Q)$(OBJDUMP) -S $@ > $@.asm
	$(Q)$(OBJDUMP) -t $@ | sed '1,/SYMBOL TABLE/d; s/ .* / /; /^$$/d' > $@.sym

$(KERNEL).bin: $(KERNEL)
	$(Q)$(OBJCOPY) -O binary $< $@

%.o: %.c $(AUTOCONF_H) $(CC_STAMP)
	$(quiet_cc)
	$(Q)$(CC) $(CFLAGS) -c -o $@ $<

%.o: %.S $(AUTOCONF_H) $(CC_STAMP)
	$(quiet_as)
	$(Q)$(CC) $(ASFLAGS) -c -o $@ $<

-include $(OBJS:.o=.d) $(LDSCRIPT).d $(OFFSETS_S).d

endif # NEED_ARCH

PHONY += clean distclean

clean:
	$(Q)find arch kernel mm lib drivers fs net -type f \
		\( -name '*.o' -o -name '*.d' \) -delete
	$(Q)rm -f nuvix nuvix.asm nuvix.sym nuvix.bin arch/*/kernel.lds \
		include/generated/offsets.h include/generated/offsets.s \
		include/generated/offsets.s.d include/generated/version.h \
		include/generated/compiler

distclean: clean
	$(Q)$(MAKE) -C scripts/kconfig clean
	$(Q)rm -f .config .config.old tags GTAGS GRTAGS GPATH ID
	$(Q)rm -rf include/config include/generated

# Developer workflows: source indexes and the help text.
INDEX_PRUNE_DIRS = \( -path './.git' -o -path './scripts/kconfig/build' -o \
	-path './.cache' \)
CTAGS_SOURCE_EXPR = \( -name '*.[ch]' -o -name '*.S' -o -name '*.s' -o \
	-name '*.ld' -o -name '*.mk' -o -name 'Makefile' \)
GTAGS_SOURCE_EXPR = \( -name '*.[ch]' -o -name '*.S' -o -name '*.s' \)

PHONY += tags gtags

tags:
	@command -v ctags >/dev/null 2>&1 || { \
		echo "ERROR: ctags not found"; exit 1; \
	}
	$(Q)tmp=$$(mktemp); \
	trap 'rm -f "$$tmp"' EXIT; \
	find . $(INDEX_PRUNE_DIRS) -prune -o $(CTAGS_SOURCE_EXPR) -print | sort > "$$tmp"; \
	ctags --quiet=yes -f tags -L "$$tmp" --languages=C,Asm,Make \
		--langmap=Asm:+.S.s --langmap=Make:+.mk \
		--fields=+iaS --extras=+q

gtags:
	@command -v gtags >/dev/null 2>&1 || { \
		echo "ERROR: gtags not found"; exit 1; \
	}
	$(Q)tmp=$$(mktemp); \
	trap 'rm -f "$$tmp"' EXIT; \
	find . $(INDEX_PRUNE_DIRS) -prune -o $(GTAGS_SOURCE_EXPR) -print | sort > "$$tmp"; \
	gtags -q --skip-unreadable -f "$$tmp" .

PHONY += help

help:
	@printf 'nuvix build usage:\n'
	@printf '  make kernelversion          		Print the kernel source version\n'
	@printf '  make ARCH=<arch>             		Build the kernel\n'
	@printf '  make ARCH=<arch> defconfig   		Reset .config from arch/<arch>/configs/defconfig\n'
	@printf '  make ARCH=<arch> DEFCONFIG=xxx 	defconfig  Load arch/<arch>/configs/xxx as .config\n'
	@printf '  make ARCH=<arch> savedefconfig  	Save .config to arch/<arch>/configs/<DEFCONFIG>\n'
	@printf '  make ARCH=<arch> menuconfig  		Configure the kernel\n'
	@printf '  make ARCH=<arch> syncconfig  		Regenerate auto.conf and autoconf.h\n'
	@printf '  make tags | make gtags       		Generate a source index\n'
	@printf '  make clean                   		Remove kernel build artifacts\n'
	@printf '  make distclean               		Remove all build artifacts and generated configuration\n'
	@printf '\n'
	@printf 'Common variables:\n'
	@printf '  ARCH=<arch>                  		Target architecture (required for builds)\n'
	@printf '  CROSS_COMPILE=<prefix>       		GNU toolchain prefix, e.g. riscv64-linux-gnu-\n'
	@printf '  LLVM=1                       		Build with clang/LLD instead of GNU\n'
	@printf '  V=1                          		Print full command lines\n'
	@printf '\n'
	@printf 'Examples:\n'
	@printf '  make ARCH=riscv menuconfig\n'
	@printf '  make ARCH=riscv CROSS_COMPILE=riscv64-linux-gnu-\n'
	@printf '  make ARCH=riscv LLVM=1\n'

.PHONY: $(PHONY)
