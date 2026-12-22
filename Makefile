# SPDX-License-Identifier: Unlicense
CC = gcc
LD = ld
READELF = readelf
QEMU = qemu-system-x86_64
XORRISO = xorriso
LIMINE_DIR ?= limine-binary
LIMINE ?= $(LIMINE_DIR)/limine
LIMINE_BIOS_SYS ?= $(LIMINE_DIR)/limine-bios.sys
LIMINE_BIOS_CD ?= $(LIMINE_DIR)/limine-bios-cd.bin
LIMINE_UEFI_CD ?= $(LIMINE_DIR)/limine-uefi-cd.bin
LIMINE_EFI ?= $(LIMINE_DIR)/BOOTX64.EFI
OVMF_CODE ?= $(shell if [ -f /usr/share/OVMF/OVMF_CODE.fd ]; then echo /usr/share/OVMF/OVMF_CODE.fd; elif [ -f /usr/share/OVMF/OVMF_CODE_4M.fd ]; then echo /usr/share/OVMF/OVMF_CODE_4M.fd; elif [ -f /usr/share/qemu/OVMF_CODE.fd ]; then echo /usr/share/qemu/OVMF_CODE.fd; elif [ -f /usr/share/ovmf/OVMF.fd ]; then echo /usr/share/ovmf/OVMF.fd; else echo /usr/share/OVMF/OVMF_CODE.fd; fi)
OVMF_VARS ?= $(shell if [ -f /usr/share/OVMF/OVMF_VARS.fd ]; then echo /usr/share/OVMF/OVMF_VARS.fd; elif [ -f /usr/share/OVMF/OVMF_VARS_4M.fd ]; then echo /usr/share/OVMF/OVMF_VARS_4M.fd; elif [ -f /usr/share/qemu/OVMF_VARS.fd ]; then echo /usr/share/qemu/OVMF_VARS.fd; elif [ -f /usr/share/ovmf/OVMF.fd ]; then echo /usr/share/ovmf/OVMF.fd; else echo /usr/share/OVMF/OVMF_VARS.fd; fi)
ISO ?= build/dawn-os.iso
KERNEL_ELF ?= build/dawn-kernel.elf

CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
         -Wundef -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
         -fno-asynchronous-unwind-tables -fno-unwind-tables \
         -m64 -mcmodel=kernel -mno-red-zone -mno-mmx -mno-sse -mno-sse2 \
         -msoft-float -Iinclude
ASFLAGS = -m64 -ffreestanding -fno-pic -fno-pie -mno-red-zone
LDFLAGS = -nostdlib -static -no-pie -z max-page-size=0x1000 --build-id=none

USER_CFLAGS = -std=gnu11 -O2 -Wall -Wextra -Werror -Wconversion -Wshadow \
              -Wundef -ffreestanding -fno-stack-protector -fno-pic -fno-pie \
              -m64 -Iuser/include
USER_LDFLAGS = -nostdlib -static -no-pie -T user/linker.ld -z max-page-size=0x1000

KERNEL_OBJECTS = build/boot.o build/gdt.o build/main.o build/physical_memory.o build/page_table.o build/interrupts.o build/interrupt-stubs.o build/acpi.o build/apic.o build/smp.o build/scheduler.o build/syscall.o build/user-mode.o build/process.o build/elf-loader.o build/vfs.o build/fat32.o build/iso9660.o build/vfs-cache.o build/file-explorer.o build/block_dev.o build/pci.o build/ahci.o build/nvme.o build/partition.o build/storage_manager.o build/device.o build/ps2.o build/xhci.o build/usb_hid.o build/input.o build/rtc.o build/gfx.o build/window_manager.o build/desktop.o build/calculator.o build/calendar.o build/shell.o build/terminal.o build/task_manager.o build/net.o build/virtio_net.o build/virtio_blk.o build/userspace_test.o build/audio.o build/settings.o build/installer.o build/security.o build/app_runtime.o build/service_manager.o build/power.o build/localization.o build/advanced.o build/os_metadata.o build/system_info.o

USER_BINARIES = build/user/init.elf build/user/sh.elf build/user/echo.elf \
                build/user/cat.elf build/user/ls.elf build/user/ld_dawn.elf \
                build/user/gui_demo.elf build/user/pwd.elf build/user/mkdir.elf \
                build/user/rm.elf build/user/date.elf build/user/kill.elf \
                build/user/uptime.elf build/user/uname.elf build/user/touch.elf \
                build/user/cp.elf build/user/head.elf build/user/tail.elf \
                build/user/wc.elf build/user/clear.elf build/user/fetch.elf \
                build/user/ifconfig.elf build/user/ping.elf build/user/nproc.elf \
                build/user/free.elf build/user/whoami.elf build/user/sleep.elf \
                build/user/grep.elf

.PHONY: all kernel clean check kernel-test iso iso-test run qemu-test qemu-uefi-test qemu-test-all qemu-smoke-bios qemu-smoke-uefi qemu-smoke-all metadata user-bins

metadata: include/dawn_metadata_generated.h

include/dawn_metadata_generated.h: config/os_metadata.json tools/generate_metadata.py $(wildcard .git/HEAD .git/index)
	python3 tools/generate_metadata.py --input config/os_metadata.json --output include/dawn_metadata_generated.h

