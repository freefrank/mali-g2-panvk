#!/system/bin/sh
# TOTKDroid A/B batch: for each spec runs totkbench.sh (60 s warmup, 40 s sample, with its GPU
# memory watchdog), takes a counter_percore capture at 80 s and a screenshot at 95 s, optionally
# with the GPU pinned. Runs one after another, never overlapping.
# usage: su -c sh totkab.sh <hz|gov> <spec>...
#   spec = label:tag[:prop=value...], props are set before the launch and cleared afterwards,
#   e.g. grp2-hsr1:grp2:debug.mesa.panvk.g2.hsr=1
# Output in Download/panvk-totk: <label>-cnt.json, <label>.png, summary lines on stdout.
R=/data/local/tmp/mali-g2; out=/storage/emulated/0/Download/panvk-totk
hz=${1:?hz or gov}; shift
for spec in "$@"; do
  label=${spec%%:*}; rest=${spec#*:}; tag=${rest%%:*}
  props=; [ "$rest" != "$tag" ] && props=$(echo ${rest#*:} | tr ':' ' ')
  for p in $props; do setprop ${p%%=*} ${p#*=}; done
  [ $hz != gov ] && sh $R/pinfreq.sh $hz 115 > /dev/null 2>&1 &
  sh $R/totkbench.sh $tag 60 40 > $R/totkab-$label.out 2>&1 &
  sleep 80
  $R/bin/counter_percore > $out/$label-cnt.json 2> $out/$label-cnt.err
  sleep 9
  screencap -p $out/$label.png
  wait
  for p in $props; do setprop ${p%%=*} ""; done
  echo "== $label ($tag $props, $hz)"; cat $R/totkab-$label.out
  sleep 5
done
