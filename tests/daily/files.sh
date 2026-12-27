# Exercise pathname limits and metadata through BusyBox.
# Use a private scratch tree to avoid touching other scenarios.
set -e
d=$(mktemp -d /tmp/files.XXXXXX)
cd "$d"
mkdir -p a/b
echo first >a/b/f
chmod 640 a/b/f
touch -t 200001010000 a/b/f
ls -l a/b/f | grep '^-rw-r----- '
[ "$(stat -c '%a %Y %s' a/b/f)" = '640 946684800 6' ]
ln a/b/f hard
ln -s b/f a/link
[ "$(readlink a/link)" = b/f ]
[ "$(stat -c %h hard)" = 2 ]
cp -a a copy
[ "$(cat copy/link)" = first ]
[ "$(stat -c %a copy/b/f)" = 640 ]
echo old >dest
mv hard dest
exec 3<dest
rm dest
[ "$(cat <&3)" = first ]
exec 3<&-
if mv a a/b/new 2>err; then exit 1; fi
grep 'Invalid argument' err
mkdir many
for i in $(seq 1000); do : >many/$i; done
[ "$(ls many | wc -l)" -eq 1000 ]
p=deep
for i in $(seq 49); do p=$p/d; done
mkdir -p "$p"
name=$(printf '%0255d' 0)
touch "$p/$name"
if touch "$p/${name}x" 2>err; then exit 1; fi
grep 'Filename too long\|File name too long' err
cd /
rm -r "$d"
[ ! -e "$d" ]
