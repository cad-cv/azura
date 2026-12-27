#!/bin/sh
# The dwl desktop of an EC2 instance, without a screen: wlroots draws into
# memory and wayvnc shows it on port 5900. Respawned by init, installed by
# scripts/aws-desktop.sh. Each new instance gets its own password and keys.
PATH=/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin
export PATH
dir=/var/lib/vnc run=/run/user/1000
umask 077
id=$(imds latest/meta-data/instance-id) || id=$(cat $dir/id 2>/dev/null)
if [ -z "$id" ] || [ "$id" != "$(cat $dir/id 2>/dev/null)" ] || [ ! -s $dir/config ]; then
    rm -rf $dir /root/vnc-login
    mkdir -p $dir
    password=$(head -c 12 /dev/urandom | base64 | tr '+/' 'xy')
    openssl req -x509 -newkey rsa:2048 -nodes -days 3650 -subj /CN=azura \
        -keyout $dir/tls.key -out $dir/tls.crt 2>/dev/null &&
    ssh-keygen -q -m pem -t rsa -b 2048 -N '' -C '' -f $dir/rsa.key || { sleep 10; exit 1; }
    cat >$dir/config <<END
enable_auth=true
username=azura
password=$password
private_key_file=$dir/tls.key
certificate_file=$dir/tls.crt
rsa_private_key_file=$dir/rsa.key
END
    echo "user azura password $password" >/root/vnc-login
    echo "$id" >$dir/id
    chown -R azura:azura $dir
    sync
fi

umask 022
mkdir -p $run
chmod 700 $run
chown azura:azura /run/user $run
rm -f $run/wayland-*
export WLR_BACKENDS=headless WLR_LIBINPUT_NO_DEVICES=1
su azura -c /usr/local/libexec/desktop/session &
tries=0
until [ -S $run/wayland-0 ] || [ $((tries += 1)) -gt 100 ]; do sleep 0.1; done
su azura -c "export XDG_RUNTIME_DIR=$run WAYLAND_DISPLAY=wayland-0
    wlr-randr --output HEADLESS-1 --custom-mode 1600x900
    exec wayvnc -C $dir/config 0.0.0.0 5900" >/var/log/wayvnc.log 2>&1
# Without the server the session is out of reach: start both again.
killall dwl 2>/dev/null
sleep 2
