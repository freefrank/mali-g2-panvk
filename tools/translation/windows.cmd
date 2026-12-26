@echo off
setlocal
rem Run in an x64 developer prompt. Both clients use the same command line.
set "src=%~dp0"
if "%~1"=="" exit /b 2
if not exist "%~1" mkdir "%~1"
pushd "%~1" || exit /b 1
fxc /nologo /T cs_5_1 /E main /O3 /Fh work_dxbc.h /Vn work_dxbc "%src%work.hlsl" || goto error
fxc /nologo /T cs_5_1 /E main /O3 /D BENCH_SHARED=1 /Fh tile_dxbc.h /Vn tile_dxbc "%src%work.hlsl" || goto error
cl /nologo /O2 /std:c11 /MT /I. "%src%dx.c" /Fe:dx.exe d3d12.lib || goto error
fxc /nologo /T vs_5_1 /E vs_main /O3 /Fh draw_vs_dxbc.h /Vn draw_vs_dxbc "%src%draw.hlsl" || goto error
fxc /nologo /T vs_5_1 /E vs_main /O3 /D BENCH_GRID=1 /Fh draw_grid_vs_dxbc.h /Vn draw_grid_vs_dxbc "%src%draw.hlsl" || goto error
fxc /nologo /T ps_5_1 /E ps_main /O3 /Fh draw_ps_dxbc.h /Vn draw_ps_dxbc "%src%draw.hlsl" || goto error
fxc /nologo /T ps_5_1 /E ps_main /O3 /D BENCH_MRT=1 /Fh draw_mrt_ps_dxbc.h /Vn draw_mrt_ps_dxbc "%src%draw.hlsl" || goto error
cl /nologo /O2 /std:c11 /MT /I. "%src%draw_dx.c" /Fe:draw_dx.exe d3d12.lib || goto error
rem Use the installed SDK import library, or generate one from Vulkan entry points.
if defined VULKAN_SDK (
   set "inc=%VULKAN_SDK%\Include"
   set "libvk=%VULKAN_SDK%\Lib\vulkan-1.lib"
) else (
   set "inc=%src%..\..\references\malibridge\third_party\Vulkan-Headers-1.4.341\include"
   set "libvk=vulkan-1.lib"
   powershell.exe -NoProfile -Command "$names=[regex]::Matches(((Get-Content -Raw -LiteralPath ($env:src+'vk.c'))+(Get-Content -Raw -LiteralPath ($env:src+'draw_vk.c'))),'\bvk[A-Z]\w+(?=\()') | ForEach-Object Value | Sort-Object -Unique; @('LIBRARY vulkan-1.dll','EXPORTS')+$names | Set-Content -Encoding ascii vulkan.def" || goto error
   lib /nologo /def:vulkan.def /machine:x64 /out:vulkan-1.lib || goto error
)
cl /nologo /O2 /std:c11 /MT /I. /I"%inc%" "%src%vk.c" /Fe:vk.exe "%libvk%" || goto error
cl /nologo /O2 /std:c11 /MT /I. /I"%inc%" "%src%draw_vk.c" /Fe:draw_vk.exe "%libvk%" || goto error
popd
exit /b 0
:error
popd
exit /b 1
