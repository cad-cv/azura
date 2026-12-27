# Verify text transformations and patch application.
# All comparisons use a dedicated scratch directory.
set -e
mkdir /tmp/text
cd /tmp/text
printf 'a 2\nb 10\na 2\n' >f
[ "$(sort -nruk2 f)" = "$(printf 'b 10\na 2')" ]
[ "$(sort f | uniq -c | awk '{print $1}' | tr -d '\n')" = 21 ]
[ "$(cut -d' ' -f1 f | tr a-z A-Z | tee copy | wc -l)" -eq 3 ]
[ "$(head -2 copy | tail -1)" = B ]
[ "$(sed -n '2s/b/c/p' f)" = 'c 10' ]
cp f old
sed -i 's/a/A/g' f
[ "$(awk 'BEGIN{s=0}{a[$1]+=$2;s+=$2}END{printf "%d:%d",a["A"],s}' f)" = 4:14 ]
diff -u old f >delta || [ $? = 1 ]
patch old <delta
cmp old f
[ "$(grep -ivc b f)" = 2 ]
[ "$(grep -r '^B' copy)" = B ]
[ "$(printf 'x y z' | xargs -n2 echo)" = "$(printf 'x y\nz')" ]
[ "$(echo x | xargs -I@ echo a@)" = ax ]
cp f 'two words'
[ "$(find . -name 'two*' -type f -mtime 0 -size +1c -exec test -s '{}' ';' -print0 | xargs -0 cat)" = "$(cat f)" ]
tail -f f >follow &
pid=$!
sleep 1
kill "$pid"
wait "$pid" || [ $? = 143 ]
cmp f follow
