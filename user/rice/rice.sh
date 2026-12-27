#!/bin/sh
# The rest of the look of make run-wayland RICE=1. user/desktop/install.sh runs
# it inside the guest, where the files of user/rice lie over those of user/desktop.
set -e
/sbin/apk.static --no-progress add fuzzel helix helix-tree-sitter-vendor yazi cbonsai
mkdir -p /etc/xdg/fuzzel
install -m644 logo.txt /usr/local/share/desktop/logo.txt
install -m644 fuzzel.ini /etc/xdg/fuzzel/fuzzel.ini
conf=/home/azura/.config
mkdir -p $conf/btop/themes $conf/fastfetch $conf/helix/themes
install -m644 azura.theme $conf/btop/themes/azura.theme
install -m644 fastfetch.jsonc $conf/fastfetch/config.jsonc
install -m644 helix.toml $conf/helix/themes/azura.toml
printf 'theme = "azura"\n[editor]\ncursorline = true\ntrue-color = true\n' >$conf/helix/config.toml
install -m644 bashrc.azura /home/azura/.bashrc
echo azura >/etc/hostname
sed -i 's|^dv:|hn:2345:wait:/bin/hostname -F /etc/hostname\n&|' inittab
