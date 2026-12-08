set -e
cd /mnt/c/Users/freefrank/ownCloud/Git/mali-g2-project/tools
glslangValidator -V --vn ird_vert_spv fixtures/ird_fs.vert -o work/ird_vert.h >/dev/null
glslangValidator -V --vn ird_write_spv fixtures/ird_write.frag -o work/ird_write.h >/dev/null
glslangValidator -V --vn ird_read_spv fixtures/ird_read.frag -o work/ird_read.h >/dev/null
cat work/ird_vert.h work/ird_write.h work/ird_read.h > ird_spv.h
CC=/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
$CC -std=c11 -Wall -Wextra -Werror -O2 -Ireferences/malibridge/third_party/Vulkan-Headers-1.4.341/include \
  -I../driver/include -I../driver/include/android_stub vulkan_ird.c -o build/bin/vulkan_ird -ldl
ls -la build/bin/vulkan_ird
