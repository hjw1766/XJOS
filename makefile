# ====================================================================
#                      Basic Variable Definitions
# ====================================================================
BUILD_DIR := build
SRC_DIR := src

DEBUG ?= 0

# Busybox-style applets (kept in sync with src/utils/image.mk)
BUSYBOX_APPLETS := ls cat echo env pwd \
clear date mkdir rmdir rm mount \
umount mkfs sh dup kill alarm float \
player pkt server ping client sync touch head wc ps kstat


# Kernel entry point address
ENTRYPOINT := 0x10000

# Compilers and linkers
# Allow environment override (e.g. CC=gcc-15 make), default to system gcc.
CC ?= gcc
LD := ld
ASM := nasm

# Resolve libgcc path via selected compiler (works across distro/version layouts).
LIBGCC := $(shell $(CC) -m32 -print-libgcc-file-name 2>/dev/null)
ifeq ($(strip $(LIBGCC)),)
LIBGCC := $(shell $(CC) -print-libgcc-file-name)
endif

# ====================================================================
#                   Compilation and Linker Options
# ====================================================================
# C compiler options
CFLAGS := -m32                     # Compile to 32-bit program
CFLAGS += -fno-builtin             # Do not use GCC built-in functions
CFLAGS += -nostdinc                # Do not include standard headers
CFLAGS += -fno-pic                 # Do not generate position-independent code
CFLAGS += -fno-pie                 # Do not generate position-independent executable
CFLAGS += -nostdlib                # Do not link standard library
CFLAGS += -fno-stack-protector     # Disable stack protection
CFLAGS += -Werror
CFLAGS += -mno-sse -mno-sse2 -mno-mmx
CFLAGS += -std=gnu17               # Keep legacy C semantics compatible with GCC15/16
CFLAGS += -g                       # Add debug info
CFLAGS += -I$(SRC_DIR)/include     # Add include path
CFLAGS += -DXJOS
CFLAGS += -MMD -MP                 # Emit .d files so header edits trigger rebuilds

ifeq ($(DEBUG), 1)
CFLAGS += -DXJOS_DEBUG
endif

KERNEL_SELFTEST ?= 0
ifeq ($(KERNEL_SELFTEST), 1)
CFLAGS += -DXJOS_KERNEL_SELFTEST
WAIT_TEST_OBJ := $(BUILD_DIR)/user/waittest.o $(BUILD_DIR)/user/iowaittest.o $(BUILD_DIR)/user/iotest.o $(BUILD_DIR)/user/schedtest.o
endif

# Assembler options (for kernel)
ASMFLAGS := -f elf32 -g -F dwarf

# Linker options
#
# -z noseparate-code is REQUIRED, not a style choice:
#   Without it the toolchain's default "separate code" layout (binutils >= 2.31,
#   hit when upgrading Fedora 44 -> 45 / GCC 15 -> 16) puts .rodata and .eh_frame
#   in their own PT_LOAD at the default 0x08048000 base while -Ttext moves .text
#   to 0x10000.  objcopy -O binary then pads the 0x10000..0x08048000 hole into
#   build/system.bin (134 MB instead of ~150 KB), which both breaks the image
#   size check and makes loader.asm receive a bogus KERNEL_SIZE.
#   Keep .text/.rodata/.data/.bss inside one contiguous image.
LDFLAGS := -m elf_i386 -static -z noexecstack -z noseparate-code
LIB_LDFLAGS := -m elf_i386 -r -z noexecstack


# ====================================================================
#                        内核目标文件列表 (自动生成)
# ====================================================================

# Auto-discover kernel sources under src/kernel.
KERNEL_C_SRCS := $(shell find $(SRC_DIR)/kernel -type f -name '*.c' | LC_ALL=C sort)
KERNEL_ASM_SRCS := $(shell find $(SRC_DIR)/kernel -type f -name '*.asm' | LC_ALL=C sort)

KERNEL_OBJS_AUTO := \
	$(patsubst $(SRC_DIR)/%.c,$(BUILD_DIR)/%.o,$(KERNEL_C_SRCS)) \
	$(patsubst $(SRC_DIR)/%.asm,$(BUILD_DIR)/%.o,$(KERNEL_ASM_SRCS))

