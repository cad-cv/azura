# What the Makefile needs to know about x86_64. The kernel is linked as ELF and
# started as a UEFI application that carries it.
MACHINE := x86_64
ARCH_FLAGS := -mno-red-zone -mgeneral-regs-only -fPIE -fvisibility=hidden -include arch/x86_64/include/arch/hidden.h -fcf-protection=none -fno-stack-protector \
              -fno-asynchronous-unwind-tables
ARCH_LDFLAGS := -static -Wl,-z,max-page-size=4096 -Wl,-z,norelro -Wl,--build-id=none
ARCH_SRC := $(addprefix arch/x86_64/,boot.S entry.S trampoline.S cpu.c trap.c mmu.c acpi.c apic.c irq.c clock.c \
            platform.c call.c copy.c sigframe.c regset.c debug.c) drivers/serial/uart16550.c
IMAGE := efi
# The tests rely on the unsigned char of arm64 and write out some of its numbers.
TEST_FLAGS := -funsigned-char -include tests/musl/native.h
OTHER_CASES := boot_el2 gicv3 gicv3_el2 # of the kernel suite, for arm64 only
OVMF ?= $(firstword $(wildcard /usr/share/OVMF/OVMF_CODE_4M.fd /usr/share/edk2/x64/OVMF_CODE.4m.fd /usr/share/OVMF/OVMF_CODE.fd))
OVMF_VARS ?= $(subst CODE,VARS,$(OVMF))
FIRMWARE := -drive if=pflash,format=raw,readonly=on,file=$(OVMF) -drive if=pflash,format=raw,snapshot=on,file=$(OVMF_VARS)
QEMU := qemu-system-x86_64 -machine q35,accel=kvm -cpu host -nic none -vga none -smp $(CPUS) -m 8G -nographic $(FIRMWARE) -device virtio-rng-pci -kernel build/kernel.efi
# The virtio transport of the devices that the targets below add.
VIRTIO := pci

EFICC := clang --target=x86_64-unknown-windows -ffreestanding -fshort-wchar -mno-red-zone -mgeneral-regs-only \
         -fno-stack-protector -O2 -Wall -Wextra -Werror
build/efi/loader.o: arch/x86_64/efi/loader.c arch/x86_64/boot.h arch/x86_64/include/arch/layout.h
	@mkdir -p $(@D)
	@$(EFICC) -Iarch/x86_64/include -c $< -o $@
build/efi/jump.o: arch/x86_64/efi/jump.S
	@mkdir -p $(@D)
	@clang --target=x86_64-unknown-windows -c $< -o $@
build/%.efi: build/%.elf build/efi/loader.o build/efi/jump.o arch/x86_64/efi/image.S
	@mkdir -p $(dir build/efi/$*)
	@llvm-objcopy --strip-all $< build/efi/$*.elf
	@clang --target=x86_64-unknown-windows -c arch/x86_64/efi/image.S -DKERNEL='"build/efi/$*.elf"' -o build/efi/$*.o
	@lld-link -subsystem:efi_application -entry:efi_main -nodefaultlib -out:$@ build/efi/loader.o build/efi/jump.o build/efi/$*.o
	@rm build/efi/$*.elf build/efi/$*.o
# SLIM=1 empties the files of the test kernels that no guest boots, 6 of 13 GB.
	$(if $(and $(SLIM),$(findstring ktest/,$@)),@touch -r $< $@.time && : > $< && touch -r $@.time $< && rm $@.time)

# For tests/aws: the card that enadev.c emulates, programs for the
# guest, and a kernel whose loader makes trouble for itself.
build/aws/enadev: $(addprefix tests/aws/,enadev.c ena_admin.c vfio.c enadev.h)
	@mkdir -p $(@D)
	@cc -std=gnu11 -O2 -Wall -Wextra -Werror $(filter %.c,$^) -o $@
build/aws/rawio build/aws/allcpus build/aws/huge: build/aws/%: tests/aws/%.c build/musl/.installed scripts/musl-cc.sh
	@mkdir -p $(@D)
	@$(MUSLCC) -Wall -Werror $< -o $@
build/aws/loader.o: arch/x86_64/efi/loader.c arch/x86_64/boot.h arch/x86_64/include/arch/layout.h
	@mkdir -p $(@D)
	@$(EFICC) -DLOADER_TEST -Iarch/x86_64/include -c $< -o $@
build/aws/jump.o: arch/x86_64/efi/jump.S
	@mkdir -p $(@D)
	@clang --target=x86_64-unknown-windows -DLOADER_TEST -c $< -o $@
build/aws/loader.efi: build/kernel.elf build/aws/loader.o build/aws/jump.o arch/x86_64/efi/image.S
	@llvm-objcopy --strip-all $< build/aws/kernel.elf
	@clang --target=x86_64-unknown-windows -c arch/x86_64/efi/image.S -DKERNEL='"build/aws/kernel.elf"' -o build/aws/image.o
	@lld-link -subsystem:efi_application -entry:efi_main -nodefaultlib -out:$@ build/aws/loader.o build/aws/jump.o build/aws/image.o
	@rm build/aws/kernel.elf build/aws/image.o
