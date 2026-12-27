# Smoke-test the host tools and bare-metal target before kernel builds.
# Run directly to compile, link and inspect a temporary ELF.
import machine
import pathlib
import shutil
import subprocess
import tempfile

for tool in (machine.QEMU, 'clang', 'ld.lld', 'make', 'python3',
             'git', 'dtc'):
    if not shutil.which(tool):
        raise SystemExit(f'FAIL toolchain (unexpected-exit)\nMissing {tool}')
if not (shutil.which('gdb-multiarch') or shutil.which('gdb')):
    raise SystemExit('FAIL toolchain (unexpected-exit)\nMissing gdb-multiarch or gdb')
with tempfile.TemporaryDirectory() as directory:
    subprocess.run(['clang', f'--target={machine.MACHINE}-none-elf', '-ffreestanding',
                    '-c', '-x', 'c', '-', '-o', 'probe.o'], cwd=directory,
                   input=b'void probe(void) {}', check=True)
    subprocess.run(['ld.lld', '-m', 'elf_x86_64' if machine.X86 else 'aarch64elf', '-e', 'probe', 'probe.o',
                    '-o', 'probe.elf'], cwd=directory, check=True)
    header = (pathlib.Path(directory) / 'probe.elf').read_bytes()[:20]
    if machine.X86:
        if header[:6] != b'\x7fELF\x02\x01' or header[18:] != b'\x3e\x00':
            raise SystemExit('FAIL toolchain (assertion)')
    elif header[:6] != b'\x7fELF\x02\x01' or header[18:] != b'\xb7\x00':
        raise SystemExit('FAIL toolchain (assertion)')
print('PASS toolchain')
