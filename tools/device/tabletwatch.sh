#!/bin/bash
# Says when the tablet changes hands (tablet.sh): one line per change, on the computer, until stopped. The other session
# does not tell anyone when it is done, so a session that waits or works on the tablet keeps this running.
# usage: bash tabletwatch.sh [<own name>]   changes to and from the own name are left out, but not that others wait for it
A=${TABLET:-192.168.78.247:5555}; me=$1; old=; lost=0
while :; do
  now=$(MSYS_NO_PATHCONV=1 timeout 10 adb -s "$A" shell 'sh /data/local/tmp/tablet.sh show; echo ok' 2> /dev/null < /dev/null | tr -d '\r')
  if [ "${now##*$'\n'}" != ok ]; then
    lost=$((lost + 1)); [ $lost = 3 ] && echo "tablet: no answer from $A"
  else
    [ $lost -ge 3 ] && echo "tablet: answers again"
    lost=0; now=${now%$'\n'ok}
    [ -n "$me" ] && case $now in "$me until "*"next: "*) now="yours, but ${now##*$'\n'next: } waits: drop it soon" ;; "$me until "*"over its time"*) now="yours, over its time" ;; "$me until "*) now=yours ;; esac
    [ -n "$me" ] && now=${now%$'\n'next: "$me"}
    [ "$now" != "$old" ] && [ "$now" != yours ] && echo "tablet $(date +%H:%M:%S): ${now//$'\n'/, }"
    old=$now
  fi
  sleep 10
done
