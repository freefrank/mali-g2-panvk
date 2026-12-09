#!/system/bin/sh
# Hold the GPU at a fixed frequency for a while (re-pinned every 5 s, the system restores it
# after ~30 s), then restore the limits.
# usage: su -c sh pinfreq.sh <hz> <seconds> [delay_s] [devfreq dir, default gpufreq_core]
D=${4:-/sys/class/devfreq/gpufreq_core}
hz=${1:?hz}; secs=${2:?seconds}; sleep ${3:-0}
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
end=$(( $(date +%s) + secs ))
while [ $(date +%s) -lt $end ]; do
  echo $hz > $D/max_freq; echo $hz > $D/min_freq; echo $hz > $D/max_freq
  sleep 5
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
