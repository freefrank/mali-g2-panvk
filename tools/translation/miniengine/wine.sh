# wine.sh <seconds> <warm> <name[:ENV=V,...]>...
set -eu
cd /tmp/q577
sec=$1; warm=$2; shift 2
export DISPLAY=:577 PAN_G2_LATENCY=96
LD_LIBRARY_PATH=/tmp/q577 ./Xvfb :577 -nolisten tcp -screen 0 2560x1440x24 -noreset >xvfb.log 2>&1 &
xpid=$!
trap 'kill "$xpid" ${cpid:-} 2>/dev/null || true' EXIT
sleep 1
kill -0 "$xpid"
[ -L proton11 ] || ln -s '/root/.local/share/Steam/compatibilitytools.d/DroidDeck-Proton 11-19.10' proton11
export VK_DRIVER_FILES=/tmp/q577/lib/new.json VK_ICD_FILENAMES=/tmp/q577/lib/new.json
export WINEDLLOVERRIDES='dxgi,d3d12,d3d12core=n' PROTON_NO_ESYNC=1 PROTON_NO_FSYNC=1 WINEDEBUG=-all
export DXVK_LOG_LEVEL=info VKD3D_DEBUG=info
export STEAM_COMPAT_CLIENT_INSTALL_PATH=/root/.local/share/Steam
export STEAM_COMPAT_DATA_PATH=/tmp/q577/compat STEAM_COMPAT_INSTALL_PATH=/tmp/q577/win
export SteamAppId=97100577 STEAM_COMPAT_APP_ID=97100577 SteamGameId=97100577
cd win
if [ ! -d ../compat/pfx ]; then
  timeout 100 droiddeck-proton-run --prefix 97100577 --compatdata /tmp/q577/compat --verb run \
    /tmp/q577/win/ModelViewer.exe -bench 2 -warm 1 -offscreen 1 >../first.txt 2>../first.log || echo "first rc $?"
fi
for spec in "$@"; do
  name=${spec%%:*}; vars=; case $spec in *:*) vars=$(echo "${spec#*:}" | tr , ' ');; esac
  rm -f bench.csv bench.raw
  s=$(date +%s)
  (while :; do cat /sys/class/devfreq/gpufreq_core/cur_freq /sys/class/devfreq/gpufreq_top/cur_freq \
     /sys/class/devfreq/ddr_devfreq/cur_freq | tr '\n' ' '; echo "$(cut -d' ' -f1 /proc/uptime)"; sleep 0.25; done) \
     >../$name.clk 2>/dev/null &
  cpid=$!
  env $vars timeout $((sec + warm + 90)) ../proton11/proton runinprefix ./ModelViewer.exe \
    -bench $sec -warm $warm -offscreen 1 >../$name.txt 2>../$name.log && rc=0 || rc=$?
  kill "$cpid" 2>/dev/null || true
  echo "$name rc $rc $(($(date +%s) - s))s"
  [ -f bench.csv ] && mv bench.csv ../$name.csv
  [ -f bench.raw ] && mv bench.raw ../$name.raw
done
sleep 1
