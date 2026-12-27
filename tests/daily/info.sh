# Check process, memory, mount, clock and terminal data.
# Run in a fresh non-interactive instance of either shell.
set -e
cd /tmp
df -k >df.out
grep '^tmpfs .* /$' df.out
du -k df.out | grep 'df.out$'
free | grep '^Mem:'
uptime | grep 'load average'
ps | grep init
top -b -n1 >top.out
grep init top.out
[ "$(uname -a)" = "Azura virt 0.1 M10 aarch64 GNU/Linux" ]
[ "$(id -u):$(whoami):$(hostname)" = 0:root:virt ]
[ "$(date -d @0 '+%F %T %Z')" = "1970-01-01 00:00:00 UTC" ]
[ "$(date -d 2000-01-01 +%s)" = 946684800 ]
date -u
[ "$(env -u TZ date -d @0 +%Z)" = UTC ]
[ "$(nproc)" = 1 ]
mount | grep 'proc on /proc type proc'
mkdir mp
mount -t tmpfs tmpfs mp
echo ok >mp/x
[ "$(df -k /tmp/mp | awk 'NR==2 {print $2,$3,$4}')" = "131072 4 131068" ]
mv mp/x moved
[ "$(df -k /tmp/mp | awk 'NR==2 {print $3,$4}')" = "0 131072" ]
[ "$(cat moved)" = ok ] && [ ! -e mp/x ] || exit 1
umount mp
mount -t proc proc mp
grep MemTotal mp/meminfo
umount mp
stty -a | grep 'rows 24; columns 80'
env | grep '^USER=root$'
sync