all: kernel

kernel: build/dawn-kernel.elf

build:
	mkdir -p build

build/boot.o: arch/x86_64/boot.S | build
	$(CC) $(ASFLAGS) -c $< -o $@

build/gdt.o: kernel/gdt.c include/gdt.h arch/x86_64/gdt.S | build
	$(CC) $(CFLAGS) -c kernel/gdt.c -o build/gdt-c.o
	$(CC) $(ASFLAGS) -c arch/x86_64/gdt.S -o build/gdt-asm.o
	$(LD) -r -o $@ build/gdt-c.o build/gdt-asm.o

build/main.o: kernel/main.c include/gdt.h include/process.h include/limine_requests.h include/physical_memory.h include/page_table.h include/interrupts.h include/acpi.h include/apic.h include/smp.h include/scheduler.h include/syscall.h include/elf_loader.h include/vfs.h include/fat32.h include/iso9660.h include/vfs_cache.h include/file_explorer.h include/block_dev.h include/pci.h include/ahci.h include/nvme.h include/partition.h include/storage_manager.h include/device.h include/ps2.h include/xhci.h include/usb_hid.h include/input.h include/rtc.h include/gfx.h include/window_manager.h include/desktop.h include/calculator.h include/calendar.h include/shell.h include/terminal.h include/task_manager.h include/net.h include/virtio_net.h include/virtio_blk.h include/userspace_test.h include/audio.h include/settings.h include/installer.h include/security.h include/app_runtime.h include/service_manager.h include/power.h include/localization.h include/advanced.h include/os_metadata.h include/system_info.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/physical_memory.o: kernel/physical_memory.c include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/acpi.o: kernel/acpi.c include/acpi.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/apic.o: kernel/apic.c include/apic.h include/acpi.h include/page_table.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/smp.o: kernel/smp.c include/smp.h include/apic.h include/gdt.h include/interrupts.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/scheduler.o: kernel/scheduler.c include/scheduler.h include/interrupts.h include/process.h include/gdt.h include/page_table.h include/physical_memory.h include/elf_loader.h include/syscall.h include/apic.h include/app_runtime.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/syscall.o: kernel/syscall.c include/syscall.h include/page_table.h include/process.h include/vfs.h include/rtc.h arch/x86_64/syscall.S | build
	$(CC) $(CFLAGS) -c kernel/syscall.c -o build/syscall-c.o
	$(CC) $(ASFLAGS) -c arch/x86_64/syscall.S -o build/syscall-asm.o
	$(LD) -r -o $@ build/syscall-c.o build/syscall-asm.o

build/process.o: kernel/process.c include/process.h include/page_table.h include/gdt.h include/physical_memory.h include/elf_loader.h include/scheduler.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@
build/user-mode.o: kernel/user_mode.c include/user_mode.h include/gdt.h include/page_table.h include/process.h include/physical_memory.h arch/x86_64/user_mode.S | build
	$(CC) $(CFLAGS) -c kernel/user_mode.c -o build/user-mode-c.o
	$(CC) $(ASFLAGS) -c arch/x86_64/user_mode.S -o build/user-mode-asm.o
	$(LD) -r -o $@ build/user-mode-c.o build/user-mode-asm.o

