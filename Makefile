# Build the kernel and isolated test images with Clang and LLD.
# tests/workflow.py selects cases and requests only their build targets.
# ARCH is x86_64 or arm64, by default that of the host. arch/$(ARCH)/arch.mk
# adds sources, flags and the QEMU command. See the target arm64 for both.
ARCH ?= $(subst aarch64,arm64,$(shell uname -m))
CPUS ?= 4
include arch/$(ARCH)/arch.mk
ifneq ($(ARCH),arm64)
$(if $(filter hot-order,$(MAKECMDGOALS)),$(error hot-order is for ARCH=arm64 only))
endif
export ARCH MACHINE
# LOCKSTAT=1 counts who holds the kernel lock. Build that in a worktree of its own.
CPPFLAGS += $(if $(filter 1,$(LOCKSTAT)),-DCONFIG_LOCKSTAT) $(if $(filter 1,$(LOCKCHECK)),-DCONFIG_LOCKCHECK)
CC := clang --target=$(MACHINE)-none-elf
CFLAGS := -ffreestanding $(ARCH_FLAGS) -fno-omit-frame-pointer \
         -fno-optimize-sibling-calls -ffunction-sections -g -O2 -Wall -Wextra -Werror -Iinclude -Iarch/$(ARCH)/include
LDFLAGS := -nostdlib -fuse-ld=lld -Wl,-T,arch/$(ARCH)/linker.ld $(ARCH_LDFLAGS)
BUILTINS := $(shell clang --target=$(MACHINE)-linux-musl --rtlib=compiler-rt -print-libgcc-file-name)
MUSLCC := MUSL=$(CURDIR)/build/musl/usr BUILTINS=$(BUILTINS) scripts/musl-cc.sh
SRC := $(ARCH_SRC) kernel/main.c kernel/console.c kernel/panic.c kernel/altstack.c kernel/pages.c \
       kernel/stash.c kernel/summary.c kernel/heap.c
SRC += arch/common/usercopy.c arch/common/user.c arch/common/unmap.c arch/common/visit.c \
       arch/common/block.c arch/common/merge.c arch/common/force.c
SRC += kernel/power.c kernel/lockstat.c kernel/smp.c kernel/spin.c kernel/share.c kernel/retire.c \
       kernel/share_file.c kernel/share_name.c kernel/share_write.c kernel/chunks_share.c \
       kernel/fast.c kernel/alone.c kernel/fork_fast.c kernel/exit_fast.c kernel/exec_fast.c \
       kernel/thread_fast.c kernel/futex_fast.c kernel/sched.c kernel/string.c kernel/process.c \
       kernel/exec.c kernel/pipe.c kernel/pipe_fast.c kernel/handoff.c kernel/eventfd.c \
       kernel/waitq.c kernel/poll.c kernel/epoll.c kernel/inotify.c kernel/tty.c kernel/pty.c \
       kernel/session.c kernel/vm.c kernel/mm.c kernel/regions.c kernel/proc.c kernel/procdata.c \
       kernel/time.c kernel/tick.c drivers/ramfb.c drivers/virtio_rng.c drivers/virtio.c \
       drivers/input.c drivers/input_sys.c kernel/syscall.c kernel/elf.c
SRC += drivers/devices.c drivers/pci.c drivers/xhci.c drivers/xhci_context.c drivers/xhci_port.c \
       drivers/usb_hid.c drivers/usb_disk.c drivers/usb_uas.c drivers/store_part.c \
       drivers/store_raw.c drivers/store_volume.c drivers/nvme.c drivers/nvme_disk.c drivers/gpu.c \
       drivers/gpu_fb.c drivers/drm.c drivers/drm_sys.c drivers/gpu_cursor.c drivers/drm_mode.c \
       drivers/drm_commit.c drivers/drm_prop.c drivers/drm_prime.c drivers/drm_event.c \
       drivers/drm_cursor.c
SRC += kernel/xattr.c kernel/acl.c kernel/cred.c kernel/caps.c kernel/permission.c kernel/rlimit.c \
       kernel/uts.c
SRC += kernel/unix.c kernel/unix_state.c kernel/unix_io.c kernel/unix_control.c kernel/unix_batch.c
SRC += kernel/signal.c kernel/sigcall.c kernel/vdso.c kernel/vdsoimage.S
SRC += kernel/advise.c kernel/areaname.c kernel/remap.c kernel/vm_share.c kernel/fault.c \
       kernel/prefault.c kernel/uring_load.c kernel/oom.c kernel/swap.c kernel/swapfile.c \
       kernel/hugepage.c kernel/uffd.c kernel/ksm.c kernel/sysv.c kernel/sysvshm.c \
       kernel/sysvsem.c kernel/sysvmsg.c kernel/procmem.c kernel/disk_map.c
