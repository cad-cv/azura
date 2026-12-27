# Azura

kernel in C for arm64 and x86_64. It implements the Linux syscall ABI, so musl programs, busybox, bash and alpine packages run unmodified. On x86_64 it runs Firefox under wayland.

Many syscalls are only partly implemented, and there's no sound. arm64 has only run in QEMU.

## Usage

```sh
scripts/install-deps.sh
export PATH="/usr/lib/llvm-21/bin:$PATH"   # Ubuntu only

make run            # shell in QEMU
make run-disk       # Alpine on ext4, SSH port on localhost:2222
make run-wayland VNC_LISTEN=127.0.0.1   # desktop on VNC port 5900
make check-quick    # tests
```

x86_64 needs KVM. Set `ARCH=arm64` or `ARCH=x86_64` to override the host's.
