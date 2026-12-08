#!/system/bin/sh
# Per-render-pass GPU time: vulkan_tiles 64x64, many passes per frame, GPU pinned at 979.2 MHz.
# usage: su -c sh passlat.sh <tag[:ENV=v...]>...   (vendor = vendor driver; TILES_FRAG, PASSES)
R=/data/local/tmp/mali-g2; S=$R/shaders; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
p=${PASSES:-600}
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
for spec in "$@"; do
  tag=${spec%%:*}; envs=; [ "$spec" != "$tag" ] && envs=$(echo ${spec#*:} | tr ':' ' ')
  if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
  for nb in 0 1; do
    nbe=; [ $nb = 1 ] && nbe=MALI_G2_TILES_NO_BARRIER=1
    r=$(env $envs $nbe MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=$p timeout 120 $R/bin/vulkan_tiles $d \
        $S/tiles_sample.comp.spv 64 64 8 37 $S/tiles_depth.vert.spv $S/${TILES_FRAG:-tiles.frag.spv} 2>&1 |
        grep -oE 'render_median_us=[0-9.]+' | sed 's/render_median_us=//')
    echo "$spec no_barrier=$nb frame_us=${r:-none} per_pass_us=$(echo "${r:-0} $p" | awk '{printf "%.2f", $1/$2}')"
  done
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