SRC += kernel/posix_timer.c kernel/anonfd.c kernel/timerfd.c kernel/signalfd.c kernel/priority.c \
       kernel/nodefs.c kernel/sysdev.c kernel/uevent.c kernel/sysfs.c net/sysfs.c
SRC += kernel/trace.c kernel/ptrace.c kernel/seccomp.c kernel/pidfd.c kernel/wait.c kernel/clone3.c
SRC += kernel/vfs.c kernel/names.c kernel/fs.c kernel/chunks.c kernel/fd.c kernel/files.c \
       kernel/transfer.c kernel/splice.c kernel/uring.c kernel/uring_run.c kernel/uring_wait.c \
       kernel/uring_op.c kernel/uring_prep.c kernel/uring_reg.c kernel/uring_buf.c \
       kernel/uring_sq.c kernel/futex.c kernel/klog.c kernel/locks.c kernel/metadata.c \
       kernel/namespace.c kernel/initramfs.c
SRC += kernel/memfd.c kernel/mount.c kernel/mountns.c kernel/mountcall.c kernel/mountproc.c \
       kernel/ns.c kernel/pidns.c kernel/userns.c kernel/cgroup.c kernel/cgroupfs.c
SRC += drivers/blk.c kernel/disk_wait.c kernel/cache.c kernel/cache_share.c kernel/lot.c \
       kernel/writeback.c kernel/block.c kernel/disk_io.c kernel/ext4.c kernel/ext4_alloc.c \
       kernel/ext4_share.c kernel/ext4_put.c kernel/ext4_entry.c kernel/ext4_group.c \
       kernel/ext4_extent.c kernel/ext4_tree.c kernel/ext4_file.c kernel/ext4_dir.c \
       kernel/ext4_names.c kernel/ext4_orphan.c kernel/ext4_xattr.c kernel/ext4_range.c \
       kernel/bootargs.c kernel/journal.c kernel/journal_commit.c kernel/journal_replay.c
SRC += drivers/net.c drivers/ena.c drivers/ena_ring.c net/stack.c net/loop.c net/config.c \
       net/callbacks.c net/icmp.c net/errors.c net/socket.c net/info.c net/netlink.c net/netns.c
LW := $(addprefix core/,init def dns inet_chksum ip mem memp netif pbuf raw stats sys tcp tcp_in \
       tcp_out timeouts udp ipv4/dhcp ipv4/etharp ipv4/icmp ipv4/ip4 ipv4/ip4_addr ipv4/ip4_frag \
       ipv6/ethip6 ipv6/icmp6 ipv6/inet6 ipv6/ip6 ipv6/ip6_addr ipv6/ip6_frag ipv6/mld6 ipv6/nd6) \
       netif/ethernet