build/elf-loader.o: kernel/elf_loader.c include/elf_loader.h include/page_table.h include/physical_memory.h include/process.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/vfs.o: kernel/vfs.c include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/fat32.o: kernel/fat32.c include/fat32.h include/vfs.h include/block_dev.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/iso9660.o: kernel/iso9660.c include/iso9660.h include/vfs.h include/block_dev.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/vfs-cache.o: kernel/vfs_cache.c include/vfs_cache.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/file-explorer.o: kernel/file_explorer.c include/file_explorer.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/block_dev.o: kernel/block_dev.c include/block_dev.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/pci.o: kernel/pci.c include/pci.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/ahci.o: kernel/ahci.c include/ahci.h include/block_dev.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/nvme.o: kernel/nvme.c include/nvme.h include/block_dev.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/partition.o: kernel/partition.c include/partition.h include/block_dev.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/storage_manager.o: kernel/storage_manager.c include/storage_manager.h include/block_dev.h include/pci.h include/ahci.h include/nvme.h include/partition.h include/vfs.h include/fat32.h include/iso9660.h include/virtio_blk.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/device.o: kernel/device.c include/device.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/ps2.o: kernel/ps2.c include/ps2.h include/device.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/xhci.o: kernel/xhci.c include/xhci.h include/device.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/usb_hid.o: kernel/usb_hid.c include/usb_hid.h include/ps2.h include/device.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/input.o: kernel/input.c include/input.h include/ps2.h include/usb_hid.h include/xhci.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/rtc.o: kernel/rtc.c include/rtc.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/gfx.o: kernel/gfx.c include/gfx.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/window_manager.o: kernel/window_manager.c include/window_manager.h include/gfx.h include/input.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/desktop.o: kernel/desktop.c include/desktop.h include/window_manager.h include/gfx.h include/input.h include/os_metadata.h include/settings.h include/power.h include/rtc.h include/calculator.h include/calendar.h include/terminal.h include/file_explorer.h include/storage_manager.h include/task_manager.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/calculator.o: kernel/calculator.c include/calculator.h include/gfx.h include/window_manager.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/calendar.o: kernel/calendar.c include/calendar.h include/rtc.h include/gfx.h include/window_manager.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/shell.o: kernel/shell.c include/shell.h include/vfs.h include/process.h include/storage_manager.h include/physical_memory.h include/file_explorer.h include/os_metadata.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/terminal.o: kernel/terminal.c include/terminal.h include/shell.h include/gfx.h include/window_manager.h include/input.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/task_manager.o: kernel/task_manager.c include/task_manager.h include/gfx.h include/window_manager.h include/process.h include/physical_memory.h include/scheduler.h include/apic.h include/smp.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/net.o: kernel/net.c include/net.h include/device.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/virtio_net.o: kernel/virtio_net.c include/virtio_net.h include/net.h include/pci.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/virtio_blk.o: kernel/virtio_blk.c include/virtio_blk.h include/block_dev.h include/pci.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/userspace_test.o: kernel/userspace_test.c include/userspace_test.h include/elf_loader.h include/process.h include/scheduler.h include/syscall.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/audio.o: kernel/audio.c include/audio.h include/device.h include/pci.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/settings.o: kernel/settings.c include/settings.h include/vfs.h include/audio.h include/net.h include/window_manager.h include/gfx.h include/desktop.h include/os_metadata.h include/system_info.h include/rtc.h include/pci.h include/device.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/installer.o: kernel/installer.c include/installer.h include/storage_manager.h include/partition.h include/fat32.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/security.o: kernel/security.c include/security.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/app_runtime.o: kernel/app_runtime.c include/app_runtime.h include/process.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/service_manager.o: kernel/service_manager.c include/service_manager.h include/vfs.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/power.o: kernel/power.c include/power.h include/gfx.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/localization.o: kernel/localization.c include/localization.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/advanced.o: kernel/advanced.c include/advanced.h include/vfs.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/os_metadata.o: kernel/os_metadata.c include/os_metadata.h include/dawn_metadata_generated.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/system_info.o: kernel/system_info.c include/system_info.h include/os_metadata.h include/apic.h include/block_dev.h include/physical_memory.h include/storage_manager.h include/limine_requests.h include/smp.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/page_table.o: kernel/page_table.c include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/interrupts.o: kernel/interrupts.c include/interrupts.h include/gdt.h include/apic.h include/scheduler.h include/smp.h include/process.h include/page_table.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -c $< -o $@

build/interrupt-stubs.o: arch/x86_64/interrupts.S | build
	$(CC) $(ASFLAGS) -c $< -o $@

build/dawn-kernel.elf: $(KERNEL_OBJECTS) linker.ld
	$(LD) $(LDFLAGS) -T linker.ld -o $@ $(KERNEL_OBJECTS)

kernel-test: build/dawn-kernel-test.elf

build/main-test.o: kernel/main.c include/gdt.h include/process.h include/limine_requests.h include/physical_memory.h include/page_table.h include/interrupts.h include/acpi.h include/apic.h include/smp.h include/scheduler.h include/syscall.h include/user_mode.h include/elf_loader.h include/vfs.h include/fat32.h include/iso9660.h include/vfs_cache.h include/file_explorer.h include/block_dev.h include/pci.h include/ahci.h include/nvme.h include/partition.h include/storage_manager.h include/device.h include/ps2.h include/xhci.h include/usb_hid.h include/input.h include/rtc.h include/gfx.h include/window_manager.h include/desktop.h include/calculator.h include/calendar.h include/shell.h include/terminal.h include/task_manager.h include/net.h include/virtio_net.h include/virtio_blk.h include/userspace_test.h include/audio.h include/settings.h include/installer.h include/security.h include/app_runtime.h include/service_manager.h include/power.h include/localization.h include/advanced.h include/os_metadata.h include/system_info.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/physical-memory-test.o: kernel/physical_memory.c include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/page-table-test.o: kernel/page_table.c include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/interrupts-test.o: kernel/interrupts.c include/interrupts.h include/gdt.h include/apic.h include/scheduler.h include/smp.h include/process.h include/page_table.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/acpi-test.o: kernel/acpi.c include/acpi.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/apic-test.o: kernel/apic.c include/apic.h include/acpi.h include/page_table.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/smp-test.o: kernel/smp.c include/smp.h include/apic.h include/gdt.h include/interrupts.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/scheduler-test.o: kernel/scheduler.c include/scheduler.h include/interrupts.h include/process.h include/gdt.h include/page_table.h include/physical_memory.h include/elf_loader.h include/syscall.h include/apic.h include/app_runtime.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/syscall-test.o: kernel/syscall.c include/syscall.h include/page_table.h include/process.h include/vfs.h include/rtc.h arch/x86_64/syscall.S | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c kernel/syscall.c -o build/syscall-test-c.o
	$(CC) $(ASFLAGS) -c arch/x86_64/syscall.S -o build/syscall-test-asm.o
	$(LD) -r -o $@ build/syscall-test-c.o build/syscall-test-asm.o

