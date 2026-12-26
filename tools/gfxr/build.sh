#!/bin/sh
# WSL Ubuntu, with the same NDK and glibc sysroot as the DroidDeck driver.
set -eu
here=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
root=${GFXR_ROOT:-"$HOME/gfxr438"}
src="$root/src"
rev=f051b2884fe9b949c96204d869d2dee4fade27aa
if [ ! -d "$src" ]; then
    git clone --depth=1 --branch vulkan-sdk-1.4.370.0 https://github.com/LunarG/gfxreconstruct.git "$src"
fi
[ "$(git -C "$src" rev-parse HEAD)" = "$rev" ] || { echo "Expected $rev in $src" >&2; exit 1; }
git -C "$src" submodule update --init --depth 1 external/Vulkan-Headers external/SPIRV-Headers
export CMAKE_BUILD_PARALLEL_LEVEL=${JOBS:-2}
configure() {
    cmake -S "$src" -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_WERROR=OFF -DRUN_TESTS=OFF \
        -DGFXRECON_ENABLE_OPENXR=OFF -DGFXRECON_TOCPP_SUPPORT=OFF \
        -Dnlohmann_json_DIR="$src/external/nlohmann-json/share/cmake/nlohmann_json" "$@"
}
case "${1:-layer}" in
    layer|replay)
        export PKG_CONFIG_SYSROOT_DIR=/root/mali-g2-project/driver/build-linux-sysroot
        export PKG_CONFIG_LIBDIR="$PKG_CONFIG_SYSROOT_DIR/usr/lib/aarch64-linux-gnu/pkgconfig:$PKG_CONFIG_SYSROOT_DIR/usr/share/pkgconfig"
        if [ "${1:-layer}" = replay ]; then
            patch_loop() {
                tr -d '\r' < "$here/loop-timing.patch" | git -C "$src" apply "$@"
            }
            patch_loop
            trap 'patch_loop -R' EXIT
            configure -B "$root/build-replay" -DCMAKE_TOOLCHAIN_FILE="$here/aarch64-linux.cmake" \
                -DZLIB_USE_STATIC_LIBS=TRUE -DBUILD_WSI_XCB_SUPPORT=OFF -DBUILD_WSI_XLIB_SUPPORT=OFF \
                -DBUILD_WSI_WAYLAND_SUPPORT=OFF -DBUILD_WSI_DISPLAY_SUPPORT=OFF -DHEADLESS=ON
            cmake --build "$root/build-replay" --target gfxrecon-replay
            cmake --install "$root/build-replay/tools/replay" --strip --prefix "$root/build-replay/stage"
            sha256sum "$root/build-replay/stage/bin/gfxrecon-replay"
            exit 0
        fi
        configure -B "$root/build" -DCMAKE_TOOLCHAIN_FILE="$here/aarch64-linux.cmake" -DZLIB_USE_STATIC_LIBS=TRUE
        cmake --build "$root/build" --target VkLayer_gfxreconstruct VkLayer_gfxreconstruct_json
        sha256sum "$root/build/layer/libVkLayer_gfxreconstruct.so" "$root/build/layer/VkLayer_gfxreconstruct.json"
        ;;
    host)
        configure -B "$root/build-host" -DCMAKE_C_COMPILER=/usr/bin/gcc -DCMAKE_CXX_COMPILER=/usr/bin/g++ \
            -DBUILD_WSI_XCB_SUPPORT=OFF -DBUILD_WSI_XLIB_SUPPORT=OFF -DBUILD_WSI_WAYLAND_SUPPORT=OFF \
            -DBUILD_WSI_DISPLAY_SUPPORT=OFF -DHEADLESS=ON
        cmake --build "$root/build-host" --target gfxrecon-info gfxrecon-convert gfxrecon-replay
        "$root/build-host/tools/info/gfxrecon-info" --version
        ;;
    *) echo "Usage: $0 [layer|replay|host]" >&2; exit 2 ;;
esac
