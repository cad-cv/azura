# What the Makefile needs to know about arm64.
MACHINE := aarch64
ARCH_FLAGS := -mgeneral-regs-only -mstrict-align
ARCH_SRC := $(addprefix arch/arm64/,boot.S psci.c vectors.S irq.c gic.c gicv3.c gic_its.c fdt.c platform.c \
            copy.c mmu.c page.S sigframe.c regset.c debug.c) drivers/serial/pl011.c
IMAGE := elf
OTHER_CASES := apic
QEMU := qemu-system-aarch64 -M virt,gic-version=2 -cpu cortex-a72 -nic none -smp $(CPUS) -m 8G -nographic -global virtio-mmio.force-legacy=false -device virtio-rng-device -kernel build/kernel.elf
# The virtio transport of the devices that the targets below add.
VIRTIO := device
