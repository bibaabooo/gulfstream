@echo off
rem Builds run\hybrid_step0.exe (rollout step 0 of the hybrid model, src\shader\README.md 11.10) with build.cmd's flags.
rem The HLSL (step0.hlsl, cost.hlsl) is compiled at run time from this folder by the DXC in DXC_DIR (copied beside the exe).
rem   run\hybrid_step0.exe suite warp      every case and every negative control on WARP (no GPU)
rem   run\hybrid_step0.exe suite hw        the same cases on the host GPU (small trip counts first, then 1000 dispatches)
rem   run\hybrid_step0.exe suite neg-hw    the negative controls that cannot hang, on the host GPU
rem   run\hybrid_step0.exe suite time      hybrid vs split wave vs wave model, and the barrier cost, on the host GPU
rem Before a host-GPU run: no other GPU job (CONTRIBUTING.md, "GPU jobs one at a time").
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0..\..\..\.."
if "%DXC_DIR%"=="" set DXC_DIR=C:\gulfstream-work\sdk\dxc
if not exist run mkdir run
if not exist build\obj\hybrid mkdir build\obj\hybrid
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /DNOMINMAX /I src\common /I "%DXC_DIR%\inc" /Fobuild\obj\hybrid\ /Fdbuild\obj\hybrid\ src\shader\tests\hybrid\step0.cpp /Fe:run\hybrid_step0.exe /link d3d12.lib dxgi.lib || exit /b 1
if not exist run\dxcompiler.dll copy /y "%DXC_DIR%\bin\x64\dxcompiler.dll" run\ >nul
if not exist run\dxil.dll copy /y "%DXC_DIR%\bin\x64\dxil.dll" run\ >nul
echo hybrid_step0: built
