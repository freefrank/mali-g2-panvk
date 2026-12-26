#!/system/bin/sh
# O3 驱动助手's placing of one busy thread of a game on the largest cores (cpu8-9 of the O3), run as root (KernelSU) by the app.
# The scheduler keeps a game's busy threads together on cpu4-7, where they wait for each other, while cpu8-9 stay idle at a low
# clock. Every few seconds this looks at how long each thread of the game ran and waited for a core, and at the game's last frames.
# While frames come late and the busy threads wait a lot, one of them is put there, with a utilization clamp so that these cores
# clock up: the busiest of those that need at most FULL % of a largest core. Which one matters: on the clocks of a warm tablet a
# largest core is slower than cpu4-7, and Kirby fell from 59 to 38 frames/s with its busiest thread there (2.71 §1). So the
# frames before and after are compared, and a thread that does not help is given back and another one tried. It is also given back
# when nothing waits any more, when the system lets the cores clock higher again (then it is decided anew), while the game is not in front, when it exits, on stop, or on the next check after this process
# was killed. No thread is chosen by its name; a thread the game has placed itself is left alone; the system's clock limits stay
# as they are.
# usage: sh bigcore.sh start <package> [clamp, 1-1024, default 300: as good as 1024 on Kirby]
#          waits up to 90 s for the game to start; run it detached (setsid) before starting the game
#        sh bigcore.sh stop      stop now and give the thread back
#        sh bigcore.sh check     give back a thread left on the largest cores when this script's process is gone
#        sh bigcore.sh status    one line for the app
#        sh bigcore.sh watch <package> [samples]   only print what start would look at and choose
S=/data/local/tmp/g2fg-bigcore.state; P=/data/local/tmp/g2fg-bigcore.phase; C=/sys/devices/system/cpu
EVERY=3     # seconds between looks while something is to be decided
SLOW=6      # else (no late frames, or the move has been judged): a look costs a small core a tenth of a second
BUSY=20     # % of a core: a thread that runs less is not looked at
WAIT_ON=8   # % of the time the busy threads wait for a core, all together, and
LATE_ON=30  # late frames in a thousand: after BEFORE more looks with both than without a thread is moved
BEFORE=5
WAIT_OFF=4  # below this for five looks it is given back
FULL=60     # % of a largest core the thread to move may need there, from what it ran where it was
MUCH=8      # % fewer frames a second than before in the first two seconds after the move: given back at once, and
            # not moved again while this game runs
WORSE=3     # % fewer in two looks one after the other: given back
BETTER=85   # % of the late frames from before that may be left after TRY looks; else as many looks again (how
            # many are late changes with the place in the game), and then it is given back
TRY=8
AGAIN=60    # looks until a thread that was given back may be tried again