build/process-test.o: kernel/process.c include/process.h include/page_table.h include/gdt.h include/physical_memory.h include/elf_loader.h include/scheduler.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@
build/user-mode-test.o: kernel/user_mode.c include/user_mode.h include/gdt.h include/page_table.h include/process.h include/physical_memory.h arch/x86_64/user_mode.S | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c kernel/user_mode.c -o build/user-mode-test-c.o
	$(CC) $(ASFLAGS) -c arch/x86_64/user_mode.S -o build/user-mode-test-asm.o
	$(LD) -r -o $@ build/user-mode-test-c.o build/user-mode-test-asm.o

build/elf-loader-test.o: kernel/elf_loader.c include/elf_loader.h include/page_table.h include/physical_memory.h include/process.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/vfs-test.o: kernel/vfs.c include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/fat32-test.o: kernel/fat32.c include/fat32.h include/vfs.h include/block_dev.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/iso9660-test.o: kernel/iso9660.c include/iso9660.h include/vfs.h include/block_dev.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/vfs-cache-test.o: kernel/vfs_cache.c include/vfs_cache.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/file-explorer-test.o: kernel/file_explorer.c include/file_explorer.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/block-dev-test.o: kernel/block_dev.c include/block_dev.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/pci-test.o: kernel/pci.c include/pci.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/ahci-test.o: kernel/ahci.c include/ahci.h include/block_dev.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/nvme-test.o: kernel/nvme.c include/nvme.h include/block_dev.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/partition-test.o: kernel/partition.c include/partition.h include/block_dev.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/storage-manager-test.o: kernel/storage_manager.c include/storage_manager.h include/block_dev.h include/pci.h include/ahci.h include/nvme.h include/partition.h include/vfs.h include/fat32.h include/iso9660.h include/virtio_blk.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/device-test.o: kernel/device.c include/device.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/ps2-test.o: kernel/ps2.c include/ps2.h include/device.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/xhci-test.o: kernel/xhci.c include/xhci.h include/device.h include/pci.h include/page_table.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/usb-hid-test.o: kernel/usb_hid.c include/usb_hid.h include/ps2.h include/device.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/input-test.o: kernel/input.c include/input.h include/ps2.h include/usb_hid.h include/xhci.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/rtc-test.o: kernel/rtc.c include/rtc.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/gfx-test.o: kernel/gfx.c include/gfx.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/window-manager-test.o: kernel/window_manager.c include/window_manager.h include/gfx.h include/input.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/desktop-test.o: kernel/desktop.c include/desktop.h include/window_manager.h include/gfx.h include/input.h include/os_metadata.h include/settings.h include/power.h include/rtc.h include/calculator.h include/calendar.h include/terminal.h include/file_explorer.h include/storage_manager.h include/task_manager.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/calculator-test.o: kernel/calculator.c include/calculator.h include/gfx.h include/window_manager.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/calendar-test.o: kernel/calendar.c include/calendar.h include/rtc.h include/gfx.h include/window_manager.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/shell-test.o: kernel/shell.c include/shell.h include/vfs.h include/process.h include/storage_manager.h include/physical_memory.h include/file_explorer.h include/os_metadata.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/terminal-test.o: kernel/terminal.c include/terminal.h include/shell.h include/gfx.h include/window_manager.h include/input.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/task-manager-test.o: kernel/task_manager.c include/task_manager.h include/gfx.h include/window_manager.h include/process.h include/physical_memory.h include/scheduler.h include/apic.h include/smp.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/net-test.o: kernel/net.c include/net.h include/device.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/virtio_net-test.o: kernel/virtio_net.c include/virtio_net.h include/net.h include/pci.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/virtio_blk-test.o: kernel/virtio_blk.c include/virtio_blk.h include/block_dev.h include/pci.h include/physical_memory.h include/limine_requests.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/userspace_test-test.o: kernel/userspace_test.c include/userspace_test.h include/elf_loader.h include/process.h include/scheduler.h include/syscall.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/audio-test.o: kernel/audio.c include/audio.h include/device.h include/pci.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/settings-test.o: kernel/settings.c include/settings.h include/vfs.h include/audio.h include/net.h include/window_manager.h include/gfx.h include/desktop.h include/os_metadata.h include/system_info.h include/rtc.h include/pci.h include/device.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/installer-test.o: kernel/installer.c include/installer.h include/storage_manager.h include/partition.h include/fat32.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/security-test.o: kernel/security.c include/security.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/app_runtime-test.o: kernel/app_runtime.c include/app_runtime.h include/process.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/service_manager-test.o: kernel/service_manager.c include/service_manager.h include/vfs.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/power-test.o: kernel/power.c include/power.h include/gfx.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/localization-test.o: kernel/localization.c include/localization.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/advanced-test.o: kernel/advanced.c include/advanced.h include/vfs.h include/physical_memory.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/os-metadata-test.o: kernel/os_metadata.c include/os_metadata.h include/dawn_metadata_generated.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/system-info-test.o: kernel/system_info.c include/system_info.h include/os_metadata.h include/apic.h include/block_dev.h include/physical_memory.h include/storage_manager.h include/limine_requests.h include/smp.h | build
	$(CC) $(CFLAGS) -DDAWN_KERNEL_TEST=1 -c $< -o $@

