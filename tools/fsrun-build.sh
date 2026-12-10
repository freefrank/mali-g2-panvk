set -e
cd /mnt/c/Users/freefrank/ownCloud/Git/mali-g2-project/tools
CC=/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android31-clang
$CC -std=c11 -Wall -Wextra -Werror -O2 -Ireferences/malibridge/third_party/Vulkan-Headers-1.4.341/include \
  -I../driver/include -I../driver/include/android_stub vulkan_fsrun.c -o build/bin/vulkan_fsrun -ldl -lm
$CC -std=c11 -Wall -Wextra -Werror -O2 -Ireferences/malibridge/third_party/Vulkan-Headers-1.4.341/include \
  -I../driver/include -I../driver/include/android_stub vulkan_teseq.c -o build/bin/vulkan_teseq -ldl
$CC -std=c11 -Wall -Wextra -O2 -fPIC -shared trace_ioctl.c -o build/bin/libtrace_ioctl.so -ldl -pthread
ls -la build/bin/vulkan_fsrun build/bin/vulkan_teseq build/bin/libtrace_ioctl.so
