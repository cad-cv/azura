# Exercise a pathname socket with independent shell background jobs.
# Check the BusyBox long listing before allowing the client to run.
/bin/sockpath server &
server=$!
while [ ! -f /tmp/listening ]; do sleep 0.01; done
ls -l /tmp/unix.sock | grep '^s' >/dev/null
/bin/sockpath client &
client=$!
wait "$client"
wait "$server"
rm /tmp/listening /tmp/unix.sock
