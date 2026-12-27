# Boot one CONFIG_KTEST ELF per test and retain failure diagnostics.
# A pass needs both the UART output and the host exit status.
import argparse
from collections import deque
from pathlib import Path
import asyncio
import re
import qmp_input
import devices
import machine
import network

LOGS = Path('build/test-logs')
# What a program prints when it passes, unless that is just its name and ok.
EXPECTED = {
    'dynlink': ['hello dynamic', 'dynlink ok'],
    'uasdisk': ['usbdisk ok'],
    'uasvolume': ['usbvolume ok'],
    'usbyanklog': ['usbyank ok'],
    'fork': ['fork child', 'fork parent', '[clone] unsupported flags=0x0000000000000111'],
    'forkbench': ['bench ok'],
    'smpsched': ['affinity ok', 'teardown ok', 'smpsched ok'],
    'ext4_stashswap': ['stashswap ok'],
    'ext4_stashoom': ['stashoom ok'],
    'ext4_smpstash': ['smpstash ok'],
    'ext4_smpfiles': ['smpfiles ok'],
    'ext4_smpchurn': ['smpchurn ok'],
    'ext4_smpmix': ['smpmix ok'],
    'thjob': ['thread resumed', 'thjob ok'],
    'inetdual': ['ipv6 ok', 'inetdual ok'],
    'inetlink_inetdual': ['inetlink6 ok'],
    'inetrecverr_inetdual': ['inetrecverr ok'],
    'hello': ['hello world', 'puts works'],
    'args': ['args env auxv ok'],
    'formats': ['-7 musl beef 1.125 5000000000 -6000000000'],
    'tls': ['tls 1 ok', 'tls 2 ok'],
    'exit': ['exit three'],
    'stdio': ['stdout', 'stderr'],
    'fault': ['writing read-only page', 'hello EL0'],
}


def classify(name, status, lines):
    if status is None:
        return 'timeout'
    # An unregistered name exercises the actual panic path in a fresh VM.
    if name == 'panic-report':
        report = '\n'.join(lines)
        required = ['KERNEL PANIC: unknown test panic-report',
                    *(f'x{i:02}=' for i in range(31)), 'sp=', 'ESR_EL1=',
                    ' EC=', ' ISS=', 'FAR_EL1=', 'ELR_EL1=', 'Backtrace: 0x']
        if status != 1:
            return 'unexpected-exit'
        return None if all(key in report for key in required) else 'assertion'
    faults = {
        'fault_ro': (0x25, 'data write abort permission'),
        'fault_nx': (0x21, 'instruction abort permission'),
        'fault_unmapped': (0x25, 'data read abort translation'),
    }
    if name in faults:
        if status != 1:
            return 'unexpected-exit'
        ec, cause = faults[name]
        required = ['KERNEL PANIC: unhandled synchronous exception',
                    f' EC=0x{ec:016x}', 'FAR_EL1=0xffffff8240000000',
                    f' same EL {cause} level=0x0000000000000003']
        if name == 'fault_nx':
            required.append('ELR_EL1=0xffffff8240000000')
        report = '\n'.join(lines)
        required = machine.expect(required)
        return None if all(key in report for key in required) else 'assertion'
    if name == 'pages' and not any('page double free at 0x' in s for s in lines):
        return 'assertion'
    if name in ('breakpoint', 'unhandled'):
        if status != 1:
            return 'unexpected-exit'
        required = ['KERNEL PANIC: unhandled synchronous exception',
                    'ESR_EL1=', 'ELR_EL1=', 'Backtrace: 0x']
        if name == 'breakpoint':
            required += [' EC=0x000000000000003c', ' BRK immediate=0x0000000000001234',
                         'x09=0x000000000000abcd']
        else:
            required += [' EC=0x0000000000000000', ' unknown class']
        report = '\n'.join(lines)
        required = machine.expect(required)
        return None if all(key in report for key in required) else 'assertion'
    if name.startswith(('static_', 'pie_')):
        program = name.split('_', 1)[1]
        expected = EXPECTED.get(program, [program + ' ok'])
        if not all(lines.count(line) == 1 for line in expected):
            return 'assertion'
        if program == 'cowoom' and lines.count('[COW] out of memory, SIGKILL') != 3:
            return 'missing COW kills'
        if program == 'fault':
            if not any('lower EL data write abort permission' in s for s in lines):
                return 'assertion'
        missing = [s for s in lines if '[ENOSYS]' in s]
        # The post-fault M4 survivor probes an unknown syscall.
        probes = {'fault': [9999], 'klog': [9999]}
        if missing != [f'[ENOSYS] nr={nr} name=unknown' for nr in probes.get(program, ())]:
            return 'assertion'
    if name == 'user_io':
        for line in ('hello EL0',
                     '[ENOSYS] nr=9999 name=unknown'):
            if lines.count(line) != 2:
                return 'assertion'
    if name in ('user_faults', 'user_copy', 'user_efault'):
        if lines.count('continued after EFAULT') != 1:
            return 'assertion'
        kills = sum(line.startswith('[EL0] killed') for line in lines)
        if kills != (4 if name == 'user_faults' else 0):
            return 'assertion'
    if name == 'user_faults':
        required = ['far=0x0000000000000000', 'far=0xffffff8040200000',
                    'lower EL data read abort translation',
                    'lower EL data read abort permission',
                    'lower EL data write abort permission',
                    'lower EL instruction abort permission',
                    'hello EL0']
        required = machine.expect(required)
        if not all(any(key in s for s in lines) for key in required):
            return 'assertion'
    if any('KERNEL PANIC' in line for line in lines):
        return 'panic'
    if any('TEST_FAIL' in line for line in lines):
        return 'assertion'
    if status != 0 or f'TEST_PASS {name}' not in lines:
        return 'unexpected-exit'
    return None


