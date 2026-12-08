#!/system/bin/sh
# Unattended Lost Odyssey Recomp benchmark: installs drv/<tag> into LOR's selected custom driver
# directory, starts LOR, holds Enter / Z until the save loads (runtime log shows map=...), waits
# warm_s, then reads FPS from the log's frame= counters over samp_s and stops the app.
# usage: su -c sh lorbench.sh <label> <tag> [warm_s] [samp_s] [prop=val ...]
#   props are system properties (debug.mesa.panvk.*), set for the run and cleared after.
# Output line: label tag map fps frames secs gpu_mhz; log and screenshot in Download/panvk-lor/.
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
label=${1:?label}; tag=${2:?tag}; warm=${3:-30}; samp=${4:-60}
if [ $# -ge 4 ]; then shift 4; else shift $#; fi
P=io.github.freefrank.lostodyssey
R=/data/local/tmp/mali-g2
LD=/data/media/0/Android/data/$P/files/logs
out=/storage/emulated/0/Download/panvk-lor
mkdir -p $out
# The driver directory LOR has selected (from its newest log), kept as is; the original library
# is saved once to $R/lor-orig.so.
dd=$(grep -ho 'LO_CUSTOM_DRIVER_DIR=[^ ]*' $(ls -t $LD/runtime-*.log | head -3) | head -1 | sed 's/.*=//; s#/$##')
dd=${dd:-/data/user/0/$P/files/gpu_driver/panvk-mali-g2-vtnowait-8a1dd93-cd5aea84}
[ -e $R/lor-orig.so ] || cp $dd/libvulkan_panfrost.so $R/lor-orig.so
if [ $tag = orig ]; then src=$R/lor-orig.so; else src=$R/drv/$tag/libvulkan_panfrost.so; fi
if ! cmp -s $src $dd/libvulkan_panfrost.so; then
  cp $src $dd/libvulkan_panfrost.so
fi
u=$(stat -c %u /data/data/$P)
chown $u:$u $dd/libvulkan_panfrost.so; chmod 600 $dd/libvulkan_panfrost.so
chcon $(stat -c %C /data/data/$P/files) $dd/libvulkan_panfrost.so
for p in "$@"; do setprop ${p%%=*} ${p#*=}; done
input keyevent KEYCODE_WAKEUP
am force-stop $P
sleep 2
before=$(ls -t $LD/runtime-*.log 2>/dev/null | head -1)
am start -n $P/.RuntimeActivity --es LO_SHADER_PACK_DOWNLOAD 0 >/dev/null
t0=$(date +%s)
F=/sys/class/devfreq/gpufreq_core/cur_freq
echo -1000 > /proc/$$/oom_score_adj 2>/dev/null
lim=${LOR_GPU_LIMIT_PAGES:-786432}   # 3 GiB of GPU pages, then stop the game
minavail=${LOR_MIN_AVAIL_KB:-1500000}
GD=/sys/class/devfreq/gpufreq_core; omin=$(cat $GD/min_freq); omax=$(cat $GD/max_freq)
sh $R/pinfreq.sh 979200000 $((300 + warm + samp)) > /dev/null 2>&1 &
pin=$!
t=0; log=; map=; mapts=; killed=; k=0; kb=0; lastkey=0; lt=0; fs=0; fn=0
while [ $t -lt $((300 + warm + samp)) ]; do
  pid=$(pidof $P)
  g=0; [ -n "$pid" ] && g=$(awk -v p=$pid '$1 == p { print $2 }' /proc/xgpu/gpu_memory)
  avail=$(awk '/^MemAvailable/ { print $2 }' /proc/meminfo)
  if [ ${g:-0} -gt $lim ] || [ $avail -lt $minavail ]; then killed="gpu=$g avail=$avail t=$t"; break; fi
  [ -z "$log" ] && { l=$(ls -t $LD/runtime-*.log 2>/dev/null | head -1); [ "$l" != "$before" ] && log=$l; }
  if [ -n "$log" ] && [ -z "$map" ]; then
    # "scene load: map <package> id=N" is logged as soon as the save starts loading; the map=
    # field of the renderer lines only every 10 s, and keys pressed after the load pause the game.
    m=$(grep -m1 'scene load: map ' $log)
    if [ -n "$m" ]; then
      map=$(echo "$m" | sed 's/.*scene load: map \([^ ]*\).*/\1/'); mapts=$(echo "$m" | sed 's/^\[ *\([0-9.]*\).*/\1/')
      screencap -p $out/$label-map.png
    elif grep -q 'update check: .* opened' $log; then
      # A confirm key landed on the update prompt and opened the browser: drop this run.
      killed="update prompt accepted t=$t"; break
    else
      # A short keyevent is missed (down and up land in one frame), so hold the key; see
      # keyboard_map in LOR's settings.ini. From 6 s after launch, every 3 s:
      # - "update check:" says anything but up-to-date: X (B) once to dismiss the update prompt;
      # - until the save list opens ("content create 'save'"), Enter (START, title screen) and
      #   Z (A, picks the highlighted "continue" in the menu) in turn; Enter does nothing in the
      #   menu;
      # - then Z (A) on the save slot. Keys stop at "scene load".
      lt=$(( $(date +%s) - t0 ))
      if [ $lt -ge 6 ] && [ $((lt - lastkey)) -ge 3 ]; then
        lastkey=$lt; k=$((k + 1))
        u=$(grep -m1 'update check:' $log)
        if [ -n "$u" ] && [ "${u#*up-to-date}" = "$u" ] && [ $kb = 0 ]; then
          input keyevent --longpress KEYCODE_X; kb=1
        elif grep -q "content create 'save'" $log || [ $((k % 2)) = 0 ]; then
          input keyevent --longpress KEYCODE_Z
        else
          input keyevent --longpress KEYCODE_ENTER
        fi
      fi
    fi
  fi
  if [ -n "$mapts" ]; then
    now=$(tail -1 $log | sed 's/^\[ *\([0-9.]*\).*/\1/')
    awk -v n=$now -v m=$mapts -v w=$warm -v s=$samp 'BEGIN { exit !(n >= m + w && n <= m + w + s) }' &&
      { fs=$((fs + $(cat $F) / 1000000)); fn=$((fn + 1)); }
    awk -v n=$now -v m=$mapts -v w=$warm -v s=$samp 'BEGIN { exit !(n > m + w + s + 10) }' && break
  fi
  sleep 1; t=$((t + 1))
done
screencap -p $out/$label-end.png
am force-stop $P
kill $pin 2>/dev/null; echo $omax > $GD/max_freq; echo $omin > $GD/min_freq
for p in "$@"; do setprop ${p%%=*} ""; done
[ -n "$log" ] && cp $log $out/$label.log
res=none
if [ -n "$mapts" ]; then
  res=$(sed -n 's/^\[ *\([0-9.]*\) .* frame=\([0-9]*\) .*/\1 \2/p' $log |
    awk -v a=$mapts -v w=$warm -v s=$samp '$1 >= a + w && $1 <= a + w + s { if (!n) { t0 = $1; f0 = $2 } t1 = $1; f1 = $2; n++ }
      END { if (n > 1 && t1 > t0) printf "fps=%.2f frames=%d secs=%.1f", (f1 - f0) / (t1 - t0), f1 - f0, t1 - t0; else print "fps=none" }')
fi
echo "$label $tag map=${map:-none} mapts=${mapts:-none} keys=$k $res gpu_mhz=$([ $fn -gt 0 ] && echo $((fs / fn)) || echo -) ${killed:+KILLED $killed}"
