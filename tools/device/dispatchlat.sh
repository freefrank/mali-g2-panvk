#!/system/bin/sh
# Per-dispatch GPU time of 1000 small dispatches with different barriers between them, vendor vs
# panvk, GPU pinned at 979.2 MHz. usage: su -c sh dispatchlat.sh <tag[:ENV=v...]>... (vendor = vendor driver)
R=/data/local/tmp/mali-g2; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
for spec in "$@"; do
  tag=${spec%%:*}; envs=; [ "$spec" != "$tag" ] && envs=$(echo ${spec#*:} | tr ':' ' ')
  if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
  for mode in 0 1 2 3; do
    for g in 1 16; do
      echo "$spec $(env $envs timeout 60 $R/bin/vulkan_dispatch $d 1000 $g $mode 2>&1 | grep -a DISPATCH_RESULT)"
    done
  done
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
