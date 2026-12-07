#!/system/bin/sh
# KernelSU boot script (installed as /data/adb/service.d/mali-g2-recover.sh by install-bootrecover.sh).
# Makes the tablet reachable again without a person after a hang or reboot:
#  - adb over TCP on 5555 (the PC reaches it through Tailscale);
#  - a kernel soft lockup, hung task or RCU stall panics, and a panic reboots after 10 s, so a
#    hard hang turns into a reboot instead of a frozen tablet.
# It also keeps the last boot's pstore and kernel log under /data/local/tmp/mali-g2/boot/.
# Remove it with: su -c rm /data/adb/service.d/mali-g2-recover.sh
log=/data/local/tmp/mali-g2/boot
mkdir -p $log
n=$(date +%Y%m%d-%H%M%S)
{
  echo "boot $n reason=$(getprop sys.boot.reason) bootreason=$(getprop ro.boot.bootreason)"
  ls -la /sys/fs/pstore 2>&1
} > $log/$n.txt
cp /sys/fs/pstore/* $log/ 2>/dev/null && for f in $log/console-ramoops* $log/dmesg-ramoops*; do
  [ -f "$f" ] && mv "$f" "$log/$n-$(basename $f)"; done

echo 1 > /proc/sys/kernel/softlockup_panic 2>/dev/null
echo 1 > /proc/sys/kernel/hung_task_panic 2>/dev/null
echo 120 > /proc/sys/kernel/hung_task_timeout_secs 2>/dev/null
echo 1 > /proc/sys/kernel/panic_on_rcu_stall 2>/dev/null
echo 10 > /proc/sys/kernel/panic 2>/dev/null

# Wait for boot, then turn on adb over TCP.
until [ "$(getprop sys.boot_completed)" = 1 ]; do sleep 5; done
setprop persist.adb.tcp.port 5555
setprop service.adb.tcp.port 5555
stop adbd; sleep 1; start adbd
echo "adb tcp $(getprop service.adb.tcp.port) at $(date +%T)" >> $log/$n.txt
