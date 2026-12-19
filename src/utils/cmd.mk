.PHONY: bochs
bochs: $(IMAGES)
	bochs -q -f ../bochs/bochsrc -unlock

# AUDIO_OUT := $(BUILD_DIR)/sb16_capture.wav

QEMU:= qemu-system-i386
QEMU+= -m 32M
# QEMU+= -audiodev pa,id=hda	# audio dev				* temp ban audio
# QEMU+= -machine pcspk-audiodev=hda	# pc speaker dev
# QEMU += -audiodev wav,id=snd,path=$(AUDIO_OUT)
# QEMU += -machine pcspk-audiodev=snd
# QEMU += -device sb16,audiodev=snd

QEMU+= -rtc base=localtime	# set rtc to localtime
QEMU+= -drive file=$(BUILD_DIR)/master.img,if=ide,index=0,media=disk,format=raw # master hard disk
QEMU+= -drive file=$(BUILD_DIR)/slave.img,if=ide,index=1,media=disk,format=raw # slave hard disk
# QEMU+= -drive file=$(BUILD_DIR)/floppya.img,if=floppy,index=0,media=disk,format=raw # software floppy disk
QEMU+= -chardev stdio,mux=on,id=com1 # char dev 1
# QEMU+= -chardev vc,mux=on,id=com1 # char dev 1
# QEMU+= -chardev vc,mux=on,id=com2 # char dev 2
#QEMU+= -chardev udp,mux=on,id=com2,port=7777,ipv4=on # char dev 2
QEMU+= -serial chardev:com1 # COM 1
#QEMU+= -serial chardev:com2 # COM 2
QEMU+= -netdev tap,id=eth0,ifname=tap0,script=no,downscript=no # 网络设备
QEMU+= -device e1000,netdev=eth0,mac=5A:5A:5A:5A:5A:33 # 网卡 e1000

QEMU_DISK:=-boot c

QEMU_DEBUG:= -s -S

.PHONY: database
database:
	@echo "Updating compile_commands.json via compiledb..."
	@python3 -m compiledb -n $(MAKE) all || (echo "Error: compiledb not found. Try 'pip install compiledb'"; exit 1)
	@echo "Update complete."

.PHONY: qemu
qemu: $(IMAGES) netup
	$(QEMU) $(QEMU_DISK)

# Headless boot regression: builds the images, boots them under QEMU and asserts the
# kernel reached the shell.  See tools/smoke.py for what is actually checked.
.PHONY: check
check: $(IMAGES)
	@python3 tools/smoke.py --build $(BUILD_DIR)

.PHONY: fscheck
fscheck: $(IMAGES)
	@python3 tools/fscheck.py --build $(BUILD_DIR)

.PHONY: proccheck
proccheck: $(IMAGES)
	@python3 tools/proccheck.py --build $(BUILD_DIR)

IRQTEST_BUILD_DIR ?= build-irqtest

.PHONY: selftest-image
selftest-image:
	@$(MAKE) --no-print-directory BUILD_DIR=$(IRQTEST_BUILD_DIR) KERNEL_SELFTEST=1 image

.PHONY: waitcheck
waitcheck: selftest-image
	@python3 tools/waitcheck.py --build $(IRQTEST_BUILD_DIR)

.PHONY: irqcheck
irqcheck: selftest-image
	@python3 tools/irqcheck.py --build $(IRQTEST_BUILD_DIR)

.PHONY: iocheck
iocheck: selftest-image
	@python3 tools/iocheck.py --build $(IRQTEST_BUILD_DIR)

.PHONY: schedcheck
schedcheck: sched-host-test selftest-image
	@python3 tools/schedcheck.py --build $(IRQTEST_BUILD_DIR)

# Both image recipes use /dev/loop0 and /mnt.
.NOTPARALLEL: regression
.PHONY: regression
regression: $(IMAGES) selftest-image
	@python3 tools/regression.py --build $(BUILD_DIR) --irq-build $(IRQTEST_BUILD_DIR)

.PHONY: qemug
qemug: $(IMAGES) netup
	$(QEMU) $(QEMU_DISK) $(QEMU_DEBUG)

# vmware vmdk image
$(BUILD_DIR)/master.vmdk: $(BUILD_DIR)/master.img
	qemu-img convert -O vmdk $< $@

.PHONY: vmdk
vmdk: $(BUILD_DIR)/master.vmdk

