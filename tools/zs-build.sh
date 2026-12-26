set -eu
cd "$(dirname "$0")"
ZS_DERIV=${ZS_DERIV:-0}
case "$ZS_DERIV" in
  0) suffix= ;;
  1) suffix=_deriv ;;
  *) echo "ZS_DERIV must be 0 or 1" >&2; exit 2 ;;
esac
W=${ZS_WORK:-work/zs$suffix}
OUT=${ZS_OUT:-build/bin/vulkan_zs$suffix}
mkdir -p "$W" "$(dirname "$OUT")"
compile_shader() {
  glslangValidator -V --target-env vulkan1.1 -DZS_DERIV="$ZS_DERIV" "$@" > /dev/null
}
compile_shader --vn zs_vert_spv fixtures/zs.vert -o "$W/vert.h"
compile_shader -DPREPARE -DDEPTH_LAYOUT=0 --vn zs_prepare_spv fixtures/zs.frag -o "$W/prepare.h"
for i in 0 1 2 3; do
  compile_shader -DDEPTH_LAYOUT=$i --vn zs_frag${i}_spv fixtures/zs.frag -o "$W/frag$i.h"
  compile_shader -DDEPTH_LAYOUT=$i fixtures/zs.frag -o "$W/frag$i.spv"
  spirv-val --target-env vulkan1.1 "$W/frag$i.spv"
  compile_shader -DSIDE_EFFECTS -DDEPTH_LAYOUT=$i --vn zs_sidefx${i}_spv fixtures/zs.frag -o "$W/sidefx$i.h"
  compile_shader -DSIDE_EFFECTS -DDEPTH_LAYOUT=$i fixtures/zs.frag -o "$W/sidefx$i.spv"
  spirv-val --target-env vulkan1.1 "$W/sidefx$i.spv"
done
cat "$W/vert.h" "$W/prepare.h" "$W"/frag?.h "$W"/sidefx?.h > "$W/zs_spv.h"
CC=${CC:-/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang}
"$CC" -std=c11 -Wall -Wextra -Werror -O2 -DZS_DERIV="$ZS_DERIV" -I"$W" \
  -I../references/malibridge/third_party/Vulkan-Headers-1.4.341/include \
  -I../driver/include -I../driver/include/android_stub vulkan_zs.c -o "$OUT" -ldl
ls -l "$OUT"
