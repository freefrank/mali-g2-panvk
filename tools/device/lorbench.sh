#!/system/bin/sh
# Unattended Lost Odyssey Recomp benchmark: installs drv/<tag> into LOR's selected custom driver
# directory, starts LOR, holds Enter / Z until the save loads (runtime log shows map=...), waits
# warm_s, then reads FPS from the log's frame= counters over samp_s and stops the app.
# usage: su -c sh lorbench.sh <label> <tag> [warm_s] [samp_s] [prop=val ...]
#   tag: drv/<tag>, "orig" (the library LOR shipped with) or "vendor" (system driver).
#   LOR_HZ=<hz> pins the GPU core at another frequency (default 979200000; 0 leaves the
#   governor alone); LOR_TOP_HZ=<hz>
#   also pins gpufreq_top for the run.
#   LOR_DDR=1 holds the DDR at its top frequency step for the run; use it for every A/B that
#   compares per-frame GPU time.
#   props are system properties (debug.mesa.panvk.*), set for the run and cleared after.
#   LOR_SAMPLE_HOOK=<script> runs "sh <script> <label>" once, in the background, when the sample
#   window starts (uijank.sh: a UI load next to the game).
#   The original frequency limits, the DDR minimum and the prop names are saved to
#   $R/lorbench.state before anything is changed. A normal end, INT/TERM/HUP and lorstop.sh all
#   restore from it; a state file left by a run that was killed hard is restored first by the next run.
# Output line: label tag map fps frames secs gpu_mhz top_mhz (gpufreq_top, not pinned); log and screenshot in Download/panvk-lor/.
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
label=${1:?label}; tag=${2:?tag}; warm=${3:-30}; samp=${4:-60}
if [ $# -ge 4 ]; then shift 4; else shift $#; fi
P=io.github.freefrank.lostodyssey
R=/data/local/tmp/mali-g2
LD=/data/media/0/Android/data/$P/files/logs
out=/storage/emulated/0/Download/panvk-lor
# The driver directory LOR has selected (from its newest log), kept as is; the original library
# is saved once to $R/lor-orig.so. Runs on the system driver log no directory, so look back over
# more logs and then at the directory this tablet has always used; if that does not exist either,
# stop before touching anything (copying into a directory LOR does not use would record the run
# under the wrong driver).
dd=$(grep -ho 'LO_CUSTOM_DRIVER_DIR=[^ ]*' $(ls -t $LD/runtime-*.log 2>/dev/null | head -30) 2>/dev/null </dev/null | head -1 | sed 's/.*=//; s#/$##')
dd=${dd:-/data/user/0/$P/files/gpu_driver/panvk-mali-g2-vtnowait-8a1dd93-cd5aea84}
if [ -z "$dd" ] || [ ! -d "$dd" ]; then
  # A vendor run needs no driver directory if the original library was saved before.
  if [ $tag != vendor ] || [ ! -e $R/lor-orig.so ]; then
    echo "lorbench: LOR driver directory not found in $LD/runtime-*.log (got '$dd'); start LOR once with a custom driver selected" >&2
    exit 1
  fi
fi
mkdir -p $out
[ -e $R/lor-orig.so ] || cp $dd/libvulkan_panfrost.so $R/lor-orig.so
u=$(stat -c %u /data/data/$P)
GP=/data/data/$P/shared_prefs/gpu_driver.xml
GD=/sys/class/devfreq/gpufreq_core; TD=/sys/class/devfreq/gpufreq_top; DD=/sys/class/devfreq/ddr_devfreq
ST=$R/lorbench.state; BAK=$R/lor-gpu_driver.xml.bak
HZ=${LOR_HZ:-979200000}
props=; for p in "$@"; do props="$props ${p%%=*}"; done
tpin_on=; [ -n "$LOR_TOP_HZ" ] && tpin_on=1
pin=; tpin=; cleaned=
kill_pins() { for q in $(ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*pinfreq' | awk '{print $1}'); do kill $q; done; }
restore_xml() { if [ -s $BAK ]; then cat $BAK > $GP; rm -f $BAK; fi; }
# A killed pinfreq only dies when its "sleep 5" returns: wait for it, or the next lorbench finds it
# still alive (and it could write its pin once more after the limits were restored).
restore_freq() {
  [ -n "$pin" ] && { kill $pin 2>/dev/null; wait $pin 2>/dev/null; }; echo $omax > $GD/max_freq; echo $omin > $GD/min_freq
  [ -n "$tpin_on" ] && { [ -n "$tpin" ] && { kill $tpin 2>/dev/null; wait $tpin 2>/dev/null; }; echo $tmax > $TD/max_freq; echo $tmin > $TD/min_freq; }
  [ -n "$dmin" ] && echo $dmin > $DD/min_freq
  for q in $props; do setprop $q ""; done
}
# Restores everything lorbench changed, once: called at the normal end, from the signal traps and
# from EXIT.
cleanup() {
  [ -n "$cleaned" ] && return; cleaned=1
  trap '' INT TERM HUP
  am force-stop $P
  restore_xml
  restore_freq
  rm -f $ST
}
# The originals: from a state file an earlier run left behind (it died before restoring, and the
# pins or the DDR floor may still be in place), else what the system holds now.
omin=; omax=; tmin=; tmax=; dmin=
if [ -s $ST ]; then
  . $ST
  echo "lorbench: restoring the state left by an interrupted run" >&2
  kill_pins; am force-stop $P; restore_xml; restore_freq
  props=; for p in "$@"; do props="$props ${p%%=*}"; done
  tpin_on=; [ -n "$LOR_TOP_HZ" ] && tpin_on=1
else
  w=0; while [ $w -lt 8 ] && [ -n "$(ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*pinfreq')" ]; do sleep 1; w=$((w + 1)); done
  if [ -n "$(ps -A -o PID,ARGS | grep -E '^ *[0-9]+ sh [^ ]*pinfreq')" ]; then
    echo "lorbench: a pinfreq from an earlier run is still active and no state file exists; run lorstop.sh first" >&2
    exit 1
  fi
  omin=$(cat $GD/min_freq); omax=$(cat $GD/max_freq)
  tmin=$(cat $TD/min_freq); tmax=$(cat $TD/max_freq)
fi
[ -z "$dmin" ] && [ "${LOR_DDR:-0}" = 1 ] && dmin=$(cat $DD/min_freq)
printf "omin=%s\nomax=%s\ntmin=%s\ntmax=%s\ndmin=%s\ntpin_on=%s\nprops='%s'\n" "$omin" "$omax" "$tmin" "$tmax" "$dmin" "$tpin_on" "$props" > $ST
trap cleanup EXIT
trap 'cleanup; exit 1' INT TERM HUP
# tag "vendor": select LOR's "System GPU driver" (empty "selected" in shared_prefs/gpu_driver.xml)
# for this run; the preference file is restored afterwards. A backup left by an interrupted vendor
# run holds the user's real selection, so it is never overwritten; any other tag puts it back first.
if [ $tag != vendor ]; then am force-stop $P; restore_xml; fi
if [ $tag = vendor ]; then
  am force-stop $P
  [ -s $BAK ] || cp -p $GP $BAK
  # Rewrite in place (cat >) so the file keeps the app's owner and SELinux label.
  sed 's#<string name="selected">[^<]*</string>#<string name="selected"></string>#' $R/lor-gpu_driver.xml.bak > $R/lor-gpu_driver.xml.new
  cat $R/lor-gpu_driver.xml.new > $GP; rm -f $R/lor-gpu_driver.xml.new
else
  if [ $tag = orig ]; then src=$R/lor-orig.so; else src=$R/drv/$tag/libvulkan_panfrost.so; fi
  if ! cmp -s $src $dd/libvulkan_panfrost.so; then
    cp $src $dd/libvulkan_panfrost.so
  fi
  chown $u:$u $dd/libvulkan_panfrost.so; chmod 600 $dd/libvulkan_panfrost.so
  chcon $(stat -c %C /data/data/$P/files) $dd/libvulkan_panfrost.so
fi
for p in "$@"; do setprop ${p%%=*} ${p#*=}; done
input keyevent KEYCODE_WAKEUP
am force-stop $P
sleep 2
before=$(ls -t $LD/runtime-*.log 2>/dev/null | head -1)
am start -n $P/.RuntimeActivity --es LO_SHADER_PACK_DOWNLOAD 0 >/dev/null
t0=$(date +%s)
F=/sys/class/devfreq/gpufreq_core/cur_freq
FT=/sys/class/devfreq/gpufreq_top/cur_freq
FD=/sys/class/devfreq/ddr_devfreq/cur_freq
echo -1000 > /proc/$$/oom_score_adj 2>/dev/null
lim=${LOR_GPU_LIMIT_PAGES:-786432}   # 3 GiB of GPU pages, then stop the game
minavail=${LOR_MIN_AVAIL_KB:-1500000}
if [ -n "$LOR_TOP_HZ" ]; then
  sh $R/pinfreq.sh $LOR_TOP_HZ $((300 + warm + samp)) 0 $TD > /dev/null 2>&1 &
  tpin=$!
fi
if [ "$HZ" != 0 ]; then
  sh $R/pinfreq.sh $HZ $((300 + warm + samp)) > /dev/null 2>&1 &
  pin=$!
fi
# LOR_DDR=1 holds the DDR at its top step for the run. Left alone, the DDR governor settles on
# different steps from one run to the next and our per-frame GPU time follows it by 13-16%
# (HANDOFF 2.26), which is more than most A/B differences.
if [ "${LOR_DDR:-0}" = 1 ]; then cat $DD/max_freq > $DD/min_freq; fi
rm -f $R/lorbench-gu0 $R/lorbench-gu1
hooked=; nofg=0; t=0; log=; map=; mapts=; killed=; k=0; kb=0; lastkey=0; lt=0; fs=0; fn=0; ft=0; fdd=0; u0=; u1=; up0=; up1=; cnt=; dead=0
while [ $t -lt $((300 + warm + samp)) ]; do
  pid=$(pidof $P)
  # The game died (it has crashed at startup in hwui before): stop, or the keys below go to
  # whatever app is in front.
  if [ -z "$pid" ]; then dead=$((dead + 1)); else dead=0; fi
  if [ $dead -ge 8 ]; then killed="died t=$t"; break; fi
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
        lastkey=$lt
        # Only while LOR is the resumed activity; a crash dialog, the browser or the user's own
        # app in front must not get the key.
        if ! dumpsys activity activities 2>/dev/null | grep -m1 topResumedActivity | grep -q $P; then
          nofg=$((nofg + 1))
        else
          k=$((k + 1))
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
  fi
  if [ -n "$mapts" ]; then
    now=$(tail -1 $log | sed 's/^\[ *\([0-9.]*\).*/\1/')
    if awk -v n=$now -v m=$mapts -v w=$warm -v s=$samp 'BEGIN { exit !(n >= m + w && n <= m + w + s) }'; then
      fs=$((fs + $(cat $F) / 1000000)); ft=$((ft + $(cat $FT) / 1000000)); dv=$(cat $FD); fdd=$((fdd + ${dv%??????})); fn=$((fn + 1))
      # gpufreq_usage: per-frequency counters; the pinned 979.2 MHz row over the sample window,
      # against /proc/uptime, gives the GPU busy share if the counter is busy time in ms.
      u=$(awk -v k=$((HZ / 1000)) '$1 == k { print $2 }' $GD/gpufreq_usage); up=$(cut -d' ' -f1 /proc/uptime)
      [ -z "$up0" ] && { u0=$u; up0=$up; cat $GD/gpufreq_usage > $R/lorbench-gu0; }
      cat $GD/gpufreq_usage > $R/lorbench-gu1
      u1=$u; up1=$up
      if [ -z "$hooked" ] && [ -n "$LOR_SAMPLE_HOOK" ]; then hooked=1; sh $LOR_SAMPLE_HOOK $label > /dev/null 2>&1 & fi
      # LOR_CNT=1: one hardware counter capture (~6 s) 10 s into the sample window.
      if [ "${LOR_CNT:-0}" = 1 ] && [ -z "$cnt" ] &&
         awk -v a=$up -v b=$up0 'BEGIN { exit !(a - b >= 10) }'; then
        cnt=1; $R/bin/counter_percore > $out/$label-cnt.json 2> $out/$label-cnt.err &
      fi
    fi
    awk -v n=$now -v m=$mapts -v w=$warm -v s=$samp 'BEGIN { exit !(n > m + w + s + 10) }' && break
  fi
  sleep 1; t=$((t + 1))
done
screencap -p $out/$label-end.png
cleanup
[ $nofg -gt 0 ] && echo "lorbench: $nofg key presses skipped, LOR was not in front" >&2
[ -n "$log" ] && cp $log $out/$label.log
res=none
if [ -n "$mapts" ]; then
  res=$(sed -n 's/^\[ *\([0-9.]*\) .* frame=\([0-9]*\) .*/\1 \2/p' $log |
    awk -v a=$mapts -v w=$warm -v s=$samp '$1 >= a + w && $1 <= a + w + s { if (!n) { t0 = $1; f0 = $2 } t1 = $1; f1 = $2; n++ }
      END { if (n > 1 && t1 > t0) printf "fps=%.2f frames=%d secs=%.1f", (f1 - f0) / (t1 - t0), f1 - f0, t1 - t0; else print "fps=none" }')
fi
busy=-
[ -n "$u0" ] && busy=$(awk -v a=$u0 -v b=$u1 -v s=$up0 -v e=$up1 'BEGIN { if (e > s) printf "%.1f%%", (b - a) / ((e - s) * 1000) * 100; else print "-" }')
echo "$label $tag map=${map:-none} mapts=${mapts:-none} keys=$k $res gpu_mhz=$([ $fn -gt 0 ] && echo $((fs / fn)) || echo -) top_mhz=$([ $fn -gt 0 ] && echo $((ft / fn)) || echo -) ddr_mhz=$([ $fn -gt 0 ] && echo $((fdd / fn)) || echo -) usage=$([ -s $R/lorbench-gu0 ] && awk 'NR == FNR { a[$1] = $2; next } $2 != a[$1] { printf "%s%d:%d", sep, $1 / 1000, $2 - a[$1]; sep = "," }' $R/lorbench-gu0 $R/lorbench-gu1) busy979=$busy ${killed:+KILLED $killed}"
