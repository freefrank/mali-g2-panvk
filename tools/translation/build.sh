#!/usr/bin/env bash
# WSL. First generate the SPIR-V header, then run windows.cmd for DXBC,
# then build for Linux against a configured vkd3d-proton tree.
set -eu
src=$(cd "$(dirname "$0")" && pwd)
out=${1:?output directory}
mkdir -p "$out"
glslangValidator -V --target-env vulkan1.1 --vn work_spv -o "$out/work_spv.h" "$src/work.comp"
glslangValidator -V --target-env vulkan1.1 -DBENCH_SHARED=1 --vn tile_spv -o "$out/tile_spv.h" "$src/work.comp"
glslangValidator -V --target-env vulkan1.1 --vn draw_vs_spv -o "$out/draw_vs_spv.h" "$src/draw.vert"
glslangValidator -V --target-env vulkan1.1 -DBENCH_GRID=1 --vn draw_grid_vs_spv -o "$out/draw_grid_vs_spv.h" "$src/draw.vert"
glslangValidator -V --target-env vulkan1.1 --vn draw_ps_spv -o "$out/draw_ps_spv.h" "$src/draw.frag"
glslangValidator -V --target-env vulkan1.1 -DBENCH_MRT=1 --vn draw_mrt_ps_spv -o "$out/draw_mrt_ps_spv.h" "$src/draw.frag"
[ "${2:-}" != headers ] || exit 0
target=${2:?host or arm64}
v3=${VKD3D_SOURCE:-/root/v3/src}
build=${VKD3D_BUILD:-/root/v3/build}
cc=(gcc)
vk_lib=()
case "$target" in
    arm64)
        cc=("${CLANG:-/opt/android-ndk-r29/toolchains/llvm/prebuilt/linux-x86_64/bin/clang}"
            --target=aarch64-linux-gnu --sysroot="${SYSROOT:-/root/ddeck/sysroot}"
            -fuse-ld=lld --rtlib=libgcc --unwindlib=libgcc)
        vk_lib=(-L"${VK_LIB_DIR:-/root/ddeck/q/root/usr/lib/aarch64-linux-gnu}")
        ;;
    host) ;;
    *) echo "expected headers, host or arm64" >&2; exit 2 ;;
esac
flags=(-std=gnu11 -O2 -Wall -I"$out" -I"$v3/khronos/Vulkan-Headers/include")
for prefix in "" draw_; do
    "${cc[@]}" "${flags[@]}" "$src/${prefix}vk.c" "${vk_lib[@]}" -l:libvulkan.so.1 -o "$out/${prefix}vk-$target"
    "${cc[@]}" "${flags[@]}" -I"$v3/include" -I"$build/include" "$src/${prefix}dx.c" \
        -L"$build/libs/d3d12" -lvkd3d-proton-d3d12 "${vk_lib[@]}" -l:libvulkan.so.1 -o "$out/${prefix}dx-$target"
done
