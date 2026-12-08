#!/system/bin/sh
# vkCmdCopyImage timing (vulkan_copybench), GPU pinned at 979.2 MHz, LOR-like copies.
# usage: su -c sh copybench.sh <tag[:ENV=v...]>...   (vendor = vendor driver)
R=/data/local/tmp/mali-g2; D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
omin=$(cat $D/min_freq); omax=$(cat $D/max_freq)
echo 979200000 > $D/max_freq; echo 979200000 > $D/min_freq; echo 979200000 > $D/max_freq
for spec in "$@"; do
  tag=${spec%%:*}; envs=; [ "$spec" != "$tag" ] && envs=$(echo ${spec#*:} | tr ':' ' ')
  if [ $tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=$R/drv/$tag/libvulkan_panfrost.so; fi
  for sz in "1920 1308 1920 1280" "720 853 648 430" "672 430 642 430"; do
    echo "$spec $(env $envs timeout 60 $R/bin/vulkan_copybench $d $sz 8 15 2>&1 | grep -E 'COPYBENCH|failed|missing' | head -2)"
  done
done
echo $omax > $D/max_freq; echo $omin > $D/min_freq
