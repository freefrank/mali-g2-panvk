#!/system/bin/sh
# Usage: sh world519.sh <new|old> [benchNNN [--batch-split|--wide-tile]] from a fresh shell-owned staging directory.
# See BUILD_AND_TEST.md for the app-private inputs. Do not use elevated privileges.
set -u
[ "$(id -u)" = 2000 ] || exit 2
tag=${1:?}
case "$tag" in old|new) ;; *) exit 2;; esac
pkg=com.totkrecompandroid
bench=${2:-bench519}
case "$bench" in bench[0-9][0-9][0-9]) ;; *) exit 2;; esac
[ "$#" -le 3 ] || exit 2
case ${3:-} in ""|--batch-split|--wide-tile) ;; *) exit 2;; esac
base=/data/user/0/$pkg/files/$bench/$tag
# Android hides other UIDs from pidof on this tablet.
game_pid() {
  dumpsys activity processes "$pkg" | awk -v name=":$pkg/" '/\*APP\* UID / && index($0,name) {split($NF,x,":");print x[1];exit}'
}
[ -z "$(game_pid)" ] || exit 3
mkdir "$tag" || exit 4
cd "$tag" || exit 4
args="LARECOMP_NO_LAUNCHER=1,LARECOMP_VK_DRIVER=$base/libvulkan_panfrost.so,LARECOMP_LOG_FILE=$base/game.log"
args="$args,LARECOMP_SAVE_DIR=$base/save,LARECOMP_SAVE_SEED=save-out-base,LARECOMP_SETTINGS=$base/test.ini"
args="$args,LARECOMP_UNLOCKED_FPS=60,LARECOMP_CUTSCENE_FPS30=0,PANVK_G2_FRAMEGEN=0,LARECOMP_BENCHMARK_CONFIG=1,LARECOMP_TIMING_TRACE=1"
args="$args,LARECOMP_INPUT=600:A:6,750:A:6,900:A:6,1100:A:6,1300:A:6,1500:A:6"
if [ -n "${3:-}" ]; then
  mode=0
  [ "$tag" = new ] && mode=1
  case "$3" in
    --batch-split) option=PANVK_G2_BATCH_SPLIT ;;
    --wide-tile) option=PANVK_G2_WIDE_TILE ;;
  esac
  args="$args,PANVK_G2_VT_TRACK=2530,$option=$mode"
fi
pid=
sample=
finish() {
  if [ -n "$sample" ]; then kill "$sample" 2>/dev/null || :; wait "$sample" 2>/dev/null || :; fi
  if [ -n "$pid" ] && [ "$(game_pid)" = "$pid" ]; then am force-stop "$pkg"; fi
  dumpsys battery | grep temperature
}
trap finish EXIT
trap 'exit 5' HUP INT TERM
dumpsys battery | grep temperature
am start -n "$pkg/.TOTKRecompAndroidActivity" --es env "$args" || exit 6
now() { cut -d. -f1 /proc/uptime; }
start=$(now)
g=/sys/class/devfreq/gpufreq_core
layer=
while :; do
  t=$(($(now)-start))
  p=$(game_pid)
  if [ -z "$pid" ] && [ "$t" -lt 10 ] && [ -z "$p" ]; then sleep 0.3; continue; fi
  [ -n "$p" ] && [ "$p" = "${pid:-$p}" ] || { echo "exited $t"; exit 7; }
  if [ -z "$pid" ]; then
    pid=$p
    echo "$pid" > pid
  fi
  pages=$(awk -v p="$pid" '$1==p {print $2}' /proc/xgpu/gpu_memory)
  free=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
  if [ "${pages:-0}" -gt 1441792 ] || [ "${free:-0}" -lt 1500000 ]; then
    echo "WATCHDOG $t $pages $free"; exit 8
  fi
  echo "$t ${pages:-0} $free $(cat $g/cur_freq) $(cat $g/dynamic/util) $(cat /sys/class/devfreq/ddr_devfreq/cur_freq) $(cat /sys/devices/system/cpu/cpufreq/policy8/scaling_max_freq) $(cat /sys/class/thermal/thermal_zone0/temp)" >> clocks
  cat /proc/uptime >> up
  [ ! -e stop ] && [ "$t" -lt 151 ] || break
  if [ "$t" -ge 70 ]; then
    if [ -z "$layer" ]; then
      layer=$(dumpsys SurfaceFlinger --list | grep -i 'SurfaceView.*totkrecompandroid.*BLAST' | head -1)
      layer=${layer#*\{}
      layer=${layer%% parentId*}
      echo "$layer" > layer
    fi
    if [ -n "$layer" ]; then
      echo "at $t" >> present
      dumpsys SurfaceFlinger --latency "$layer" >> present
    fi
    if [ "$t" -ge 95 ] && [ -z "$sample" ]; then
      dumpsys activity activities | grep topResumedActivity
      cat /proc/uptime > begin
      ../../bin/counter_timeline 5000 50000 > counters 2> counts &
      sample=$!
    fi
  fi
  sleep 0.92
done
[ ! -e stop ] || exit 5
if [ -n "$sample" ]; then
  wait "$sample"
  status=$?
  sample=
  [ "$status" = 0 ] || exit 9
fi
echo "end $t"