hex() { printf '%x' $1; }
# The cores by size: the largest ones, all, the smallest ones as masks, and the next size below the largest.
cores() {
  all=0; big=0; small=0; bigcap=0; smallcap=99999; mid=0; bigcpu=0; midcpu=0
  for f in $C/cpu[0-9]*/cpu_capacity; do read c < $f
    [ $c -gt $bigcap ] && bigcap=$c; [ $c -lt $smallcap ] && smallcap=$c; done
  for f in $C/cpu[0-9]*/cpu_capacity; do read c < $f; n=${f#$C/cpu}; n=${n%%/*}
    all=$((all | 1 << n)); [ $c = $bigcap ] && { big=$((big | 1 << n)); bigcpu=$n; }
    [ $c = $smallcap ] && small=$((small | 1 << n)); [ $c -lt $bigcap ] && [ $c -gt $mid ] && { mid=$c; midcpu=$n; }; done
  all=$(hex $all); big=$(hex $big); small=$(hex $small)
}
# What a core can do at the clock the system allows now.
now_cap() { read x < $C/cpu$1/cpufreq/scaling_max_freq; read y < $C/cpu$1/cpufreq/cpuinfo_max_freq; read z < $C/cpu$1/cpu_capacity; echo $((z * (x / 1000) / (y / 1000))); }
mask_of() { m=$(grep '^Cpus_allowed:' /proc/$1/task/$2/status 2> /dev/null); m=${m##*[	 ]}; m=${m##*,}; while [ "${m#0}" != "$m" ]; do m=${m#0}; done; echo $m; }
clamp_of() { grep '^uclamp.min' /proc/$1/task/$2/sched 2> /dev/null | tr -dc '0-9'; }
born() { sed 's/.*) //' /proc/$1/stat 2> /dev/null | cut -d' ' -f20; }
in_front() { grep -q 'cpuset:/top-app$' /proc/$1/cgroup 2> /dev/null; }
# Threads on the largest cores only.
there() { for f in $(grep -l "^Cpus_allowed:.*[	 0,]$big\$" /proc/$1/task/*/status 2> /dev/null); do f=${f%/status}; echo ${f##*/}; done; }

note() { echo "$(date +%T) $name ($tid) $*"; }
save() { printf 'pid=%s\npkg=%s\nclamp=%s\ngame=%s\ngborn=%s\ntid=%s\nomask=%s\noclamp=%s\nown="%s"\n' $$ "$pkg" "$clamp" "$game" "$gborn" "$tid" "$omask" "$oclamp" "$own" > $S; }
alive() {
  [ -s $S ] || return 1
  pid=; . $S
  [ -n "$pid" ] && [ -r /proc/$pid/cmdline ] && tr '\0' ' ' < /proc/$pid/cmdline | grep -q 'bigcore.sh start'
}
# Gives the thread back, and the threads it has started since (they inherit both), as long as it is still the same game.
give_back() {
  if [ -n "$tid" ] && [ -n "$omask" ] && [ "$(born $game)" = "$gborn" ]; then
    for t in $tid $(there $game); do case " $own " in *" $t "*) continue ;; esac
      [ -d /proc/$game/task/$t ] || continue
      [ "$(mask_of $game $t)" = $big ] && taskset -p $omask $t > /dev/null 2>&1; uclampset -m ${oclamp:-0} -p $t 2> /dev/null; done
  fi
  tid=; omask=; oclamp=; own=
}
put_back() { [ -s $S ] || return 0; . $S; give_back; rm -f $S $P; }
end_old() { if alive; then kill $pid; n=0; while kill -0 $pid 2> /dev/null && [ $n -lt 25 ]; do sleep 0.2; n=$((n + 1)); done; fi; put_back; }

# One look: % of the time each thread ran and waited since the last one. Sets n (busy threads), waits (% they waited, together),
# best (what to move) and list (for watch). $1: the thread that is there already.
look() {
  read up x < /proc/uptime; new=$(grep . /proc/$game/task/*/schedstat 2> /dev/null)
  [ -n "$old" ] || { old=$new; oldup=$up; n=; return 1; }
  set -- "$1" $(printf '%s\n-\n%s\n' "$old" "$new" | awk -v s=$oldup -v e=$up -v busy=$BUSY -v full=$FULL -v on=${1:-0} -v skip=" $skip $bad " \
      -v grow=$(now_cap $midcpu) -v bigc=$(now_cap $bigcpu) '
    $0 == "-" {second = 1; next}
    {split($1, a, "/"); t = a[5]; sub(/.*schedstat:/, "", $1)}
    !second {r[t] = $1; w[t] = $2; next}
    t in r {x = ($1 - r[t]) / (e - s) / 1e7; y = ($2 - w[t]) / (e - s) / 1e7
      if (t == on) mine = x
      if (x < busy) next
      n++; sum += y; l = l sprintf(" %d:%.0f:%.0f", t, x, y)
      if (t != on && x > top && x * grow / bigc <= full && !index(skip, " " t " ")) {top = x; b = t}}
    END {printf "%d %.0f %d %.0f%s\n", n, sum, b, mine, l}')
  old=$new; oldup=$up; shift; n=${1:-0}; waits=${2:-0}; best=${3:-0}; mine=${4:-0}; shift 4; list=$*
}

# The game's last 127 frames: rate = frames a second, times ten, late = how many in a thousand took more than 1.35 times the usual
# (median) time. Both empty when the system does not say. $1: only the last so many.
frames() {
  last_n=${1:-127}
  # A SurfaceView if there is one; a game may also draw into its window (after a look without frames every layer is tried).
  looked=$((looked + 1)); [ $((looked % 10)) = 1 ] && layers=$(dumpsys SurfaceFlinger --list 2> /dev/null | tr -d '\r' | grep -F "$pkg" | grep -E "$which" | grep -v -E 'Background|InputSink|ActivityRecord|Bounds' | sed 's/^RequestedLayerState{//; s/ parentId=.*//')
  set -- $(echo "$layers" | while read -r l; do dumpsys SurfaceFlinger --latency "$l" 2> /dev/null | awk 'NF == 3 && $2 > 0 && $2 < 9e18 {if (n++) print ($2 - p) / 1000; p = $2}' | tail -$last_n | sort -n \
      | awk '{d[++n] = $1; s += $1} END {if (n > 25 && s > 0) {m = d[int((n + 1) / 2)] * 1.35; for (i = 1; i <= n; i++) if (d[i] > m) k++; printf "%d %d\n", n * 1e7 / s, 1000 * k / n}}'; done | sort -n | tail -1)
  rate=$1; late=$2
  # None: the game may have a new layer (it gets one when it comes back from the home screen), or it draws elsewhere.
  [ -n "$rate" ] || { looked=0; [ "$which" = . ] && which='SurfaceView|BLAST' || which=.; }
}

looked=0; layers=; which='SurfaceView|BLAST'
cores
[ $mid -gt 0 ] || { echo "no larger cores here"; exit 2; }
case $1 in
stop) end_old; echo stopped ;;
check) alive || put_back; echo checked ;;
status) st=none; alive && st="on $pkg $(cat $P 2> /dev/null)"; echo "$st" ;;
watch)
  pkg=${2:?package}; game=$(pidof $pkg); game=${game%% *}; [ -n "$game" ] || { echo "$pkg is not running"; exit 1; }
  taskset -p $small $$ > /dev/null; old=; skip=; k=0
  while [ $k -le ${3:-10} ] && look $(there $game | head -1); [ $k -le ${3:-10} ]; do k=$((k + 1))
    [ -z "$n" ] || frames; [ -z "$n" ] || echo "frames/s*10 $rate late $late/1000 busy $n wait $waits% there $mine% of core $(now_cap $midcpu)/$(now_cap $bigcpu) best $best $(cat /proc/$game/task/$best/comm 2> /dev/null) |$(for x in $list; do echo " $(cat /proc/$game/task/${x%%:*}/comm 2> /dev/null):${x#*:}"; done | tr '\n' ' ')"
    sleep $EVERY; done ;;
start)
  want_pkg=${2:?package}; want_clamp=${3:-300}
  # Out of the app's cgroup first, as gpulock.sh does: Android freezes a cached app's cgroup and kills what is in it when the
  # app is stopped.
  echo $$ > /sys/fs/cgroup/cgroup.procs 2> /dev/null
  grep -q '^0::/$' /proc/$$/cgroup || { echo "could not leave the app's cgroup: $(grep '^0::' /proc/$$/cgroup)"; exit 3; }
  end_old
  pkg=$want_pkg; clamp=$want_clamp; game=; gborn=; tid=; omask=; oclamp=; own=; save
  trap put_back EXIT; trap 'exit 1' INT TERM HUP
  echo waiting > $P
  k=0; while ! pidof $pkg > /dev/null; do k=$((k + 1)); [ $k -gt 90 ] && exit 0; sleep 1; done
  taskset -p $small $$ > /dev/null   # this script itself stays out of the game's way
  game=$(pidof $pkg); game=${game%% *}; gborn=$(born $game); save; old=; skip=; high=0; low=0; lost=0; k=0
  bad=; last=0; sr=0; sl=0; there_for=0; worse=0; tight=0
  while [ -n "$gborn" ] && [ "$(born $game)" = "$gborn" ]; do k=$((k + 1))
    [ $((k % AGAIN)) = 0 ] && skip=
    every=$EVERY; [ -n "$tid" ] || frames
    if ! in_front $game; then
      [ -n "$tid" ] && { give_back; save; }
      old=; high=0; low=0; every=$EVERY; looked=0; echo away > $P
    elif [ -z "$tid" ] && [ ${late:-0} -lt $LATE_ON ] && [ $high = 0 ]; then
      old=; last=0; every=$SLOW; [ -n "$late" ] && echo "off 0 0 $late" > $P || echo noframes > $P   # nothing to do: the threads are not looked at
    elif look $tid || { [ -n "$tid" ] && [ $there_for = 0 ]; }; then
      if [ -n "$tid" ] && [ ! -d /proc/$game/task/$tid ]; then give_back; save; high=0; fi   # the thread has ended
      if [ -z "$tid" ]; then
        echo "off $n $waits ${late:-0}" > $P
        # sr, sl: rate and late frames of the looks that count towards a move
        [ $high = 0 ] && { sr=0; sl=0; seen=0; }
        if [ $waits -ge $WAIT_ON ] && [ $best != 0 ] && [ ${late:-0} -ge $LATE_ON ]; then high=$((high + 1)); elif [ $high -gt 0 ]; then high=$((high - 1)); fi
        [ -n "$late" ] && { seen=$((seen + 1)); sr=$((sr + rate)); sl=$((sl + late)); }
        if [ $high -ge $BEFORE ] && [ $best != 0 ] && [ $best = $last ]; then
          omask=$(mask_of $game $best); high=0
          if [ "$omask" != $all ]; then bad="$bad $best"; omask=   # the game or the system has placed it
          else
            tid=$best; oclamp=$(clamp_of $game $tid); own=$(there $game | tr '\n' ' '); save
            uclampset -m $clamp -p $tid; taskset -p $big $tid > /dev/null
            rate0=$((sr / seen)); late0=$((sl / seen)); sr=0; sl=0; seen=0; low=0; old=; there_for=0; worse=0; tight=0; lost=0; rose=0; judged=0; every=2; cap0=$(($(now_cap $midcpu) + $(now_cap $bigcpu)))
            name=$(cat /proc/$game/task/$tid/comm 2> /dev/null | tr ' ' '_'); note "moved: $n busy threads waited $waits%, frames/s $((rate0 / 10)), late $late0/1000"
            echo "holding $name $n $waits" > $P
          fi
        fi
        last=$best
      else
        why=
        if [ "$(mask_of $game $tid)" != $big ]; then
          # Something else places it too: again a few times, then leave it.
          lost=$((lost + 1)); note "was moved away by something else"
          [ $lost -ge 5 ] && { bad="$bad $tid"; why="left alone"; }
          taskset -p $big $tid > /dev/null; uclampset -m $clamp -p $tid
        fi
        there_for=$((there_for + 1))
        if [ $there_for = 1 ]; then
          # The wrong thread shows within a second (Kirby 58 -> 39): not a whole look of that.
          frames 40; [ -n "$rate" ] && [ $((rate * 100)) -lt $((rate0 * (100 - MUCH))) ] && { bad="$bad $tid"; why="much slower, frames/s $((rate / 10))"; }
        elif [ $judged = 0 ]; then
          frames
          if [ -n "$late" ]; then
            sr=$((sr + rate)); sl=$((sl + late)); seen=$((seen + 1))
            [ $((rate * 100)) -lt $((rate0 * (100 - WORSE))) ] && worse=$((worse + 1)) || worse=0
            [ $worse -ge 2 ] && why="slower"
            if [ $there_for -ge $TRY ]; then
              if [ $((sl * 100)) -le $((late0 * BETTER * seen)) ]; then judged=1; elif [ $there_for -ge $((2 * TRY)) ]; then why="no better"; fi
            fi
            [ -n "$why" ] && skip="$skip $tid"
            [ -n "$why" ] || [ $judged = 1 ] && note "after $seen looks: frames/s $((sr / seen / 10)), late $((sl / seen))/1000"
          fi
        fi
        [ $judged = 1 ] && every=$SLOW
        [ $there_for -gt 1 ] && [ $mine -gt 90 ] && tight=$((tight + 1)) || tight=0
        [ $tight -ge 2 ] && { skip="$skip $tid"; why="it needs $mine% of the core"; }
        # What it costs and wins is known for low limits only (2.71 §1).
        [ $(($(now_cap $midcpu) + $(now_cap $bigcpu))) -gt $((cap0 * 103 / 100)) ] && rose=$((rose + 1)) || rose=0
        [ $rose -ge 2 ] && why="the cores may clock higher again"
        # Threads it has started since are not to stay there.
        [ $((k % 10)) = 0 ] && for t in $(there $game); do [ $t = $tid ] || case " $own " in *" $t "*) ;; *) taskset -p $omask $t > /dev/null; uclampset -m ${oclamp:-0} -p $t;; esac; done
        [ $there_for -gt 1 ] && { [ $waits -lt $WAIT_OFF ] || [ $mine -lt $((BUSY / 2)) ]; } && low=$((low + 1)) || low=0
        [ $low -ge 5 ] && why="nothing waits any more"
        echo "holding $name $n $waits" > $P
        [ -n "$why" ] && { note "given back: $why${n:+; $n busy threads waited $waits%, it ran $mine%}"; give_back; save; old=; high=0; low=0; }
      fi
    fi
    sleep $every
  done ;;
*) echo "usage: sh bigcore.sh start <package> [clamp] | stop | check | status | watch <package> [samples]"; exit 1 ;;
esac
