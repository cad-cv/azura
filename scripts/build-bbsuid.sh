#!/bin/sh
# Build the account tools as a second BusyBox that is installed set-user-ID root.
# FEATURE_SUID drops root in every applet except login, su and passwd.
. ./scripts/userland-common.sh
mkdir -p build/bbsuid
name=busybox-1.37.0.tar.bz2
test -f build/bbsuid/$name || test ! -f build/busybox/$name || cp build/busybox/$name build/bbsuid/
prepare bbsuid $name \
    3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4 \
    busybox/busybox_1.37.0.orig.tar.bz2

uapi include
# Both edits are explained in build-busybox.sh.
sed -i "s/find \. -type d ! .*-prune ')'; }/find . -type d | grep -v '\/\\\\.'; }/" scripts/gen_build_files.sh
grep -qF "find . -type d | grep -v '/\.'; }" scripts/gen_build_files.sh
sed -i "s/\*BB_GLOBAL_CONST ptr_to_globals;/\*ptr_to_globals;/" include/libbb.h
bbmake() {
    make -s CC="$CC" AR="$AR" LD=ld.lld NM=llvm-nm STRIP=llvm-strip HOSTCC=cc "$@"
}
bbmake defconfig > "$out/configure.log"
# musl has crypt with SHA-512. BusyBox's own aborts on a locked "*" entry.
applets="LOGIN SU PASSWD ADDUSER ADDGROUP DELUSER DELGROUP CHPASSWD GROUPS"
features="FEATURE_SUID FEATURE_SHADOWPASSWDS FEATURE_ADDUSER_TO_GROUP
FEATURE_DEL_USER_FROM_GROUP FEATURE_CHECK_NAMES FEATURE_SU_CHECKS_SHELLS STATIC LFS SHOW_USAGE LONG_OPTS"
sed -i 's/^CONFIG_\(.*\)=y$/# CONFIG_\1 is not set/' .config
for option in $applets $features; do
    echo "s/^# CONFIG_${option} is not set$/CONFIG_${option}=y/"
done | sed -i -f - .config
yes '' | bbmake oldconfig >> "$out/configure.log"
sed -i 's/^CONFIG_LAST_ID=0$/CONFIG_LAST_ID=60000/; s/^CONFIG_FIRST_SYSTEM_ID=0$/CONFIG_FIRST_SYSTEM_ID=100/
s/^CONFIG_LAST_SYSTEM_ID=0$/CONFIG_LAST_SYSTEM_ID=999/
s/^CONFIG_FEATURE_DEFAULT_PASSWD_ALGO=.*/CONFIG_FEATURE_DEFAULT_PASSWD_ALGO="sha512"/' .config
for option in $applets FEATURE_SUID FEATURE_SHADOWPASSWDS FEATURE_CHECK_NAMES; do
    grep -qx "CONFIG_$option=y" .config || { echo "Missing $option" >&2; exit 1; }
done
grep -E '_ID=|PASSWD_ALGO' .config
bbmake -j"${JOBS:-6}" busybox
bbmake busybox.links
cp busybox "$out/busybox"
