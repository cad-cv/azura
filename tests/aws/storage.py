# A root file system of 20 TiB. Its journal and one of its files lie beyond the
# first 2^32 blocks, so what the guest adds to that file goes there as well.
# Then the guest is killed while it frees a file of 1 TB, which takes many
# transactions, and the kernel has to finish that without the help of e2fsck.
import os
from pathlib import Path
import re
import subprocess as sp
import sys
import tempfile
import time

from guest import Guest, finish

FAR = 4600000000  # a block
FORMS = {'groups': '^meta_bg', 'meta': 'meta_bg'}


def debugfs(image, *commands):
    done = sp.run(['debugfs', '-w', '-f', '/dev/stdin', image], input='\n'.join(commands) + '\n', text=True,
                  stdout=sp.PIPE, stderr=sp.STDOUT, check=True)
    return done.stdout


def make(image, tree, form):
    with image.open('wb') as f:
        f.truncate(20 << 40)
    sp.run(['mkfs.ext4', '-qF', '-b4096', '-O', f'64bit,^metadata_csum,^resize_inode,{FORMS[form]},extent,flex_bg,^orphan_file,uninit_bg',
            '-E', 'lazy_itable_init=1,lazy_journal_init=1,root_owner=0:0', '-J', 'size=64,location=18T', '-i', '1048576',
            '-d', tree, image], check=True)
    debugfs(image, 'write /dev/null far', f'setb {FAR}', 'extent_open far', f'insert_node 0 1 {FAR}', 'extent_close',
            'set_inode_field far size 4096', 'set_inode_field far blocks 8')
    sp.run(['e2fsck', '-fy', image], stdout=sp.DEVNULL, stderr=sp.DEVNULL)  # counts the block that setb took
    clean(image)


def clean(image):
    done = sp.run(['e2fsck', '-fn', image], stdout=sp.PIPE, stderr=sp.STDOUT, text=True, env=dict(os.environ, LC_ALL='C'))
    # Holes in random order leave trees with room, as in Linux. That is a hint, no error.
    report = [line for line in done.stdout.splitlines() if line and not line.endswith('could be narrower.  Optimize? no')]
    assert not done.returncode and all(line.startswith(('e2fsck ', 'Pass ', f'{image}: ')) for line in report), done.stdout


def guest(image, line='root=/dev/nvme0n1'):
    return Guest('-drive', f'file={image},if=none,format=raw,id=d0,discard=unmap', '-device', 'nvme,drive=d0,serial=vol',
                 memory='2G', line='loglevel=7 ' + line)


def survive(image, command, delay, size):
    """Lose power in the middle of a command, then let the kernel recover."""
    with guest(image) as g:
        g.read()
        assert 'huge ok' in g.command('huge reserve /big 1000')
        g.command('sync')
        g.proc.stdin.write((command + '\n').encode())
        g.proc.stdin.flush()
        time.sleep(delay)
    with guest(image, 'root=/dev/none') as g:  # ends in the shell of the boot archive
        g.read()
        out = g.command('mkdir -p /m; mount -t ext4 /dev/nvme0n1 /m && dmesg | tail -n 8; ls -l /m/big; umount /m && echo unmounted')
        assert 'journal recovered' in out and '\nunmounted\n' in out, out
        found = re.search(r'(\d+) \S+ +\d+ +\S+ +/m/big', out)
        # The command may have come too late to count.
        assert (int(found[1]) if found else None) in (size, 1000 << 30), out
        done = (int(found[1]) if found else None) == size
    clean(image)
    return done


def main():
    start, hits = time.monotonic(), []
    with tempfile.TemporaryDirectory(dir='/dev/shm') as tmp:
        tmp = Path(tmp)
        tree = tmp / 'tree'
        tree.mkdir()
        sp.run('cpio --quiet -id && rm init sbin/e2fsck && rmdir newroot; mkdir -p tmp run dev proc sys mnt', shell=True, check=True, cwd=tree,
               stdin=open('build/console.cpio', 'rb'))
        sp.run(['cp', 'build/aws/huge', tree / 'bin'], check=True)
        for form in FORMS:
            image = tmp / form
            make(image, tree, form)
            with guest(image) as g:
                boot = g.read()
                assert f'ext4 blocks={5 << 30}' in boot and 'ext4 root rw' in boot, boot
                assert 'huge ok' in g.command('huge comb /far 9001')
                assert 'huge ok' in g.command('huge comb /near 4000; mkdir /d; for i in 1 2 3; do echo $i >/d/$i; done')
                g.off()
            clean(image)
            low, high = (re.findall(r'\(\d+(?:-\d+)?\):(\d+)', debugfs(image, f'ex /{n}', f'stat /{n}')) for n in ('near', 'far'))
            assert len(high) > 4000 and all(int(block) >= FAR for block in high) and int(low[0]) < 1 << 32, (low[:5], high[:5])
            with guest(image) as g:
                g.read()
                assert 'huge ok' in g.command('huge comb /far 9001 check')
                g.command('rm /near /far')
                g.off()
            clean(image)
            cases = [('huge cut /big 5', .5, 5 << 30), ('rm /big', .4, None)]
            hits += [survive(image, *case) for case in cases[:1 if form == 'meta' else 2]]
            image.unlink()
    assert any(hits), 'every power loss came before its operation'
    finish('aws_storage', start)


if __name__ == '__main__':
    sys.exit(main())
