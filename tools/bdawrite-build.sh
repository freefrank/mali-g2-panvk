set -e
cd /mnt/c/Users/freefrank/ownCloud/Git/mali-g2-project/tools
mkdir -p work build/bin
glslangValidator -V --target-env vulkan1.2 --vn bdawrite_vert_spv fixtures/bdawrite.vert -o work/bdawrite_vert.h >/dev/null
glslangValidator -V --target-env vulkan1.2 --vn bdawrite_frag_spv fixtures/bdawrite.frag -o work/bdawrite_frag.h >/dev/null
glslangValidator -V --target-env vulkan1.2 -DOUTSIDE --vn bdawrite_frag_outside_spv fixtures/bdawrite.frag -o work/bdawrite_frag_outside.h >/dev/null
glslangValidator -V --target-env vulkan1.2 -DPILOT --vn bdawrite_frag_pilot_spv fixtures/bdawrite.frag -o work/bdawrite_frag_pilot.h >/dev/null
glslangValidator -V --target-env vulkan1.2 --vn bdawrite_comp_spv fixtures/bdawrite.comp -o work/bdawrite_comp.h >/dev/null
{ echo '#pragma once'; cat work/bdawrite_vert.h work/bdawrite_frag.h work/bdawrite_frag_outside.h work/bdawrite_frag_pilot.h work/bdawrite_comp.h \
  | grep -v '^\s*#pragma once' | sed 's/^const uint32_t/static const uint32_t/'; } > bdawrite_spv.h
CC=/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
$CC -std=c11 -Wall -Wextra -Werror -O2 -Ireferences/malibridge/third_party/Vulkan-Headers-1.4.341/include \
  -I../driver/include -I../driver/include/android_stub vulkan_bdawrite.c -o build/bin/vulkan_bdawrite -ldl
ls -la build/bin/vulkan_bdawrite
