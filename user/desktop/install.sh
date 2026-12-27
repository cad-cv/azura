#!/bin/sh
# Runs once inside the guest, from /desktop on a new disk: packages, dwl from
# source, the user azura and the session. scripts/desktop.py starts it and
# looks for the last line.
set -e
export PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
cd /desktop
apk() { /sbin/apk.static --no-progress "$@"; }
tries=0
until apk update; do [ $((tries += 1)) -lt 10 ]; sleep 2; done
apk add foot eudev seatd swaybg wmenu grim wlr-randr btop cmatrix fastfetch bash \
    dwm st dmenu cage xwayland xsetroot xprop xwallpaper font-dejavu \
    font-jetbrains-mono-nerd adwaita-icon-theme xkeyboard-config
apk add --virtual .dwl-build gcc make musl-dev pkgconf wlroots-dev wayland-dev wayland-protocols \
    libinput-dev libxkbcommon-dev pixman-dev fcft-dev tllist-dev
# The libraries themselves have to stay when the build packages leave.
apk add wlroots libinput libxkbcommon pixman fcft
tar xzf dwl.tar.gz
cd dwl
patch -p1 <../bar.patch
[ ! -e ../rice.patch ] || patch -p1 <../rice.patch
cp ../config.h config.h
# Without input devices, as with VNC alone on a headless output, dwl would never
# tell its clients that there is a keyboard and a pointer.
sed -i 's/^\tkb_group = createkeyboardgroup();$/&\n\twlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_KEYBOARD);/' dwl.c
grep -q 'wlr_seat_set_capabilities(seat, WL_SEAT_CAPABILITY_POINTER |' dwl.c
make -s PREFIX=/usr/local dwl
install -Dm755 dwl /usr/local/bin/dwl
cd ..
apk del .dwl-build
mkdir -p /usr/local/libexec/desktop /usr/local/share/desktop /etc/xdg/foot
for f in devices display session status xsession xstart start; do install -m755 $f /usr/local/libexec/desktop/$f; done
install -m644 wallpaper.png /usr/local/share/desktop/wallpaper.png
install -m644 foot.ini /etc/xdg/foot/foot.ini
id azura 2>/dev/null || adduser -D -s /bin/bash -g Azura azura
mkdir -p /home/azura/.config/btop
install -m644 btop.conf /home/azura/.config/btop/btop.conf
[ ! -e rice.sh ] || sh rice.sh
chown -R azura:azura /home/azura
for g in seat video input; do addgroup azura $g; done
dwm -v 2>&1 | grep '^dwm-6'
# Also shows that no library went away with the build packages.
dwl -v 2>&1 | grep '^dwl 0.7'
grep -q libexec/desktop /etc/inittab || cat inittab >>/etc/inittab
cd /
rm -r /desktop
sync
echo '[desktop] result: good'
