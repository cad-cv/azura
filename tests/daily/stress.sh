# Exercise command expansion, long pipelines and job bookkeeping.
# The archive packer expands the literal pipeline and heredoc fixtures.
set -e
echo long @PIPE@ | grep -qx long
wc -c >/tmp/count <<END
@DATA@
END
[ "$(cat /tmp/count)" -eq 102400 ]
i=0
while [ "$i" -lt 4000 ]; do i=$((i+1)); done
[ "$i" = 4000 ]
recur() {
 if [ "$1" = 0 ]; then echo done; else recur "$(($1-1))"; fi
}
[ "$(recur 200)" = done ]
for i in $(seq 64); do echo "$i" >>/tmp/jobs & done
wait
[ "$(sort -n /tmp/jobs)" = "$(seq 64)" ]
