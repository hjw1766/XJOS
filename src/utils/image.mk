BUSYBOX_APPLETS ?= ls cat echo env sh

# Sectors reserved for system.bin, starting at LBA 10 (right after loader.bin).
# Kept below the first partition (LBA 2048) and below loader.asm's BLOCK_SIZE loop limits.
KERNEL_MAX_SECTORS ?= 1000

# Sectors the loader may occupy; boot.asm refuses a header claiming more.
LOADER_MAX_SECTORS ?= 12

.NOTPARALLEL: image $(BUILD_DIR)/master.img $(BUILD_DIR)/slave.img

# MUSIC:= $(SRC_DIR)/utils/KN.mp3

# $(BUILD_DIR)/mono.wav: $(MUSIC)
# 	ffmpeg -i $< -t 30 -ac 1 -ar 44100 -acodec pcm_u8 -y $@

# $(BUILD_DIR)/stereo.wav: $(MUSIC)
# 	ffmpeg -i $< -t 30 -ac 2 -ar 44100 -acodec pcm_s16le -y $@

$(BUILD_DIR)/master.img: $(BUILD_DIR)/boot/boot.bin \
	$(BUILD_DIR)/boot/loader.bin \
	$(BUILD_DIR)/system.bin \
	$(BUILD_DIR)/system.map \
	$(SRC_DIR)/utils/master.sfdisk \
	$(BUILTIN_APPS) \

# 	$(BUILD_DIR)/mono.wav \
# 	$(BUILD_DIR)/stereo.wav \
	
# create a blank 16M disk image; bximage is not packaged on every distro
	rm -f $@
	truncate -s 16M $@

# write boot.bin
	dd if=$(BUILD_DIR)/boot/boot.bin of=$@ bs=512 count=1 conv=notrunc

# write loader.bin: its size decides how many sectors boot.asm must read
	@size=$$(stat -c%s "$(BUILD_DIR)/boot/boot.bin"); \
	if [ "$$size" -gt 512 ]; then \
		echo "ERROR: boot.bin is $$size bytes, must stay within the 512-byte boot sector."; \
		exit 1; \
	fi; \
	lsize=$$(stat -c%s "$(BUILD_DIR)/boot/loader.bin"); \
	lsecs=$$(( (lsize + 511) / 512 )); \
	if [ "$$lsecs" -lt 1 ] || [ "$$lsecs" -gt $(LOADER_MAX_SECTORS) ]; then \
		echo "ERROR: loader.bin is $$lsize bytes ($$lsecs sectors), limit is $(LOADER_MAX_SECTORS) sectors."; \
		exit 1; \
	fi; \
	dd if=$(BUILD_DIR)/boot/loader.bin of=$@ bs=512 count=$$lsecs seek=2 conv=notrunc

# test system.bin fits in the sectors reserved for it (keep in sync with the dd below)
	@size=$$(stat -c%s "$(BUILD_DIR)/system.bin"); \
	limit=$$(( $(KERNEL_MAX_SECTORS) * 512 )); \
	if [ "$$size" -gt "$$limit" ]; then \
		echo "ERROR: $(BUILD_DIR)/system.bin is $$size bytes, limit is $$limit bytes ($(KERNEL_MAX_SECTORS) sectors)."; \
		echo "       A size near 134 MB means objcopy padded the 0x10000..0x08048000 hole:"; \
		echo "       make sure LDFLAGS contains '-z noseparate-code' (see makefile)."; \
		exit 1; \
	fi

# write system.bin
	dd if=$(BUILD_DIR)/system.bin of=$@ bs=512 count=$(KERNEL_MAX_SECTORS) seek=10 conv=notrunc

# part
	sfdisk $@ < $(SRC_DIR)/utils/master.sfdisk

# mount dev
	sudo losetup /dev/loop0 --partscan $@

# minix
	sudo mkfs.minix -1 -n 14 /dev/loop0p1

# mount
	sudo mount /dev/loop0p1 /mnt

# root
	sudo chown ${USER} /mnt

# mkdir
	mkdir -p /mnt/bin
	mkdir -p /mnt/dev
	mkdir -p /mnt/mnt

# copy music
# 	mkdir -p /mnt/data
# 	cp $(BUILD_DIR)/mono.wav /mnt/data
# 	cp $(BUILD_DIR)/stereo.wav /mnt/data

# copy builtin apps
	for app in $(BUILTIN_APPS); \
	do \
		cp $$app /mnt/bin; \
	done

	# init convenience name
	if [ -f /mnt/bin/init.out ]; then ln -f /mnt/bin/init.out /mnt/bin/init; fi
	if [ -f /mnt/bin/regtest.out ]; then ln -f /mnt/bin/regtest.out /mnt/bin/regtest; fi

# busybox-style applets (hardlinks)
	ln -f /mnt/bin/busybox.out /mnt/bin/busybox
	for app in $(BUSYBOX_APPLETS); \
	do \
		ln -f /mnt/bin/busybox.out /mnt/bin/$$app; \
	done

# file
	echo "hello xjos!!!" > /mnt/hello.txt
	chmod 666 /mnt/hello.txt

# Fix gip bug
	sudo chown -R 1000:0 /mnt
# un file sys
	sudo umount /mnt

# un dev
	sudo losetup -d /dev/loop0

$(BUILD_DIR)/slave.img: \
	$(SRC_DIR)/utils/slave.sfdisk

# create a blank 32M disk image
	rm -f $@
	truncate -s 32M $@

# part
	sfdisk $@ < $(SRC_DIR)/utils/slave.sfdisk

	sudo losetup /dev/loop0 --partscan $@

	sudo mkfs.minix -1 -n 14 /dev/loop0p1

	sudo mount /dev/loop0p1 /mnt

	sudo chown ${USER} /mnt 

	echo "slave root dir file..." > /mnt/hello.txt

	sudo chown -R 1000:0 /mnt

	sudo umount /mnt

	sudo losetup -d /dev/loop0


# $(BUILD_DIR)/floppya.img:

# # create 1.44M floppy image
# 	yes | bximage -q -fd=1.44M -func=create -sectsize=512 -imgmode=flat $@

.PHONY: mount0
mount0: $(BUILD_DIR)/master.img
	sudo losetup /dev/loop0 --partscan $<
	sudo mount /dev/loop0p1 /mnt
	sudo chown ${USER} /mnt

.PHONY: umount0
umount0: /dev/loop0
	-sudo umount /mnt
	-sudo losetup -d $<

.PHONY: mount1
mount1: $(BUILD_DIR)/slave.img
	sudo losetup /dev/loop1 --partscan $<
	sudo mount /dev/loop1p1 /mnt
	sudo chown ${USER} /mnt
	
.PHONY: umount1
umount1: /dev/loop1
	-sudo umount /mnt
	-sudo losetup -d $<

IMAGES:= $(BUILD_DIR)/master.img \
	$(BUILD_DIR)/slave.img \
# 	$(BUILD_DIR)/floppya.img

image: $(IMAGES)
