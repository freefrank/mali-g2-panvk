#!/usr/bin/env bash
# Git Bash on Windows: fetch MiniEngine (MIT), apply the benchmark patch, build it and collect the files to run.
# usage: build.sh <empty work directory>     needs VS 2022 Build Tools with the Windows SDK
set -euo pipefail
here=$(cd "$(dirname "$0")" && pwd)
work=${1:?work directory}
mkdir -p "$work" && cd "$work"
export MSYS2_ARG_CONV_EXCL='*'
msb=${MSBUILD:-/c/Program Files (x86)/Microsoft Visual Studio/2022/BuildTools/MSBuild/Current/Bin/MSBuild.exe}
if [ ! -d src ]; then
  git clone --filter=blob:none --no-checkout https://github.com/microsoft/DirectX-Graphics-Samples src
  git -C src sparse-checkout set MiniEngine
  git -C src checkout 6cbc15a0
  git -C src apply --ignore-whitespace "$here/bench.patch"
  # The scene ships converted, so DirectXTex and DirectXMesh (vcpkg) are not needed.
  cat > src/MiniEngine/Model/TextureConvert.cpp <<'C'
#include "TextureConvert.h"
void CompileTextureOnDemand(const std::wstring&, uint32_t) {}
bool ConvertToDDS(const std::wstring&, uint32_t) { return false; }
C
  cat > src/MiniEngine/Model/MeshConvert.cpp <<'C'
#include "MeshConvert.h"
#include <cstdlib>
void OptimizeMesh(Renderer::Primitive&, const glTF::Primitive&, const Math::Matrix4&) { abort(); }
C
fi
cd src/MiniEngine/ModelViewer
"$msb" ModelViewer.vcxproj -t:Restore -p:RestorePackagesConfig=true -p:Configuration=Profile -p:Platform=x64 -v:q
"$msb" ../Core/Core.vcxproj -t:Restore -p:RestorePackagesConfig=true -p:Configuration=Profile -p:Platform=x64 -v:q
"$msb" ModelViewer.slnx -m:2 -nr:false -p:CL_MPCount=4 -p:Configuration=Profile -p:Platform=Windows -v:m
cd "$work"
out=src/MiniEngine/Build/x64/Profile/Output/ModelViewer
rm -rf pkg && mkdir -p pkg/Sponza pkg/Textures
cp -r "$out/ModelViewer.exe" "$out/WinPixEventRuntime.dll" "$out/D3D12" pkg/
find src/MiniEngine/ModelViewer/Sponza -maxdepth 1 -iname '*.dds' -exec cp {} pkg/Sponza/ \;
cp src/MiniEngine/ModelViewer/Sponza/{sponza.h3d,particles.json} pkg/Sponza/
cp src/MiniEngine/ModelViewer/Textures/*.dds pkg/Textures/
du -sh pkg
