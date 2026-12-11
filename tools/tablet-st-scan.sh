#!/bin/sh
# Ask the tablet's Syncthing (Syncthing-Fork, REST on 127.0.0.1:8384) to rescan the mali-g2-sync
# folder; on Android it often misses changes until a manual rescan. The API key is read from the
# app's config on the device and never printed. usage: sh tools/tablet-st-scan.sh [adb serial]
export MSYS_NO_PATHCONV=1
S=${1:-100.126.137.8:34765}
C=/data/data/com.github.catfriend1.syncthingfork/files/config.xml
key=$(timeout 20 adb -s $S shell "su -c 'sed -n \"s:.*<apikey>\(.*\)</apikey>.*:\1:p\" $C'" | tr -d '\r')
[ -n "$key" ] || { echo "no api key"; exit 1; }
adb -s $S forward tcp:18384 tcp:8384 > /dev/null
curl -sk -X POST -H "X-API-Key: $key" "https://127.0.0.1:18384/rest/db/scan?folder=mali-g2-sync" -w "scan http=%{http_code}\n" -o /dev/null
curl -sk -H "X-API-Key: $key" "https://127.0.0.1:18384/rest/db/status?folder=mali-g2-sync" | python -c "import sys,json; d=json.load(sys.stdin); print('state', d.get('state'), 'need', d.get('needFiles'), 'needBytes', d.get('needBytes'))"
adb -s $S forward --remove tcp:18384
