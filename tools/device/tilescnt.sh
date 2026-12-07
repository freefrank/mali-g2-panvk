#!/system/bin/sh
# Hardware counters during a long vulkan_tiles render: pins 979.2 MHz, starts vulkan_tiles with
# many passes per frame, waits <delay> s, takes one counter_percore capture (~6 s) into
# Download/panvk-totk/<label>-cnt.json and prints the render median.
# usage: su -c sh tilescnt.sh <label> <tag> <frag.spv> <env,env,...> [passes] [frames] [delay]
R=/data/local/tmp/mali-g2; S=$R/shaders; D=/sys/class/devfreq/gpufreq_core
out=/storage/emulated/0/Download/panvk-totk
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
label=$1; tag=$2; frag=$3; e=$4; passes=${5:-600}; frames=${6:-6}; delay=${7:-4}
if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
env $(echo $e | tr ',' ' ') MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=$passes timeout 300 \
  $R/bin/vulkan_tiles $d $S/${TILES_COMP:-tiles_sample.comp.spv} ${TILES_W:-1920} ${TILES_H:-1308} \
  $frames 37 $S/${TILES_VERT:-tiles_depth.vert.spv} $S/$frag > $R/tilescnt-$label.out 2>&1 &
sleep $delay
$R/bin/counter_percore > $out/$label-cnt.json 2> $out/$label-cnt.err
wait
echo "$label $(grep -oE 'render_median_us=[0-9.]+' $R/tilescnt-$label.out) $(cat $D/cur_freq)"
echo $omax > $D/max_freq; echo $omin > $D/min_freq
