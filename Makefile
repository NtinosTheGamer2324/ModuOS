# Makefile for ModuOS x86_64

# Target architecture
ARCH := AMD64

# ========================
# Source file definitions
# ========================

# Kernel C files
kernel_c_source_files := $(shell find src/kernel -name '*.c')
kernel_c_object_files := $(patsubst src/kernel/%.c, build/kernel/%.o, $(kernel_c_source_files))

# Kernel ASM files
kernel_asm_source_files := $(shell find src/kernel -name '*.asm')
kernel_asm_object_files := $(patsubst src/kernel/%.asm, build/kernel/%.o, $(kernel_asm_source_files))

# All kernel object files
kernel_object_files := $(kernel_c_object_files) $(kernel_asm_object_files)

# It is time to stop memorising build numbers.
BUILD_COUNT_FILE := build.txt

# Driver C files
# NOTE: USB stack is provided via SQRM modules; do not compile the in-kernel USB drivers.
drivers_c_source_files := $(shell find src/drivers -name '*.c' ! -path 'src/drivers/USB/*')
drivers_object_files := $(patsubst src/drivers/%.c, build/drivers/%.o, $(drivers_c_source_files))

# Filesystem C files
fs_c_source_files := $(shell find src/fs -name '*.c')
fs_object_files := $(patsubst src/fs/%.c, build/fs/%.o, $(fs_c_source_files))

# Architecture-specific C files
arch_c_source_files := $(shell find src/arch/$(ARCH) -name '*.c')
arch_c_object_files := $(patsubst src/arch/$(ARCH)/%.c, build/arch/$(ARCH)/%.o, $(arch_c_source_files))

# Architecture-specific ASM files
arch_asm_source_files := $(shell find src/arch/$(ARCH) -name '*.asm')
arch_asm_object_files := $(patsubst src/arch/$(ARCH)/%.asm, build/arch/$(ARCH)/%.o, $(arch_asm_source_files))

# All architecture object files
arch_object_files := $(arch_c_object_files) $(arch_asm_object_files)

# ========================
# Common kernel CFLAGS
# ========================

# -mgeneral-regs-only: kernel C code must never touch XMM/x87 state. FPU
# switching is lazy (fpu_lazy.c) and only tracks user processes and threads
# that opt in via process_t.fpu_user; any SSE the compiler emitted in a plain
# kernel thread, the idle task or an IRQ handler would silently overwrite the
# registers of whichever user process owns the FPU on that CPU.
KERNEL_CFLAGS := -I include -ffreestanding -mno-red-zone -mcmodel=kernel -fno-pic -fno-pie \
                 -fno-stack-protector -mgeneral-regs-only -DFBCON_DEBUG=1

# ========================
# Compilation rules
# ========================

# Kernel C files
$(kernel_c_object_files): build/kernel/%.o : src/kernel/%.c
	mkdir -p $(dir $@)
	x86_64-elf-gcc -c $(KERNEL_CFLAGS) $< -o $@

# Kernel ASM files
$(kernel_asm_object_files): build/kernel/%.o : src/kernel/%.asm
	mkdir -p $(dir $@)
	nasm -f elf64 $< -o $@

# Drivers C files
$(drivers_object_files): build/drivers/%.o : src/drivers/%.c
	mkdir -p $(dir $@)
	x86_64-elf-gcc -c $(KERNEL_CFLAGS) $< -o $@

# FS C files
$(fs_object_files): build/fs/%.o : src/fs/%.c
	mkdir -p $(dir $@)
	x86_64-elf-gcc -c $(KERNEL_CFLAGS) $< -o $@

# Arch C files
$(arch_c_object_files): build/arch/$(ARCH)/%.o : src/arch/$(ARCH)/%.c
	mkdir -p $(dir $@)
	x86_64-elf-gcc -c $(KERNEL_CFLAGS) $< -o $@

# Arch ASM files
$(arch_asm_object_files): build/arch/$(ARCH)/%.o : src/arch/$(ARCH)/%.asm
	mkdir -p $(dir $@)
	nasm -f elf64 $< -o $@

# ========================
# SQRM module static libraries
# ========================

SQRM_LIBC := dist/$(ARCH)/md/libsqrmlibc.a

