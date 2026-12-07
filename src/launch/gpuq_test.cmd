@echo off
rem Builds gpurun with a test slot namespace (gulfstream-gpu-test: the real GPU queue is never touched) and gpuq_test, then
rem runs gpuq_test (about 2.5 min). No GPU work: the payloads only sleep. Run it directly, NOT under gpurun.
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
cd /d "%~dp0..\.."
set OUT=build\obj\gpuq_test
if not exist %OUT% mkdir %OUT%
set CXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /I src\common /Fo%OUT%\ /Fd%OUT%\
%CXX% "/DXL_GPU_SLOT_NS=L\"gulfstream-gpu-test\"" /DXL_GPU_SLOT_TEST_HOOKS src\launch\gpurun.cpp /Fe:%OUT%\gpurun_test.exe || exit /b 1
%CXX% src\launch\gpuq_test.cpp /Fe:%OUT%\gpuq_test.exe || exit /b 1
%OUT%\gpuq_test.exe "%CD%\%OUT%\gpurun_test.exe" "%CD%\%OUT%\work"