# Kernel also links a private build of libs/common with __KERNEL__ defined.
KERNEL_COMMON_C_SRCS := $(shell find $(SRC_DIR)/libs/common -type f -name '*.c' | LC_ALL=C sort)
KERNEL_COMMON_OBJS := $(patsubst $(SRC_DIR)/libs/common/%.c,$(BUILD_DIR)/kernel/common/%.o,$(KERNEL_COMMON_C_SRCS))

# DEBUG=1 used to link user-space objects (init.o, sh.o, libc) straight into the
# kernel so a debugger could step through userland code running on a kernel thread.
# That silently polluted kernel.bin, so the legacy path is now opt-in and visible
# in the link line: DEBUG=1 KERNEL_DEBUG_UTILS=1.
KERNEL_DEBUG_UTILS ?= 0
ifeq ($(DEBUG), 1)
ifeq ($(KERNEL_DEBUG_UTILS), 1)
KERNEL_DEBUG_OBJS := \
	$(BUILD_DIR)/user/init.o \
	$(BUILD_DIR)/user/builtin/sh.o \
    $(BUILD_DIR)/libs/libc/printf.o \
    $(BUILD_DIR)/libs/libc/syscall.o
CFLAGS += -DXJOS_DEBUG_UTILS
else
$(warning DEBUG=1 without KERNEL_DEBUG_UTILS=1: legacy in-kernel userland is disabled)
KERNEL_DEBUG_OBJS :=
endif
else
KERNEL_DEBUG_OBJS :=
endif

# Ensure start.o remains first in the link list.
KERNEL_START_OBJ := $(BUILD_DIR)/kernel/x86/start.o
KERNEL_OBJS := $(KERNEL_START_OBJ) $(filter-out $(KERNEL_START_OBJ),$(KERNEL_OBJS_AUTO) $(KERNEL_COMMON_OBJS)) $(KERNEL_DEBUG_OBJS)

# ====================================================================
#                        用户态库文件列表 (手动维护)
# ====================================================================
# 对应 libs/ 目录下的通用库
LIB_OBJS := \
	$(BUILD_DIR)/libs/libc/crt.o \
	$(BUILD_DIR)/libs/libc/crt1.o \
	$(BUILD_DIR)/libs/libc/assert.o \
	$(BUILD_DIR)/libs/libc/time.o \
	$(BUILD_DIR)/libs/libc/printf.o \
	$(BUILD_DIR)/libs/libc/syscall.o \
	$(BUILD_DIR)/libs/libc/restorer.o \
	$(BUILD_DIR)/libs/common/vsprintf.o \
	$(BUILD_DIR)/libs/common/string.o \
	$(BUILD_DIR)/libs/common/stdlib.o \
	$(BUILD_DIR)/libs/common/math.o \
	$(BUILD_DIR)/libs/common/addr.o \
	$(BUILD_DIR)/libs/common/chksum.o \

# ====================================================================
#                           构建规则
# ====================================================================

.PHONY: all clean image

all: image

# 1. 编译 Bootloader
$(BUILD_DIR)/boot/%.bin: $(SRC_DIR)/boot/%.asm
	@mkdir -p $(dir $@)
	@echo "ASM		$<"
	@$(ASM) -f bin $< -o $@

$(BUILD_DIR)/boot/loader.bin: $(SRC_DIR)/boot/loader.asm $(BUILD_DIR)/system.bin
	@mkdir -p $(dir $@)
	@$(ASM) -f bin $< -o $@ -DKERNEL_SIZE=$$(stat -c%s "$(BUILD_DIR)/system.bin")

# 2. 编译汇编代码 (Kernel & Libs)
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.asm
	@mkdir -p $(dir $@)
	@echo "ASM		$<"
	@$(ASM) $(ASMFLAGS) $< -o $@

# 3. 编译 C 代码 (Kernel & Libs)
$(BUILD_DIR)/%.o: $(SRC_DIR)/%.c
	@mkdir -p $(dir $@)
	@echo "CC		$<"
	@$(CC) $(CFLAGS) -c $< -o $@

# Target-specific compile flags to enforce kernel/user separation
$(BUILD_DIR)/kernel/%.o: CFLAGS += -D__KERNEL__
# Enforce strict function-pointer and prototype checking across all drivers
$(BUILD_DIR)/kernel/driver/%.o: CFLAGS += -Wcast-function-type -Wmissing-prototypes -Wold-style-definition -Wreturn-type
$(BUILD_DIR)/user/%.o: CFLAGS += -D__USER__
$(BUILD_DIR)/libs/libc/%.o: CFLAGS += -D__USER__
$(BUILD_DIR)/libs/common/%.o: CFLAGS += -D__USER__

