#!/system/bin/sh
# Pinned-frequency vulkan_tiles run with the reference check: prints PASS/FAIL, bad pixel count
# and render time for each "env" argument (use X=0 for none; join several variables with ","; TILES_COMP picks the compute shader).
# usage: su -c sh tilescheck.sh <tag> <frag.spv> <env...>
R=/data/local/tmp/mali-g2; S=$R/shaders; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
tag=$1; frag=$2; shift 2
if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
for e in "$@"; do
  echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
  r=$(env $(echo $e | tr ',' ' ') MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=${TILES_PASSES:-9} timeout 180 $R/bin/vulkan_tiles $d $S/${TILES_COMP:-tiles_sample.comp.spv} ${TILES_W:-1920} ${TILES_H:-1308} ${TILES_FRAMES:-41} 37 $S/${TILES_VERT:-tiles_depth.vert.spv} $S/$frag 2>&1 | grep -oE 'TILES_(PASS|FAIL)|render_bad=[0-9]+|render_median_us=[0-9.]+' | tr '\n' ' ')
  echo "$tag $e: ${r:-none} $(cat $D/cur_freq)"
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
