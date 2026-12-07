@echo off
rem The material of `xstest --offline <work folder>`: test\xstest_offline.hlsl compiled by the console SDK's compiler and
rem cooked into offline pipelines by the SDK's PC driver (xshader_cook, src\shader\cook.cpp: it runs against the SDK's
rem null-GPU driver from a folder without our d3d12_xs.dll and writes what SerializeGraphicsPipelineStateX returns).
rem The outputs are SDK-made: the work folder lies outside the tree. Usage: xstest_cook.cmd <work folder>
setlocal
if "%~1"=="" (echo usage: xstest_cook.cmd ^<work folder^> & exit /b 64)
if "%GDKX_DXC%"=="" set GDKX_DXC=C:\gulfstream-work\gdkx-ref\sdk\devpctools\xdxc.exe
if "%GDKX_DEVPC%"=="" set GDKX_DEVPC=C:\gulfstream-work\gdkx-ref\sdk\devpctools
set RUN=%~dp0..\..\..\run
set W=%~1
set H=%~dp0xstest_offline.hlsl
if not exist "%W%\cookrun" mkdir "%W%\cookrun"
copy /y "%RUN%\xshader_cook.exe" "%W%\cookrun\" >nul || exit /b 1
"%GDKX_DXC%" -T vs_6_6 -E vs_main "%H%" -Fo "%W%\vp.vs.cdxil" >nul || exit /b 1
"%GDKX_DXC%" -T ps_6_6 -E ps_main "%H%" -Fo "%W%\vp.ps.cdxil" >nul || exit /b 1
"%GDKX_DXC%" -T ms_6_5 -E ms_main "%H%" -Fo "%W%\mesh.ms.cdxil" >nul || exit /b 1
"%GDKX_DXC%" -T ps_6_5 -E msps_main "%H%" -Fo "%W%\mesh.ps.cdxil" >nul || exit /b 1
set D16=%~dp0xstest_pixel_d16.hlsl
"%GDKX_DXC%" -T vs_6_6 -E vs_main -enable-16bit-types "%D16%" -Fo "%W%\d16.vs.cdxil" >nul || exit /b 1
"%GDKX_DXC%" -T ps_6_6 -E ps_main -enable-16bit-types "%D16%" -Fo "%W%\d16.ps.cdxil" >nul || exit /b 1
set PATH=%GDKX_DEVPC%;%PATH%
pushd "%W%\cookrun"
rem the state xstest's reference pipelines have: one R32G32B32A32_FLOAT target, no depth, no culling, no blending
"%W%\cookrun\xshader_cook.exe" "%W%\vp" --vs "%W%\vp.vs.cdxil" --ps "%W%\vp.ps.cdxil" > "%W%\vp.cook.log" 2>&1 || (popd & type "%W%\vp.cook.log" & exit /b 1)
"%W%\cookrun\xshader_cook.exe" "%W%\mesh" --ms "%W%\mesh.ms.cdxil" --ps "%W%\mesh.ps.cdxil" > "%W%\mesh.cook.log" 2>&1 || (popd & type "%W%\mesh.cook.log" & exit /b 1)
"%W%\cookrun\xshader_cook.exe" "%W%\d16" --vs "%W%\d16.vs.cdxil" --ps "%W%\d16.ps.cdxil" > "%W%\d16.cook.log" 2>&1 || (popd & type "%W%\d16.cook.log" & exit /b 1)
popd
type "%W%\vp.cook.log" "%W%\mesh.cook.log" "%W%\d16.cook.log"
