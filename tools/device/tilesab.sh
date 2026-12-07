#!/system/bin/sh
# Pinned-frequency A/B of one vulkan_tiles configuration across drivers, alternating drivers.
# usage: su -c sh tilesab.sh <hz> <frag.spv> <reps> <tags...>   (extra env: TILES_ENV="A=1 B=2")
# Prints "tag render_median_us"; the render check is ignored (shaders other than tiles.frag
# draw something else than the reference).
R=/data/local/tmp/mali-g2; S=$R/shaders; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
hz=$1; frag=$2; reps=$3; shift 3
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
i=0
while [ $i -lt $reps ]; do
  for tag in "$@"; do
    if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
    echo $hz > $D/max_freq; echo $hz > $D/min_freq; echo $hz > $D/max_freq
    r=$(env $TILES_ENV MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=${TILES_PASSES:-9} timeout 180 $R/bin/vulkan_tiles $d $S/tiles_sample.comp.spv ${TILES_W:-1920} ${TILES_H:-1308} 41 37 $S/${TILES_VERT:-tiles_depth.vert.spv} $S/$frag 2>&1 | grep -oE 'render_median_us=[0-9.]+' | sed 's/render_median_us=//')
    echo "$tag ${r:-none} $(cat $D/cur_freq)"
  done
  i=$((i+1))
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