# Kernel uses its own build of libs/common with __KERNEL__ defined.
$(BUILD_DIR)/kernel/common/%.o: CFLAGS += -D__KERNEL__
$(BUILD_DIR)/kernel/common/%.o: $(SRC_DIR)/libs/common/%.c
	@mkdir -p $(dir $@)
	@echo "CC		$<"
	@$(CC) $(CFLAGS) -c $< -o $@

# 4. 链接用户态运行时库 (libc.o)
$(BUILD_DIR)/lib/libc.o: $(LIB_OBJS)
	@mkdir -p $(dir $@)
	@echo "LD		$<"
	@$(LD) $(LIB_LDFLAGS) $^ -o $@

.SECONDARY: $(BUILD_DIR)/user/init.o $(BUILD_DIR)/user/regtest.o

$(BUILD_DIR)/user/regtest.out: $(WAIT_TEST_OBJ)

$(BUILD_DIR)/user/%.out: \
	$(BUILD_DIR)/user/%.o \
	$(BUILD_DIR)/lib/libc.o
	@mkdir -p $(dir $@)
	@echo "LD       $<"
	@$(LD) $(LDFLAGS) $^ -o $@ -Ttext 0x1001000

# Busybox links multiple applet objects into one binary
BUSYBOX_APPS := $(addprefix $(BUILD_DIR)/user/busybox/applets/,$(addsuffix .o,$(BUSYBOX_APPLETS)))

$(BUILD_DIR)/user/busybox.out: \
	$(BUILD_DIR)/user/busybox/busybox.o \
	$(BUSYBOX_APPS) \
	$(BUILD_DIR)/lib/libc.o
	@mkdir -p $(dir $@)
	@echo "LD       $<"
	@$(LD) $(LDFLAGS) $^ -o $@ -Ttext 0x1001000

# busybox.c includes user/builtin/applets.h
$(BUILD_DIR)/user/busybox/busybox.o: CFLAGS += -I$(SRC_DIR)/user/builtin

# Busybox applet objects are built from user/builtin/*.c with main() disabled.
$(BUILD_DIR)/user/busybox/applets/%.o: CFLAGS += -DXJOS_BUSYBOX_APPLET
$(BUILD_DIR)/user/busybox/applets/%.o: $(SRC_DIR)/user/builtin/%.c
	@mkdir -p $(dir $@)
	@echo "CC		$<"
	@$(CC) $(CFLAGS) -c $< -o $@

BUILTIN_APPS := \
	$(BUILD_DIR)/user/busybox.out \
	$(BUILD_DIR)/user/init.out \
	$(BUILD_DIR)/user/regtest.out \

# 5. 链接内核 (kernel.bin)
# Section placement is pinned by src/kernel/kernel.ld (see the comment there for the
# 134 MB system.bin story); -Ttext is gone on purpose.
$(BUILD_DIR)/kernel.bin: $(KERNEL_OBJS) $(SRC_DIR)/kernel/kernel.ld
	@mkdir -p $(dir $@)
	@echo "LD		$<"
	@$(LD) $(LDFLAGS) -T $(SRC_DIR)/kernel/kernel.ld $(KERNEL_OBJS) $(LIBGCC) -o $@

# 6. 生成最终镜像
$(BUILD_DIR)/system.bin: $(BUILD_DIR)/kernel.bin
	@echo "OBJCOPY		$<"
	@objcopy -O binary $< $@

$(BUILD_DIR)/system.map: $(BUILD_DIR)/kernel.bin
	@echo "NM		$<"
	@nm $< | sort > $@


# Header dependency tracking: CFLAGS carries -MMD -MP, so every object drops a .d file
# next to it.  The shell scan runs before the build; on a pristine tree the list is empty.
DEPS := $(shell find $(BUILD_DIR) -name '*.d' 2>/dev/null)
-include $(DEPS)

include $(SRC_DIR)/utils/image.mk
include $(SRC_DIR)/utils/net.mk
include $(SRC_DIR)/utils/cmd.mk

clean:
	@echo "CLEAN		$(BUILD_DIR) build-irqtest"
	@rm -rf $(BUILD_DIR) build-irqtest