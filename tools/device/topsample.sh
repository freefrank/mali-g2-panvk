#!/system/bin/sh
# Sample GPU core util / top freq every 2 s for N samples: label util top_cur core_cur
n=${1:-10}
D=/sys/class/devfreq
i=0; while [ $i -lt $n ]; do
  echo "$(cat $D/gpufreq_core/dynamic/util) $(cat $D/gpufreq_top/cur_freq) $(cat $D/gpufreq_core/cur_freq) $(cat $D/gpufreq_top/target_freq)"
  sleep 2; i=$((i+1)); done
