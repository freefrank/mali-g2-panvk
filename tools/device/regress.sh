#!/system/bin/sh
# Synthetic regression over adb: MSAA clear/sample/resolve (3 formats x 2/4/8/16 samples x
# single/array layer) and vulkan_tiles colour/depth/stencil cases, for each driver given.
#
# usage (from the PC): tools/device/adb-run.sh regress.sh   with REGRESS_DRIVERS set on the
# device, or directly: adb shell sh /data/local/tmp/mali-g2/regress.sh vendor test74 new
#
# Layout under /data/local/tmp/mali-g2 (prepare with tools/device/regress-prep.sh):
#   bin/vulkan_msaa bin/vulkan_tiles   shaders/*.spv   drv/<tag>/libvulkan_panfrost.so
# "vendor" means /vendor/lib64/hw/vulkan.mali.so. REGRESS_SUITES="msaa" or "tiles" runs one part;
# "depthrb" (not in the default "msaa tiles") adds depth/stencil read-back cases.
# Output: /storage/emulated/0/Download/panvk-regress/<tag>.txt, one "case PASS|FAIL [us]" line each.
export PATH=/system/bin:/system/xbin
unset LD_PRELOAD LD_LIBRARY_PATH
tags="${*:-${REGRESS_DRIVERS:-vendor}}"
suites="${REGRESS_SUITES:-msaa tiles}"
/system/bin/su -c "
fmts='37 97 122'
R=/data/local/tmp/mali-g2
out=/storage/emulated/0/Download/panvk-regress
mkdir -p \$out
export LD_LIBRARY_PATH=/vendor/lib64:/vendor/lib64/egl:/system/lib64
S=\$R/shaders
for tag in $tags; do
  if [ \$tag = vendor ]; then d=/vendor/lib64/hw/vulkan.mali.so; else d=\$R/drv/\$tag/libvulkan_panfrost.so; fi
  f=\$out/\$tag.txt
  : > \$f
  case \" $suites \" in *\" msaa \"*) ;; *) fmts=;; esac
  for fmt in \$fmts; do for n in 2 4 8 16; do for layer in 0 1; do
    # vulkan_msaa only checks whether MALI_G2_MSAA_LAYER exists, so leave it unset for one layer.
    if [ \$layer = 1 ]; then spv=\$S/msaa_sample-array.comp.spv; L=MALI_G2_MSAA_LAYER=1; else spv=\$S/msaa_sample.comp.spv; L=X=0; fi
    r=\$(env MALI_G2_MSAA_CLEAR=1 \$L timeout 30 \$R/bin/vulkan_msaa \$d - \$spv \$fmt \$n 2>&1 | grep -c MSAA_PASS)
    [ \"\$r\" -ge 1 ] && echo \"msaa-fmt\$fmt-s\$n-l\$layer PASS\" >> \$f || echo \"msaa-fmt\$fmt-s\$n-l\$layer FAIL\" >> \$f
  done; done; done
  tiles() { name=\$1; shift
    r=\$(env \"\$@\" MALI_G2_TILES_TIMING=1 MALI_G2_TILES_PASSES=9 timeout 120 \$R/bin/vulkan_tiles \$d \$S/tiles_sample.comp.spv 1920 1308 41 37 \$S/tiles_depth.vert.spv \$S/tiles.frag.spv 2>&1 | grep -oE 'TILES_(PASS|FAIL)|render_median_us=[0-9.]+' | sed 's/TILES_//; s/render_median_us=//' | tr '\n' ' ')
    echo \"tiles-\$name \${r:-FAIL}\" >> \$f
  }
  case \" $suites \" in *\" tiles \"*|*\" depthrb \"*) ;; *) echo \"\$tag pass=\$(grep -c ' PASS' \$f) fail=\$(grep -c FAIL \$f)\"; continue;; esac
  case \" $suites \" in *\" tiles \"*)
  tiles rgba8 X=0
  tiles rgba16f MALI_G2_TILES_RT_FORMAT=97
  tiles d16 MALI_G2_TILES_DEPTH_FORMAT=124
  tiles d32 MALI_G2_TILES_DEPTH_FORMAT=126
  tiles d24s8 MALI_G2_TILES_DEPTH_FORMAT=129
  tiles d32s8 MALI_G2_TILES_DEPTH_FORMAT=130
  tiles rgba16f-d32s8 MALI_G2_TILES_RT_FORMAT=97 MALI_G2_TILES_DEPTH_FORMAT=130
  tiles d24s8-reverse MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_REVERSE_DEPTH=1
  tiles d24s8-reject MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_REJECT_DEPTH=1
  tiles d24s8-blend-scissor-load-partial MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_WHITE=1 MALI_G2_TILES_BLEND=1 MALI_G2_TILES_SCISSOR=1 MALI_G2_TILES_LOAD_DRAW=1 MALI_G2_TILES_PARTIAL_RENDER=1
  tiles idx16 MALI_G2_TILES_INDEX_BITS=16
  tiles idx32-negoffset MALI_G2_TILES_INDEX_BITS=32 MALI_G2_TILES_VERTEX_OFFSET=-30000
  ;; esac
  # Opt-in (REGRESS_SUITES=\"depthrb\" or \"msaa tiles depthrb\"): the cases above never read the
  # depth/stencil values back, these do (DEPTH_READBACK) and also round-trip them (DEPTH_ROUNDTRIP).
  case \" $suites \" in *\" depthrb \"*)
  tiles d16-rb MALI_G2_TILES_DEPTH_FORMAT=124 MALI_G2_TILES_DEPTH_READBACK=1
  tiles d32-rb MALI_G2_TILES_DEPTH_FORMAT=126 MALI_G2_TILES_DEPTH_READBACK=1
  tiles d24s8-rb MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_DEPTH_READBACK=1
  tiles d32s8-rb MALI_G2_TILES_DEPTH_FORMAT=130 MALI_G2_TILES_DEPTH_READBACK=1
  tiles d24s8-roundtrip MALI_G2_TILES_DEPTH_FORMAT=129 MALI_G2_TILES_DEPTH_ROUNDTRIP=1
  tiles d32s8-roundtrip MALI_G2_TILES_DEPTH_FORMAT=130 MALI_G2_TILES_DEPTH_ROUNDTRIP=1
  ;; esac
  echo \"\$tag pass=\$(grep -c ' PASS' \$f) fail=\$(grep -c FAIL \$f)\"
done
chmod -R a+r \$out
"
