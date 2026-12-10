#!/system/bin/sh
# Prepare /data/local/tmp/mali-g2 for regress.sh from files already on the device, so nothing large
# has to cross a slow adb link: test programs and SPIR-V from the shared-storage project copy, and
# each driver ZIP named on the command line (Download/<zip>) unpacked into drv/<tag>/.
# usage: adb shell sh /data/local/tmp/mali-g2/regress-prep.sh test74=panvk-mali-g2-hsr-cbb43fc-b5eaa811.zip ...
# A ZIP pushed separately (adb push x.zip /data/local/tmp/mali-g2/) is used when present there.
export PATH=/system/bin:/system/xbin
R=/data/local/tmp/mali-g2
P=/storage/emulated/0/mali-g2-project/tools/build
mkdir -p $R/bin $R/shaders $R/drv
for b in vulkan_msaa vulkan_tiles; do
  cmp -s $P/bin/$b $R/bin/$b || { cp $P/bin/$b $R/bin/$b && chmod 755 $R/bin/$b; }
done
cp $P/shaders/*.spv $R/shaders/
rc=0
for arg in "$@"; do
  tag=${arg%%=*}; zip=${arg#*=}
  src=$R/$zip; [ -f $src ] || src=/storage/emulated/0/Download/$zip
  # tag becomes a directory name under drv/: refuse empty, "/" and ".." (rm -rf below).
  case "$tag" in ""|*/*|*..*) echo "bad tag '$tag' in '$arg', skipped" >&2; rc=1; continue;; esac
  rm -rf "$R/drv/$tag"; mkdir -p "$R/drv/$tag"
  unzip -oq "$src" libvulkan_panfrost.so -d "$R/drv/$tag" && echo "$tag <- $src" || { echo "unzip failed: $src" >&2; rc=1; }
done
chmod -R a+rX $R
ls -l $R/bin $R/drv/*
exit $rc