$(SQRM_LIBC):
	$(MAKE) -C sdk/sqrmlibc ARCH=$(ARCH) OUT_DIR=../../dist/$(ARCH)/md

# ========================
# Kernel modules (.sqrm)
# ========================

# SQRM modules built by the generic rule (exclude modules with custom Makefiles)
sqrm_modules_src := $(shell find modules -name '*_sqrm.c' ! -path 'modules/QXL/*')
sqrm_modules_out_generic := $(patsubst modules/%_sqrm.c, dist/$(ARCH)/md/%.sqrm, $(sqrm_modules_src))

# Special SQRM modules with their own build systems
sqrm_modules_out_special := dist/$(ARCH)/md/qxl_gpu.sqrm $(shell [ -f modules/NET/Makefile ] && echo dist/$(ARCH)/md/e1000.sqrm)

dist/$(ARCH)/md/e1000.sqrm:
	$(MAKE) -C modules/NET ARCH=$(ARCH)

$(filter dist/$(ARCH)/md/qxl_gpu.sqrm,$(sqrm_modules_out_special)):
	$(MAKE) -C modules/QXL ARCH=$(ARCH)

$(sqrm_modules_out_generic): dist/$(ARCH)/md/%.sqrm : modules/%_sqrm.c
	mkdir -p $(dir $@)
	x86_64-elf-gcc -I include -ffreestanding -fPIC -mno-red-zone \
	  -nostdlib -fno-builtin -fno-stack-protector \
	  -Wl,-shared -Wl,-e,sqrm_module_init $< -o $@

sqrm_modules_out := $(sqrm_modules_out_generic) $(sqrm_modules_out_special)

# Rebuild the bootstrap archive from the module names in modules/initmod.txt.
# This runs after those modules are built and before the ISO recipe executes.
INITMOD_ARCHIVE := targets/$(ARCH)/iso/ModuOS/System64/initmod.tpk
.PHONY: initmod-tpk
initmod-tpk: $(sqrm_modules_out) modules/initmod.txt modules/tpkcli.sh
	@echo Repacking bootstrap modules into $(INITMOD_ARCHIVE)
	bash modules/tpkcli.sh pack-list modules/initmod.txt dist/$(ARCH)/md $(INITMOD_ARCHIVE)

