# Interactive normal-image regression suite. Each scenario has a timeout.
# suite drives actual serial input and main checks both QEMU and guest output.
import asyncio
from collections import deque
import sys
from time import monotonic
import machine
from run import LOGS


async def suite(shell, proc, log, timeout, selected, setup, timings):
    pending = bytearray()
    trace = bytearray()

    async def expect(text):
        nonlocal trace
        token = text.encode()
        while token not in pending:
            data = await proc.stdout.read(4096)
            if not data:
                raise EOFError(text)
            log.write(data)
            pending.extend(data)
            trace.extend(data)
            while b'\n' in trace:
                line, _, trace = trace.partition(b'\n')
                if b'[proc miss]' in line:
                    print(line.decode(errors='replace').strip(), flush=True)
            if b'[ENOSYS]' in pending or b'KERNEL PANIC' in pending:
                raise ValueError('guest error')
        del pending[:pending.index(token) + len(token)]

    async def step(name, *actions):
        if selected is not None and name not in selected and name not in setup:
            return
        report = name not in setup
        started = monotonic()
        watchdog = asyncio.get_running_loop().call_later(timeout * .95, proc.stdin.write, bytes([20]))
        try:
            async with asyncio.timeout(timeout):
                for action in actions:
                    if isinstance(action, bytes):
                        if action in (b"\x03", b"\x1a"):
                            await asyncio.sleep(.1)
                        proc.stdin.write(action)
                        await proc.stdin.drain()
                    else:
                        await expect(action)
                await expect('# ')
        except Exception:
            print(f'FAIL {shell}_{name}', flush=True)
            raise
        finally:
            watchdog.cancel()
            if timings is not None:
                timings[name] = monotonic() - started
        if report:
            print(f'PASS {shell}_{name}', flush=True)

    await scenarios(shell, step)
    proc.stdin.write(b'\x01x')
    if await asyncio.wait_for(proc.wait(), timeout):
        raise ValueError('QEMU exit')


