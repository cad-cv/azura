# Force 200 complete two-process pipelines.
# Check every consumer exit code.
set -e
for i in $(seq 200); do echo "$i" | grep -qx "$i"; done
