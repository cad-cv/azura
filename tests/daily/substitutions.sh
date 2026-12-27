# Check 500 successive subshells.
# The loop carries the result across forks.
set -e
i=0
while [ "$i" -lt 500 ]; do i=$(echo $((i+1))); done
[ "$i" = 500 ]