async def scenarios(shell, step):
    async def check(name, command, output):
        await step(name, command.encode() + b'\n', '\r\n' + output + '\r\n')

    if shell == 'ash':
        await step('boot', 'BusyBox v1.37.0', 'built-in shell (ash)')
    else:
        await step('boot', 'Azura\x1b')
        await check('argv', 'echo shell-$0-$#', 'shell--bash-0')
        # Status, branch and directory. Names from a repository stay inert.
        await step('prompt', b'mkdir -p /tmp/repo/.git/x; cd /tmp/repo/.git/x; cd ../..; '
                   b"echo 'ref: refs/heads/a$(echo b)`echo c`' >.git/HEAD; (exit 3)\n",
                   'root', 'Azura', '/tmp/repo', '(a$(echo b)`echo c`)', '[exit 3]')
        await step('prompt_nested', b'bash\n', 'Azura', '/tmp/repo', '# ', b'exit\n')
        # A line past the right margin wraps instead of scrolling sideways.
        await step('wrap', b'echo ' + b'w' * 150 + b' $((40 + 2))\n', 'echo www', 'w' * 150 + ' 42\r\n')
        await check('prompt_reset', 'cd /; rm -r /tmp/repo; echo cleared-$?', 'cleared-0')
    if shell == 'ash':
        await check('ps', "ps >/tmp/ps && grep init /tmp/ps >/dev/null && echo ps-$?", 'ps-0')
        await check('top', "top -b -n 1 >/tmp/top && grep init /tmp/top >/dev/null && echo top-$?", 'top-0')
    else:
        await check('sub_in', 'cat <(echo sub-$?)', 'sub-0')
        await check('sub_out', 'echo out-$? > >(cat >/tmp/sub); wait; cat /tmp/sub', 'out-0')
    for mode in ('static', 'pie'):
        job = 'thjob-' + mode
        await step(job + '_stop', (job + ' foreground\n').encode(),
                   'thread ready', b'\x1a', 'Stopped')
        await check(job + '_ps', f"ps -o comm >/tmp/tps && grep -cx {job} /tmp/tps", '1')
        await check(job + '_top', f"top -b -n 1 >/tmp/ttop && grep -c {job} /tmp/ttop", '1')
        await step(job + '_resume', b'fg\n', 'thread resumed', b'\x03')
        await check(job + '_status', 'echo threaded-$?', 'threaded-130')
    await check('flock', '(flock -x 9 && echo lock-$?) 9>/tmp/lck', 'lock-0')
    await check('dmesg', 'echo console-test >/dev/kmsg && dmesg | grep -q console-test && echo log-$?', 'log-0')
    for case in ('info', 'text', 'archive', 'files', 'signals', 'substitutions', 'pipelines', 'stress', 'socket'):
        await check(case, f'/bin/{shell} -e /bin/{case}.sh /bin/{shell}; echo {case}-$?', f'{case}-0')
    await check('devfd', 'echo fd-$? | cat /dev/fd/0', 'fd-0')
    await check('exit_signal', 'cat /tmp/trapped', 'EXIT')
    # Synchronize on the sender after vi has entered raw mode.
    editor = (b"sh -c 'p=$$; (sleep 1; kill -WINCH $p && echo winch-$$) & "
              b"exec vi /tmp/edit'\n")
    await step('vi', editor, '\x1b[', 'winch-', b'iapple\rbanana\rcherry\x1b',
               'cherry', b'gg/banana\r', '/banana', b'yyPdd', b'u:w\r',
               '4L, 27C', b'dd:q!\r')
    await check('vi_saved', "printf 'apple\\nbanana\\nbanana\\ncherry\\n' | cmp - /tmp/edit && echo saved-$?", 'saved-0')
    await step('vi_wq', b'vi /tmp/edit\n', 'cherry', b'ggdd:wq\r')
    await check('vi_result', "printf 'banana\\nbanana\\ncherry\\n' | cmp - /tmp/edit && echo edited-$?", 'edited-0')
    await check("interrupt_setup", "mkdir /tmp/scan; for i in $(seq 1000); do : >/tmp/scan/$i; done; roots=$(printf '/ %.0s' $(seq 1000)); echo scan-$?", "scan-0")
    # The missing path proves find runs. The 1000 scans keep it running until Ctrl-C.
    await step('find_interrupt', b"find /ready-$? $roots | sort >/tmp/sorted\n", '/ready-0: No such file', b'\x03')
    await check('pipeline_status', 'echo pipeline-$?', 'pipeline-130')
    await check('reaped', "ps -o pid,stat,comm >/tmp/reaped && awk '$2 ~ /^Z/ {n++} END {print n+0}' /tmp/reaped", '0')
    await check('proc_status', 'cat /proc/self/status | grep ^Threads', 'Threads:\t1')
    await check('echo', 'echo con"sole"', 'console')
    if machine.X86:
        await check('applets', '/bin/echo applet; uname -m; tty', 'applet\r\nx86_64\r\n/dev/console')
    else:
        await check('applets', '/bin/echo applet; uname -m; tty', 'applet\r\naarch64\r\n/dev/console')
    await check('id', 'id -u', '0')
    await check('identity', 'id && echo id-$?', 'id-0')
    # Accounts. A user owns its home, reaches no secrets and needs a password for su.
    await check('adduser', 'adduser -D -s /bin/sh ann && echo ann:secret | chpasswd 2>/dev/null && stat -c %U:%a /home/ann && '
                'grep -c "^ann:.6." /etc/shadow', 'ann:2755\r\n1')
    await check('su', "su - ann -c 'id -un; id -u; pwd; echo $HOME'", 'ann\r\n1000\r\n/home/ann\r\n/home/ann')
    await check('su_denied', "su ann -c 'cat /etc/shadow; echo x >/etc/passwd; rm -f /bin/busybox; kill -9 1; "
                "mount -t tmpfs x /mnt; ls /proc/1/fd' >/tmp/denied 2>&1; grep -c 'denied\\|not permitted' /tmp/denied", '6')
    await step('login', b'login ann\n', 'Password:', b'wrong\n', 'incorrect', 'login:', b'ann\n', 'Password:', b'secret\n',
               '$ ', b'id -un; echo mine >own; stat -c %U:%G own\n', 'ann\r\nann:ann\r\n', '$ ',
               b'su\n', 'Password:', b'secret\n', 'incorrect', '$ ',
               b'passwd\n', 'Old password:', b'secret\n', 'New password:', b'Other-9word\n', 'Retype password:', b'Other-9word\n',
               'changed', '$ ', b'exit\n')
    await step('login_changed', b'login ann\n', 'Password:', b'Other-9word\n', '$ ', b'exit\n')
    await check('deluser', 'deluser --remove-home ann && [ ! -e /home/ann ] && echo gone-$?', 'gone-0')
    await check('kill', '/bin/kill -0 $$ && echo alive-$?', 'alive-0')
    await check('pipeline', 'echo alphabet | grep alpha | tr a-z A-Z', 'ALPHABET')
    await check('redirect', 'echo one >/tmp/r; echo two >>/tmp/r; cat </tmp/r', 'one\r\ntwo')
    await check('stderr', "(echo error >&2) >/tmp/e 2>&1; cat /tmp/e", 'error')
    await check('ls', 'touch /tmp/x; ls /tmp | grep ^x$ >/tmp/out; cat /tmp/out', 'x')
    await check('variable', 'v=$(echo value); echo got-$v', 'got-value')
    await check('loop', 'f() { echo item-$1; }; for i in a b; do f $i; done', 'item-a\r\nitem-b')
    await check('wait', '(exit 7) & p=$!; wait $p; echo waited-$?', 'waited-7')
    await check('status', 'false; echo false-$?', 'false-1')
    await step('heredoc', b'cat <<END\nhello-$v\nEND\n', 'hello-value\r\n')
    await check('glob', 'touch /tmp/g1 /tmp/g2; echo /tmp/g*', '/tmp/g1 /tmp/g2')
    await check('cwd', 'cd /tmp && pwd', '/tmp')
    await check('subshell', '(cd /; exec /bin/echo nested); pwd', 'nested\r\n/tmp')
    await step('stop', b"sh -c 'echo ready-$$; exec sleep 60'\n", '\r\nready-', b'\x1a', 'Stopped')
    await step('jobs', b'jobs\n', 'Stopped')
    await step('bg', b'bg\n', 'sleep')
    await step('running', b'jobs\n', 'Running')
    await step('stop_again', b'fg\n', 'sleep', b'\x1a', 'Stopped')
    await step('fg', b'fg\n', 'sleep', b'\x03')
    await check('interrupt', 'echo signal-$?', 'signal-130')
    if shell == 'bash':
        await check('background', 'for ((i=0;i<200;i++)); do true & wait $! || break; done; echo ran-$i', 'ran-200')
        await check('version', 'echo bash-$BASH_VERSION', 'bash-5.2.37(1)-release')
        await check('options', '[[ -o history && -o emacs && ! -o histexpand && -z $HISTFILE ]] && echo options-$?', 'options-0')
        await check('array', 'a=(10 21); echo calc-$((a[1]*2))', 'calc-42')
        await check('wait_n', '(sleep 1; exit 6) & wait -n; echo result-$?', 'result-6')
        await check('disown', 'sleep 1 & disown && [ -z "$(jobs -p)" ] && echo removed-$?', 'removed-0')
        await step('read', b'read -p ready- line\n', '\r\nready-', b'input text\n', 'input text\r\n')
        await check('read_value', 'echo read-"$line"', 'read-input text')
        await check('int_trap', "trap 'echo caught-INT' INT; kill -INT $$", 'caught-INT')
        await check('exit_trap', "(trap 'echo caught-EXIT' EXIT; exit)", 'caught-EXIT')
    await step('respawn', b'exit\n')
    await check('fresh', 'echo fresh-${v-unset}', 'fresh-unset')


async def main(shell, timeout, selected=None, setup=(), timings=None):
    LOGS.mkdir(parents=True, exist_ok=True)
    path = LOGS / f'{shell}.log'
    kernel = 'ash' if shell == 'ash' else 'kernel'
    proc = await asyncio.create_subprocess_exec(
        *machine.command(['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72', '-nic', 'none',
        '-m', '1G', '-nographic', '-global', 'virtio-mmio.force-legacy=false',
        '-device', 'virtio-rng-device', '-kernel', f'build/{kernel}.elf']),
        stdin=asyncio.subprocess.PIPE, stdout=asyncio.subprocess.PIPE,
        stderr=asyncio.subprocess.STDOUT)
    try:
        with path.open('wb') as log:
            await suite(shell, proc, log, timeout, selected, setup, timings)
    except Exception as error:
        print(type(error).__name__, error)
        print('\n'.join(deque(path.read_text(errors='replace').splitlines(), 40)))
        return 1
    finally:
        if proc.returncode is None:
            proc.kill()
            await proc.communicate()
    return 0


if __name__ == '__main__':
    sys.exit(asyncio.run(main(sys.argv[1], int(sys.argv[2]))))
