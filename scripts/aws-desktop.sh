#!/bin/bash
# Turn a running instance of the EC2 image into the dwl desktop with VNC on port
# 5900: the packages and dwl of user/desktop, then user/aws/desktop.sh. The root
# volume needs 8 GiB. RICE=1 gives it the look of user/rice.
# Usage: aws-desktop.sh ssh-options... root@address
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
mkdir "$work/desktop"
PYTHONDONTWRITEBYTECODE=1 python3 -c '
import shutil, sys
from pathlib import Path
sys.path.insert(0, "scripts")
import desktop
out = Path(sys.argv[1])
for name in desktop.SOURCES:
    shutil.copy(desktop.fetch(name), out / name)
desktop.wallpaper(out / "wallpaper.png")
' "$work/desktop"
cp user/desktop/* user/aws/desktop.sh "$work/desktop/"
case ${RICE:-0} in 0) ;; *) cp user/rice/* "$work/desktop/" ;; esac
tar -C "$work" --owner=0 --group=0 -cf - desktop | ssh "$@" 'tar -xf - -C /'
ssh "$@" 'set -e
apk=/sbin/apk.static; [ -x $apk ] || apk=apk
$apk --no-progress update
$apk --no-progress add wayvnc wlr-randr openssl
install -m 755 /desktop/desktop.sh /usr/libexec/desktop-vnc
[ -x /sbin/apk.static ] || ln -s "$(command -v apk)" /sbin/apk.static
sh /desktop/install.sh
# The entries for a graphics card give way to the one without.
sed -i "/^\(dv\|se\|de\):/d" /etc/inittab
echo "vd:2345:respawn:/usr/libexec/desktop-vnc" >>/etc/inittab
sync'