LWOBJ := $(LW:%=build/lwobj/%.o)
NETFLAGS = -Inet -Ibuild/lwip/src/include -isystem $(MUSL)/include
NETDEPS := include/kernel/netctl.h build/lwip/.ready build/musl/.installed net/lwipopts.h net/arch/cc.h net/internal.h include/kernel/net.h
KERNEL := $(addprefix build/kernel/,$(addsuffix .o,$(SRC)))
COMMON := $(addprefix build/obj/,$(addsuffix .o,$(SRC) tests/kernel/memory.c))
TEST_SRC := tests/kernel/tty.c tests/kernel/ktest.c tests/kernel/user.c tests/kernel/images.S
comma := ,
# 0 leaves login, su, passwd, adduser and /etc/shadow out of the console image.
USERS ?= 1
CASES := $(filter-out $(OTHER_CASES),$(shell sed -n 's/^ *CASE(\([a-zA-Z0-9_]*\)).*/\1/p' tests/kernel/ktest.c))
MUSL := build/musl/usr
DYN := build/dyn
DYNFILES := $(addprefix $(DYN)/,dynhello dynpie dynapp dynmissing libdep.so plugin.so)
PROGRAMS := $(basename $(notdir $(wildcard tests/musl/*.c)))
MUSL_CASES := $(addprefix static_,$(PROGRAMS)) $(addprefix pie_,$(PROGRAMS))
.NOTINTERMEDIATE: $(addprefix build/user/,$(MUSL_CASES))
CASES += panic-report $(MUSL_CASES)
TIMEOUT ?= 30

.PHONY: all run debug check test test-toolchain test-runner $(addprefix test-,$(CASES))
all: build/kernel.$(IMAGE)

# Count pending compile recipes once, on the first compile. Make expands
# recipes serially even under -j, so the counter needs no shared file.
ifdef COUNT_COMPILES
progress = $(info COMPILE_STEP)
else
plan = $(shell MAKEFLAGS= $(MAKE) -sn --no-print-directory $(if $(findstring B,$(firstword $(MAKEFLAGS))),-B) COUNT_COMPILES=1 $(MAKECMDGOALS) | grep -x COMPILE_STEP)
remaining = $(wordlist 2,$(words $(1)),$(1))
progress = $(eval plan := $(call remaining,$(plan)))$(info [$(words $(plan)) left] CC $(1))
endif

ROOT_INPUTS := $(shell find initramfs -print)
.SECONDARY: build/static.cpio build/pie.cpio
build/%.cpio: scripts/newc.py $(DYNFILES) build/fbdemo build/fbterm-lite build/busybox/busybox $(ROOT_INPUTS) $(addprefix build/user/%_,$(PROGRAMS))
	@python3 $< $@ $(filter build/user/%,$^)

build/archive-%.o: kernel/archive.S build/%.cpio Makefile
	$(call progress,$< -> $@)
	@$(CC) -c $< -DARCHIVE='"build/$*.cpio"' -o $@

build/ash-main.o: kernel/main.c
build/ash-main.o: CPPFLAGS += -DBOOT_ASH
$(KERNEL): build/kernel/%.o: %
$(KERNEL) build/ash-main.o: Makefile arch/$(ARCH)/arch.mk
	@mkdir -p $(@D)
	$(call progress,$(filter %.c %.S,$^))
	@$(CC) $(CFLAGS) $(CPPFLAGS) -MMD -MP -c $(filter %.c %.S,$^) -o $@

-include $(KERNEL:.o=.d) build/ash-main.d

KERNEL_DEPS := $(LWOBJ) build/archive-console.o arch/$(ARCH)/linker.ld arch/$(ARCH)/hot.order
# Busy functions lie next to each other. Names that no longer exist are ignored.
HOT := -Wl,--symbol-ordering-file=arch/$(ARCH)/hot.order,--no-warn-symbol-ordering
build/kernel.elf: $(KERNEL) $(KERNEL_DEPS)
build/ash.elf: $(subst build/kernel/kernel/main.c.o,build/ash-main.o,$(KERNEL)) $(KERNEL_DEPS)
build/kernel.elf build/ash.elf:
	@echo "LD $@"
	@$(CC) $(LDFLAGS) $(HOT) $(filter %.o,$^) -o $@

$(addprefix build/ktest/,$(addsuffix .elf,$(filter pie_%,$(CASES)))): build/archive-pie.o
.SECONDARY: $(addprefix build/ktest/,$(addsuffix .elf,$(CASES)))
$(addprefix build/ktest/,$(addsuffix .elf,$(filter-out pie_%,$(CASES)))): build/archive-static.o
$(MUSL_CASES:%=build/ktest/%.elf): EXTRA = -DMUSL_FILE='"/bin/$(patsubst pie_%,%,$(patsubst static_%,%,$*))"' \
    -DEXPECTED=$(if $(filter %_fault,$*),-11,$(if $(filter %_exit,$*),3,0)) \
    -DELF_TYPE=$(if $(filter pie_%,$*),3,2) $(if $(filter %_tls,$*),-DTLS_PAIR)

# The vDSO is user code inside the kernel, see arch/common/vdso.
VDSO_SRC := arch/common/vdso/clock.c arch/$(ARCH)/vdso.S
build/vdso.so: $(VDSO_SRC) arch/common/vdso/vdso.lds arch/$(ARCH)/vdso.map include/kernel/vdso.h \
               arch/$(ARCH)/include/arch/vdso.h arch/$(ARCH)/include/arch/cpu.h Makefile arch/$(ARCH)/arch.mk
	@mkdir -p build/vdso
	$(call progress,$(VDSO_SRC) -> $@)
	@$(foreach f,$(VDSO_SRC),$(CC) $(CFLAGS) -fPIC -fomit-frame-pointer -fasynchronous-unwind-tables -g0 -c $f -o build/vdso/$(notdir $f).o &&) \
	    ld.lld -shared -s -Bsymbolic --hash-style=both --eh-frame-hdr --build-id=none -z noexecstack -z nosectionheader -z max-page-size=4096 \
	    -soname linux-vdso.so.1 -T arch/common/vdso/vdso.lds --version-script=arch/$(ARCH)/vdso.map \
	    $(foreach f,$(VDSO_SRC),build/vdso/$(notdir $f).o) -o $@
build/kernel/kernel/vdsoimage.S.o build/obj/kernel/vdsoimage.S.o: build/vdso.so
build/kernel/kernel/vdsoimage.S.o build/obj/kernel/vdsoimage.S.o: CFLAGS += -DVDSO='"build/vdso.so"'

# Keep shared test objects between targeted runs, including on Make 4.3.
$(COMMON):

build/obj/%.o: % Makefile arch/$(ARCH)/arch.mk
	$(call progress,$<)
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) -DCONFIG_KTEST -Itests/kernel -MMD -MP -c $< -o $@
-include $(COMMON:.o=.d)

build/ktest/%.elf: $(COMMON) $(LWOBJ) $(TEST_SRC) arch/$(ARCH)/linker.ld tests/kernel/ktest.h tests/kernel/machine.h build/user/exec build/user/pie
	$(call progress,$(TEST_SRC) -> $@)
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) $(LDFLAGS) $(EXTRA) -DCONFIG_KTEST -DTEST_NAME='"$*"' -Itests/kernel \
	    $(COMMON) $(LWOBJ) $(TEST_SRC) $(filter build/archive-%.o,$^) -o $@

build/user/exec build/user/pie: tests/user/start.S tests/user/probe.c Makefile
	$(call progress,$(filter-out Makefile,$^) -> $@)
	@mkdir -p $(@D)
	@$(CC) -O2 -Wall -Wextra -Werror -ffreestanding -nostdlib -fuse-ld=lld \
	    -Wl,-z,max-page-size=4096 -Wl,--no-dynamic-linker \
	    $(if $(filter pie,$(@F)),-DSTATIC_PIE -fpie -Xlinker -pie,-static) $(filter-out Makefile,$^) -o $@

.PHONY: run-gui
run-gui: all
	@$(subst -nographic,-display none -vnc :0 -serial mon:stdio -device ramfb -device virtio-keyboard-$(VIRTIO) -device virtio-tablet-$(VIRTIO),$(QEMU))

# virtio-gpu, USB keyboard and tablet, seen through VNC on 127.0.0.1:5900
# (VNC_LISTEN= for another address). With DISK= on the command line it boots from that disk like run-disk.
run-desktop: $(if $(filter command,$(origin DISK)),build/kernel.$(IMAGE) $(DISK),all)
	@$(subst -nographic,-display none -vnc $(or $(VNC_LISTEN),127.0.0.1):0 -serial mon:stdio -device virtio-gpu-$(VIRTIO)$(if $(RES),$(comma)xres=$(word 1,$(subst x, ,$(RES)))$(comma)yres=$(word 2,$(subst x, ,$(RES)))) -device qemu-xhci -device usb-kbd -device usb-tablet,$(QEMU)) \
		$(if $(filter command,$(origin DISK)),-append "root=/dev/vda$(if $(SESSION), session=$(SESSION))" -drive file=$(DISK)$(comma)if=none$(comma)format=raw$(comma)id=d0 -device virtio-blk-$(VIRTIO)$(comma)drive=d0) \
		-netdev user,id=n0 -device virtio-net-$(VIRTIO),netdev=n0

# A Wayland desktop: dwl (dwm for Wayland) with foot, btop and cmatrix, at RES on
# VNC port 5900 of all IPv4 addresses, without a password (VNC_LISTEN=127.0.0.1 keeps it local). SESSION=dwm starts the real dwm in Xwayland with st instead. The first run creates its disk and needs the network.
.PHONY: run-wayland test-wayland
# RICE=1 builds the desktop with the look of user/rice, on a disk of its own.
WAYLAND_DISK ?= build/desktop$(if $(filter-out 0,$(RICE)),-rice).img
# run-wayland passes it on as DISK, which has a recipe of its own.
ifneq ($(WAYLAND_DISK),$(DISK))
$(WAYLAND_DISK): | build/kernel.$(IMAGE) build/console.cpio
	@RICE=$(RICE) python3 -B scripts/desktop.py "$@"
endif
run-wayland: $(WAYLAND_DISK)
	@$(MAKE) --no-print-directory run-desktop DISK=$(WAYLAND_DISK) RES=$(or $(RES),1600x900) VNC_LISTEN=$(or $(VNC_LISTEN),0.0.0.0)
test-wayland: build/kernel.$(IMAGE) $(WAYLAND_DISK)
	@RICE=$(RICE) python3 -B tests/wayland.py "$(WAYLAND_DISK)"

run: all
	@$(QEMU)
debug: all
	@$(QEMU) -s -S

.PHONY: list-tests check-host check-kernel check-musl check-shell check-quick check-changed
.PHONY: test-fbterm
test-fbterm: build/fbterm-test
	@./build/fbterm-test
build/fbterm-test: tests/fbterm.c user/terminal.h user/fb.h
	@mkdir -p build
	@cc -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

build/fsck-test: tests/fsck.c user/fsck.h
	@mkdir -p build
	@cc -std=c11 -O2 -Wall -Wextra -Werror $< -o $@

list-tests:
	@python3 -B tests/workflow.py $@ $(CASES)

# Share the jobserver with the submake building the selected images.
test check-serial check-host check-kernel check-musl check-shell check-quick check-changed:
	+@python3 -B tests/workflow.py $@ $(CASES) --make "$(MAKE)" --timeout $(TIMEOUT)
# Every suite in parallel guests with one CPU each, JOBS= of them at a time.
# check-serial runs one case at a time, for timing problems.
.PHONY: check
check:
	+@python3 -B tests/smp.py $(CASES) --check --make "$(MAKE)" --cpus 1 --timeout $(SMP_TIMEOUT) $(if $(JOBS),--jobs $(JOBS))
# Every suite again on CPUS cores, in parallel guests. T= selects, REPEAT= soaks.
.PHONY: check-smp
REPEAT ?= 1
SMP_TIMEOUT ?= 60
check-smp:
	+@python3 -B tests/smp.py $(CASES) --make "$(MAKE)" --cpus $(CPUS) --repeat $(REPEAT) --timeout $(SMP_TIMEOUT) $(if $(JOBS),--jobs $(JOBS))
test-toolchain:
	@python3 tests/toolchain.py
test-runner:
	@python3 tests/runner_test.py
# All CPUs panic at once, only one may report.
.PHONY: test-smp-panic
test-smp-panic: build/kernel.$(IMAGE)
	@python3 -B tests/smppanic.py
$(addprefix test-,$(CASES)): test-%: build/ktest/%.$(IMAGE)
	@$(if $(filter static_ext4_% pie_ext4_%,$*),python3 -B tests/disk.py $* $(TIMEOUT),python3 tests/run.py --timeout $(TIMEOUT) $*)

.PHONY: userland
userland: $(MUSL_CASES:%=build/ktest/%.$(IMAGE))

.PHONY: busybox bash
busybox: build/busybox/busybox
bash: build/bash/bash
build/busybox/busybox build/busybox/src/busybox.links &: include/kernel/netctl.h user/ip.c scripts/build-busybox.sh scripts/userland-common.sh scripts/musl-cc.sh build/musl/.installed
	$(call progress,BusyBox)
	@mkdir -p build/busybox
	@./scripts/build-busybox.sh >build/busybox/compile.log 2>&1 || { tail -40 build/busybox/compile.log; exit 1; }
build/bbsuid/busybox: scripts/build-bbsuid.sh scripts/userland-common.sh scripts/musl-cc.sh build/musl/.installed
	$(call progress,account tools)
	@mkdir -p $(@D)
	@./scripts/build-bbsuid.sh >$(@D)/compile.log 2>&1 || { tail -40 $(@D)/compile.log; exit 1; }
build/bash/bash: scripts/build-bash.sh scripts/userland-common.sh scripts/musl-cc.sh build/musl/.installed
	$(call progress,Bash)
	@./scripts/build-bash.sh
build/fbterm-lite: user/terminal.h
build/fbterm-lite build/user/static_fbkeys build/user/pie_fbkeys: user/keyboard.h
build/fbdemo build/fbterm-lite: build/%: user/%.c user/fb.h build/musl/.installed scripts/musl-cc.sh
	@$(MUSLCC) -Wall -Werror $< -o $@
build/power-test: tests/power.c build/musl/.installed scripts/musl-cc.sh
	@$(MUSLCC) -Wall -Werror $< -o $@
build/sysvinit/.built: scripts/build-sysvinit.sh scripts/userland-common.sh scripts/musl-cc.sh build/musl/.installed
	$(call progress,sysvinit)
	@./scripts/build-sysvinit.sh
	@touch $@
build/e2fsprogs/e2fsck build/e2fsprogs/resize2fs &: scripts/build-e2fsprogs.sh scripts/userland-common.sh scripts/musl-cc.sh build/musl/.installed
	$(call progress,e2fsck)
	@mkdir -p $(@D)
	@./scripts/build-e2fsprogs.sh >$(@D)/compile.log 2>&1 || { tail -40 $(@D)/compile.log; exit 1; }
build/init: user/fsck.h user/grow.c user/grow.h
build/console build/init: build/%: user/%.c build/musl/.installed scripts/musl-cc.sh
	$(call progress,$<)
	@$(MUSLCC) -Wall -Werror $(filter user/%.c,$^) -o $@
build/console.cpio: scripts/newc.py build/httpsget /etc/ca-certificates.conf build/fbdemo build/fbterm-lite build/user/static_sockpath build/user/static_thjob build/user/pie_thjob build/console build/init build/e2fsprogs/e2fsck build/e2fsprogs/resize2fs build/sysvinit/.built user/inittab user/azura.sh build/busybox/busybox build/busybox/src/busybox.links build/bash/bash $(if $(filter 1,$(USERS)),build/bbsuid/busybox) $(wildcard tests/daily/*.sh)
	@USERS=$(USERS) python3 $< $@ --console
.PHONY: run-ash
run-ash: build/ash.$(IMAGE)
	@$(subst kernel.$(IMAGE),ash.$(IMAGE),$(QEMU))

build/musl/.installed: scripts/build-musl.sh
	$(call progress,musl)
	@./scripts/build-musl.sh
	@touch $@

build/user/static_ext4_exchange build/user/pie_ext4_exchange: tests/musl/exchange.c
build/user/static_ext4_smpfiles build/user/pie_ext4_smpfiles: tests/musl/smpfiles.c
build/user/static_ext4_acl build/user/pie_ext4_acl: tests/musl/acl.c
build/user/static_ext4_filecaps build/user/pie_ext4_filecaps: tests/musl/filecaps.c
build/user/static_usbyanklog build/user/pie_usbyanklog: tests/musl/usbyank.c
build/user/static_uasdisk build/user/pie_uasdisk: tests/musl/usbdisk.c
build/user/static_uasvolume build/user/pie_uasvolume: tests/musl/usbvolume.c
build/user/static_% build/user/pie_% &: tests/musl/%.c tests/musl/unix.h tests/musl/inet.h tests/musl/smp.h tests/musl/uring.h tests/musl/cred.h tests/musl/cold.h tests/musl/coldproc.h tests/musl/evict.h tests/musl/swap.h tests/musl/ns.h tests/musl/native.h build/musl/.installed Makefile
	$(call progress,$< (static + PIE))
	@mkdir -p $(@D)
	@set -e; for mode in static pie; do \
	    flags="-fno-pie"; crt=crt1; \
	    if [ "$$mode" = pie ]; then flags="-fPIE -Wl,-pie,--no-dynamic-linker"; crt=rcrt1; fi; \
	    clang --target=$(MACHINE)-linux-musl --sysroot=$(MUSL) -nostdlib -static \
	        -fuse-ld=lld -O2 -Wall -Wextra -Werror -fno-builtin -I$(MUSL)/include $(TEST_FLAGS) \
	        -Wl,-z,max-page-size=4096 $$flags $(MUSL)/lib/$$crt.o $(MUSL)/lib/crti.o \
	        $< $(MUSL)/lib/libc.a $(BUILTINS) $(MUSL)/lib/crtn.o -o build/user/$${mode}_$*; \
	done

.PHONY: test-ash test-bash
test-ash: build/ash.$(IMAGE)
	@python3 -B tests/console.py ash $(TIMEOUT)
test-bash: build/kernel.$(IMAGE)
	@python3 -B tests/console.py bash $(TIMEOUT)

.PHONY: clean
clean:
	@if test -d build; then find build -depth -delete; fi

.PHONY: mkimg grow-disk add-journal upgrade-disk run-disk apk-prepare test-apk
DISK ?= build/disk.img
SIZE ?= 8G
# A new image asks for a login, and for a root password on the first boot.
# LOGIN=0 creates one that opens a root shell. AUTOLOGIN=1 opens a shell on
# any image for this run. Existing disks stay as they are.
LOGIN ?= $(USERS)
AUTOLOGIN ?= 0
apk-prepare:
	@python3 scripts/apk.py prepare
mkimg: $(DISK)
$(DISK): | build/console.cpio
	@test -e "$@" || { python3 scripts/apk.py prepare && APK_ROOT=1 LOGIN=$(LOGIN) IMG_SIZE=$(SIZE) scripts/mkimg.sh "$@" build/console.cpio; }
# Enlarge an existing image and its ext4 filesystem in place, with no guest
# running. It never shrinks an image.
grow-disk:
	@test -f "$(DISK)"
	@e2fsck -fp "$(DISK)"
	@truncate -s ">$(SIZE)" "$(DISK)"
	@resize2fs "$(DISK)"
	@e2fsck -fn "$(DISK)"
# Give an existing DISK a journal in place, with no guest running. JOURNAL_SIZE=
# is in MiB. Volumes without one keep working, but a crash needs e2fsck.
add-journal:
	@SIZE=$(JOURNAL_SIZE) scripts/add-journal.sh "$(DISK)"
# Install the current console-base and GNU coreutils on an existing DISK. Needs
# network and no running guest. The old image stays as DISK.before-upgrade.
upgrade-disk: build/kernel.$(IMAGE) build/console.cpio
	@test -f "$(DISK)"
	@python3 scripts/upgrade_disk.py "$(DISK)"
build/chroot-test: tests/chroot.c build/musl/.installed scripts/musl-cc.sh
	@$(MUSLCC) -Wall -Werror $< -o $@
test-apk: build/kernel.$(IMAGE) build/console.cpio build/chroot-test
	@mkdir -p build/test-logs
	@python3 scripts/apk.py prepare
	@python3 -B tests/apk_local.py >build/test-logs/apk.log 2>&1 && echo "apk PASS" || { tail -40 build/test-logs/apk.log; exit 1; }
run-disk: build/kernel.$(IMAGE) $(DISK)
	@$(QEMU) -append "root=/dev/vda$(if $(filter 1,$(AUTOLOGIN)), autologin)" \
		-m 8G \
		-netdev user,id=n0,hostfwd=tcp:127.0.0.1:2222-:22 \
		-device virtio-net-$(VIRTIO),netdev=n0 \
		-drive file=$(DISK),if=none,format=raw,id=d0 \
		-device virtio-blk-$(VIRTIO),drive=d0

# A disk that UEFI firmware boots by itself, for x86_64: the kernel in an EFI
# system partition and a copy of DISK as the root. run-usb starts it in QEMU.
.PHONY: usb-image run-usb
USB ?= build/usb.img
usb-image: build/kernel.efi $(DISK)
	@scripts/mkusb.sh "$(USB)" "$(DISK)" build/kernel.efi
run-usb:
	@$(patsubst %.efi,,$(subst -kernel,,$(QEMU))) -drive file=$(USB),if=none,format=raw,id=usb -device qemu-xhci -device usb-storage,drive=usb,bootindex=0

# A disk image for EC2 instances. AWS_SIZE= is in MiB.
.PHONY: aws-image test-aws-image
AWS_IMAGE ?= build/aws.img
build/imds: user/aws/imds.c build/musl/.installed scripts/musl-cc.sh
	@$(MUSLCC) -D_GNU_SOURCE -Wall -Werror $< -o $@
aws-image: build/kernel.efi build/console.cpio build/imds
	@AWS_SIZE=$(AWS_SIZE) scripts/aws-image.sh "$(AWS_IMAGE)"
test-aws-image: aws-image build/aws/enadev
	@python3 -B tests/aws/image.py "$(AWS_IMAGE)"

# Package install and raw disk timings in a private guest.
.PHONY: bench-disk
build/bench/diskbench: tests/bench/diskbench.c build/musl/.installed scripts/musl-cc.sh
	@mkdir -p $(@D)
	@$(MUSLCC) -Wall -Werror $< -o $@
bench-disk: build/kernel.$(IMAGE) build/console.cpio build/bench/diskbench
	@python3 scripts/apk.py prepare
	@CPUS=$(CPUS) python3 -B tests/diskbench.py $(PHASE)

# ./configure and make timings of GNU hello in a private guest.
.PHONY: bench-build
build/bench/procbench: tests/bench/procbench.c build/musl/.installed scripts/musl-cc.sh
	@mkdir -p $(@D)
	@$(MUSLCC) -Wall -Werror $< -o $@
bench-build: build/kernel.$(IMAGE) build/console.cpio build/bench/diskbench build/bench/procbench
	@python3 scripts/apk.py prepare
	@CPUS=$(CPUS) python3 -B tests/buildbench.py $(PHASE)

# The same benchmarks on Alpine's stock kernel in the same QEMU. PHASE= picks suites, ROUNDS= repeats them.
.PHONY: bench-linux
.PHONY: hot-order
hot-order: build/kernel.elf build/bench/hotpath build/busybox/busybox
	@python3 -B tests/hotorder.py
	@$(MAKE) -s build/kernel.elf
LINUX_BENCH := $(addprefix build/bench/,callbench ipcbench scalebench linuxinit)
$(LINUX_BENCH) build/bench/hotpath: build/bench/%: tests/bench/%.c tests/bench/bench.h build/musl/.installed scripts/musl-cc.sh
	@mkdir -p $(@D)
	@$(MUSLCC) -Wall -Werror $< -o $@
bench-linux: build/kernel.$(IMAGE) build/console.cpio build/bench/diskbench build/bench/procbench $(LINUX_BENCH)
	@python3 scripts/apk.py prepare
	@CPUS=$(CPUS) python3 -B tests/linuxbench.py $(PHASE)

build/lwip/.ready: scripts/lwip.sources scripts/build-lwip.sh
	@sh scripts/build-lwip.sh
# Only the callers get the new name, net/loop.c defines it.
build/lwobj/core/ipv4/ip4.o build/lwobj/core/ipv6/ip6.o: private NETFLAGS += -Dnetif_loop_output=inet_loop
$(LWOBJ): build/lwobj/%.o: $(NETDEPS) Makefile arch/$(ARCH)/arch.mk
	@mkdir -p $(@D)
	@$(CC) $(CFLAGS) $(NETFLAGS) -Wno-tautological-constant-out-of-range-compare -c build/lwip/src/$*.c -o $@
NETOBJECTS := $(filter build/kernel/net/% build/obj/net/% build/%/drivers/net.c.o build/%/drivers/net.o build/%/drivers/ena_ring.c.o build/%/drivers/ena_ring.o,$(COMMON) $(KERNEL))
$(NETOBJECTS): $(NETDEPS)
$(NETOBJECTS): private CFLAGS += -Inet -Ibuild/lwip/src/include -isystem build/musl/usr/include
.PHONY: run-net
run-net: all
	@$(QEMU) -append net=dual -netdev user,id=n0,hostfwd=tcp::2222-:22,hostfwd=tcp::8080-:8080 -device virtio-net-$(VIRTIO),netdev=n0

build/tls/.installed: scripts/build-tls.sh scripts/musl-cc.sh build/musl/.installed
	@mkdir -p build/tls
	@sh scripts/build-tls.sh >build/tls/compile.log 2>&1 || { tail -40 build/tls/compile.log; exit 1; }

build/httpsget: user/httpsget.c build/tls/.installed
	@$(MUSLCC) -Wall -Werror -Ibuild/tls/include $< -Lbuild/tls/library -lmbedtls -lmbedx509 -lmbedcrypto -o $@
	@llvm-strip $@

# Only the dynamic fixtures opt into the shared runtime.
DYNCC = clang --target=$(MACHINE)-linux-musl --sysroot=$(MUSL) -I$(MUSL)/include -nostdlib -fuse-ld=lld -O2 -Wall -Werror -Wl,-z,max-page-size=4096,-z,relro
$(DYNFILES) &: tests/dyn/hello.c tests/dyn/app.c tests/dyn/lib.c tests/dyn/plugin.c build/musl/.installed Makefile
	@mkdir -p $(DYN)
	@set -e; \
	for name in libdep plugin missing; do \
	    src=lib; if [ "$$name" = plugin ]; then src=plugin; fi; \
	    $(DYNCC) -fPIC -shared tests/dyn/$$src.c -Wl,-soname,$$name.so -L$(MUSL)/lib -lc -o $(DYN)/$$name.so; \
	done; \
	for name in dynhello dynpie dynapp dynmissing; do \
	    crt=Scrt1; flags="-fPIE -pie"; src="hello.c -DEXPECT_TYPE=3"; \
	    case $$name in \
	        dynhello) crt=crt1; flags="-fno-pie -Wl,-no-pie"; src="hello.c -DEXPECT_TYPE=2";; \
	        dynapp) src="app.c $(DYN)/libdep.so";; \
	        dynmissing) src="app.c $(DYN)/missing.so";; \
	    esac; \
	    $(DYNCC) $$flags -Wl,--dynamic-linker=/lib/ld-musl-$(MACHINE).so.1 $(MUSL)/lib/$$crt.o \
	        tests/dyn/$$src -L$(MUSL)/lib -lc -o $(DYN)/$$name; \
	done

# The other architecture beside this one: a tree of links with its own build/.
# Only compiled, its tests need their own machine. T= names targets.
OTHER := $(if $(filter arm64,$(ARCH)),x86_64,arm64)
.PHONY: $(OTHER)
$(OTHER):
	@mkdir -p build/$@/build
	@ln -sfn $(addprefix ../../,$(filter-out build,$(wildcard *))) build/$@/
	+@$(MAKE) --no-print-directory -C build/$@ ARCH=$@ $(or $(T),build/kernel.elf)
