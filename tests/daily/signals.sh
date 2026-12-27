# Drive signal delivery and wait statuses from a noninteractive shell.
# Use a separate shell for the orphan so the caller can inspect adoption.
set -e
trap 'echo EXIT >/tmp/trapped' EXIT
trap 'caught=INT' INT
trap 'caught=TERM' TERM
kill -INT $$
[ "$caught" = INT ]
kill -TERM $$
[ "$caught" = TERM ]
sleep 60 &
pid=$!
kill -STOP "$pid"
sleep 1
grep '^State:.*T' /proc/$pid/status
kill -CONT "$pid"
sleep 1
grep '^State:.*S' /proc/$pid/status
status=0
killall sleep
wait "$pid" || status=$?
[ "$status" = 143 ]
sleep 60 &
pid=$!
(sleep 1; kill -KILL "$pid") &
wait "$pid" || status=$?
[ "$status" = 137 ]
wait
"$1" -c 'sleep 60 </dev/null >/dev/null 2>&1 & echo $!' >/tmp/orphan
pid=$(cat /tmp/orphan)
grep '^PPid:[[:space:]]*1$' /proc/$pid/status
kill "$pid"
