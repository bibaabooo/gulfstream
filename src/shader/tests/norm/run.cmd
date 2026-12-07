@echo off
rem norm\run.cmd <work dir>: xl_unorm_f / xl_snorm_f against the host's typed views (DXGI formats by number)
setlocal enabledelayedexpansion
set W=%~1
if "%W%"=="" set W=%TEMP%\xs_norm
if not exist "%W%" mkdir "%W%"
if "%HOST_DXC%"=="" set HOST_DXC=C:\gulfstream-work\sdk\dxc\bin\x64\dxc.exe
set RUN=%~dp0..\..\..\..\run
set FAIL=0
for %%c in ("28 8 0 R8G8B8A8_UNORM" "31 8 1 R8G8B8A8_SNORM" "35 16 0 R16G16_UNORM" "37 16 1 R16G16_SNORM" "24 10 0 R10G10B10A2_UNORM") do (
    for /f "tokens=1-4" %%a in (%%c) do (
        "%HOST_DXC%" -nologo -T cs_6_2 -E main -DW=%%b -DS=%%c "%~dp0norm.hlsl" -Fo "%W%\own.dxil" >nul || set FAIL=1
        "%HOST_DXC%" -nologo -T cs_6_2 -E main -DW=%%b -DS=%%c -DREF "%~dp0norm.hlsl" -Fo "%W%\ref.dxil" >nul || set FAIL=1
        echo --- %%d
        "%RUN%\xshader_gputest.exe" "%W%\own.dxil" "%W%\ref.dxil" --dispatch 64 1 1 --typed 1 %%a --same | findstr /v /c:"adapter"
        "%RUN%\xshader_gputest.exe" "%W%\own.dxil" "%W%\ref.dxil" --dispatch 64 1 1 --typed 1 %%a --same >nul || set FAIL=1
    )
)
if "%FAIL%"=="0" (echo norm: all passed) else (echo norm: FAILED)
exit /b %FAIL%
