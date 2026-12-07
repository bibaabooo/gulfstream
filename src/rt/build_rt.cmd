@echo off
rem Builds src\rt (ray tracing bench, node test, tests) into run\ and runs the quick tests. Called by build.cmd with
rem the VS environment set. GDKX_INC: the console SDK's headers (outside this tree); DXC_DIR: the public DirectX
rem Shader Compiler (header to compile against).
setlocal
cd /d "%~dp0..\.."
if "%GDKX_INC%"=="" set GDKX_INC=C:\gulfstream-work\gdkx-ref\sdk\include
if "%DXC_DIR%"=="" set DXC_DIR=C:\gulfstream-work\sdk\dxc
if not exist build\obj\rt mkdir build\obj\rt
set RXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I src\common /I src\rt /Fobuild\obj\rt\ /Fdbuild\obj\rt\
%RXX% /c src\rt\rt_scene.cpp src\rt\rt_arena.cpp src\rt\rt_walk.cpp || exit /b 1
lib /nologo /OUT:build\obj\bvhbench.lib build\obj\rt\rt_scene.obj build\obj\rt\rt_arena.obj build\obj\rt\rt_walk.obj || exit /b 1
rem bvh_build.exe: the SDK's own builder (its PC driver, loaded from the SDK folder at run time) builds the bench
rem scenes' bottom levels into files outside the tree (default C:\gulfstream-work\xl-scratch\rt2\bvh, XL_RT_DATA).
%RXX% /I "%GDKX_INC%" src\rt\rt_sdkbuild.cpp build\obj\bvhbench.lib /Fe:run\bvh_build.exe /link ole32.lib || exit /b 1
rem bvh_test.exe: the C++ node test against the SDK's software model (its CPU traversal header, compiled from the SDK
rem folder in rt_sdkcpu.cpp only), the structures validated, both traversals against the brute-force reference.
%RXX% /I "%GDKX_INC%" /c src\rt\rt_sdkcpu.cpp || exit /b 1
%RXX% src\rt\rt_test.cpp build\obj\rt\rt_sdkcpu.obj build\obj\bvhbench.lib /Fe:run\bvh_test.exe || exit /b 1
rem bvh_gputest.exe: xl_bvh_test in HLSL on the GPU against the C++ mirror; host ray queries against the reference.
if exist src\rt\rt_gputest.cpp (
    %RXX% /I "%DXC_DIR%\inc" src\rt\rt_gputest.cpp build\obj\bvhbench.lib /Fe:run\bvh_gputest.exe /link d3d12.lib dxgi.lib || exit /b 1
)
if "%XL_RT_SKIP_TESTS%"=="1" exit /b 0
run\bvh_build.exe >nul || (echo bvh_build FAILED: run run\bvh_build.exe & exit /b 1)
run\bvh_test.exe --quick >build\obj\rt\bvh_test.log || (echo bvh_test FAILED: see build\obj\rt\bvh_test.log & exit /b 1)
echo bvh_test: passed
exit /b 0