# Optional Linux/i386 host test with deterministic UART timing.
.PHONY: serial-tx-test
serial-tx-test: tools/serial_tx_test.c $(BUILD_DIR)/kernel/driver/serial.o \
                $(BUILD_DIR)/kernel/sync/mutex.o $(BUILD_DIR)/kernel/sync/semaphore.o \
                $(BUILD_DIR)/kernel/sync/wait.o
	@$(CC) -m32 -ffreestanding -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
		-I$(SRC_DIR)/include -D__KERNEL__ $^ -o $(BUILD_DIR)/serial-tx-test
	@timeout 5 $(BUILD_DIR)/serial-tx-test
	@echo "PASS [serial-tx-test]: 6 simulated TX scenarios x 100, both IF states"

# Optional Linux/i386 host tests with deterministic hardware fault injection.
.PHONY: device-io-test
device-io-test: tools/device_io_test.c \
                $(BUILD_DIR)/kernel/sync/completion.o \
                $(BUILD_DIR)/kernel/sync/wait.o \
                $(BUILD_DIR)/kernel/sync/mutex.o \
                $(BUILD_DIR)/kernel/sync/semaphore.o \
                $(BUILD_DIR)/kernel/driver/ide_core.o \
                $(BUILD_DIR)/kernel/driver/ide_pio.o \
                $(BUILD_DIR)/kernel/driver/ide_dma.o \
                $(BUILD_DIR)/kernel/driver/floppy.o \
                $(BUILD_DIR)/kernel/driver/sb16.o \
                $(BUILD_DIR)/kernel/driver/device.o \
                $(BUILD_DIR)/kernel/common/string.o
	@$(CC) -m32 -ffreestanding -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
		-I$(SRC_DIR)/include -D__KERNEL__ $^ -o $(BUILD_DIR)/device-io-test
	@timeout 5 $(BUILD_DIR)/device-io-test
	@echo "PASS [device-io-test]: completion, IDE PIO/DMA, floppy, SB16 and request queue fault injection"

.PHONY: buffer-cache-test
buffer-cache-test: tools/buffer_cache_test.c \
                   $(BUILD_DIR)/kernel/fs/buffer.o \
                   $(BUILD_DIR)/kernel/sync/mutex.o \
                   $(BUILD_DIR)/kernel/sync/semaphore.o \
                   $(BUILD_DIR)/kernel/sync/wait.o \
                   $(BUILD_DIR)/kernel/common/string.o
	@$(CC) -m32 -ffreestanding -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
		-I$(SRC_DIR)/include -D__KERNEL__ $^ -o $(BUILD_DIR)/buffer-cache-test
	@timeout 10 $(BUILD_DIR)/buffer-cache-test
	@echo "PASS [buffer-cache-test]: concurrent cache miss, exhaustion, relay, dirty eviction and bsync"

.PHONY: minix-bmap-test
minix-bmap-test: tools/minix_bmap_test.c src/kernel/fs/minix/minix.c \
                 $(BUILD_DIR)/kernel/lib/bitmap.o \
                 $(BUILD_DIR)/kernel/sync/mutex.o \
                 $(BUILD_DIR)/kernel/sync/semaphore.o \
                 $(BUILD_DIR)/kernel/sync/wait.o \
                 $(BUILD_DIR)/kernel/common/string.o
	@$(CC) -m32 -ffreestanding -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
		-ffunction-sections -fdata-sections -Wl,--gc-sections \
		-I$(SRC_DIR)/include -I$(SRC_DIR)/kernel/fs/minix -DXJOS -D__KERNEL__ $^ -o $(BUILD_DIR)/minix-bmap-test
	@timeout 5 $(BUILD_DIR)/minix-bmap-test
	@echo "PASS [minix-bmap-test]: L1/L2 indirect init, bread rollback, re-entry, 2-task concurrent extend and ENOSPC"

.PHONY: sched-host-test
sched-host-test: tools/sched_host_test.c \
                 $(BUILD_DIR)/kernel/task/sched.o \
                 $(BUILD_DIR)/kernel/lib/rbtree.o \
                 $(BUILD_DIR)/kernel/time/timer.o \
                 $(BUILD_DIR)/kernel/common/string.o
	@$(CC) -m32 -ffreestanding -nostdlib -static -fno-pie -no-pie -fno-stack-protector \
		-I$(SRC_DIR)/include -D__KERNEL__ $^ $(LIBGCC) -o $(BUILD_DIR)/sched-host-test
	@timeout 5 $(BUILD_DIR)/sched-host-test
	@echo "PASS [sched-host-test]: rbtree invariants, timer wrap-around/rounding, CFS precision and accounting"