# Each step consumes through the expected bytes, then sends after a delay.
FLOOD = bytes(65 + i % 26 for i in range(10240))
SCRIPTS = {
    'sigjobs': [(b'stop?', bytes([26]), .03), (b'kill?', bytes([3]), .03)],
    'sigwaits': [(b'continue?', bytes([10]), .03)],
    'jobs': [(b'interrupt?', bytes([3]), .03), (b'alive?', bytes([10]), .03)],
    'flood': [(b'flood?\n', FLOOD, 0), (FLOOD, b'', 0)],
    'terminal': [
        (b'edit\r\n', b'abc\x7fd', 0),
        (b'abc\b \bd', b'\r', .15),
        (b'\r\nsilent\r\n', b'bad\x15hi bye\x17\x16\x03\n\x04end\x04', 0),
        (b'raw\r\nbyte\n', b'\x03', .04),
        (b'four\n', b'12', .02), (b'', b'34', .08),
        (b'inter\n', b'x', .02), (b'', b'y', .12),
        (b'discard\n', b'z', 0),
    ],
    'serial': [(prompt, b'\n', .03) for prompt in (b'poll?', b'select?', b'read?')],
}


# The guest prints its status before it powers off. QEMU itself then exits with
# zero, any other status of it wins.
def verdict(status, tail):
    found = re.findall(rb'^\[exit\] (\d+)\r?$', bytes(tail), re.M)
    return int(found[-1]) if status == 0 and found else status


async def boot(command, output, script, timeout):
    tail = bytearray()

    def keep(chunk):
        output.write(chunk)
        tail.extend(chunk)
        del tail[:-64]

    proc = await asyncio.create_subprocess_exec(
        *machine.command(command), stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.STDOUT)

    async def exchange():
        pending = bytearray()
        for expected, reply, delay in script:
            while expected not in pending:
                chunk = await proc.stdout.read(4096)
                if not chunk:
                    return -1
                keep(chunk)
                pending.extend(chunk)
            del pending[:pending.index(expected) + len(expected)]
            await asyncio.sleep(delay)
            if callable(reply):
                reply = await reply()
            try:
                proc.stdin.write(reply)
                await proc.stdin.drain()
            except ConnectionError:
                break  # the guest ended first, read what it said
        while chunk := await proc.stdout.read(4096):
            keep(chunk)
        return verdict(await proc.wait(), tail)

    watchdog = asyncio.get_running_loop().call_later(timeout * .95, proc.stdin.write, bytes([20]))
    try:
        return await asyncio.wait_for(exchange(), timeout)
    except asyncio.TimeoutError:
        return None
    finally:
        watchdog.cancel()
        if proc.returncode is None:
            proc.kill()
            await proc.communicate()


