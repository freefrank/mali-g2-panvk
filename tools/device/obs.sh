#!/system/bin/sh
# Read-only, once a second for N s: core util, gpufreq_usage 979.2 MHz row, dynamic/user_valid,
# core/top/DDR cur_freq.
n=${1:-60}; D=/sys/class/devfreq
i=0; while [ $i -lt $n ]; do
  echo "$(date +%s) util=$(cat $D/gpufreq_core/dynamic/util) u979=$(awk '$1 == 979200 { print $2 }' $D/gpufreq_core/gpufreq_usage) uv=$(cat $D/gpufreq_core/dynamic/user_valid) core=$(cat $D/gpufreq_core/cur_freq) top=$(cat $D/gpufreq_top/cur_freq) ddr=$(cat $D/ddr_devfreq/cur_freq)"
  sleep 1; i=$((i+1)); done
