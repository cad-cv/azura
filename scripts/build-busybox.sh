#!/bin/sh
# Build the static BusyBox applet set for the M11 initramfs.
# Run via make busybox, optionally setting JOBS.
. ./scripts/userland-common.sh
prepare busybox busybox-1.37.0.tar.bz2 \
    3311dff32e746499f4df0d5df04d7eb396382d7e108bb9250e7b519b837043a4 \
    busybox/busybox_1.37.0.orig.tar.bz2

uapi include
# The find in our own guest has neither ! nor -prune. Without this list no
# Config.in is generated and defconfig fails.
sed -i "s/find \. -type d ! .*-prune ')'; }/find . -type d | grep -v '\/\\\\.'; }/" scripts/gen_build_files.sh
grep -qF "find . -type d | grep -v '/\.'; }" scripts/gen_build_files.sh
# Keep BusyBox configuration, registration and usage directives.
sed -i '\|^//|!d' networking/ip.c
cp "$out/../../include/kernel/netctl.h" include/netctl.h
cat "$out/../../user/ip.c" >> networking/ip.c
# Keep the plain HTTP implementation and pass HTTPS to our verified TLS client.
sed -i '/^int wget_main(.*)$/ { n; a\
    for (int arg = 1; arg < argc; arg++) if (!strncmp(argv[arg], "https://", 8)) { execv("/bin/httpsget", argv); bb_perror_msg_and_die("httpsget"); }
}' networking/wget.c
grep -q '/bin/httpsget' networking/wget.c
# Clang can reuse the pre-initialization value when this pointer is const.
sed -i "s/\*BB_GLOBAL_CONST ptr_to_globals;/\*ptr_to_globals;/" include/libbb.h
bbmake() {
    make -s CC="$CC" AR="$AR" LD=ld.lld NM=llvm-nm STRIP=llvm-strip HOSTCC=cc "$@"
}
bbmake defconfig > "$out/configure.log"
# Without FEATURE_PREFER_APPLETS find, xargs and env run what PATH selects.
# Keep defconfig's numeric/string tunables and only the selected booleans.
applets="BUSYBOX IFCONFIG IP ROUTE PING NC WGET NSLOOKUP NETSTAT TELNET HTTPD ASH LS CAT CP MV RM MKDIR LN CHMOD STAT TOUCH ECHO SLEEP GREP SED AWK
SORT HEAD TAIL WC TR CUT FIND XARGS KILL TEST TEST1 TEST2 ENV ID UNAME TTY
PS TOP FLOCK DMESG STTY TRUE FALSE DATE PRINTF PWD UNIQ EGREP TEE DIFF PATCH TAR GZIP GUNZIP ZCAT BZIP2 BUNZIP2 CPIO MOUNT UMOUNT DF DU FREE UPTIME KILLALL WHOAMI CHOWN CHGRP READLINK REALPATH RMDIR BASENAME DIRNAME OD HEXDUMP MD5SUM SHA1SUM SHA256SUM BASE64 EXPR SEQ USLEEP YES WHICH HOSTNAME MKTEMP SYNC VI LESS MORE RESET CLEAR NPROC DD CMP CHROOT ADD_SHELL REMOVE_SHELL MKSWAP SWAPON SWAPOFF"
features="FEATURE_INSTALLER FEATURE_SWAPON_PRI FEATURE_IPV6 FEATURE_IFCONFIG_STATUS FEATURE_FANCY_PING NC_SERVER NC_EXTRA FEATURE_IP_ADDRESS FEATURE_IP_LINK FEATURE_IP_ROUTE FEATURE_FIND_MTIME FEATURE_FIND_SIZE FEATURE_XARGS_SUPPORT_REPL_STR FEATURE_TAR_CREATE FEATURE_SEAMLESS_GZ FEATURE_SEAMLESS_BZ2 FEATURE_CPIO_O FEATURE_GZIP_LEVELS FEATURE_VI_COLON FEATURE_VI_SEARCH FEATURE_VI_YANKMARK FEATURE_VI_UNDO FEATURE_VI_WIN_RESIZE FEATURE_VI_USE_SIGNALS FEATURE_VI_SETOPTS FEATURE_TOUCH_SUSV3 FEATURE_TOUCH_NODEREF FEATURE_DATE_ISOFMT FEATURE_READLINK_FOLLOW FEATURE_MOUNT_FLAGS FEATURE_KILL_REMOVED FEATURE_TOP_CPU_USAGE_PERCENTAGE FEATURE_TOP_CPU_GLOBAL_PERCENTS FEATURE_TOP_SMP_CPU FEATURE_TOP_INTERACTIVE STATIC DESKTOP LFS SHOW_USAGE LONG_OPTS
SH_IS_ASH BASH_IS_NONE SHELL_ASH ASH_JOB_CONTROL ASH_ALIAS ASH_ECHO ASH_TEST
ASH_PRINTF ASH_EXPAND_PRMT ASH_GETOPTS FEATURE_SH_MATH FEATURE_EDITING
FEATURE_TAB_COMPLETION FEATURE_LS_FILETYPES FEATURE_LS_FOLLOWLINKS
FEATURE_LS_RECURSIVE FEATURE_LS_SORTFILES FEATURE_LS_TIMESTAMPS
FEATURE_LS_USERNAME FEATURE_STAT_FORMAT FEATURE_FANCY_ECHO FEATURE_FANCY_SLEEP FLOAT_DURATION
FEATURE_FANCY_HEAD FEATURE_FANCY_TAIL FEATURE_SORT_BIG FEATURE_GREP_CONTEXT
FEATURE_FIND_TYPE FEATURE_FIND_EXEC FEATURE_FIND_PRINT0
FEATURE_XARGS_SUPPORT_ZERO_TERM FEATURE_XARGS_SUPPORT_QUOTES FEATURE_TEST_64"
sed -i 's/^CONFIG_\(.*\)=y$/# CONFIG_\1 is not set/' .config
for option in $applets $features; do
    echo "s/^# CONFIG_${option} is not set$/CONFIG_${option}=y/"
done | sed -i -f - .config
yes '' | bbmake oldconfig >> "$out/configure.log"
for option in $applets STATIC FLOAT_DURATION FEATURE_INSTALLER; do
    grep -qx "CONFIG_$option=y" .config || { echo "Missing $option" >&2; exit 1; }
done
bbmake -j"${JOBS:-6}" busybox
cp busybox "$out/busybox"
bbmake busybox.links
