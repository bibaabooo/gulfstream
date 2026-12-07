@echo off
rem Builds xlup (run\xlup.dll + build\obj\upscale\xlup.lib) and its standalone test program (run\xlup_test.exe),
rem and copies the required Streamline, DXC, and Agility SDK runtime DLLs into run\.
rem
rem Design choice: xlup is built as a DLL (run\xlup.dll) rather than a static library so that Streamline headers
rem (including sl_security.h, which defines non-inline functions and globals) and dynamic loading of
rem sl.interposer.dll remain strictly isolated from the host application's translation units and link graph.
setlocal
cd /d "%~dp0..\.."

if "%VSCMD_VER%"=="" (
    if exist "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Community\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Professional\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
    ) else if exist "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" (
        call "C:\Program Files\Microsoft Visual Studio\2022\Enterprise\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
    ) else (
        echo ERROR: Could not locate VS 2022 vcvars64.bat. Run from a VS 2022 x64 Developer Command Prompt.
        exit /b 1
    )
)

if "%STREAMLINE_DIR%"=="" set STREAMLINE_DIR=C:\gulfstream-work\thirdparty\streamline-2.14.16
if "%AGILITY_DIR%"==""    set AGILITY_DIR=C:\gulfstream-work\sdk\agility\build\native
if "%DXHEADERS_DIR%"==""  set DXHEADERS_DIR=C:\gulfstream-work\sdk\directx-headers\include
if "%DXC_DIR%"==""        set DXC_DIR=C:\gulfstream-work\sdk\dxc

if not exist run mkdir run
if not exist run\D3D12 mkdir run\D3D12
if not exist build\obj\upscale mkdir build\obj\upscale

set UXX=cl /nologo /std:c++20 /O2 /W4 /EHsc /MD /DUNICODE /D_UNICODE /Fobuild\obj\upscale\ /Fdbuild\obj\upscale\

echo Building run\xlup.dll ...
%UXX% /LD /I src\upscale /I "%STREAMLINE_DIR%\include" /I "%AGILITY_DIR%\include" /I "%DXHEADERS_DIR%" ^
    src\upscale\xlup.cpp /Fe:run\xlup.dll ^
    /link /IMPLIB:build\obj\upscale\xlup.lib d3d12.lib dxgi.lib dxguid.lib || exit /b 1

echo Building run\xlup_test.exe ...
rem Notice: STREAMLINE_DIR\include is intentionally NOT passed here to prove xlup.h exposes no Streamline types.
%UXX% /I src\upscale /I "%AGILITY_DIR%\include" /I "%DXHEADERS_DIR%" /I "%DXC_DIR%\inc" ^
    src\upscale\xlup_test.cpp /Fe:run\xlup_test.exe ^
    /link build\obj\upscale\xlup.lib d3d12.lib dxgi.lib dxguid.lib user32.lib ole32.lib windowscodecs.lib || exit /b 1

echo Copying Streamline runtime DLLs to run\ ...
for %%f in (sl.interposer.dll sl.common.dll sl.dlss.dll sl.dlss_g.dll sl.reflex.dll sl.pcl.dll nvngx_dlss.dll nvngx_dlssg.dll) do (
    if exist "%STREAMLINE_DIR%\bin\x64\%%f" (
        copy /y "%STREAMLINE_DIR%\bin\x64\%%f" run\ >nul || exit /b 1
    ) else (
        echo WARNING: Missing Streamline binary "%STREAMLINE_DIR%\bin\x64\%%f"
    )
)

echo Copying DXC and Agility SDK runtime DLLs to run\ ...
if exist "%DXC_DIR%\bin\x64\dxcompiler.dll" copy /y "%DXC_DIR%\bin\x64\dxcompiler.dll" run\ >nul || exit /b 1
if exist "%DXC_DIR%\bin\x64\dxil.dll"       copy /y "%DXC_DIR%\bin\x64\dxil.dll" run\ >nul || exit /b 1
if exist "%AGILITY_DIR%\bin\x64\D3D12Core.dll"      copy /y "%AGILITY_DIR%\bin\x64\D3D12Core.dll" run\D3D12\ >nul || exit /b 1
if exist "%AGILITY_DIR%\bin\x64\d3d12SDKLayers.dll" copy /y "%AGILITY_DIR%\bin\x64\d3d12SDKLayers.dll" run\D3D12\ >nul || exit /b 1

echo Built run\xlup.dll and run\xlup_test.exe
exit /b 0
