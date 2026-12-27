# Production serial networking smoke test. Every service runs on this host
# or in the guest. Use the real boot lease and live BusyBox applets.
import asyncio
import hashlib
import machine
import network
import sys


async def console(fallback):
    command = ['qemu-system-aarch64', '-M', 'virt,gic-version=2', '-cpu', 'cortex-a72',
               '-m', '1G', '-nographic', '-monitor', 'none', '-serial', 'stdio',
               '-global', 'virtio-mmio.force-legacy=false', '-device', 'virtio-rng-device',
               '-kernel', 'build/kernel.elf'] + network.ARGS
    if fallback:
        command[command.index('-netdev') + 1] = 'user,id=n0,ipv4=off'
    async with network.services():
        proc = await asyncio.create_subprocess_exec(*machine.command(command), stdin=asyncio.subprocess.PIPE,
                                                    stdout=asyncio.subprocess.PIPE,
                                                    stderr=asyncio.subprocess.STDOUT)

        async def step(cmd, *expected):
            if cmd:
                proc.stdin.write(cmd.encode() + b'\n')
            output = (await proc.stdout.readuntil(b'# ')).decode(errors='replace')
            print(output, flush=True)
            for marker in expected:
                assert marker in output, marker

        try:
            await step('', 'Azura')
            if fallback:
                await step('sleep 5; dmesg', 'eth0 static ip=10.0.2.15 gw=10.0.2.2 dns=10.0.2.3')
                await step('ifconfig eth0', 'inet addr:10.0.2.15')
                return
            await step('dmesg', 'eth0 DHCP ip=10.0.2.15 gw=10.0.2.2 dns=10.0.2.3')
            await step('cat /etc/resolv.conf', 'nameserver 10.0.2.3')
            await step('ifconfig', 'inet addr:10.0.2.15', '127.0.0.1')
            await step('route -n', '10.0.2.2', 'eth0')
            await step('ip addr show dev eth0', 'MTU:1500')
            await step('ping -c 1 10.0.2.2', '1 packets received')
            await step('ping -c 1 -I eth0 -s 3000 10.0.2.2', '3008 bytes', '1 packets received')
            await step('wget -O - http://gateway.test:19081/ | sha256sum',
                       hashlib.sha256(b'offline\n').hexdigest())
            await step('echo network | nc 10.0.2.2 19080', '\nnetwork\r')
            await step('nslookup gateway.test 10.0.2.3', 'Address 1: 10.0.2.2')
            await step('httpd -p 8080 && netstat -ant', '0.0.0.0:8080', 'LISTEN')
            await step('cat /proc/net/arp', '10.0.2.2 0x1 0x2')
            await step('nc -l -p 18088 >/tmp/rx &')
            # Connect once the job listens (bound but CLOSE is too early), read once it exits.
            await step("until netstat -ltn | grep ':18088 .*LISTEN'; do sleep 0.1; done",
                       '0.0.0.0:18088')
            await step('echo inbound | nc 127.0.0.1 18088; wait; cat /tmp/rx', '\ninbound\r')
        finally:
            if proc.returncode is None:
                proc.kill()
            await proc.wait()


fallback = '--fallback' in sys.argv
asyncio.run(asyncio.wait_for(console(fallback), 30))
print('PASS netfallback' if fallback else 'PASS netconsole')
