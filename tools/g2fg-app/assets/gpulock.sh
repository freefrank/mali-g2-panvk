#!/system/bin/sh
# O3 驱动助手's GPU clock lock, run as root (KernelSU) by the app. Holds gpufreq_core at one frequency while a game is in
# front (the system's limits while it is away: home screen, another app), gives the floor back while the board is hot (Xiaomi caps the frame rate from 43.5 C on; a lock below the system's
# ceiling keeps that lower ceiling then) and puts the system's limits back when the game exits, on stop, or on the next
# check after the lock's process was killed. Only the GPU core clock's min and max: the system's own frequency filter
# for games in Game Turbo (SchedGenius, LOR's 979.2 MHz) is not in them: a lock above it still holds while held (LOR ran
# at 1593.6), and the filter is not written.
# usage: sh gpulock.sh start <package> <hz> [hot, millidegrees on the board sensor, default 42000]
#          waits up to 90 s for the game to start; run it detached (setsid) before starting the game
#        sh gpulock.sh stop      stop a lock now and put the limits back
#        sh gpulock.sh check     put back limits a lock left behind when its process is gone
#        sh gpulock.sh status    one line for the app
D=/sys/class/devfreq/gpufreq_core; T=/sys/class/thermal/thermal_message/board_sensor_temp
S=/data/local/tmp/g2fg-gpulock.state; P=/data/local/tmp/g2fg-gpulock.phase

# Writes a floor and a ceiling whichever way they move: the kernel may refuse a max below the min or a min above the max.
limits() { echo $1 > $D/min_freq; echo $2 > $D/max_freq; echo $1 > $D/min_freq; }
put_back() {
  [ -s $S ] || return 0
  omin=; omax=; . $S
  [ -n "$omin" ] && [ -n "$omax" ] && limits $omin $omax
  rm -f $S $P
}
# The game is in front: one of its processes in the top-app cpuset (background after Home, oom_score_adj 0 -> 410).
in_front() { for q in $(pidof $want_pkg); do grep -q 'cpuset:/top-app$' /proc/$q/cgroup 2> /dev/null && return 0; done; return 1; }
# The lock's process is still there (and is a lock, not a pid used again).
alive() {
  [ -s $S ] || return 1
  pid=; . $S
  [ -n "$pid" ] && [ -r /proc/$pid/cmdline ] && tr '\0' ' ' < /proc/$pid/cmdline | grep -q gpulock
}

case $1 in
stop)
  if alive; then
    kill $pid; n=0; while kill -0 $pid 2> /dev/null && [ $n -lt 25 ]; do sleep 0.2; n=$((n + 1)); done
  fi
  put_back; echo stopped ;;
check)
  alive || put_back; echo checked ;;
status)
  st=none; alive && st="locked $pkg $hz $(cat $P 2> /dev/null)"
  echo "$st|cur=$(cat $D/cur_freq)|util=$(cat $D/dynamic/util)|min=$(cat $D/min_freq)|max=$(cat $D/max_freq)|board=$(cat $T)|freqs=$(cat $D/available_frequencies | tr ' ' ',')" ;;
start)
  want_pkg=${2:?package}; want_hz=${3:?hz}; hot=${4:-42000}
  case " $(cat $D/available_frequencies) " in *" $want_hz "*) ;; *) echo "no such frequency $want_hz"; exit 2 ;; esac
  # Out of the app's cgroup first (su started by the app may stay in it; not seen, the move covers both): Android
  # freezes a cached app's cgroup and kills everything in it when the app is stopped, which would leave the clock held.
  # No lock otherwise.
  echo $$ > /sys/fs/cgroup/cgroup.procs 2> /dev/null
  grep -q '^0::/$' /proc/$$/cgroup || { echo "could not leave the app's cgroup: $(grep '^0::' /proc/$$/cgroup)"; exit 3; }
  # One lock at a time: a new one replaces the old, after the old one has put its limits back.
  if alive; then
    kill $pid; n=0; while kill -0 $pid 2> /dev/null && [ $n -lt 25 ]; do sleep 0.2; n=$((n + 1)); done
  fi
  put_back
  printf 'omin=%s\nomax=%s\npkg=%s\nhz=%s\npid=%s\n' "$(cat $D/min_freq)" "$(cat $D/max_freq)" $want_pkg $want_hz $$ > $S
  trap put_back EXIT; trap 'exit 1' INT TERM HUP
  echo waiting > $P
  n=0; while ! pidof $want_pkg > /dev/null; do n=$((n + 1)); [ $n -gt 90 ] && exit 0; sleep 1; done
  . $S; held=0; cooling=0; mine=0
  # While hot: the system's floor, and a ceiling never above the lock (a low lock is there to save power).
  cap=$omax; [ $want_hz -lt $cap ] && cap=$want_hz; flo=$omin; [ $cap -lt $flo ] && flo=$cap
  while pidof $want_pkg > /dev/null; do
    t=$(cat $T 2> /dev/null); t=${t:-0}
    if ! in_front; then
      # Away from the game (home screen, another app, the game still cached): the system's limits until it is back.
      [ $mine = 1 ] && limits $omin $omax
      held=0; mine=0; echo away > $P
    elif [ $t -ge $hot ] || { [ $cooling = 1 ] && [ $t -ge $((hot - 3000)) ]; }; then
      if [ $held = 1 ]; then limits $flo $cap; fi
      # The system may put a higher ceiling back later: keep it down (a lower one the system sets stays).
      [ $(cat $D/max_freq) -gt $cap ] && { echo $cap > $D/max_freq; mine=1; }
      held=0; cooling=1; echo "hot $t" > $P
    else
      # The system puts its own limits back now and then: set them again every second.
      echo $want_hz > $D/max_freq; echo $want_hz > $D/min_freq; echo $want_hz > $D/max_freq
      held=1; mine=1; cooling=0; echo holding > $P
    fi
    sleep 1
  done ;;
*)
  echo "usage: sh gpulock.sh start <package> <hz> [hot] | stop | check | status"; exit 1 ;;
esac