build/dawn-kernel-test.elf: build/boot.o build/gdt.o build/main-test.o build/physical-memory-test.o build/page-table-test.o build/interrupts-test.o build/interrupt-stubs.o build/acpi-test.o build/apic-test.o build/smp-test.o build/scheduler-test.o build/syscall-test.o build/user-mode-test.o build/process-test.o build/elf-loader-test.o build/vfs-test.o build/fat32-test.o build/iso9660-test.o build/vfs-cache-test.o build/file-explorer-test.o build/block-dev-test.o build/pci-test.o build/ahci-test.o build/nvme-test.o build/partition-test.o build/storage-manager-test.o build/device-test.o build/ps2-test.o build/xhci-test.o build/usb-hid-test.o build/input-test.o build/rtc-test.o build/gfx-test.o build/window-manager-test.o build/desktop-test.o build/calculator-test.o build/calendar-test.o build/shell-test.o build/terminal-test.o build/task-manager-test.o build/net-test.o build/virtio_net-test.o build/virtio_blk-test.o build/userspace_test-test.o build/audio-test.o build/settings-test.o build/installer-test.o build/security-test.o build/app_runtime-test.o build/service_manager-test.o build/power-test.o build/localization-test.o build/advanced-test.o build/os-metadata-test.o build/system-info-test.o linker.ld
	$(LD) $(LDFLAGS) -T linker.ld -o $@ build/boot.o build/gdt.o build/main-test.o build/physical-memory-test.o build/page-table-test.o build/interrupts-test.o build/interrupt-stubs.o build/acpi-test.o build/apic-test.o build/smp-test.o build/scheduler-test.o build/syscall-test.o build/user-mode-test.o build/process-test.o build/elf-loader-test.o build/vfs-test.o build/fat32-test.o build/iso9660-test.o build/vfs-cache-test.o build/file-explorer-test.o build/block-dev-test.o build/pci-test.o build/ahci-test.o build/nvme-test.o build/partition-test.o build/storage-manager-test.o build/device-test.o build/ps2-test.o build/xhci-test.o build/usb-hid-test.o build/input-test.o build/rtc-test.o build/gfx-test.o build/window-manager-test.o build/desktop-test.o build/calculator-test.o build/calendar-test.o build/shell-test.o build/terminal-test.o build/task-manager-test.o build/net-test.o build/virtio_net-test.o build/virtio_blk-test.o build/userspace_test-test.o build/audio-test.o build/settings-test.o build/installer-test.o build/security-test.o build/app_runtime-test.o build/service_manager-test.o build/power-test.o build/localization-test.o build/advanced-test.o build/os-metadata-test.o build/system-info-test.o

build/user:
	mkdir -p build/user

build/user/crt0.o: user/crt0.S | build/user
	$(CC) $(ASFLAGS) -c $< -o $@

build/user/libdawn.o: user/libdawn.c user/include/dawn.h | build/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

build/user/libdawn_gui.o: user/libdawn_gui.c user/include/dawn_gui.h user/include/dawn.h | build/user
	$(CC) $(USER_CFLAGS) -c $< -o $@

build/user/init.elf: build/user/crt0.o user/init.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/init.c -o build/user/init.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/init.o build/user/libdawn.o

build/user/sh.elf: build/user/crt0.o user/sh.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/sh.c -o build/user/sh.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/sh.o build/user/libdawn.o

build/user/echo.elf: build/user/crt0.o user/echo.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/echo.c -o build/user/echo.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/echo.o build/user/libdawn.o

build/user/cat.elf: build/user/crt0.o user/cat.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/cat.c -o build/user/cat.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/cat.o build/user/libdawn.o

build/user/ls.elf: build/user/crt0.o user/ls.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/ls.c -o build/user/ls.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/ls.o build/user/libdawn.o

build/user/ld_dawn.elf: build/user/crt0.o user/ld_dawn.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/ld_dawn.c -o build/user/ld_dawn.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/ld_dawn.o build/user/libdawn.o

build/user/gui_demo.elf: build/user/crt0.o user/gui_demo.c build/user/libdawn.o build/user/libdawn_gui.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/gui_demo.c -o build/user/gui_demo.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/gui_demo.o build/user/libdawn.o build/user/libdawn_gui.o

build/user/pwd.elf: build/user/crt0.o user/pwd.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/pwd.c -o build/user/pwd.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/pwd.o build/user/libdawn.o

build/user/mkdir.elf: build/user/crt0.o user/mkdir.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/mkdir.c -o build/user/mkdir.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/mkdir.o build/user/libdawn.o

build/user/rm.elf: build/user/crt0.o user/rm.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/rm.c -o build/user/rm.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/rm.o build/user/libdawn.o

build/user/date.elf: build/user/crt0.o user/date.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/date.c -o build/user/date.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/date.o build/user/libdawn.o

build/user/kill.elf: build/user/crt0.o user/kill.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/kill.c -o build/user/kill.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/kill.o build/user/libdawn.o

build/user/uptime.elf: build/user/crt0.o user/uptime.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/uptime.c -o build/user/uptime.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/uptime.o build/user/libdawn.o

build/user/uname.elf: build/user/crt0.o user/uname.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/uname.c -o build/user/uname.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/uname.o build/user/libdawn.o

