#!/system/bin/sh
# TOTKDroid hardware counter capture: starts totkbench.sh <tag> (with its GPU memory watchdog),
# waits <delay> s into the run, takes one counter_percore capture (~6 s) and keeps it as
# Download/panvk-totk/<tag>-cnt.json. usage: su -c sh totkcnt.sh <tag> [delay_s]
R=/data/local/tmp/mali-g2; out=/storage/emulated/0/Download/panvk-totk
tag=${1:?tag}; delay=${2:-80}
sh $R/totkbench.sh $tag 60 40 > $R/totkcnt-$tag.out 2>&1 &
sleep $delay
$R/bin/counter_percore > $out/$tag-cnt.json 2> $out/$tag-cnt.err
wait
cat $R/totkcnt-$tag.out