# ========================
# Build target
# ========================
.PHONY: build-$(ARCH)
build-$(ARCH): $(kernel_object_files) $(drivers_object_files) $(fs_object_files) $(arch_object_files) $(SQRM_LIBC) $(sqrm_modules_out) initmod-tpk
	@echo Building kernel
	mkdir -p dist/$(ARCH)
	x86_64-elf-ld -n -o dist/$(ARCH)/mdsys.sqr -T targets/$(ARCH)/linker.ld -Map dist/$(ARCH)/mdsys.map \
		$(kernel_object_files) $(drivers_object_files) $(fs_object_files) $(arch_object_files)
	cp dist/$(ARCH)/mdsys.sqr targets/$(ARCH)/iso/ModuOS/System64/mdsys.sqr
	mkdir -p targets/$(ARCH)/iso/ModuOS/System64/md
	rm -f targets/$(ARCH)/iso/ModuOS/System64/md/*.sqrm 2>/dev/null || true
	find dist/$(ARCH)/md -name '*.sqrm' -exec cp -f {} targets/$(ARCH)/iso/ModuOS/System64/md/ \; 2>/dev/null || true
	@echo Building userland apps
	chmod +x userland/build.sh
	sed -i 's/\r$$//' userland/build.sh
	cd userland && sh ./build.sh -j 12
	cp -f userland/dist/*.sqr targets/$(ARCH)/iso/Apps/
	cp -f userland/dist/automan.sqr targets/$(ARCH)/iso/ModuOS/System64/automan.sqr 2>/dev/null || true
	mkdir -p targets/$(ARCH)/iso/ModuOS/shared/lib
	cp -f userland/dist/*.sqrl targets/$(ARCH)/iso/ModuOS/shared/lib/ 2>/dev/null || true
	cp -f userland/dist/ld-moduos.sqr targets/$(ARCH)/iso/ModuOS/shared/lib/ 2>/dev/null || true
	@echo Building BIOS ISO
	mkdir -p dist/$(ARCH)/iso_grub/boot/grub/i386-pc
	grub-mkimage \
		--format=i386-pc-eltorito \
		--output=dist/$(ARCH)/iso_grub/boot/grub/i386-pc/eltorito.img \
		--prefix=/ModuOS/System64/boot/grub \
		biosdisk iso9660 normal search search_fs_file configfile \
		part_msdos part_gpt ext2 fat multiboot2 gfxterm gfxmenu \
		all_video font png jpeg video_bochs video_cirrus
	cp /usr/lib/grub/i386-pc/boot.img   dist/$(ARCH)/iso_grub/boot/grub/i386-pc/
	cp -r /usr/lib/grub/i386-pc/*.mod   dist/$(ARCH)/iso_grub/boot/grub/i386-pc/ 2>/dev/null || true
	cp -r /usr/lib/grub/i386-pc/*.lst   dist/$(ARCH)/iso_grub/boot/grub/i386-pc/ 2>/dev/null || true
	xorriso -as mkisofs \
		-b boot/grub/i386-pc/eltorito.img \
		-no-emul-boot -boot-load-size 4 -boot-info-table \
		--grub2-boot-info \
		--grub2-mbr /usr/lib/grub/i386-pc/boot_hybrid.img \
		-r -J \
		-o dist/$(ARCH)/kernel.iso \
		-graft-points \
		dist/$(ARCH)/iso_grub \
		targets/$(ARCH)/iso

	@count=$$(cat $(BUILD_COUNT_FILE) 2>/dev/null || echo 0); \
	count=$$((count + 1)); \
	echo $$count > $(BUILD_COUNT_FILE); \
	echo "ModuOS successful build count: $$count"

.PHONY: iso-$(ARCH)-uefi
iso-$(ARCH)-uefi: build-$(ARCH)
	@echo Building UEFI ISO
	rm -rf dist/$(ARCH)/iso_grub_uefi
	mkdir -p dist/$(ARCH)/iso_grub_uefi/EFI/BOOT
	mkdir -p dist/$(ARCH)/iso_grub_uefi/boot/grub
	grub-mkimage \
		--format=x86_64-efi \
		--output=dist/$(ARCH)/iso_grub_uefi/EFI/BOOT/BOOTX64.EFI \
		--prefix=/ModuOS/System64/boot/grub \
		iso9660 normal search search_fs_file configfile \
		part_msdos part_gpt ext2 fat multiboot2 gfxterm gfxmenu \
		all_video font png jpeg efi_gop efi_uga
	dd if=/dev/zero of=dist/$(ARCH)/iso_grub_uefi/boot/grub/efi.img \
		bs=1M count=8 status=none
	mformat -i dist/$(ARCH)/iso_grub_uefi/boot/grub/efi.img -v MODUOS ::
	mmd -i dist/$(ARCH)/iso_grub_uefi/boot/grub/efi.img ::/EFI
	mmd -i dist/$(ARCH)/iso_grub_uefi/boot/grub/efi.img ::/EFI/BOOT
	mcopy -i dist/$(ARCH)/iso_grub_uefi/boot/grub/efi.img \
		dist/$(ARCH)/iso_grub_uefi/EFI/BOOT/BOOTX64.EFI \
		::/EFI/BOOT/BOOTX64.EFI
	xorriso -as mkisofs \
		-e boot/grub/efi.img \
		-no-emul-boot \
		-r -J \
		-o dist/$(ARCH)/kernel_uefi.iso \
		-graft-points \
		dist/$(ARCH)/iso_grub_uefi \
		targets/$(ARCH)/iso

.PHONY: build-$(ARCH)-uefi
build-$(ARCH)-uefi: iso-$(ARCH)-uefi

# ========================
# Clean build artifacts
# ========================
.PHONY: clean
clean:
	rm -rf build dist

.PHONY: check
check:
	@echo "Running Static Analysis for memory leaks on ModuOS..."
	@$(foreach file, $(kernel_c_source_files) $(drivers_c_source_files) $(fs_c_source_files) $(arch_c_source_files), \
		x86_64-elf-gcc $(file) -I include -ffreestanding -mcmodel=kernel $(ANALYZER_FLAGS) || true; \
	)
	@echo "Analysis complete."
