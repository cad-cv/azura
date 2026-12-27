# Archive metadata and stream round trips.
# Verify known abc digests independently of decompression.
set -e
mkdir -p /tmp/ar/src/sub
cd /tmp/ar
printf abc >src/f
chmod 751 src/f
ln src/f src/h
ln -s f src/l
tar cf a.tar src
tar tf a.tar | sort >list
[ "$(cat list)" = "$(printf 'src/\nsrc/f\nsrc/h\nsrc/l\nsrc/sub/')" ]
mkdir out
(cd out && tar xf ../a.tar)
[ "$(stat -c '%a:%h' out/src/f)" = 751:2 ]
[ "$(readlink out/src/l)" = f ]
[ -d out/src/sub ]
tar cf - src | gzip | gunzip | (cd out && tar xf -)
cmp src/f out/src/f
dd if=/dev/zero of=data bs=65536 count=80
for level in -1 -9; do
 gzip "$level" -c data >data.gz
 zcat data.gz | cmp - data
done
echo src/f | cpio -o -H newc >a.cpio
rm out/src/f
(cd out && cpio -i <../a.cpio)
cmp src/f out/src/f
cd src
bzip2 -c f | bunzip2 | cmp - f
[ "$(md5sum f)" = '900150983cd24fb0d6963f7d28e17f72  f' ]
[ "$(sha1sum f)" = 'a9993e364706816aba3e25717850c26c9cd0d89d  f' ]
[ "$(sha256sum f)" = 'ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad  f' ]
base64 f | base64 -d | cmp - f
od -b f | grep '141 142 143'
hexdump -C f | grep '61 62 63'
