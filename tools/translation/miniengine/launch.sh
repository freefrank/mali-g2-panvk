set -eu
u=$(id -u)
test "$u" = 10328
FS=$PWD/linuxfs
W=$FS/tmp/q577
P=$(dirname "$(echo "$PWD"/addons/proot/*/libproot.so)")
test -f "$P/libproot.so"
mkdir -p -m 700 "$W/shm" "$W/runtime" "$W/proot-tmp"
export PROOT_LOADER="$P/libproot-loader.so" PROOT_TMP_DIR="$W/proot-tmp"
exec "$P/libproot.so" --kill-on-exit -i "$u:$u" -r "$FS" -w /tmp/q577 \
 -b /dev -b /proc -b /sys -b "$W/shm:/dev/shm" -b /dev/urandom:/dev/random \
 -b /proc/self/fd:/dev/fd /usr/bin/env -i HOME=/root USER=droiddeck LOGNAME=droiddeck \
 LANG=C.UTF-8 XDG_RUNTIME_DIR=/tmp/q577/runtime PATH=/usr/local/bin:/usr/bin:/bin /bin/sh ./wine.sh "$@"
