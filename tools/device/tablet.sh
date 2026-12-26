#!/system/bin/sh
# Whose turn it is on the tablet: one file, so that sessions do not take the screen or the GPU from each other.
# usage: sh tablet.sh take <who> <minutes> <what for>   0: it is yours (again: a new time); 1: not now, and you are next in line
#        sh tablet.sh drop <who>                        give it back: after every run, not only at the end of the work
#        sh tablet.sh show                              who has it and who waits
# Ask again every 15 s or so while you wait: a place in line that is not renewed for WAIT seconds is lost, and one that
# is keeps the others from taking the tablet again before you. A turn that is over its time can be taken by the next one.
F=${TABLET_FILE:-/data/local/tmp/tablet.lock}; N=$F.next; WAIT=60
umask 0; now=$(date +%s)
who=; end=0; what=; [ "$1" = show ] || { exec 9>> $F.guard; flock 0 <&9 || exit 2; } # mksh closes 9 for flock itself
[ -s $F ] && { read who end what < $F; }
next=; seen=0; [ -s $N ] && read next seen < $N
[ $((now - seen)) -gt $WAIT ] && next=
[ -n "$who" ] && [ $now -ge $end ] && { over=" (over its time)"; } || over=
case $1 in
take)
  me=${2:?who}; min=${3:?minutes}; shift 3
  case "$me$min" in *[!A-Za-z0-9_-]*) echo "who: letters, digits, - and _ only; minutes: a number"; exit 2 ;; esac
  if [ "$who" != "$me" ]; then
    if [ -n "$who" ] && [ -z "$over" ]; then why="$who has it for $(((end - now + 59) / 60)) more min: $what"
    elif [ -n "$next" ] && [ "$next" != "$me" ]; then why="$next is next"
    else why=; fi
    if [ -n "$why" ]; then
      [ -z "$next" ] || [ "$next" = "$me" ] && echo "$me $now" > $N
      echo "busy: $why"; exit 1
    fi
    [ "$next" = "$me" ] && rm -f $N
  fi
  echo "$me $((now + min * 60)) $*" > $F.new && mv -f $F.new $F && echo "yours until $(date -d @$((now + min * 60)) +%H:%M)" ;;
drop)
  me=${2:?who}
  [ -n "$who" ] && [ "$who" != "$me" ] && { echo "not yours: $who has it"; exit 1; }
  rm -f $F; [ "$next" = "$me" ] && rm -f $N; echo "free${next:+, $next is next}" ;;
show)
  if [ -n "$who" ]; then echo "$who until $(date -d @$end +%H:%M)$over: $what"; else echo free; fi
  [ -n "$next" ] && echo "next: $next"; exit 0 ;;
*) echo "usage: sh tablet.sh take <who> <minutes> <what for> | drop <who> | show"; exit 2 ;;
esac