async def screenshot(name, bars):
    reader, writer = await asyncio.open_unix_connection(str(LOGS / (name + '.sock')))
    ppm = LOGS / (name + '.ppm')
    ppm.unlink(missing_ok=True)
    try:
        await reader.readuntil(b'(qemu) ')
        writer.write(f'screendump {ppm}\n'.encode())
        await reader.readuntil(b'(qemu) ')
    finally:
        writer.close()
    magic, dimensions, maximum, data = ppm.read_bytes().split(b'\n', 3)
    if (magic, dimensions, maximum) != (b'P6', b'1024 768', b'255'):
        print(name, "unexpected ramfb screen size", dimensions)
        return b'x\n'

    def pixel(x, y):
        i = (1024*y + x)*3
        return int.from_bytes(data[i:i+3], 'big')

    if name.endswith('_fbkeys'):
        # Match an entire output line, never the echoed command.
        rows = [16, 16, 30, 17, 17, 17, 17, 0], [4, 0, 12, 4, 4, 4, 14, 0]
        expected = b''.join(
            b''.join(b'\xff' * 3 if row & (32 >> x) else bytes(3)
                     for row in pair for x in range(8)) + bytes(3 * (1024 - 16))
            for pair in zip(*rows))
        ok = any(data.startswith(expected, top * 3072) for top in range(0, 768, 8))
    elif bars:
        ok = (pixel(120, 0), pixel(130, 0), pixel(300, 0), pixel(512, 600),
              pixel(0, 1), pixel(1, 1), pixel(1023, 767)) == (0xff0000, 0xff00, 255, 0x808080, 0x123456, 0xfedcba, 0xabcdef)
    else:
        rows = [17, 17, 17, 31, 17, 17, 17, 0], [14, 4, 4, 4, 4, 4, 14, 0]
        ok = all(pixel(x + 8*i, y) == (0xffffff if row & (32 >> x) else 0)
                 for i, glyph in enumerate(rows) for y, row in enumerate(glyph)
                 for x in range(8))
        ok &= all(pixel(x, y) == 0xffffff for y in range(760, 768) for x in range(8))
    if ok:
        ppm.unlink()
    return b'\n' if ok else b'x\n'


def run(name, timeout):
    log = LOGS / f'{name}.log'
    trace = LOGS / f'{name}.qemu.log'
    board = 'virt,gic-version=2'
    if name.startswith('gicv3'):
        board = 'virt,gic-version=3'
    if name.endswith('_el2'):
        board += ',virtualization=on'
    command = [
        'qemu-system-aarch64', '-M', board, '-cpu', 'cortex-a72', '-nic', 'none', '-m', '8G' if name == 'ram' else '1G',
        '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device',
        '-nographic', '-no-reboot', '-monitor', 'none', '-serial', 'stdio',
        '-kernel', f'build/ktest/{name}.elf',
        '-d', 'int,guest_errors', '-D', str(trace),
    ]
    with log.open('wb') as output:
        try:
            script = SCRIPTS.get(name.partition('_')[2], ())
            if name.endswith(('_evdev', '_fbkeys')):
                path = LOGS / (name + ".qmp")
                command += ["-device", "virtio-keyboard-device", "-device", "virtio-tablet-device",
                            "-qmp", f"unix:{path},server=on,wait=off"]
                if name.endswith('_fbkeys'):
                    command += ['-device', 'ramfb', '-monitor',
                                f'unix:{LOGS}/{name}.sock,server=on,wait=off']
                    script = [(b'keyboard ready', lambda: qmp_input.type_commands(path), .15),
                              (b'shell done', lambda: screenshot(name, False), .1)]
                else:
                    script = qmp_input.script(path)
            if name.endswith('_display'):
                command += ['-device', 'ramfb', '-monitor',
                            f'unix:{LOGS}/{name}.sock,server=on,wait=off']
                script = [(b'bars ready', lambda: screenshot(name, True), .1),
                          (b'text ready', lambda: screenshot(name, False), .1)]
            script = devices.configure(name, command, LOGS) or script
            if name.partition("_")[2].startswith("inet"):
                status = asyncio.run(network.guest(boot, name, command, output, timeout))
            else:
                status = asyncio.run(boot(command, output, script, timeout))
        except OSError as error:
            output.write(str(error).encode())
            status = -1
    lines = log.read_text(errors='replace').splitlines()
    reason = classify(name, status, lines)
    if not reason and name.endswith('_terminal') and b'silent\r\nraw\r\n' not in log.read_bytes():
        reason = 'unexpected echo'
    reason = reason or devices.verify(name, LOGS)
    if not reason:
        trace.unlink(missing_ok=True)
        detail = next((line for line in lines if line.startswith('bench fork=')), '') if name.endswith('_forkbench') else ''
        print(f'PASS {name} {detail}'.rstrip(), flush=True)
        return True
    print(f'FAIL {name} ({reason})')
    for line in deque(lines, maxlen=40):
        print(line)
    return False


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('names', nargs='+')
    parser.add_argument('--timeout', type=int, default=30)
    args = parser.parse_args()
    LOGS.mkdir(parents=True, exist_ok=True)
    results = [run(name, args.timeout) for name in args.names]
    return int(not all(results))


if __name__ == '__main__':
    raise SystemExit(main())
