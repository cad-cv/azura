#!/bin/sh
# SSH server of the EC2 image, installed as /usr/libexec/instance and started
# by init. A new instance gets its own host keys and the public key that was
# chosen at launch. An image made from an instance is a new instance again.
PATH=/usr/sbin:/usr/bin:/sbin:/bin
export PATH
umask 022
ssh=/etc/ssh state=/var/lib/instance-id
mkdir -p /var/lib /var/empty "$ssh/authorized_keys"
chmod 755 /var/empty

# Without the service this takes 30 s, then the keys of the last start are used.
id=$(imds latest/meta-data/instance-id) || id=
[ -z "$id" ] || { name=$(imds latest/meta-data/local-hostname) && hostname "${name%%.*}"; }
if [ -n "$id" ] && [ "$id" != "$(cat $state 2>/dev/null)" ]; then
    rm -f $ssh/ssh_host_*
    key=$(imds latest/meta-data/public-keys/0/openssh-key)
    case $? in
    0)
        echo "$key" | grep -E '^(ssh-|ecdsa-|sk-)[^ ]+ [A-Za-z0-9+/=]+' >$ssh/authorized_keys/.new
        mv $ssh/authorized_keys/.new $ssh/authorized_keys/root ;;
    2)
        echo "[instance] launched without a key pair, nobody can log in by SSH"
        rm -f $ssh/authorized_keys/root ;;
    *) id= ;; # ask again at the next start
    esac
fi

for type in ed25519 ecdsa; do
    file=$ssh/ssh_host_${type}_key
    [ -s $file ] && [ -s $file.pub ] && continue
    rm -f $ssh/.new $ssh/.new.pub
    ssh-keygen -q -t $type -N '' -C '' -f $ssh/.new && mv $ssh/.new.pub $file.pub && mv $ssh/.new $file
    # Whoever reads the console can compare them before the first login.
    echo "[instance] SSH host key $(ssh-keygen -lf $file.pub)"
done
sync
if [ -n "$id" ]; then
    echo "$id" >$state.new && mv $state.new $state
    sync
fi
# There is no syslogd. The console would lose the boot messages to port scans.
log=/var/log/sshd.log
mkdir -p /var/log
[ "$(wc -c 2>/dev/null <$log || echo 0)" -lt 1000000 ] || mv $log $log.old
exec /usr/sbin/sshd -D -E $log
