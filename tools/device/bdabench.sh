#!/system/bin/sh
# Per-pixel constant reads: UBO (tiles_uboN) vs buffer_reference through a push-constant address
# (tiles_bdaN, like Xenia/DXC RawBufferLoad), vendor driver vs a panvk build, GPU pinned.
# usage: sh bdabench.sh <tag>
R=/data/local/tmp/mali-g2; S=$R/shaders; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
tag=$1
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
for rep in 1 2; do
for drv in vendor $tag; do
  if [ $drv = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$drv/libvulkan_panfrost.so; fi
  for fs in tiles_tint tiles_ubo16 tiles_ubo32 tiles_bda0 tiles_bda16 tiles_bda32; do
    extra=""; case $fs in tiles_bda*) extra="MALI_G2_TILES_BDA=1";; esac
    r=$(env MALI_G2_TILES_TINT=1 MALI_G2_TILES_BINDING=2 MALI_G2_TILES_UBO_SIZE=1024 MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=9 $extra \
      timeout 60 $R/bin/vulkan_tiles $d $S/tiles_sample_b2.comp.spv 1920 1308 41 37 $S/tiles_depth.vert.spv $S/$fs.frag.spv 2>&1 |
      grep -o -E "TILES_(PASS|FAIL)|render_bad=[0-9]+|render_median_us=[0-9.]+" | tr '\n' ' ')
    echo "$drv $fs $r $(cat $D/cur_freq)"
  done
done
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