build/user/touch.elf: build/user/crt0.o user/touch.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/touch.c -o build/user/touch.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/touch.o build/user/libdawn.o

build/user/cp.elf: build/user/crt0.o user/cp.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/cp.c -o build/user/cp.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/cp.o build/user/libdawn.o

build/user/head.elf: build/user/crt0.o user/head.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/head.c -o build/user/head.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/head.o build/user/libdawn.o

build/user/tail.elf: build/user/crt0.o user/tail.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/tail.c -o build/user/tail.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/tail.o build/user/libdawn.o

build/user/wc.elf: build/user/crt0.o user/wc.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/wc.c -o build/user/wc.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/wc.o build/user/libdawn.o

build/user/clear.elf: build/user/crt0.o user/clear.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/clear.c -o build/user/clear.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/clear.o build/user/libdawn.o

build/user/fetch.elf: build/user/crt0.o user/fetch.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/fetch.c -o build/user/fetch.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/fetch.o build/user/libdawn.o

build/user/ifconfig.elf: build/user/crt0.o user/ifconfig.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/ifconfig.c -o build/user/ifconfig.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/ifconfig.o build/user/libdawn.o

build/user/ping.elf: build/user/crt0.o user/ping.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/ping.c -o build/user/ping.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/ping.o build/user/libdawn.o

build/user/nproc.elf: build/user/crt0.o user/nproc.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/nproc.c -o build/user/nproc.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/nproc.o build/user/libdawn.o

build/user/free.elf: build/user/crt0.o user/free.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/free.c -o build/user/free.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/free.o build/user/libdawn.o

build/user/whoami.elf: build/user/crt0.o user/whoami.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/whoami.c -o build/user/whoami.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/whoami.o build/user/libdawn.o

build/user/sleep.elf: build/user/crt0.o user/sleep.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/sleep.c -o build/user/sleep.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/sleep.o build/user/libdawn.o

build/user/grep.elf: build/user/crt0.o user/grep.c build/user/libdawn.o user/linker.ld | build/user
	$(CC) $(USER_CFLAGS) -c user/grep.c -o build/user/grep.o
	$(LD) $(USER_LDFLAGS) -o $@ build/user/crt0.o build/user/grep.o build/user/libdawn.o

user-bins: $(USER_BINARIES)

check: kernel
	@set -eu; \
	$(READELF) -h build/dawn-kernel.elf | grep -q 'Class:.*ELF64'; \
	$(READELF) -h build/dawn-kernel.elf | grep -q 'Machine:.*Advanced Micro Devices X86-64'; \
	$(READELF) -h build/dawn-kernel.elf | grep -q 'Type:.*EXEC'; \
	$(READELF) -S build/dawn-kernel.elf | grep -q '\.limine_requests'; \
	$(READELF) -l build/dawn-kernel.elf | grep -q 'R E'; \
	$(READELF) -l build/dawn-kernel.elf | grep -q 'RW '; \
	echo 'ELF check: PASS (ELF64 x86-64 executable; Limine requests and load segments present)'

build/test-disk.iso: | build
	@command -v $(XORRISO) >/dev/null 2>&1 || { echo 'xorriso not found' >&2; exit 1; }
	rm -rf build/test_disk_root
	mkdir -p build/test_disk_root
	printf "DAWN-OS VIRTIO BLOCK DEVICE ROOT\n" > build/test_disk_root/test.txt
	$(XORRISO) -as mkisofs -R -r -J -o build/test-disk.iso build/test_disk_root

build/ahci-test.img: | build
	python3 -c 'data = bytearray(4096 * 512); s0 = b"DAWN-OS AHCI DMA VERIFIED\n"; s1 = b"SECTOR1-PATTERN-0123456789ABCDEF\n"; data[0:len(s0)] = s0; data[512:512+len(s1)] = s1; open("build/ahci-test.img", "wb").write(data)'

build/nvme-test.img: | build
	python3 -c 'data = bytearray(2048 * 512); s0 = b"DAWN-OS NVME DMA VERIFIED\n"; s1 = b"NVME-SECTOR1-FEDCBA9876543210\n"; data[0:len(s0)] = s0; data[512:512+len(s1)] = s1; open("build/nvme-test.img", "wb").write(data)'

