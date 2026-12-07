#!/system/bin/sh
# Fixed-frequency vulkan_tiles timing: pins the GPU to $FREQ (min=max, re-pinned before every
# run because the system restores it after ~30 s), then runs each case for each driver,
# alternating drivers, and prints "case tag render_median_us freq_before freq_after".
# usage: adb shell sh /data/local/tmp/mali-g2/tilesfreq.sh [freq_hz] [tags...]
#   tags default: vendor test74.  Cases: TILES_CASES (default "rgba8 d24s8 d32s8 rgba16f-d32s8").
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
FREQ=${1:-979200000}; shift
tags="${*:-vendor test74}"
cases="${TILES_CASES:-rgba8 d24s8 d32s8 rgba16f-d32s8}"
reps=${TILES_REPS:-2}
/system/bin/su -c "
R=/data/local/tmp/mali-g2
S=\$R/shaders
D=/sys/class/devfreq/gpufreq_core
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
omin=\$(cat \$D/min_freq); omax=\$(cat \$D/max_freq)
pin() { echo $FREQ > \$D/max_freq; echo $FREQ > \$D/min_freq; echo $FREQ > \$D/max_freq; }
for c in $cases; do
  case \$c in
    rgba8) E=X=0;;
    rgba16f) E=MALI_G2_TILES_RT_FORMAT=97;;
    d16) E=MALI_G2_TILES_DEPTH_FORMAT=124;;
    d24s8) E=MALI_G2_TILES_DEPTH_FORMAT=129;;
    d32s8) E=MALI_G2_TILES_DEPTH_FORMAT=130;;
    rgba16f-d32s8) E='MALI_G2_TILES_RT_FORMAT=97 MALI_G2_TILES_DEPTH_FORMAT=130';;
    reverse) E='MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_REVERSE_DEPTH=1';;
    reject) E='MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_REJECT_DEPTH=1';;
    *) E=\$c;;
  esac
  i=0
  while [ \$i -lt $reps ]; do
    for tag in $tags; do
      if [ \$tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=\$R/drv/\$tag/libvulkan_panfrost.so; fi
      pin; f0=\$(cat \$D/cur_freq)
      r=\$(env \$E $TILES_EXTRA MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=${TILES_PASSES:-9} timeout 120 \$R/bin/vulkan_tiles \$d \$S/tiles_sample.comp.spv ${TILES_W:-1920} ${TILES_H:-1308} 41 37 \$S/tiles_depth.vert.spv \$S/${TILES_FRAG:-tiles.frag.spv} 2>&1 | grep -oE 'TILES_FAIL|render_median_us=[0-9.]+' | sed 's/render_median_us=//' | tr '\n' ' ')
      f1=\$(cat \$D/cur_freq)
      echo \"\$c \$tag \$r \$f0 \$f1\"
    done
    i=\$((i+1))
  done
done
echo \$omax > \$D/max_freq; echo \$omin > \$D/min_freq
"
