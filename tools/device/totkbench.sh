#!/system/bin/sh
# Unattended TOTKDroid benchmark: starts the game past the start screen (LARECOMP_NO_LAUNCHER=1),
# which loads the latest save, waits, samples for a while, then stops the app.
#
# Run it detached so a dropped link cannot leave the game running:
#   adb shell "su -c 'setsid nohup sh /data/local/tmp/mali-g2/totkbench.sh <tag> ... > /dev/null 2>&1 &'"
# Runs as root (the watchdog reads /proc/xgpu). usage: su -c sh /data/local/tmp/mali-g2/totkbench.sh <tag> [warmup_s] [sample_s] [extra env]
#   tag "vendor" runs the system driver; any other tag loads drv/<tag>/libvulkan_panfrost.so, copied
#   into the app's private files/drivers/bench-<tag>/ (root, app uid and SELinux label).
#   extra env: comma separated LARECOMP_* switches passed through the launch intent.
# Output: /storage/emulated/0/Download/panvk-totk/<tag>-<n>.log (the runtime log) and a summary
# line on stdout: tag, run, fps samples after warmup (mean, min), GPU frequency samples (mean MHz).
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
tag=${1:?tag}; warm=${2:-60}; samp=${3:-60}; extra=${4:-}
P=com.totkrecompandroid
A=$P/com.totkrecompandroid.TOTKRecompAndroidActivity
R=/data/local/tmp/mali-g2
out=/storage/emulated/0/Download/panvk-totk
mkdir -p $out
n=1; while [ -e $out/$tag-$n.log ]; do n=$((n+1)); done
ext=/storage/emulated/0/Android/data/$P/files
log=$ext/bench-$tag-$n.log
if [ $tag = vendor ]; then
  drv=
else
  drv=/data/data/$P/files/drivers/bench-$tag/libvulkan_panfrost.so
  /system/bin/su -c "
    d=/data/data/$P/files/drivers/bench-$tag
    if ! cmp -s $R/drv/$tag/libvulkan_panfrost.so \$d/libvulkan_panfrost.so; then
      mkdir -p \$d && cp $R/drv/$tag/libvulkan_panfrost.so \$d/
    fi
    u=\$(stat -c %u /data/data/$P)
    chown -R \$u:\$u \$d; chmod 700 \$d; chmod 600 \$d/libvulkan_panfrost.so
    chcon -R \$(stat -c %C /data/data/$P/files) \$d
  "
fi
input keyevent KEYCODE_WAKEUP
am force-stop $P
sleep 2
env="LARECOMP_NO_LAUNCHER=1,LARECOMP_VK_DRIVER=$drv,LARECOMP_LOG_FILE=$log"
[ -n "$extra" ] && env="$env,$extra"
am start -n $A --es env "$env" >/dev/null
F=/sys/class/devfreq/gpufreq_core/cur_freq
# Watchdog, once a second for the whole run: the game's GPU pages (/proc/xgpu/gpu_memory, 4 KiB
# pages per pid) and MemAvailable. Over the limit, stop the game at once: on 2026-12-07 the GPU
# memory reached ~7.9 GiB, the system ran out of memory and the hardware watchdog reset the tablet.
echo -1000 > /proc/$$/oom_score_adj 2>/dev/null   # the low-memory killer must not take the watchdog
lim=${TOTK_GPU_LIMIT_PAGES:-786432}   # 3 GiB
minavail=${TOTK_MIN_AVAIL_KB:-1500000}
mem=$out/$tag-$n.mem
: > $mem
fs=0; fn=0; t=0; peak=0; killed=
while [ $t -lt $((warm + samp)) ]; do
  pid=$(pidof $P)
  g=0; [ -n "$pid" ] && g=$(awk -v p=$pid '$1 == p { print $2 }' /proc/xgpu/gpu_memory)
  g=${g:-0}; [ $g -gt $peak ] && peak=$g
  avail=$(awk '/^MemAvailable/ { print $2 }' /proc/meminfo)
  echo "$t $g $avail" >> $mem
  # Every 20 s keep the game's /dev/mali0 mappings (sizes tell which kind of BO is growing).
  [ -n "$pid" ] && [ $((t % 20)) = 10 ] && grep mali0 /proc/$pid/maps > $out/$tag-$n.maps.$t 2>/dev/null
  if [ $g -gt $lim ] || [ $avail -lt $minavail ]; then
    am force-stop $P; killed="killed at t=$t gpu_pages=$g avail_kb=$avail"; break
  fi
  if [ $t -ge $warm ] && [ $((t % 2)) = 0 ]; then
    f=$(cat $F); fs=$((fs + f / 1000000)); fn=$((fn+1))
  fi
  sleep 1; t=$((t+1))
done
[ -n "$killed" ] && echo "$tag run=$n WATCHDOG $killed" | tee -a $out/summary.txt
echo "$tag run=$n gpu_peak_mib=$((peak / 256))" | tee -a $out/summary.txt
pidof $P >/dev/null || [ -n "$killed" ] || echo "$tag: app exited early"
am force-stop $P
sleep 1
cp $log $out/$tag-$n.log 2>/dev/null
# "[vk] t=12.3 frame 456 29.8 fps max 50.1ms ..." lines; keep those after the warmup
awk -v w=$warm -v tag=$tag -v n=$n -v fmhz=$((fs / (fn ? fn : 1))) '
  /\[vk\] t=/ { for (i = 1; i <= NF; i++) if ($i ~ /^t=/) { t = substr($i, 3) + 0 }
               for (i = 2; i <= NF; i++) if ($i == "fps") { v = $(i-1) + 0 }
               if (t >= w) { s += v; c++; if (!c0 || v < mn) mn = v; c0 = 1 } }
  END { printf "%s run=%d fps_mean=%.2f fps_min=%.2f samples=%d gpu_mhz=%d\n", tag, n, c ? s / c : 0, mn, c, fmhz }
' $out/$tag-$n.log 2>/dev/null | tee -a $out/summary.txt || echo "$tag run=$n no log" | tee -a $out/summary.txt
grep -m3 -E "\[vk\] driver|Mali|PanVK|panvk" $out/$tag-$n.log 2>/dev/null