iso: $(KERNEL_ELF) user-bins build/test-disk.iso
	@command -v $(XORRISO) >/dev/null 2>&1 || { echo 'xorriso not found' >&2; exit 1; }
	@test -x "$(LIMINE)" || { echo 'Limine installer not found/executable: $(LIMINE)' >&2; exit 1; }
	@test -f "$(LIMINE_BIOS_SYS)" || { echo 'Missing $(LIMINE_BIOS_SYS)' >&2; exit 1; }
	@test -f "$(LIMINE_BIOS_CD)" || { echo 'Missing $(LIMINE_BIOS_CD)' >&2; exit 1; }
	@test -f "$(LIMINE_UEFI_CD)" || { echo 'Missing $(LIMINE_UEFI_CD)' >&2; exit 1; }
	@test -f "$(LIMINE_EFI)" || { echo 'Missing $(LIMINE_EFI)' >&2; exit 1; }
	rm -rf build/iso_root
	mkdir -p build/iso_root/boot/limine build/iso_root/EFI/BOOT build/iso_root/bin
	cp "$(KERNEL_ELF)" build/iso_root/boot/dawnos.elf
	cp limine.conf build/iso_root/boot/limine/limine.conf
	cp "$(LIMINE_BIOS_SYS)" "$(LIMINE_BIOS_CD)" "$(LIMINE_UEFI_CD)" build/iso_root/boot/limine/
	cp "$(LIMINE_EFI)" build/iso_root/EFI/BOOT/BOOTX64.EFI
	cp build/user/*.elf build/iso_root/bin/ 2>/dev/null || true
	$(XORRISO) -as mkisofs -R -r -J -hfsplus -apm-block-size 2048 \
		-b boot/limine/limine-bios-cd.bin -no-emul-boot -boot-load-size 4 -boot-info-table \
		--efi-boot boot/limine/limine-uefi-cd.bin -efi-boot-part --efi-boot-image \
		--protective-msdos-label build/iso_root -o "$(ISO)"
	$(LIMINE) bios-install "$(ISO)"

iso-test: kernel-test build/test-disk.iso
	$(MAKE) iso KERNEL_ELF=build/dawn-kernel-test.elf ISO=build/dawn-os-test.iso

run: iso build/test-disk.iso build/ahci-test.img build/nvme-test.img
	$(QEMU) -M q35 -m 256M -smp 2 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
		-drive file=build/test-disk.iso,if=none,id=d0,format=raw,readonly=on -device virtio-blk-pci,drive=d0 \
		-drive file=build/ahci-test.img,if=none,id=ahci0,format=raw,snapshot=on -device ide-hd,drive=ahci0,bus=ide.1 \
		-drive file=build/nvme-test.img,if=none,id=nvme0,format=raw,snapshot=on -device nvme,drive=nvme0,serial=DAWNNVME1 \
		-device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 \
		-cdrom "$(ISO)" -serial stdio -no-reboot -no-shutdown

qemu-test: iso-test build/test-disk.iso build/ahci-test.img build/nvme-test.img
	@command -v $(QEMU) >/dev/null 2>&1 || { echo 'QEMU not found' >&2; exit 1; }
	@command -v timeout >/dev/null 2>&1 || { echo 'timeout command not found' >&2; exit 1; }
	@set +e; timeout 20s $(QEMU) -M q35 -m 256M -smp 2 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
		-drive file=build/test-disk.iso,if=none,id=d0,format=raw,readonly=on -device virtio-blk-pci,drive=d0 \
		-drive file=build/ahci-test.img,if=none,id=ahci0,format=raw,snapshot=on -device ide-hd,drive=ahci0,bus=ide.1 \
		-drive file=build/nvme-test.img,if=none,id=nvme0,format=raw,snapshot=on -device nvme,drive=nvme0,serial=DAWNNVME1 \
		-device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 \
		-cdrom build/dawn-os-test.iso -boot order=d,menu=off -vga std \
		-serial file:build/qemu-bios-serial.log -display none -no-reboot -no-shutdown \
		-d guest_errors,cpu_reset -D build/qemu-bios-debug.log \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04; status=$$?; \
	cat build/qemu-bios-serial.log; \
	if [ $$status -eq 33 ]; then echo 'QEMU BIOS boot test: PASS'; exit 0; \
	elif [ $$status -eq 35 ]; then echo 'QEMU BIOS boot test: FAIL (kernel self-test failed)'; exit 1; \
	else echo "QEMU BIOS boot test: FAIL (exit status $$status)"; exit 1; fi

qemu-uefi-test: iso-test build/test-disk.iso build/ahci-test.img build/nvme-test.img
	@command -v $(QEMU) >/dev/null 2>&1 || { echo 'QEMU not found' >&2; exit 1; }
	@test -f "$(OVMF_CODE)" || { echo 'OVMF UEFI code image not found: $(OVMF_CODE)' >&2; exit 1; }
	@test -f "$(OVMF_VARS)" || { echo 'OVMF UEFI variables image not found: $(OVMF_VARS)' >&2; exit 1; }
	@command -v timeout >/dev/null 2>&1 || { echo 'timeout command not found' >&2; exit 1; }
	cp "$(OVMF_VARS)" build/OVMF_VARS.fd
	@set +e; timeout 25s $(QEMU) -M q35 -m 256M -smp 2 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
		-drive file=build/test-disk.iso,if=none,id=d0,format=raw,readonly=on -device virtio-blk-pci,drive=d0 \
		-drive file=build/ahci-test.img,if=none,id=ahci0,format=raw,snapshot=on -device ide-hd,drive=ahci0,bus=ide.1 \
		-drive file=build/nvme-test.img,if=none,id=nvme0,format=raw,snapshot=on -device nvme,drive=nvme0,serial=DAWNNVME1 \
		-device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 \
		-drive if=pflash,format=raw,unit=0,file="$(OVMF_CODE)",readonly=on \
		-drive if=pflash,format=raw,unit=1,file=build/OVMF_VARS.fd \
		-cdrom build/dawn-os-test.iso -boot order=d,menu=off -vga std \
		-serial file:build/qemu-uefi-serial.log -display none -no-reboot -no-shutdown \
		-d guest_errors,cpu_reset -D build/qemu-uefi-debug.log \
		-device isa-debug-exit,iobase=0xf4,iosize=0x04; status=$$?; \
	cat build/qemu-uefi-serial.log; \
	if [ $$status -eq 33 ]; then echo 'QEMU UEFI boot test: PASS'; exit 0; \
	elif [ $$status -eq 35 ]; then echo 'QEMU UEFI boot test: FAIL (kernel self-test failed)'; exit 1; \
	else echo "QEMU UEFI boot test: FAIL (exit status $$status)"; exit 1; fi

qemu-test-all: qemu-test qemu-uefi-test

qemu-smoke-bios: iso build/test-disk.iso build/ahci-test.img build/nvme-test.img
	@command -v $(QEMU) >/dev/null 2>&1 || { echo 'QEMU not found' >&2; exit 1; }
	@command -v timeout >/dev/null 2>&1 || { echo 'timeout command not found' >&2; exit 1; }
	@set +e; timeout 8s $(QEMU) -M q35 -m 256M -smp 2 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
		-drive file=build/test-disk.iso,if=none,id=d0,format=raw,readonly=on -device virtio-blk-pci,drive=d0 \
		-drive file=build/ahci-test.img,if=none,id=ahci0,format=raw,snapshot=on -device ide-hd,drive=ahci0,bus=ide.1 \
		-drive file=build/nvme-test.img,if=none,id=nvme0,format=raw,snapshot=on -device nvme,drive=nvme0,serial=DAWNNVME1 \
		-device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 \
		-cdrom build/dawn-os.iso -boot order=d,menu=off -vga std \
		-serial file:build/qemu-bios-smoke.log -display none -no-reboot -no-shutdown \
		-d guest_errors,cpu_reset -D build/qemu-bios-smoke-debug.log; \
	cat build/qemu-bios-smoke.log; \
	if grep -q "DAWN-OS: Entering production desktop event and scheduler loop" build/qemu-bios-smoke.log; then \
		if grep -E -q "DAWN-OS: FAIL|DAWN-OS: FATAL|KERNEL PANIC|Triple fault" build/qemu-bios-smoke.log; then \
			echo 'QEMU BIOS production boot smoke test: FAIL (errors logged)' >&2; exit 1; \
		fi; \
		echo 'QEMU BIOS production boot smoke test: PASS'; exit 0; \
	else \
		echo 'QEMU BIOS production boot smoke test: FAIL (desktop loop not reached)' >&2; exit 1; \
	fi

qemu-smoke-uefi: iso build/test-disk.iso build/ahci-test.img build/nvme-test.img
	@command -v $(QEMU) >/dev/null 2>&1 || { echo 'QEMU not found' >&2; exit 1; }
	@test -f "$(OVMF_CODE)" || { echo 'OVMF UEFI code image not found: $(OVMF_CODE)' >&2; exit 1; }
	@test -f "$(OVMF_VARS)" || { echo 'OVMF UEFI variables image not found: $(OVMF_VARS)' >&2; exit 1; }
	@command -v timeout >/dev/null 2>&1 || { echo 'timeout command not found' >&2; exit 1; }
	cp "$(OVMF_VARS)" build/OVMF_VARS_SMOKE.fd
	@set +e; timeout 10s $(QEMU) -M q35 -m 256M -smp 2 -netdev user,id=n0 -device virtio-net-pci,netdev=n0 \
		-drive file=build/test-disk.iso,if=none,id=d0,format=raw,readonly=on -device virtio-blk-pci,drive=d0 \
		-drive file=build/ahci-test.img,if=none,id=ahci0,format=raw,snapshot=on -device ide-hd,drive=ahci0,bus=ide.1 \
		-drive file=build/nvme-test.img,if=none,id=nvme0,format=raw,snapshot=on -device nvme,drive=nvme0,serial=DAWNNVME1 \
		-device qemu-xhci,id=xhci0 -device usb-kbd,bus=xhci0.0 \
		-drive if=pflash,format=raw,unit=0,file="$(OVMF_CODE)",readonly=on \
		-drive if=pflash,format=raw,unit=1,file=build/OVMF_VARS_SMOKE.fd \
		-cdrom build/dawn-os.iso -boot order=d,menu=off -vga std \
		-serial file:build/qemu-uefi-smoke.log -display none -no-reboot -no-shutdown \
		-d guest_errors,cpu_reset -D build/qemu-uefi-smoke-debug.log; \
	cat build/qemu-uefi-smoke.log; \
	if grep -q "DAWN-OS: Entering production desktop event and scheduler loop" build/qemu-uefi-smoke.log; then \
		if grep -E -q "DAWN-OS: FAIL|DAWN-OS: FATAL|KERNEL PANIC|Triple fault" build/qemu-uefi-smoke.log; then \
			echo 'QEMU UEFI production boot smoke test: FAIL (errors logged)' >&2; exit 1; \
		fi; \
		echo 'QEMU UEFI production boot smoke test: PASS'; exit 0; \
	else \
		echo 'QEMU UEFI production boot smoke test: FAIL (desktop loop not reached)' >&2; exit 1; \
	fi

qemu-smoke-all: qemu-smoke-bios qemu-smoke-uefi

clean:
	rm -rf build
