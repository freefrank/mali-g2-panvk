#!/system/bin/sh
# Profile a running TOTKDroid: per-thread CPU (top -H), GPU usage and frequency samples, and a
# simpleperf CPU profile. Run as root next to totkbench.sh, after its warmup.
# usage: su -c sh /data/local/tmp/mali-g2/totkprof.sh <tag> [seconds]
export PATH=/system/bin:/system/xbin
tag=${1:?tag}; secs=${2:-10}
P=com.totkrecompandroid
out=/data/local/tmp/mali-g2/prof-$tag
mkdir -p $out
pid=$(pidof $P) || { echo "no $P"; exit 1; }
D=/sys/class/devfreq/gpufreq_core
( i=0; while [ $i -lt $secs ]; do echo "$(cat $D/cur_freq) $(cat $D/gpufreq_usage 2>/dev/null | tr '\n' ' ')"; sleep 1; i=$((i+1)); done ) > $out/gpu.txt &
top -H -b -n 1 -d $secs -p $pid -o TID,%CPU,NAME | head -30 > $out/top.txt &
simpleperf record -p $pid --duration $secs -f 2000 -o $out/perf.data > /dev/null 2>&1
wait
simpleperf report -i $out/perf.data --sort dso -n 2>/dev/null | head -30 > $out/dso.txt
simpleperf report -i $out/perf.data --sort dso,symbol 2>/dev/null | head -60 > $out/sym.txt
echo done $out
