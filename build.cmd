@echo off
rem Builds gulfstream into gulfstream\run: the launcher and the replacement modules.
rem Needs the Visual Studio 2022 build tools and the console SDK's headers (GDKX_INC, a folder outside this tree).
setlocal
call "C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Auxiliary\Build\vcvars64.bat" >nul || exit /b 1
if "%GDKX_INC%"=="" set GDKX_INC=C:\gulfstream-work\gdkx-ref\sdk\include
cd /d "%~dp0"
if not exist run mkdir run
if not exist build\obj mkdir build\obj
set CXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /I src\common /Fobuild\obj\ /Fdbuild\obj\
rem Second call (below, under gpurun): only the test phase.
if "%XL_BUILD_TESTS%"=="1" goto :tests
rem XL_BUILD_TIER=quick (CONTRIBUTING.md "Fast loop", tools\build_tier.py): compile only the groups whose inputs changed since
rem this tree last built them, test only the modules that differ from XL_BUILD_BASE (default main) or that
rem XL_BUILD_MODULES names. Default (full): everything is compiled and tested, as before.
if "%XL_BUILD_TIER%"=="quick" (python tools\build_tier.py build\obj\tier.cmd || exit /b 1) else (python tools\build_tier.py --full build\obj\tier.cmd || exit /b 1)
call build\obj\tier.cmd

if "%XL_C_LAUNCH%"=="0" goto :c_launch_end
rem xlaunch.exe and gpurun.exe are usually running (game runs, other agents' GPU jobs): build them beside, then put
rem them in place; a running file is renamed aside first (Windows allows renaming an exe in use, not overwriting it).
%CXX% src\launch\xlaunch.cpp /Fe:build\obj\xlaunch.exe || exit /b 1
call :place xlaunch.exe || exit /b 1
%CXX% src\launch\xlaunch_test.cpp /Fe:run\xlaunch_test.exe || exit /b 1
rem memguard_test: xlaunch's memory guard decisions with given numbers (memguard.h; CPU only, no GPU, < 1 s).
%CXX% src\launch\memguard_test.cpp /Fe:run\memguard_test.exe || exit /b 1
run\memguard_test.exe >run\memguard_test.txt || (echo memguard_test FAILED: see run\memguard_test.txt & exit /b 1)
echo memguard_test: passed
rem gpurun.exe: every GPU job (test, bench, probe, census, warm-up) runs under xlaunch's run lock (CONTRIBUTING.md).
%CXX% src\launch\gpurun.cpp /Fe:build\obj\gpurun.exe || exit /b 1
call :place gpurun.exe || exit /b 1
rem threadtop.exe: CPU, switches, priority and start address of each thread of a running process (development tool).
%CXX% src\launch\threadtop.cpp /Fe:run\threadtop.exe /link psapi.lib || exit /b 1
:c_launch_end
rem xlrt.dll first: acphal.dll and xcrdapi.dll import it (the title's drives; the runtime pieces).
if "%XL_C_RUNTIME%"=="1" %CXX% /MP4 /LD src\runtime\xlrt.cpp src\runtime\xlrt_window.cpp src\runtime\xlrt_audio.cpp src\runtime\xlrt_sleep.cpp /Fe:run\xlrt.dll /link advapi32.lib user32.lib ole32.lib /IMPLIB:build\obj\xlrt.lib || exit /b 1
if "%XL_C_XMEM%"=="0" goto :c_xmem_end
%CXX% /I "%GDKX_INC%" /LD src\xmem\xmem.cpp /Fe:run\xmem.dll /link /DEF:src\xmem\xmem.def /IMPLIB:build\obj\xmem.lib advapi32.lib synchronization.lib || exit /b 1
%CXX% /I "%GDKX_INC%" src\xmem\xmem_test.cpp /Fe:run\xmem_test.exe /link build\obj\xmem.lib || exit /b 1
:c_xmem_end
if "%XL_C_XCRDAPI%"=="0" goto :c_xcrdapi_end
rem xcrdapi.dll: DirectStorage with our inflate, the SDK's BCPack.dll (loaded at run time) and the swizzle stage.
%CXX% /I "%GDKX_INC%" /I src\runtime /LD src\xcrdapi\xcrdapi.cpp src\xcrdapi\inflate.cpp src\xcrdapi\swizzle.cpp /Fe:run\xcrdapi.dll /link build\obj\xlrt.lib build\obj\xmem.lib /DEF:src\xcrdapi\xcrdapi.def /IMPLIB:build\obj\xcrdapi.lib || exit /b 1
%CXX% /I "%GDKX_INC%" src\xcrdapi\xcrdapi_test.cpp build\obj\inflate.obj build\obj\swizzle.obj /Fe:run\xcrdapi_test.exe /link build\obj\xcrdapi.lib build\obj\xmem.lib delayimp.lib /DELAYLOAD:xcrdapi.dll /DELAYLOAD:xmem.dll || exit /b 1
rem dstor_lab.exe: the measurements behind docs\directstorage-design.md (reads, inflate, archive scan, GDeflate with the
rem public PC DirectStorage SDK in ..\sdk\directstorage, frame times while streaming). Development tool.
if not exist build\obj\lab mkdir build\obj\lab
set LXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /I src\common /I src\xcrdapi /Fobuild\obj\lab\ /Fdbuild\obj\lab\
if "%DSTORAGE_INC%"=="" set DSTORAGE_INC=%~dp0..\sdk\directstorage\native\include
%LXX% /c /I "%DSTORAGE_INC%" src\xcrdapi\dstor_lab.cpp src\xcrdapi\dstor_lab_gpu.cpp || exit /b 1
%LXX% /c /I "%GDKX_INC%" src\xcrdapi\dstor_lab_frame.cpp || exit /b 1
link /nologo /OUT:run\dstor_lab.exe build\obj\lab\dstor_lab.obj build\obj\lab\dstor_lab_gpu.obj build\obj\lab\dstor_lab_frame.obj build\obj\inflate.obj build\obj\xcrdapi.lib d3d12.lib dxgi.lib || exit /b 1
:c_xcrdapi_end
rem xgameruntime.dll: ours in front of the host's game runtime (the title looks beside its executable first).
if "%GDKX_RT_INC%"=="" set GDKX_RT_INC=C:\gulfstream-work\gdkx-ref\sdk\include-gameruntime
if "%XL_C_RUNTIME%"=="0" goto :c_runtime_end
%CXX% /MP7 /I "%GDKX_RT_INC%" /I src\runtime /LD src\runtime\xgameruntime.cpp src\runtime\rt_async.cpp src\runtime\rt_user.cpp src\runtime\rt_system.cpp src\runtime\rt_package.cpp src\runtime\rt_save.cpp src\runtime\rt_offline.cpp /Fe:run\xgameruntime.dll /link build\obj\xlrt.lib advapi32.lib /IMPLIB:build\obj\xgameruntime.lib || exit /b 1
%CXX% /I src\runtime src\runtime\xlrt_test.cpp /Fe:run\xlrt_test.exe /link build\obj\xlrt.lib || exit /b 1
rem sound_test.exe: the title's sound muted and recorded exactly as submitted (xlrt_audio.cpp).
%CXX% /I src\runtime src\runtime\sound_test.cpp /Fe:run\sound_test.exe /link build\obj\xlrt.lib ole32.lib || exit /b 1
rem rt_test.exe: our users (and saves) through QueryApiImpl, on the host's XAsync; winwatch.exe: windows of other processes during a run.
%CXX% /I "%GDKX_RT_INC%" /I src\runtime src\runtime\rt_test.cpp /Fe:run\rt_test.exe /link build\obj\xgameruntime.lib || exit /b 1
%CXX% src\runtime\winwatch.cpp /Fe:run\winwatch.exe /link user32.lib || exit /b 1
:c_runtime_end
rem gameinput.dll: the console's GameInput (one pad: host controllers, keyboard+mouse, pad script); README.md, section "Input".
if not exist build\obj\input mkdir build\obj\input
set IXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /DNOMINMAX /I src\common /I "%GDKX_RT_INC%" /Fobuild\obj\input\ /Fdbuild\obj\input\
if "%XL_C_INPUT%"=="0" goto :c_input_end
%IXX% /LD src\input\gameinput.cpp src\input\keymap.cpp src\input\pad_script.cpp /Fe:run\gameinput.dll /link user32.lib /DEF:src\input\gameinput.def /IMPLIB:build\obj\input\gameinput.lib || exit /b 1
%IXX% src\input\input_test.cpp build\obj\input\keymap.obj build\obj\input\pad_script.obj /Fe:run\input_test.exe /link user32.lib || exit /b 1
if not exist run\input_map.txt copy /y src\input\input_map.txt run\ >nul
:c_input_end
rem xg_xs.dll is loaded from the SDK's PC tools folder (GULFSTREAM_SDK_BIN).
rem The audio modules (src\acphal, src\xapu, src\chad) against the SDK's audio headers (GDKX_AUDIO_INC, outside this tree).
if "%GDKX_AUDIO_INC%"=="" set GDKX_AUDIO_INC=C:\gulfstream-work\gdkx-ref\sdk\include-audio
if not exist build\obj\audio mkdir build\obj\audio
set AXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /I src\common /I src\runtime /I "%GDKX_AUDIO_INC%" /Fobuild\obj\audio\ /Fdbuild\obj\audio\
if "%XL_C_AUDIO%"=="0" goto :c_audio_end
%AXX% /LD src\acphal\acphal.cpp src\acphal\engine.cpp src\acphal\xma.cpp /Fe:run\acphal.dll /link build\obj\xlrt.lib /DEF:src\acphal\acphal.def /IMPLIB:build\obj\acphal.lib || exit /b 1
%AXX% src\acphal\acphal_test.cpp /Fe:run\acphal_test.exe /link build\obj\acphal.lib || exit /b 1
%AXX% /LD src\xapu\xapu.cpp src\xapu\opus_mf.cpp /Fe:run\xapu.dll /link /DEF:src\xapu\xapu.def /IMPLIB:build\obj\xapu.lib || exit /b 1
%AXX% src\xapu\xapu_test.cpp /Fe:run\xapu_test.exe /link build\obj\xapu.lib || exit /b 1
%AXX% /LD src\chad\chad.cpp /Fe:run\chad.dll /link /DEF:src\chad\chad.def /IMPLIB:build\obj\chad.lib || exit /b 1
%AXX% src\chad\chad_test.cpp /Fe:run\chad_test.exe /link build\obj\chad.lib || exit /b 1
:c_audio_end
rem xl_sdk_null.dll: diagnostic only (xlaunch --device sdk-null): the SDK's own driver in null-GPU mode.
if "%XL_C_STUBS%"=="1" %CXX% /I "%GDKX_INC%" /LD src\stubs\sdk_null.cpp /Fe:run\xl_sdk_null.dll /link /IMPLIB:build\obj\xl_sdk_null.lib || exit /b 1
rem Shader translator: static library, command-line tool, unit test, host GPU comparison (src\shader\README.md).
rem DXC_DIR: the public DirectX Shader Compiler release (header to compile against, dxcompiler.dll to run with).
if "%DXC_DIR%"=="" set DXC_DIR=C:\gulfstream-work\sdk\dxc
if not exist build\obj\shader mkdir build\obj\shader
set SXX=cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I src\common /I "%DXC_DIR%\inc" /Fobuild\obj\shader\ /Fdbuild\obj\shader\
if "%GDKX_LIB%"=="" set GDKX_LIB=C:\gulfstream-work\gdkx-ref\sdk\lib
if "%XL_C_SHADER%"=="0" goto :c_shader_end
%SXX% /MP7 /c src\shader\xs_container.cpp src\shader\gfx10.cpp src\shader\translate.cpp src\shader\lower.cpp src\shader\emit_hlsl.cpp src\shader\xshader_api.cpp src\shader\xs_offline.cpp || exit /b 1
lib /nologo /OUT:build\obj\xshader.lib build\obj\shader\xs_container.obj build\obj\shader\gfx10.obj build\obj\shader\translate.obj build\obj\shader\lower.obj build\obj\shader\emit_hlsl.obj build\obj\shader\xshader_api.obj build\obj\shader\xs_offline.obj || exit /b 1
%SXX% src\shader\xshader.cpp build\obj\xshader.lib /Fe:run\xshader.exe || exit /b 1
%SXX% src\shader\shader_test.cpp build\obj\xshader.lib /Fe:run\xshader_test.exe || exit /b 1
%SXX% src\shader\gpu_test.cpp build\obj\xshader.lib /Fe:run\xshader_gputest.exe /link d3d12.lib dxgi.lib || exit /b 1
%SXX% src\shader\dpp_f16_timing.cpp /Fe:run\dpp_f16_timing.exe /link d3d12.lib dxgi.lib || exit /b 1
%SXX% src\shader\gfx_test.cpp /Fe:run\xshader_gfxtest.exe /link d3d12.lib dxgi.lib || exit /b 1
rem xshader_f16test: the exhaustive measurement of the f16 transcendentals (the documented approximation, CONTRIBUTING.md)
%SXX% src\shader\f16_test.cpp /Fe:run\xshader_f16test.exe /link d3d12.lib dxgi.lib || exit /b 1
rem xshader_cook: offline graphics pipelines of our own through the SDK's PC driver (a console title: run it with
rem gdkx-ref\sdk\devpctools first on PATH, from a folder without our d3d12_xs.dll; src\shader\README.md 2b)
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I "%GDKX_INC%" /Fobuild\obj\shader\ /Fdbuild\obj\shader\ src\shader\cook.cpp /Fe:run\xshader_cook.exe /link "%GDKX_LIB%\d3d12_xs.lib" || exit /b 1
:c_shader_end
rem d3d12_xs links the translator (src\d3d12_xs\xs_translate.cpp).
if "%XL_C_D3D%"=="1" call src\d3d12_xs\build_d3d12_xs.cmd || exit /b 1
if not exist run\dxcompiler.dll copy /y "%DXC_DIR%\bin\x64\dxcompiler.dll" run\ >nul
if not exist run\dxil.dll copy /y "%DXC_DIR%\bin\x64\dxil.dll" run\ >nul
rem The compile above needs no GPU. The tests below do: unless a caller (gpurun) already holds a GPU slot for the whole
rem build, take one now for the test phase only, by running this file again under gpurun (XL_BUILD_TESTS=1 jumps here).
python tools\build_tier.py --stamp || exit /b 1
if "%XL_TESTS_GPU%"=="0" goto :tests
if "%GULFSTREAM_GPU_SLOT_HELD%"=="1" goto :tests
set XL_BUILD_TESTS=1
rem --max-seconds: with a bound the test phase may backfill a free slot while an exclusive job waits (gpuslots.h).
rem 2400: build + tests take 8-9 min at Idle priority on a busy PC; a starved test phase must not be killed (exit 124).
if not defined XL_BUILD_GPURUN set "XL_BUILD_GPURUN=C:\gulfstream-work\gulfstream\run\gpurun.exe"
rem "call": a batch run as `cmd /c file.cmd` that leaves through `exit /b 1` inside a multi-line ( ) block (the exact
rem textures loop below) ends the process with 0, so a failed test passed for gpurun; `cmd /c call file.cmd` keeps 1.
"%XL_BUILD_GPURUN%" --max-seconds 2400 --label "build.cmd test phase" -- "%ComSpec%" /d /c call "%~f0"
exit /b %errorlevel%
:tests
if "%XL_T_SHADER%"=="0" goto :t_shader_end
run\xshader_test.exe || exit /b 1
rem Cross-version reuse and the caches' identities (README.md "Incremental recounts"): a version bump with an unchanged
rem translation reaches neither DXC nor new DXIL, a changed one is compiled anew; CPU only, a few seconds.
if exist build\obj\cache-test rmdir /s /q build\obj\cache-test
run\xshader_test.exe --cache-test build\obj\cache-test >run\xshader_cache_test.txt || (echo xshader_test --cache-test FAILED: see run\xshader_cache_test.txt & exit /b 1)
echo xshader_test --cache-test: passed
:t_shader_end
if "%XL_T_RUNTIME%"=="0" goto :t_runtime_end
run\rt_test.exe >nul || (echo rt_test FAILED: run run\rt_test.exe & exit /b 1)
echo rt_test: passed
run\xlrt_test.exe >run\xlrt_test.txt || (echo xlrt_test FAILED: see run\xlrt_test.txt & exit /b 1)
echo xlrt_test: passed
run\sound_test.exe >nul || (echo sound_test FAILED: run run\sound_test.exe & exit /b 1)
echo sound_test: passed
:t_runtime_end
if not "%XL_T_INPUT%"=="0" run\input_test.exe || (echo input_test FAILED: run run\input_test.exe & exit /b 1)
if "%XL_T_AUDIO%"=="0" goto :t_audio_end
rem The audio tests log into run\audio_tests.log (not the title's log).
set GULFSTREAM_LOG=%~dp0run\audio_tests.log
run\acphal_test.exe || exit /b 1
rem xapu_test also decodes the RFC 8251 Opus test vectors when they lie in its default folder (outside this tree).
run\xapu_test.exe || exit /b 1
run\chad_test.exe || exit /b 1
:t_audio_end
set GULFSTREAM_LOG=
rem The modules' own tests that are deterministic (not the benches or stress runs): the graphics module (picture,
rem every barrier shape on each list type with the host's debug layer, waits/frame points/queues), DirectStorage, the
rem de-tiler against the SDK's (quick: shapes up to 64 K texels), xmem with the graphics module, xlaunch's run
rem lock. Their checks wait for states (bounded) instead of assuming scheduling: they pass in an Idle-priority build
rem on a busy PC. They log into run\module_tests.log. About 1 minute at Idle (xmem_test, ~1 min alone, is left to its owners).
rem The de-tiler's and xmem_vram_test's oracle is the SDK's PC build of xg_xs.dll.
if "%GULFSTREAM_SDK_BIN%"=="" set GULFSTREAM_SDK_BIN=C:\gulfstream-work\gdkx-ref\sdk\devpctools
set "PATH=%GULFSTREAM_SDK_BIN%;%PATH%"
set GULFSTREAM_LOG=%~dp0run\module_tests.log
if "%XL_T_D3D%"=="0" goto :t_d3d_end
run\xstest.exe --frames 30 >nul || (echo xstest FAILED: run run\xstest.exe & exit /b 1)
echo xstest: passed
run\xstest.exe --frame-dump >run\xstest_frame_dump.txt || (echo xstest --frame-dump FAILED: see run\xstest_frame_dump.txt & exit /b 1)
run\xstest.exe --frame-dump-budget >run\xstest_frame_dump_budget.txt || (echo xstest --frame-dump-budget FAILED: see run\xstest_frame_dump_budget.txt & exit /b 1)
run\xstest.exe --frame-dump-ei >run\xstest_frame_dump_ei.txt || (echo xstest --frame-dump-ei FAILED: see run\xstest_frame_dump_ei.txt & exit /b 1)
set XL_TEST_EI_WRONG_ADDRESS=1
run\xstest.exe --frame-dump-ei >run\xstest_frame_dump_ei_control.txt || (echo xstest --frame-dump-ei wrong address FAILED & exit /b 1)
set XL_TEST_EI_WRONG_ADDRESS=
echo xstest frame dump, budget exhaustion and indirect argument capture: passed
run\xstest.exe --frames 10 --title-copy >run\xstest_title_copy.txt || (echo xstest --title-copy FAILED: see run\xstest_title_copy.txt & exit /b 1)
echo xstest --title-copy: passed
rem Closing the window ends the run (exit reports, then the end) while the presenting thread is blocked; with a control.
run\xstest.exe --window-close >run\xstest_window_close.txt || (echo xstest --window-close FAILED: see run\xstest_window_close.txt & exit /b 1)
echo xstest --window-close: passed
run\xstest.exe --barriers >run\xstest_barriers.txt || (echo xstest --barriers FAILED: see run\xstest_barriers.txt & exit /b 1)
echo xstest --barriers: passed
run\xstest.exe --sync >run\xstest_sync.txt || (echo xstest --sync FAILED: see run\xstest_sync.txt & exit /b 1)
echo xstest --sync: passed
rem Its control for the hand-off case: with all of a list's writes after it (the order before) both queues wait for
rem each other: a gate cycle, which ends the process by name (README "Gates that do not open").
set XL_SYNC_IN_ORDER=0
set XSTEST_SYNC_CASES=handoff
run\xstest.exe --sync >run\xstest_sync_control.txt && (echo xstest --sync passed with XL_SYNC_IN_ORDER=0: the hand-off check proves nothing & exit /b 1)
set XL_SYNC_IN_ORDER=
set XSTEST_SYNC_CASES=
echo xstest --sync control (writes after the list): failed as it must
rem The control of the hand-off with work before the write: waits after a list's last work placed before the list.
set XL_SYNC_TAIL=0
set XSTEST_SYNC_CASES=handoff_work
run\xstest.exe --sync >run\xstest_sync_control2.txt && (echo xstest --sync passed with XL_SYNC_TAIL=0: the hand-off-with-work check proves nothing & exit /b 1)
set XL_SYNC_TAIL=
set XSTEST_SYNC_CASES=
echo xstest --sync control (tail waits before the list): failed as it must
rem The control of the hand-off with the write between work and a wait in the middle of the list: no cut there
rem (XL_SYNC_SPLIT=0: the write at the list's end, as before): both queues wait for each other. This is also the GPU
rem case "cycle" of branch gatefix: the gate classifier finds the closed wait-for graph after XL_GATE_STALL_MS and ends
rem the process by name, the gate never signalled (I1); before, both gates were opened unsatisfied after 500 ms.
set XL_SYNC_SPLIT=0
set XSTEST_SYNC_CASES=handoff_mid
set GULFSTREAM_LOG=%~dp0run\xstest_sync_control3.log
type nul >"%GULFSTREAM_LOG%"
run\xstest.exe --sync >run\xstest_sync_control3.txt && (echo xstest --sync passed with XL_SYNC_SPLIT=0: the mid-list hand-off check proves nothing & exit /b 1)
rem ... and it fails for the reason it is there: no cut, the two gates' wait-for graph closes (audit NIT 8; gatefix).
findstr /c:"ENDING THE PROCESS: gate CYCLE" "%GULFSTREAM_LOG%" >nul || (echo xstest --sync control with XL_SYNC_SPLIT=0 failed for another reason: see run\xstest_sync_control3.txt and %GULFSTREAM_LOG% & exit /b 1)
findstr /c:"opened UNSATISFIED" "%GULFSTREAM_LOG%" >nul && (echo xstest --sync control with XL_SYNC_SPLIT=0 opened a gate unsatisfied: see %GULFSTREAM_LOG% & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\module_tests.log
set XL_SYNC_SPLIT=
echo xstest --sync control (no cut at a mid-list wait): failed as it must, a gate CYCLE named
rem The control of the gate policy (gatefix): the old open 500 ms after a gate's submission lets the consumer of a slow
rem producer (and of a producer three frames behind) read words still being computed.
set XL_GATE_LEGACY_OPEN=1
set XSTEST_SYNC_CASES=slow_producer,ahead
run\xstest.exe --sync >run\xstest_sync_control4.txt && (set XL_GATE_LEGACY_OPEN=& echo xstest --sync passed with XL_GATE_LEGACY_OPEN=1: the slow-producer checks prove nothing & exit /b 1)
findstr /c:"FAIL: the consumer read the producer's FINAL word" run\xstest_sync_control4.txt >nul || (set XL_GATE_LEGACY_OPEN=& echo xstest --sync control with XL_GATE_LEGACY_OPEN=1 failed for another reason: see run\xstest_sync_control4.txt & exit /b 1)
set XL_GATE_LEGACY_OPEN=
echo xstest --sync control (gates opened 500 ms after submission): failed as it must
rem The classification glue with a short stall bound (Fable audit S4): a slow producer is SLOW, a CPU-written gate and
rem a producer at a title fence are STARVED; nothing ends (XL_GATE_STARVED_MS unset, audit M1), every value exact.
set XL_GATE_STALL_MS=100
set XSTEST_SYNC_CASES=slow_producer,cpu_written,title_fence
run\xstest.exe --sync >run\xstest_sync_stall.txt || (set XL_GATE_STALL_MS=& echo xstest --sync FAILED with XL_GATE_STALL_MS=100: see run\xstest_sync_stall.txt & exit /b 1)
echo xstest --sync stall classes (XL_GATE_STALL_MS=100): passed
rem Its control: the STARVED end armed (XL_GATE_STARVED_MS=500) ends the CPU-written case by name before the write.
set XL_GATE_STARVED_MS=500
set XSTEST_SYNC_CASES=cpu_written
set GULFSTREAM_LOG=%~dp0run\xstest_sync_control5.log
type nul >"%GULFSTREAM_LOG%"
run\xstest.exe --sync >run\xstest_sync_control5.txt && (set XL_GATE_STALL_MS=& set XL_GATE_STARVED_MS=& echo xstest --sync passed with XL_GATE_STARVED_MS=500: the armed end proves nothing & exit /b 1)
findstr /c:"ENDING THE PROCESS: gate STARVED" "%GULFSTREAM_LOG%" >nul || (set XL_GATE_STALL_MS=& set XL_GATE_STARVED_MS=& echo xstest --sync control with XL_GATE_STARVED_MS=500 failed for another reason: see %GULFSTREAM_LOG% & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\module_tests.log
set XL_GATE_STALL_MS=
set XL_GATE_STARVED_MS=
set XSTEST_SYNC_CASES=handoff_mid
echo xstest --sync control (STARVED end armed): ended by name as it must
rem The mid-list hand-off without barrier batching (every barrier call flushed at its end): barriers recorded after the
rem wait still go into the part after it (audit B1).
set XL_BARRIER_BATCH=0
run\xstest.exe --sync >run\xstest_sync_nobatch.txt || (set XL_BARRIER_BATCH=& set XSTEST_SYNC_CASES=& echo xstest --sync handoff_mid FAILED with XL_BARRIER_BATCH=0: see run\xstest_sync_nobatch.txt & exit /b 1)
set XL_BARRIER_BATCH=
set XSTEST_SYNC_CASES=
echo xstest --sync handoff_mid without barrier batching: passed
run\xstest.exe --cpu-texture >run\xstest_cpu_texture.txt || (echo xstest --cpu-texture FAILED: see run\xstest_cpu_texture.txt & exit /b 1)
echo xstest --cpu-texture: passed
rem Its control: with the old path (an empty host texture per placed CPU texture) the same test must fail.
set XL_PLACED_CPU_TEXTURES=0
run\xstest.exe --cpu-texture >run\xstest_cpu_texture_control.txt && (echo xstest --cpu-texture passed with XL_PLACED_CPU_TEXTURES=0: the test proves nothing & exit /b 1)
set XL_PLACED_CPU_TEXTURES=
echo xstest --cpu-texture control (old path): failed as it must
run\xstest.exe --cpu-pool-unmap >run\xstest_cpu_pool_unmap.txt || (echo xstest --cpu-pool-unmap FAILED: see run\xstest_cpu_pool_unmap.txt & exit /b 1)
echo xstest --cpu-pool-unmap: passed
rem X4 C1 / C2 (docs\unified-memory-design.md 15.6): CPU writes into textures after their upload.
run\xstest.exe --cpu-watch >run\xstest_cpu_watch.txt || (echo xstest --cpu-watch FAILED: see run\xstest_cpu_watch.txt & exit /b 1)
echo xstest --cpu-watch: passed
run\xstest.exe --cpu-video 600 double >run\xstest_cpu_video.txt || (echo xstest --cpu-video FAILED: see run\xstest_cpu_video.txt & exit /b 1)
for %%m in (single straddle stall target) do run\xstest.exe --cpu-video 200 %%m >run\xstest_cpu_video_%%m.txt || (echo xstest --cpu-video 200 %%m FAILED: see run\xstest_cpu_video_%%m.txt & exit /b 1)
run\xstest.exe --cpu-video 4 pattern >run\xstest_cpu_video_pattern.txt || (echo xstest --cpu-video 4 pattern FAILED: see run\xstest_cpu_video_pattern.txt & exit /b 1)
echo xstest --cpu-video (double, single, straddle, stall, target, pattern): passed
rem Its control: without the write watch every frame shows the planes of its first upload: the test must fail.
set XL_TEXTURE_WATCH=0
run\xstest.exe --cpu-video 60 double >run\xstest_cpu_video_control.txt && (echo xstest --cpu-video passed with XL_TEXTURE_WATCH=0: the test proves nothing & exit /b 1)
set XL_TEXTURE_WATCH=
echo xstest --cpu-video control (no write watch): failed as it must
rem The audit of X4 C1/C2 (xl-scratch\audit-x4c\FINDINGS.md) and its fixes (docs\unified-memory-design.md 15.9): the
rem auditor's repro (findings 1 and 2; also with the first round stalled), then one case per fix; the controls with a
rem switch back must fail (the other cases fail on the modules before the fixes, said in 15.9).
run\xstest.exe --audit-x4c >run\xstest_audit_x4c.txt || (echo xstest --audit-x4c FAILED: see run\xstest_audit_x4c.txt & exit /b 1)
set XL_SYNC_TEST_STALL_MS=300
run\xstest.exe --audit-x4c >run\xstest_audit_x4c_stall.txt || (echo xstest --audit-x4c with a stalled round FAILED: see run\xstest_audit_x4c_stall.txt & exit /b 1)
set XL_SYNC_TEST_STALL_MS=
for %%c in (drain points watchdog lend budget classes tail grace) do run\xstest.exe --x4fix %%c >run\xstest_x4fix_%%c.txt || (echo xstest --x4fix %%c FAILED: see run\xstest_x4fix_%%c.txt & exit /b 1)
echo xstest --audit-x4c, --x4fix (drain, points, watchdog, lend, budget, classes, tail, grace): passed
set XL_SYNC_POINT_ALL=1
run\xstest.exe --x4fix points >run\xstest_x4fix_points_control.txt && (echo xstest --x4fix points passed with XL_SYNC_POINT_ALL=1: the test proves nothing & exit /b 1)
set XL_SYNC_POINT_ALL=
set XL_SYNC_WATCHDOG=0
run\xstest.exe --x4fix watchdog >run\xstest_x4fix_watchdog_control.txt && (echo xstest --x4fix watchdog passed with XL_SYNC_WATCHDOG=0: the test proves nothing & exit /b 1)
set XL_SYNC_WATCHDOG=
set XL_SYNC_SELECT=shown
run\xstest.exe --x4fix classes >run\xstest_x4fix_classes_control.txt && (echo xstest --x4fix classes passed with XL_SYNC_SELECT=shown: the test proves nothing & exit /b 1)
set XL_SYNC_SELECT=
set XL_TEXTURE_ORPHAN_MS=600000
run\xstest.exe --x4fix grace >run\xstest_x4fix_grace_control.txt && (echo xstest --x4fix grace passed with XL_TEXTURE_ORPHAN_MS=600000: the test proves nothing & exit /b 1)
set XL_TEXTURE_ORPHAN_MS=
echo xstest --x4fix controls (points, watchdog, classes, grace): failed as they must
run\xstest.exe --lost >run\xstest_lost.txt || (echo xstest --lost FAILED: see run\xstest_lost.txt & exit /b 1)
echo xstest --lost: passed
rem Its control: without the texture sweep (the behaviour before) the sweep's check must fail.
set XL_TEXTURE_SWEEP=0
run\xstest.exe --lost >run\xstest_lost_control.txt && (echo xstest --lost passed with XL_TEXTURE_SWEEP=0: the test proves nothing & exit /b 1)
set XL_TEXTURE_SWEEP=
echo xstest --lost control (no sweep): failed as it must
set XL_TEXTURE_EVICT=0
run\xstest.exe --lost >run\xstest_lost_control2.txt && (echo xstest --lost passed with XL_TEXTURE_EVICT=0: the budget check proves nothing & exit /b 1)
set XL_TEXTURE_EVICT=
echo xstest --lost control (no eviction, no budget refusal): failed as it must
set XL_TEXTURE_SLOTS=65536
run\xstest.exe --lost >run\xstest_lost_control3.txt && (echo xstest --lost passed with XL_TEXTURE_SLOTS=65536: the slot pool check proves nothing & exit /b 1)
set XL_TEXTURE_SLOTS=
echo xstest --lost control (the old slot pool of 65,536): failed as it must
run\xstest.exe --ring >run\xstest_ring.txt || (echo xstest --ring FAILED: see run\xstest_ring.txt & exit /b 1)
echo xstest --ring: passed
rem Its control: without the bind ring (tables beyond the host part bind null entries) the ring check must fail.
set XL_DESCRIPTOR_RING=0
run\xstest.exe --ring >run\xstest_ring_control.txt && (echo xstest --ring passed with XL_DESCRIPTOR_RING=0: the test proves nothing & exit /b 1)
set XL_DESCRIPTOR_RING=
echo xstest --ring control (no bind ring): failed as it must
set XL_LIST_RESET_RING_LATE=1
run\xstest.exe --ring >run\xstest_ring_control2.txt && (echo xstest --ring passed with XL_LIST_RESET_RING_LATE=1: check 7 proves nothing & exit /b 1)
set XL_LIST_RESET_RING_LATE=
echo xstest --ring control (a list's ring records left at its Reset after the host Reset): failed as it must
set XL_CBV_EMPTY_VIEW=1
run\xstest.exe --ring >run\xstest_ring_control3.txt && (echo xstest --ring passed with XL_CBV_EMPTY_VIEW=1: check 8 proves nothing & exit /b 1)
set XL_CBV_EMPTY_VIEW=
echo xstest --ring control (a 0-byte constant buffer view made on the host: the device is removed): failed as it must
set XL_TABLE_HEAP_END=refuse
run\xstest.exe --ring >run\xstest_ring_control4.txt && (echo xstest --ring passed with XL_TABLE_HEAP_END=refuse: check 9 proves nothing & exit /b 1)
set XL_TABLE_HEAP_END=
echo xstest --ring control (a compute table within its span of the heap's end refused at the bind): failed as it must
set XL_RAW_ALIAS_SIGNATURE_SPAN=1
run\xstest.exe --ring >run\xstest_ring_control5.txt && (echo xstest --ring passed with XL_RAW_ALIAS_SIGNATURE_SPAN=1: check 9c proves nothing & exit /b 1)
set XL_RAW_ALIAS_SIGNATURE_SPAN=
findstr /l /c:"9c. " run\xstest_ring_control5.txt | findstr /l /c:"WRONG" >nul || (echo xstest --ring with XL_RAW_ALIAS_SIGNATURE_SPAN=1 failed, but not in case 9c & exit /b 1)
echo xstest --ring control (a raw-alias table compared with the signature's read span): failed in case 9c as it must
set XL_EI_TAINT=0
run\xstest.exe --ring >run\xstest_ring_control6.txt && (echo xstest --ring passed with XL_EI_TAINT=0: case 10 proves nothing & exit /b 1)
set XL_EI_TAINT=
findstr /l /c:"FAILED: a10" run\xstest_ring_control6.txt >nul || (echo xstest --ring with XL_EI_TAINT=0 failed, but not in case 10a & exit /b 1)
findstr /l /c:"FAILED: c10" run\xstest_ring_control6.txt >nul || (echo xstest --ring with XL_EI_TAINT=0 failed, but not in case 10c & exit /b 1)
findstr /l /c:"FAILED: f2_10" run\xstest_ring_control6.txt >nul || (echo xstest --ring with XL_EI_TAINT=0 failed, but not in case 10f2 & exit /b 1)
rem The audit fixes of eitaint (M1-M4, S1, S5): XL_EI_TAINT_MUTATE brings each rule before its fix back; the case that
rem proves the fix must fail (xstest_ring.cpp case 10).
set XL_EI_TAINT_MUTATE=shared
run\xstest.exe --ring >run\xstest_ring_control7.txt && (echo xstest --ring passed with XL_EI_TAINT_MUTATE=shared: case 10f proves nothing & exit /b 1)
findstr /l /c:"FAILED: hit10f" run\xstest_ring_control7.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=shared failed, but not in case 10f & exit /b 1)
set XL_EI_TAINT_MUTATE=reads
run\xstest.exe --ring >run\xstest_ring_control8.txt && (echo xstest --ring passed with XL_EI_TAINT_MUTATE=reads: case 10g proves nothing & exit /b 1)
findstr /l /c:"FAILED: g10" run\xstest_ring_control8.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=reads failed, but not in case 10g & exit /b 1)
set XL_EI_TAINT_MUTATE=whole
run\xstest.exe --ring >run\xstest_ring_control9.txt && (echo xstest --ring passed with XL_EI_TAINT_MUTATE=whole: cases 10h and 10i prove nothing & exit /b 1)
findstr /l /c:"FAILED: h10" run\xstest_ring_control9.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=whole failed, but not in case 10h & exit /b 1)
findstr /l /c:"FAILED: i10" run\xstest_ring_control9.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=whole failed, but not in case 10i & exit /b 1)
set XL_EI_TAINT_MUTATE=key
run\xstest.exe --ring >run\xstest_ring_control10.txt && (echo xstest --ring passed with XL_EI_TAINT_MUTATE=key: cases 10j and 10k prove nothing & exit /b 1)
findstr /l /c:"FAILED: j10" run\xstest_ring_control10.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=key failed, but not in case 10j & exit /b 1)
findstr /l /c:"FAILED: k10" run\xstest_ring_control10.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=key failed, but not in case 10k & exit /b 1)
set XL_EI_TAINT_MUTATE=copy
run\xstest.exe --ring >run\xstest_ring_control11.txt && (echo xstest --ring passed with XL_EI_TAINT_MUTATE=copy: case 10l proves nothing & exit /b 1)
set XL_EI_TAINT_MUTATE=
findstr /l /c:"FAILED: l10" run\xstest_ring_control11.txt >nul || (echo xstest --ring with XL_EI_TAINT_MUTATE=copy failed, but not in case 10l & exit /b 1)
echo xstest --ring controls (the rules before eitaint's audit fixes M1-M4, S1, S5): failed in cases 10f-10l as they must
echo xstest --ring control (no taint of left-out producers: ExecuteIndirects run on garbage records): failed in case 10 as it must
run\xstest.exe --volume-packing >run\xstest_volume_packing.txt || (type run\xstest_volume_packing.txt & exit /b 1)
rem The same with freed video memory reused at once: fresh volumes hold earlier cases' values unless the test zeroes them
rem (new resources have no defined contents, on the console too; xstest_volume.cpp Zeroer).
set XL_RESOURCE_RELEASE_NOW=1
run\xstest.exe --volume-packing >run\xstest_volume_reuse.txt || (type run\xstest_volume_reuse.txt & exit /b 1)
set XL_RESOURCE_RELEASE_NOW=
set XL_UNEMULATED_CONVERT=refuse
run\xstest.exe --volume-packing >run\xstest_volume_strict.txt || (type run\xstest_volume_strict.txt & exit /b 1)
set XL_UNEMULATED_CONVERT=
rem Translator 111 (black107): volume twins with evidence served by their class; XL_VOLUME_EVIDENCE=0 (107's rule) must fail
set XL_VOLUME_EVIDENCE=0
run\xstest.exe --volume-packing >run\xstest_volume_evidence_control.txt && (echo xstest --volume-packing passed with XL_VOLUME_EVIDENCE=0: the evidence cases prove nothing & exit /b 1)
set XL_VOLUME_EVIDENCE=
rem vol32: the title's own null Texture3D UAV is served (its stores are discarded on the console and the host);
rem XL_TITLE_NULL_VOLUME=0 (the rule before vol32) refuses it, so the null case must fail
set XL_TITLE_NULL_VOLUME=0
run\xstest.exe --volume-packing >run\xstest_volume_null_control.txt && (echo xstest --volume-packing passed with XL_TITLE_NULL_VOLUME=0: the null-view case proves nothing & exit /b 1)
set XL_TITLE_NULL_VOLUME=
rem vol32 (translator 114): RGBA8_UNORM volumes are served through the shader's 8-bit UNORM selector; XL_VOLUME_UNORM8=0
rem (the rule before vol32) refuses them, so the RGBA8_UNORM cases must fail
set XL_VOLUME_UNORM8=0
run\xstest.exe --volume-packing >run\xstest_volume_unorm8_control.txt && (echo xstest --volume-packing passed with XL_VOLUME_UNORM8=0: the RGBA8_UNORM cases prove nothing & exit /b 1)
set XL_VOLUME_UNORM8=
rem nullview fix: R16_FLOAT volumes are exact-proven (f16store_test --format r16f); XL_VOLUME_R16F=0 refuses them as
rem before, so case 15 must fail
set XL_VOLUME_R16F=0
run\xstest.exe --volume-packing >run\xstest_volume_r16f_control.txt && (echo xstest --volume-packing passed with XL_VOLUME_R16F=0: the R16_FLOAT case proves nothing & exit /b 1)
set XL_VOLUME_R16F=
set XL_TEST_VOLUME_FORMAT_BIT=1
set GULFSTREAM_LOG=%~dp0run\xstest_volume_wrong_bit.log
type nul >"%GULFSTREAM_LOG%"
run\xstest.exe --volume-packing >run\xstest_volume_wrong_bit.txt && (echo wrong volume selector accepted & exit /b 1)
findstr /c:"volume packing bit in shader reflection disagrees with the device root constant" "%GULFSTREAM_LOG%" >nul || exit /b 1
rem vol32 audit S3: a volume that lost its 8-bit UNORM selector while the other keeps its own is refused the same way
set XL_TEST_VOLUME_FORMAT_BIT=2
set GULFSTREAM_LOG=%~dp0run\xstest_volume_unorm8_partial.log
type nul >"%GULFSTREAM_LOG%"
run\xstest.exe --volume-packing >run\xstest_volume_unorm8_partial.txt && (echo partial 8-bit UNORM selectors accepted & exit /b 1)
findstr /c:"volume packing bit in shader reflection disagrees with the device root constant" "%GULFSTREAM_LOG%" >nul || exit /b 1
set XL_TEST_VOLUME_FORMAT_BIT=
set GULFSTREAM_LOG=%~dp0run\module_tests.log
rem vol32 audit S1 / S2 (train117): a volume slot rewritten inside the typed view check (xstest --volume-race). S1: the
rem second pass keeps a selected slot's packing check (left out at submission); control XL_TEST_RECHECK_MASK=1 (the code
rem before S1) must fail case S1. S2: ExactStore is read before Unorm8 (served with the selector); control
rem XL_TEST_UNORM8_FIRST=1 (the order before S2) must fail case S2.
run\xstest.exe --volume-race >run\xstest_volume_race.txt || (type run\xstest_volume_race.txt & exit /b 1)
set XL_TEST_RECHECK_MASK=1
run\xstest.exe --volume-race >run\xstest_volume_race_s1_control.txt && (echo xstest --volume-race passed with XL_TEST_RECHECK_MASK=1: case S1 proves nothing & exit /b 1)
findstr /r /c:"volume race S1 .*FAIL volume race" run\xstest_volume_race_s1_control.txt >nul || (type run\xstest_volume_race_s1_control.txt & exit /b 1)
set XL_TEST_RECHECK_MASK=
set XL_TEST_UNORM8_FIRST=1
run\xstest.exe --volume-race >run\xstest_volume_race_s2_control.txt && (echo xstest --volume-race passed with XL_TEST_UNORM8_FIRST=1: case S2 proves nothing & exit /b 1)
findstr /r /c:"volume race S2 .*FAIL volume race" run\xstest_volume_race_s2_control.txt >nul || (type run\xstest_volume_race_s2_control.txt & exit /b 1)
set XL_TEST_UNORM8_FIRST=
echo xstest --volume-packing: static, volatile and ring readbacks, evidence cases and their control, strict refusal and wrong selector passed, race cases S1 / S2 and their controls
rem f16vol: binary32 -> RGBA16F through Texture3D and Texture2D UAVs (648,056 listed words, every channel) equals the
rem functional spec's rule on the RTX and on the PC Radeon 1002:13c0 (the console's GPU family; all 2^32 words with
rem --all: src\d3d12_xs\test\f16store_test.cpp); its control, a reference rounding to nearest even, must differ (exit 1).
run\f16store_test.exe host >run\f16store_host.txt || (type run\f16store_host.txt & exit /b 1)
run\f16store_test.exe radeon >run\f16store_radeon.txt || (type run\f16store_radeon.txt & exit /b 1)
run\f16store_test.exe host --mutate >run\f16store_mutate.txt
if not "%errorlevel%"=="1" (echo f16store_test --mutate did not report differences: the test proves nothing & exit /b 1)
rem vol32 (translator 114): the d16 float arm (xl_half_to_float) gives all 65,536 halves back (part of both runs above);
rem its control, the f16tof32 form up to translator 113, must lose NaN halves on the RTX (exit 1)
run\f16store_test.exe host --d16-f16tof32 >run\f16store_d16_control.txt
if not "%errorlevel%"=="1" (echo f16store_test --d16-f16tof32 did not fail: the d16 arm check proves nothing & exit /b 1)
findstr /c:"(control: the f16tof32 form)" run\f16store_d16_control.txt >nul || exit /b 1
rem R16_FLOAT volume stores (exact_volume_format, nullview fix): the same rule through one-channel views, both GPUs (all
rem 2^32 words with --all: claude-nullview\fix\r16); its control, the nearest-even reference, must differ (exit 1).
run\f16store_test.exe host --format r16f >run\f16store_r16_host.txt || (type run\f16store_r16_host.txt & exit /b 1)
run\f16store_test.exe radeon --format r16f >run\f16store_r16_radeon.txt || (type run\f16store_r16_radeon.txt & exit /b 1)
run\f16store_test.exe host --format r16f --mutate >run\f16store_r16_mutate.txt
if not "%errorlevel%"=="1" (echo f16store_test --format r16f --mutate did not report differences: the test proves nothing & exit /b 1)
echo f16store_test: RGBA16F and R16_FLOAT stores equal the reference on the host and the PC Radeon, every d16 half comes back; the mutated reference and the f16tof32 arm failed as they must
rem dword views (translator 118): the host gives a stride-4 view at 4, 8 and 12 bytes past 16 the title's dwords, 0 out of
rem range, signed min/max through int, root views off 16, null dword views 0, with 0 debug-layer messages (WARP with
rem GPU-based validation, then the RTX); controls: GBV reports a stride-4 declaration on a stride-24 view (id 1387), and
rem the runtime refuses a raw view at 12 past 16 (what every view needed before 118). Both must exit 1.
run\dword_probe_test.exe warp >run\dword_probe_warp.txt || (type run\dword_probe_warp.txt & exit /b 1)
run\dword_probe_test.exe host >run\dword_probe_host.txt || (type run\dword_probe_host.txt & exit /b 1)
run\dword_probe_test.exe warp --control stride >run\dword_probe_stride.txt
if not "%errorlevel%"=="1" (type run\dword_probe_stride.txt & echo dword_probe_test --control stride: no GPU-based validation report, the 0 messages prove nothing & exit /b 1)
run\dword_probe_test.exe warp --control raw12 >run\dword_probe_raw12.txt
if not "%errorlevel%"=="1" (type run\dword_probe_raw12.txt & echo dword_probe_test --control raw12: a raw view at 12 past 16 was not refused & exit /b 1)
echo dword_probe_test: dword views at 4/8/12 past 16 exact on WARP and the RTX, 0 messages; the stride and raw-at-12 controls failed as they must
rem vol32: binary32 -> R8G8B8A8_UNORM (27,283,970 listed words, 3D and 2D views): the PC Radeon's typed store is the exact
rem nearest-even conversion; the translator's 8-bit UNORM selector (xl_unorm_8888, --emulated) gives it on the RTX too
rem (all 2^32 words with --all: src\d3d12_xs\test\unormstore_test.cpp); the toward-zero reference (--mutate) must differ.
rem The RTX's own typed store differs from it near the midpoints: printed, not part of the verdict.
run\unormstore_test.exe radeon >run\unormstore_radeon.txt || (type run\unormstore_radeon.txt & exit /b 1)
run\unormstore_test.exe host --emulated >run\unormstore_host_emulated.txt || (type run\unormstore_host_emulated.txt & exit /b 1)
run\unormstore_test.exe radeon --emulated >run\unormstore_radeon_emulated.txt || (type run\unormstore_radeon_emulated.txt & exit /b 1)
run\unormstore_test.exe host --emulated --mutate >run\unormstore_mutate.txt
if not "%errorlevel%"=="1" (echo unormstore_test --mutate did not report differences: the test proves nothing & exit /b 1)
run\unormstore_test.exe host >run\unormstore_host_plain.txt
echo unormstore_test: RGBA8_UNORM selection equals the PC Radeon's conversion on both GPUs; the mutated reference failed as it must
for %%p in (packed-atomic mixed-view computed-view) do (
    run\xstest.exe --%%p >run\xstest_%%p.txt || (type run\xstest_%%p.txt & exit /b 1)
    set XL_TEST_EXACT_TEXTURE_MUTATION=1
    run\xstest.exe --%%p >run\xstest_%%p_control.txt
    if not errorlevel 3 exit /b 1
    if errorlevel 4 exit /b 1
    set XL_TEST_EXACT_TEXTURE_MUTATION=
    findstr /l /c:"MISMATCH" run\xstest_%%p_control.txt >nul || exit /b 1
)
echo xstest exact textures: readback, post-record rewrites and mutations passed
rem Native-copy identity control: the old 32-byte-only gate must omit the copied atomic.
set XL_EXACT_TEXTURE_COPY16=0
run\xstest.exe --packed-atomic >run\xstest_packed_copy16_control.txt
if not "%errorlevel%"=="3" (echo xstest packed copy16 control did not fail & exit /b 1)
set XL_EXACT_TEXTURE_COPY16=
findstr /l /c:"case 7: 3f123456dc010203 3f123456dc010203 MISMATCH" run\xstest_packed_copy16_control.txt >nul || exit /b 1
rem Audit N2: a list left out at submission still applies its recorded value and fence signal (a second queue waits).
run\xstest.exe --left-out-values >run\xstest_left_out_values.txt || (type run\xstest_left_out_values.txt & exit /b 1)
rem Its control: the list removed from the batch (the behaviour before) must lose the signal (bounded; the test releases it).
set XL_LEFT_OUT_VALUES=0
run\xstest.exe --left-out-values >run\xstest_left_out_control.txt && (echo xstest --left-out-values passed with XL_LEFT_OUT_VALUES=0: the test proves nothing & exit /b 1)
set XL_LEFT_OUT_VALUES=
findstr /c:"signal missing" run\xstest_left_out_control.txt >nul || (type run\xstest_left_out_control.txt & exit /b 1)
echo xstest --left-out-values: the left-out list's value and fence signal arrive; control loses the signal as it must
rem The same list cut at a mid-list wait (xs_cut.cpp) and left out whole: each part's values in order, no part runs.
set XSTEST_LEFT_OUT_CUT=1
run\xstest.exe --left-out-values >run\xstest_left_out_cut.txt || (set XSTEST_LEFT_OUT_CUT=& type run\xstest_left_out_cut.txt & exit /b 1)
rem Its control: no cut (XL_SYNC_SPLIT=0): part A's value is done at the list's end, after part B's wait: must fail so.
set XL_SYNC_SPLIT=0
run\xstest.exe --left-out-values >run\xstest_left_out_cut_control.txt && (set XL_SYNC_SPLIT=& set XSTEST_LEFT_OUT_CUT=& echo xstest --left-out-values cut list passed with XL_SYNC_SPLIT=0: the test proves nothing & exit /b 1)
set XL_SYNC_SPLIT=
findstr /c:"wait opened 00000000" run\xstest_left_out_cut_control.txt >nul || (set XSTEST_LEFT_OUT_CUT=& type run\xstest_left_out_cut_control.txt & exit /b 1)
set XSTEST_LEFT_OUT_CUT=
echo xstest --left-out-values (cut list): both parts left out, their values and signal in order; control without the cut fails as it must
rem capfix: one recording with 2,000 volatile typed view words (four check blocks): every dispatch runs, and a rewrite
rem after Close in the fourth block leaves the list out. Its control checks the first block only and must miss it.
run\xstest.exe --typed-chain >run\xstest_typed_chain.txt || (type run\xstest_typed_chain.txt & exit /b 1)
set XL_TEST_TYPED_CHECK_FIRST_BLOCK=1
run\xstest.exe --typed-chain >run\xstest_typed_chain_control.txt && (set XL_TEST_TYPED_CHECK_FIRST_BLOCK=& echo xstest --typed-chain passed with XL_TEST_TYPED_CHECK_FIRST_BLOCK=1: the test proves nothing & exit /b 1)
set XL_TEST_TYPED_CHECK_FIRST_BLOCK=
findstr /c:"typed chain phase 2 (late-block rewrite after Close)" run\xstest_typed_chain_control.txt | findstr /c:"FAIL" >nul || (type run\xstest_typed_chain_control.txt & exit /b 1)
findstr /c:"typed chain phase 1 (all executed)" run\xstest_typed_chain_control.txt | findstr /c:"PASS" >nul || (type run\xstest_typed_chain_control.txt & exit /b 1)
echo xstest --typed-chain: 2,000 typed view words in one recording run; a late-block rewrite is refused; control misses it as it must
run\xstest.exe --raw-outputs >run\xstest_raw_outputs.txt || (echo xstest --raw-outputs FAILED: see run\xstest_raw_outputs.txt & exit /b 1)
echo xstest --raw-outputs: passed
rem (Its control XL_RAW_ALIAS_MULTI=0, one raw UAV alias at most, is gone since translator 118: structured views are
rem dword views and need no alias, so no table of the test holds more than one alias (its R32_UINT view); with
rem XL_PLACED_STRUCTURED_RAW=0 case 6 and case 10 fail by themselves. Open point: no test of a table with several aliases.)
rem Raw aliases x heap windows (case 5): a change of window that keeps the aliases, and alias copies in window 0's ring
rem while window 1 is bound, must each fail case 5's own check.
set XL_WINDOWS_TEST_KEEP_ALIASES=1
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control2.txt && (echo xstest --raw-outputs passed with XL_WINDOWS_TEST_KEEP_ALIASES=1: case 5 proves nothing & exit /b 1)
set XL_WINDOWS_TEST_KEEP_ALIASES=
findstr /C:"second_aliased == 1" run\xstest_raw_outputs_control2.txt >nul || (echo xstest --raw-outputs with XL_WINDOWS_TEST_KEEP_ALIASES=1 failed, but not in case 5 & exit /b 1)
set XL_WINDOWS_TEST_ALIAS_WINDOW0=1
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control3.txt && (echo xstest --raw-outputs passed with XL_WINDOWS_TEST_ALIAS_WINDOW0=1: case 5 proves nothing & exit /b 1)
set XL_WINDOWS_TEST_ALIAS_WINDOW0=
findstr /C:"second_w1 == 1" run\xstest_raw_outputs_control3.txt >nul || (echo xstest --raw-outputs with XL_WINDOWS_TEST_ALIAS_WINDOW0=1 failed, but not in case 5 & exit /b 1)
echo xstest --raw-outputs controls (aliases kept across a change of window, alias copies in window 0's ring): failed in case 5 as they must
rem U2 (case 10, byte-compared): the refusals before U2 must fail it.
set XL_RAW_ALIAS_U2=0
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control4.txt
if not "%errorlevel%"=="3" (set XL_RAW_ALIAS_U2=& echo xstest --raw-outputs control before U2 did not fail & exit /b 1)
set XL_RAW_ALIAS_U2=
findstr /l /c:"alias bytes DIFFER from the R32_UINT view's" run\xstest_raw_outputs_control4.txt >nul || (echo xstest --raw-outputs control before U2 failed, but not by the typed aliases & exit /b 1)
findstr /r /c:"10\. a null raw view in table 0.*dispatches refused 1" run\xstest_raw_outputs_control4.txt >nul || (echo xstest --raw-outputs control before U2: the null raw view was not refused & exit /b 1)
findstr /r /c:"10\. structured views with dropped counters:.*dispatches refused 1" run\xstest_raw_outputs_control4.txt >nul || (echo xstest --raw-outputs control before U2: the dropped counters were not refused & exit /b 1)
echo xstest --raw-outputs control (the alias refusals before U2): failed in case 10 as it must
rem The title's null typed views read raw (case 10): with XL_TITLE_NULL_ALIAS=0 they are refused as before.
set XL_TITLE_NULL_ALIAS=0
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control_tnull.txt && (set XL_TITLE_NULL_ALIAS=& echo xstest --raw-outputs passed with XL_TITLE_NULL_ALIAS=0: the title-null case proves nothing & exit /b 1)
set XL_TITLE_NULL_ALIAS=
findstr /r /c:"10\. a null R32_UINT view in table 0 (elements 0).*dispatches refused 1" run\xstest_raw_outputs_control_tnull.txt >nul || (echo xstest --raw-outputs with XL_TITLE_NULL_ALIAS=0 failed, but not by the title-null case & exit /b 1)
echo xstest --raw-outputs control (title null typed views refused): failed in case 10 as it must
rem finalpic: five raw UAV aliases in one table (case 11, the title's 3974114b949091ad): with the capacity before
rem 2026-12-06 (four, XL_RAW_ALIAS_LIMIT=4) case 11a must be refused and fail.
set XL_RAW_ALIAS_LIMIT=4
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control_limit.txt && (set XL_RAW_ALIAS_LIMIT=& echo xstest --raw-outputs passed with XL_RAW_ALIAS_LIMIT=4: case 11 proves nothing & exit /b 1)
set XL_RAW_ALIAS_LIMIT=
findstr /r /c:"11a\. 5 typed R32_UINT views.*dispatches refused 1" run\xstest_raw_outputs_control_limit.txt >nul || (echo xstest --raw-outputs with XL_RAW_ALIAS_LIMIT=4 failed, but not by refusing case 11a & exit /b 1)
echo xstest --raw-outputs control (four raw UAV aliases per table): failed in case 11a as it must
rem Placed buffer views of no element (case 10, the geometry-pool writers of world run r1): with XL_EMPTY_UAV_NULL=0
rem they are refused as unbacked, as before.
set XL_EMPTY_UAV_NULL=0
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control_empty.txt && (set XL_EMPTY_UAV_NULL=& echo xstest --raw-outputs passed with XL_EMPTY_UAV_NULL=0: the empty-view case proves nothing & exit /b 1)
set XL_EMPTY_UAV_NULL=
findstr /r /c:"10\. an empty placed structured view in table 0.*dispatches refused 1" run\xstest_raw_outputs_control_empty.txt >nul || (echo xstest --raw-outputs with XL_EMPTY_UAV_NULL=0 failed, but not by the empty structured view & exit /b 1)
findstr /r /c:"10\. an empty placed raw view in table 0.*dispatches refused 1" run\xstest_raw_outputs_control_empty.txt >nul || (echo xstest --raw-outputs with XL_EMPTY_UAV_NULL=0 failed, but not by the empty raw view & exit /b 1)
echo xstest --raw-outputs control (placed views of no element refused): failed in case 10 as it must
rem aliasfix (case 6c): with rule cbv_same off a bind writes the same constant buffer view again after its slot of the
rem direct-mapped view cache was taken, and the closed list is left out with equal guest words.
set XL_DESCRIPTOR_RULE_OFF=cbv_same
run\xstest.exe --raw-outputs >run\xstest_raw_outputs_control5.txt
if not "%errorlevel%"=="3" (set XL_DESCRIPTOR_RULE_OFF=& echo xstest --raw-outputs control, rule cbv_same off, did not fail & exit /b 1)
set XL_DESCRIPTOR_RULE_OFF=
findstr /l /c:"6c. the same view resolved again after its cache slot was taken: lists left out 1 (equal guest words 1; last writer a bind's constant buffer view 1" run\xstest_raw_outputs_control5.txt >nul || (echo xstest --raw-outputs control, rule cbv_same off, failed, but not by the view made again & exit /b 1)
echo xstest --raw-outputs control (rule cbv_same off): the same view made again leaves the list out, as it must
run\xstest.exe --d16s8 >run\xstest_d16s8.txt || (echo xstest --d16s8 FAILED: see run\xstest_d16s8.txt & exit /b 1)
echo xstest --d16s8: passed
run\xstest.exe --depth-array-srv >run\xstest_depth_array_srv.txt || (echo xstest --depth-array-srv FAILED: see run\xstest_depth_array_srv.txt & exit /b 1)
echo xstest --depth-array-srv: passed
rem Depth twins and the stencil home (src\d3d12_xs\README.md): every D16 code through a UAV and an EQUAL test, the
rem 1024-class fixture, the stencil home through a 120 view, one slice of a depth array; two controls must fail.
run\xstest.exe --depth-twin >run\xstest_depth_twin.txt || (echo xstest --depth-twin FAILED: see run\xstest_depth_twin.txt & exit /b 1)
echo xstest --depth-twin: passed
set XL_DEPTH_TWIN=0
run\xstest.exe --depth-twin >run\xstest_depth_twin_control.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN=0: the test proves nothing & exit /b 1)
set XL_DEPTH_TWIN=
findstr /l /c:"FAILED: o_written == N * N / 2" run\xstest_depth_twin_control.txt >nul || (echo xstest --depth-twin with XL_DEPTH_TWIN=0 failed, but not in check O, D32S8 & exit /b 1)
echo xstest --depth-twin control (no twins: null views): failed as it must
set XL_DEPTH_TWIN_COPY=0
run\xstest.exe --depth-twin >run\xstest_depth_twin_control2.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN_COPY=0: the copies prove nothing & exit /b 1)
set XL_DEPTH_TWIN_COPY=
echo xstest --depth-twin control (twins without copies): failed as it must
set XL_DEPTH_TWIN_SHARE=0
run\xstest.exe --depth-twin >run\xstest_depth_twin_control3.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN_SHARE=0: the alias check proves nothing & exit /b 1)
set XL_DEPTH_TWIN_SHARE=
echo xstest --depth-twin control (a twin per alias): failed as it must
set XL_DEPTH_TWIN_LAZY=0
run\xstest.exe --depth-twin >run\xstest_depth_twin_control4.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN_LAZY=0: check G proves nothing & exit /b 1)
set XL_DEPTH_TWIN_LAZY=
echo xstest --depth-twin control (twin memory at the view): failed as it must
set XL_DEPTH_TWIN_WHOLE=0
run\xstest.exe --depth-twin >run\xstest_depth_twin_control5.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN_WHOLE=0: check H proves nothing & exit /b 1)
set XL_DEPTH_TWIN_WHOLE=
echo xstest --depth-twin control (copies one subresource at a time): failed as it must
rem XL_DEPTH_TWIN_D32S8 (opt-in since the TDR of world run f1, xl-scratch\claude-depthfix\HANG-f1.md): xstest sets it
rem to 1 when unset (check O). Under XL_D3D_DRED=1 the twin's UAV view carries the DRED twin mark (counted once). Control:
rem =0 under DRED (the module's default: D32S8 UAVs are null views, as before depthfix) fails check O and the mark, and
rem its log names the switch.
set XL_D3D_DRED=1
run\xstest.exe --depth-twin >run\xstest_depth_twin_dred.txt || (echo xstest --depth-twin with XL_D3D_DRED=1 FAILED: see run\xstest_depth_twin_dred.txt & exit /b 1)
echo xstest --depth-twin with XL_D3D_DRED=1 (views of twins marked): passed
set XL_DEPTH_TWIN_D32S8=0
if exist run\xstest_depth_twin_d32s8_off.log del run\xstest_depth_twin_d32s8_off.log
set GULFSTREAM_LOG=%~dp0run\xstest_depth_twin_d32s8_off.log
run\xstest.exe --depth-twin >run\xstest_depth_twin_control6.txt && (echo xstest --depth-twin passed with XL_DEPTH_TWIN_D32S8=0: check O proves nothing & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\module_tests.log
set XL_DEPTH_TWIN_D32S8=
set XL_D3D_DRED=
findstr /l /c:"FAILED: o_written == N * N / 2" run\xstest_depth_twin_control6.txt >nul || (echo xstest --depth-twin with XL_DEPTH_TWIN_D32S8=0 failed, but not in check O & exit /b 1)
findstr /l /c:"FAILED: dred_views_o == 1" run\xstest_depth_twin_control6.txt >nul || (echo xstest --depth-twin with XL_DEPTH_TWIN_D32S8=0 failed, but not by the DRED twin mark & exit /b 1)
findstr /l /c:"XL_DEPTH_TWIN_D32S8 is not 1" run\xstest_depth_twin_d32s8_off.log >nul || (echo xstest --depth-twin with XL_DEPTH_TWIN_D32S8=0: the null view is not said by the switch's name & exit /b 1)
echo xstest --depth-twin control (D32S8 twins off: null views, no DRED mark): failed as it must
rem AUDIT-merge-fable S1/N1/N2/N3: a twinned UAV the title writes while a bind writes its entry is made again under the
rem entry's stripe; its twin is made before the begin, never under a stripe, and the view counts once. Control: the twin
rem asked for in the body (again under the stripe) and counted per pass, as before.
run\xstest.exe --depth-twin redo >run\xstest_depth_twin_redo.txt || (echo xstest --depth-twin redo FAILED: see run\xstest_depth_twin_redo.txt & exit /b 1)
echo xstest --depth-twin redo: passed
set XL_TEST_TWIN_MAKE_IN_BODY=1
run\xstest.exe --depth-twin redo >run\xstest_depth_twin_redo_control.txt && (set XL_TEST_TWIN_MAKE_IN_BODY=& echo xstest --depth-twin redo passed with XL_TEST_TWIN_MAKE_IN_BODY=1: the test proves nothing & exit /b 1)
set XL_TEST_TWIN_MAKE_IN_BODY=
findstr /l /c:"FAILED: under_stripe == 0" run\xstest_depth_twin_redo_control.txt >nul || (echo xstest --depth-twin redo control failed, but not by a twin asked for under the stripe & exit /b 1)
findstr /l /c:"FAILED: views_n == rounds" run\xstest_depth_twin_redo_control.txt >nul || (echo xstest --depth-twin redo control failed, but not by a view counted twice & exit /b 1)
echo xstest --depth-twin redo control (twins asked for in the body, counted per pass): failed as it must
set XL_D16S8_DSV_COPY_MARKS=0
run\xstest.exe --d16s8 >run\xstest_d16s8_control.txt && (echo xstest --d16s8 passed with XL_D16S8_DSV_COPY_MARKS=0: check 5 proves nothing & exit /b 1)
set XL_D16S8_DSV_COPY_MARKS=
echo xstest --d16s8 control (descriptor copies leave the stencil-less marks): failed as it must
run\xstest.exe --d16 >run\xstest_d16.txt || (echo xstest --d16 FAILED: see run\xstest_d16.txt & exit /b 1)
echo xstest --d16: passed
set XL_TEST_D16_MUTATION=1
run\xstest.exe --d16 >run\xstest_d16_control.txt
if not "%errorlevel%"=="3" (echo xstest --d16 mutations did not fail the fixture & exit /b 1)
set XL_TEST_D16_MUTATION=
findstr /l /c:"R32_UINT low-half readback: 64 differences" run\xstest_d16_control.txt >nul || exit /b 1
findstr /l /c:"R8_UINT bounded readback: 64 differences" run\xstest_d16_control.txt >nul || exit /b 1
findstr /r /c:"9a\. R32_UINT counter view: proven 1, count 60, .* [1-9][0-9]* words wrong" run\xstest_d16_control.txt >nul || exit /b 1
echo xstest --d16 store mutations: both readbacks and the typed atomic counters failed as expected
rem chain2: the title's own null typed buffer UAVs prove a d16 store (case 8); with XL_D16_TITLE_NULL=0 they are refused.
set XL_D16_TITLE_NULL=0
run\xstest.exe --d16 >run\xstest_d16_control_tnull.txt
if not "%errorlevel%"=="3" (set XL_D16_TITLE_NULL=& echo xstest --d16 passed with XL_D16_TITLE_NULL=0: case 8 proves nothing & exit /b 1)
set XL_D16_TITLE_NULL=
findstr /r /c:"8\. the title's own null views: R32_UINT (elements 0 and 64) proven 0, R16_FLOAT refused 1" run\xstest_d16_control_tnull.txt >nul || (echo xstest --d16 with XL_D16_TITLE_NULL=0 failed, but not by case 8 & exit /b 1)
echo xstest --d16 control (title null views refused as before): failed as it must
rem U1 (2026-12-03 audit): a source buffer UAV rewritten R32_FLOAT/R32_UINT by a title thread while binds resolve its
rem guest copy: no d16 store may be proven on a float view. Control: the carry before U1 must prove some.
set XL_TEST_COPY_STALL_US=20
run\xstest.exe --d16-race >run\xstest_d16_race.txt || (set XL_TEST_COPY_STALL_US=& echo xstest --d16-race FAILED: see run\xstest_d16_race.txt & exit /b 1)
echo xstest --d16-race: passed
set XL_DESCRIPTOR_CARRY_UNCHECKED=1
run\xstest.exe --d16-race >run\xstest_d16_race_control.txt
if not "%errorlevel%"=="3" (set XL_DESCRIPTOR_CARRY_UNCHECKED=& set XL_TEST_COPY_STALL_US=& echo xstest --d16-race control did not fail & exit /b 1)
set XL_DESCRIPTOR_CARRY_UNCHECKED=
set XL_TEST_COPY_STALL_US=
findstr /l /c:"FAILED: accepted_float == 0" run\xstest_d16_race_control.txt >nul || (echo xstest --d16-race control failed, but not by a float view & exit /b 1)
echo xstest --d16-race control (the carry before U1): d16 stores proven on float views, as it must
rem The descriptor write protocol (night4fix re-audits S1-S4 and AUDIT-fable-3 F1-F5, src\d3d12_xs\README.md "Buffer UAV
rem publication"): the fixtures of xstest --desc, each with controls that must fail. XL_DESCRIPTOR_RULE_OFF=<rule> turns
rem one rule of the protocol off (xs_device.cpp, kRuleNames), so each rule is shown by the fixture it guards.
set XL_TEST_COPY_STALL_US=20
set XL_TEST_UAV_END_STALL_US=20
run\xstest.exe --desc stripes >run\xstest_desc_stripes.txt || (set XL_TEST_COPY_STALL_US=& set XL_TEST_UAV_END_STALL_US=& echo xstest --desc stripes FAILED: see run\xstest_desc_stripes.txt & exit /b 1)
echo xstest --desc stripes: passed
call :desc_control stripes begin_expect "FAILED: after_wrong == 0" || exit /b 1
call :desc_control stripes end_cas "FAILED: after_wrong == 0" || exit /b 1
set XL_TEST_UAV_END_STALL_US=
run\xstest.exe --desc copies >run\xstest_desc_copies.txt || (set XL_TEST_COPY_STALL_US=& echo xstest --desc copies FAILED: see run\xstest_desc_copies.txt & exit /b 1)
echo xstest --desc copies: passed
set XL_DESCRIPTOR_CARRY_UNCHECKED=1
run\xstest.exe --desc copies >run\xstest_desc_copies_control.txt
if not "%errorlevel%"=="3" (set XL_DESCRIPTOR_CARRY_UNCHECKED=& set XL_TEST_COPY_STALL_US=& echo xstest --desc copies control, carry unchecked, did not fail & exit /b 1)
set XL_DESCRIPTOR_CARRY_UNCHECKED=
set XL_TEST_COPY_STALL_US=
findstr /l /c:"FAILED: wrong == 0" run\xstest_desc_copies_control.txt >nul || (echo xstest --desc copies control, carry unchecked, failed, but not by a view & exit /b 1)
set XL_TEST_RANGE_LOOKUP_OLD=1
run\xstest.exe --desc copies >run\xstest_desc_copies_control2.txt
if not "%errorlevel%"=="3" (set XL_TEST_RANGE_LOOKUP_OLD=& echo xstest --desc copies control, range lookup by handle, did not fail & exit /b 1)
set XL_TEST_RANGE_LOOKUP_OLD=
findstr /l /c:"FAILED: bits[0] == 32" run\xstest_desc_copies_control2.txt >nul || (echo xstest --desc copies control, range lookup by handle, failed, but not in case 1 & exit /b 1)
echo xstest --desc copies controls (the carry unchecked, the snapshot found by handle): failed as they must
run\xstest.exe --desc memo >run\xstest_desc_memo.txt || (echo xstest --desc memo FAILED: see run\xstest_desc_memo.txt & exit /b 1)
echo xstest --desc memo: passed
set XL_DESCRIPTOR_MEMO=0
run\xstest.exe --desc memo >run\xstest_desc_memo_control.txt
if not "%errorlevel%"=="3" (set XL_DESCRIPTOR_MEMO=& echo xstest --desc memo control, no memo, did not fail & exit /b 1)
set XL_DESCRIPTOR_MEMO=
findstr /l /c:"FAILED: reused == 3" run\xstest_desc_memo_control.txt >nul || (echo xstest --desc memo control, no memo, failed, but not in case 1 & exit /b 1)
set XL_TEST_MEMO_IGNORE_OWN=1
run\xstest.exe --desc memo >run\xstest_desc_memo_control2.txt
if not "%errorlevel%"=="3" (set XL_TEST_MEMO_IGNORE_OWN=& echo xstest --desc memo control, memo not keyed, did not fail & exit /b 1)
set XL_TEST_MEMO_IGNORE_OWN=
findstr /r /c:"memo 2\..*X's view: NO" run\xstest_desc_memo_control2.txt >nul || (echo xstest --desc memo control, memo not keyed, failed, but not in case 2 & exit /b 1)
call :desc_control memo "writing_skip,begin_expect" "FAILED: y (line" || exit /b 1
echo xstest --desc memo controls (no memo, a memo not keyed by its entry, a bind into an entry being written): failed as they must
run\xstest.exe --desc self >run\xstest_desc_self.txt || (echo xstest --desc self FAILED: see run\xstest_desc_self.txt & exit /b 1)
echo xstest --desc self: passed
set XL_TEST_SELF_RETAG=0
run\xstest.exe --desc self >run\xstest_desc_self_control.txt
if not "%errorlevel%"=="3" (set XL_TEST_SELF_RETAG=& echo xstest --desc self control did not fail & exit /b 1)
set XL_TEST_SELF_RETAG=
findstr /l /c:"FAILED: onto == 0" run\xstest_desc_self_control.txt >nul || (echo xstest --desc self control failed, but not by copies onto itself & exit /b 1)
echo xstest --desc self control (the copy onto itself at every bind): failed as it must
rem The title's bytes after a 16-byte view (the night4 world crash at title+0x4e9b4b2): the layer writes none of them, and
rem refusals keep the entry's host view. Controls: 32-byte identities for every view; refusals that null the view.
run\xstest.exe --desc bytes >run\xstest_desc_bytes.txt || (echo xstest --desc bytes FAILED: see run\xstest_desc_bytes.txt & exit /b 1)
echo xstest --desc bytes: passed
set XL_TEST_SELF32=1
run\xstest.exe --desc bytes >run\xstest_desc_bytes_control.txt
if not "%errorlevel%"=="3" (set XL_TEST_SELF32=& echo xstest --desc bytes control, 32-byte identities, did not fail & exit /b 1)
set XL_TEST_SELF32=
findstr /l /c:"FAILED: clobbered == 0" run\xstest_desc_bytes_control.txt >nul || (echo xstest --desc bytes control, 32-byte identities, failed, but not by the title's bytes & exit /b 1)
set XL_TEST_REFUSAL_NULL=1
run\xstest.exe --desc bytes >run\xstest_desc_bytes_control2.txt
if not "%errorlevel%"=="3" (set XL_TEST_REFUSAL_NULL=& echo xstest --desc bytes control, null refusals, did not fail & exit /b 1)
set XL_TEST_REFUSAL_NULL=
findstr /l /c:"FAILED: self_view" run\xstest_desc_bytes_control2.txt >nul || (echo xstest --desc bytes control, null refusals, failed, but not by the host view & exit /b 1)
echo xstest --desc bytes controls (32-byte identities, refusals that null the view): failed as they must
rem AUDIT-fable-3: gap (F3), binds (F2), store (F1: the night4 crash pattern), moving (F5), each with its rule off.
set XL_TEST_BIND_BEGIN_STALL_US=20
run\xstest.exe --desc gap >run\xstest_desc_gap.txt || (set XL_TEST_BIND_BEGIN_STALL_US=& echo xstest --desc gap FAILED: see run\xstest_desc_gap.txt & exit /b 1)
echo xstest --desc gap: passed
call :desc_control gap plain_redo "FAILED: wrong == 0" || exit /b 1
set XL_TEST_BIND_READ_STALL_US=20
call :desc_control gap begin_words "FAILED: wrong == 0" || (set XL_TEST_BIND_READ_STALL_US=& exit /b 1)
set XL_TEST_BIND_READ_STALL_US=
set XL_TEST_BIND_BEGIN_STALL_US=
set XL_TEST_COPY_STALL_US=20
for %%f in (binds store moving) do (
  run\xstest.exe --desc %%f >run\xstest_desc_%%f.txt || (set XL_TEST_COPY_STALL_US=& echo xstest --desc %%f FAILED: see run\xstest_desc_%%f.txt & exit /b 1)
  echo xstest --desc %%f: passed
)
call :desc_control binds bind_stripe "FAILED: wrong + wrong2.load() == 0" || exit /b 1
call :desc_control store words_cas "FAILED: cbv_gone == 0" || exit /b 1
call :desc_control moving scratch "FAILED: moved_kept" || exit /b 1
set XL_TEST_COPY_STALL_US=
call :desc_control self fingerprint "FAILED: other16 == 1" || exit /b 1
rem AUDIT-fable-4 S1: an identity copy that cannot be made (source outside the host heap) is one attempt per bind, counted
rem as identity_failed, not as left to a writer. Control: rule identity_once off (retried, counted as busy).
run\xstest.exe --desc outside >run\xstest_desc_outside.txt || (echo xstest --desc outside FAILED: see run\xstest_desc_outside.txt & exit /b 1)
echo xstest --desc outside: passed
call :desc_control outside identity_once "FAILED: busy == 0" || exit /b 1
rem Heap windows (src\d3d12_xs\README.md "Heap windows"): the title's heap on three host heaps, and four controls that
rem must fail: one heap and its ring (capacity), tables not set again after a change, writes into one window only,
rem writes one block off the binds' gaps.
run\xstest.exe --windows >run\xstest_windows.txt || (echo xstest --windows FAILED: see run\xstest_windows.txt & exit /b 1)
echo xstest --windows: passed
rem Case 15 (eitaint, audit S4 of eifix: compute tables at the heap's end on the windows) once more alone, with the host's
rem debug layer and GPU-based validation: exact, and no host error.
set XL_D3D_DEBUG=2
run\xstest.exe --windows heapend >run\xstest_windows_heapend_debug.txt || (set XL_D3D_DEBUG=& echo xstest --windows heapend FAILED with XL_D3D_DEBUG=2: see run\xstest_windows_heapend_debug.txt & exit /b 1)
set XL_D3D_DEBUG=
echo xstest --windows heapend (XL_D3D_DEBUG=2): passed
set XL_DESCRIPTOR_WINDOWS=1
run\xstest.exe --windows >run\xstest_windows_control1.txt && (echo xstest --windows passed with XL_DESCRIPTOR_WINDOWS=1: the capacity check proves nothing & exit /b 1)
set XL_DESCRIPTOR_WINDOWS=
set XL_WINDOWS_TEST_NO_REEMIT=1
run\xstest.exe --windows >run\xstest_windows_control2.txt && (echo xstest --windows passed with XL_WINDOWS_TEST_NO_REEMIT=1: the change of window proves nothing & exit /b 1)
set XL_WINDOWS_TEST_NO_REEMIT=
set XL_WINDOWS_TEST_WRITE_ONE=1
run\xstest.exe --windows >run\xstest_windows_control3.txt && (echo xstest --windows passed with XL_WINDOWS_TEST_WRITE_ONE=1: the write fan-out proves nothing & exit /b 1)
set XL_WINDOWS_TEST_WRITE_ONE=
set XL_WINDOWS_TEST_SHIFT=4096
run\xstest.exe --windows >run\xstest_windows_control4.txt && (echo xstest --windows passed with XL_WINDOWS_TEST_SHIFT=4096: the geometry proves nothing & exit /b 1)
set XL_WINDOWS_TEST_SHIFT=
set XL_WINDOWS_TEST_CONSTANTS_ALL=1
run\xstest.exe --windows >run\xstest_windows_control5.txt && (echo xstest --windows passed with XL_WINDOWS_TEST_CONSTANTS_ALL=1: the constants check proves nothing & exit /b 1)
set XL_WINDOWS_TEST_CONSTANTS_ALL=
set XL_CBV_EMPTY_VIEW=1
run\xstest.exe --windows >run\xstest_windows_control6.txt && (echo xstest --windows passed with XL_CBV_EMPTY_VIEW=1: the empty view check proves nothing & exit /b 1)
set XL_CBV_EMPTY_VIEW=
echo xstest --windows controls (one heap, no re-emission, one window written, shifted, constants from the shadow, empty view made): failed as they must
rem Case 12 (typed views, viewtype audit B1/B2) once more with XL_TYPED_INDEXED=refuse (the heap-indexed draw left out by
rem name), and its control: the old order of set_graphics_table (handle stored before windows_table filled it) must fail.
set XL_TYPED_INDEXED=refuse
run\xstest.exe --windows typed >run\xstest_windows_typed_refuse.txt || (set XL_TYPED_INDEXED=& echo xstest --windows typed FAILED with XL_TYPED_INDEXED=refuse: see run\xstest_windows_typed_refuse.txt & exit /b 1)
set XL_TYPED_INDEXED=
echo xstest --windows typed (XL_TYPED_INDEXED=refuse): passed
set XL_WINDOWS_TEST_TABLE_FIRST=1
run\xstest.exe --windows typed >run\xstest_windows_control7.txt && (set XL_WINDOWS_TEST_TABLE_FIRST=& echo xstest --windows typed passed with XL_WINDOWS_TEST_TABLE_FIRST=1: case 12 proves nothing & exit /b 1)
set XL_WINDOWS_TEST_TABLE_FIRST=
findstr /l /c:"FAILED (case 12): second" run\xstest_windows_control7.txt >nul || (echo xstest --windows typed with XL_WINDOWS_TEST_TABLE_FIRST=1 failed, but not in the second draw of case 12 & exit /b 1)
echo xstest --windows typed control (graphics table handle stored before the window filled it): failed in case 12 as it must
rem Case 13 (graphics channel-class twins, translator 106) ran above with the other cases. This GPU returns a view's bits
rem through either declaration, so the arms are marked (XS_TEST_MUTATE=twin-float / twin-uint: 1u ^ on that arm of every
rem select, the model marks the views of that class): both must pass, which shows every slot of both stages selected
rem the arm of its bound view's class. Control: the same with every twin word given the other class (XL_TEST_CLASS_FLIP=1,
rem the submission checks keep the right classes) must give wrong pixels.
for %%m in (twin-float twin-uint) do (
    set XS_TEST_MUTATE=%%m
    run\xstest.exe --windows gtwins >run\xstest_windows_gtwins_%%m.txt || (set XS_TEST_MUTATE=& echo xstest --windows gtwins FAILED with XS_TEST_MUTATE=%%m: see run\xstest_windows_gtwins_%%m.txt & exit /b 1)
)
set XL_TEST_CLASS_FLIP=1
run\xstest.exe --windows gtwins >run\xstest_windows_control8.txt && (set XL_TEST_CLASS_FLIP=& set XS_TEST_MUTATE=& echo xstest --windows gtwins passed with XL_TEST_CLASS_FLIP=1: case 13 proves nothing & exit /b 1)
set XL_TEST_CLASS_FLIP=
set XS_TEST_MUTATE=
findstr /l /c:"FAILED (case 13): wrong13 == 0" run\xstest_windows_control8.txt >nul || (echo xstest --windows gtwins with XL_TEST_CLASS_FLIP=1 failed, but not in the twin draws of case 13 & exit /b 1)
rem And the cut list's control (audit F1): the class dword set past the cut shadow is lost at the cut (float arm marked).
set XS_TEST_MUTATE=twin-float
set XL_TEST_CLASS_DIRECT=1
run\xstest.exe --windows gtwins >run\xstest_windows_control9.txt && (set XL_TEST_CLASS_DIRECT=& set XS_TEST_MUTATE=& echo xstest --windows gtwins passed with XL_TEST_CLASS_DIRECT=1: the cut list proves nothing & exit /b 1)
set XL_TEST_CLASS_DIRECT=
set XS_TEST_MUTATE=
findstr /l /c:"FAILED (case 13): cut_wrong13 == 0" run\xstest_windows_control9.txt >nul || (echo xstest --windows gtwins with XL_TEST_CLASS_DIRECT=1 failed, but not in the cut list of case 13 & exit /b 1)
echo xstest --windows gtwins (both arms marked in turn): passed; controls (the other twin selected; the class dword past the cut shadow): failed in case 13 as they must
rem srvfix: draw 10 of case 13 samples the title's own null R32_UINT view through a float declaration (0s in either class);
rem control XL_TITLE_NULL_ANY=0 (the null keeps its format's class alone) must leave it out.
set XL_TITLE_NULL_ANY=0
run\xstest.exe --windows gtwins >run\xstest_windows_control_null.txt && (set XL_TITLE_NULL_ANY=& echo xstest --windows gtwins passed with XL_TITLE_NULL_ANY=0: draw 10 proves nothing & exit /b 1)
set XL_TITLE_NULL_ANY=
findstr /l /c:"FAILED (case 13): null_exact" run\xstest_windows_control_null.txt >nul || (echo xstest --windows gtwins with XL_TITLE_NULL_ANY=0 failed, but not in draw 10 of case 13 & exit /b 1)
echo xstest --windows gtwins control (title null SRV of one class only): failed in draw 10 as it must
rem Case 14 (compute channel-class twins, translator 107, F1) ran above too; the same marks for its loads and stores and
rem the same control (every dispatch given the other twins) must fail in case 14.
for %%m in (twin-float twin-uint) do (
    set XS_TEST_MUTATE=%%m
    run\xstest.exe --windows ctwins >run\xstest_windows_ctwins_%%m.txt || (set XS_TEST_MUTATE=& echo xstest --windows ctwins FAILED with XS_TEST_MUTATE=%%m: see run\xstest_windows_ctwins_%%m.txt & exit /b 1)
)
set XL_TEST_CLASS_FLIP=1
run\xstest.exe --windows ctwins >run\xstest_windows_control10.txt && (set XL_TEST_CLASS_FLIP=& set XS_TEST_MUTATE=& echo xstest --windows ctwins passed with XL_TEST_CLASS_FLIP=1: case 14 proves nothing & exit /b 1)
set XL_TEST_CLASS_FLIP=
set XS_TEST_MUTATE=
findstr /l /c:"FAILED (case 14): wrong14 == 0" run\xstest_windows_control10.txt >nul || (echo xstest --windows ctwins with XL_TEST_CLASS_FLIP=1 failed, but not in the twin dispatches of case 14 & exit /b 1)
echo xstest --windows ctwins (both arms marked in turn): passed; control (the other twin selected): failed in case 14 as it must
run\xstest.exe --jobs >run\xstest_jobs.txt || (echo xstest --jobs FAILED: see run\xstest_jobs.txt & exit /b 1)
echo xstest --jobs: passed
rem Its control: without job groups a real pass of a middleware module's job runs on what its stand-in pass never wrote.
set XL_JOB_GROUPS=0
run\xstest.exe --jobs >run\xstest_jobs_control.txt && (echo xstest --jobs passed with XL_JOB_GROUPS=0: the test proves nothing & exit /b 1)
set XL_JOB_GROUPS=
echo xstest --jobs control (no job groups): failed as it must
rem Its second control: root constants past the end of their parameter only left out (not given to the next one).
set XL_ROOT_CONSTANT_SPILL=0
run\xstest.exe --jobs >run\xstest_jobs_control2.txt && (echo xstest --jobs passed with XL_ROOT_CONSTANT_SPILL=0: check 4 proves nothing & exit /b 1)
set XL_ROOT_CONSTANT_SPILL=
echo xstest --jobs control (root constants past the end left out): failed as it must
rem Section 16 S1 / S2 (docs\unified-memory-design.md 16.7): blocks by size class, compaction, the limit; supersede,
rem exact extents, twins, once-upload. Each with its controls (must fail).
run\xstest.exe --blocks >run\xstest_blocks.txt || (echo xstest --blocks FAILED: see run\xstest_blocks.txt & exit /b 1)
echo xstest --blocks: passed
set XL_VRAM_COMPACT=0
run\xstest.exe --blocks >run\xstest_blocks_control.txt && (echo xstest --blocks passed with XL_VRAM_COMPACT=0: the test proves nothing & exit /b 1)
set XL_VRAM_COMPACT=
set XL_TEXTURE_LIMIT_OLD=1
run\xstest.exe --blocks >run\xstest_blocks_control2.txt && (echo xstest --blocks passed with XL_TEXTURE_LIMIT_OLD=1: the test proves nothing & exit /b 1)
set XL_TEXTURE_LIMIT_OLD=
echo xstest --blocks controls (no compaction, the old limit): failed as they must
run\xstest.exe --supersede >run\xstest_supersede.txt || (echo xstest --supersede FAILED: see run\xstest_supersede.txt & exit /b 1)
echo xstest --supersede: passed
set XL_TEXTURE_SUPERSEDE=0
run\xstest.exe --supersede >run\xstest_supersede_control.txt && (echo xstest --supersede passed with XL_TEXTURE_SUPERSEDE=0: the test proves nothing & exit /b 1)
set XL_TEXTURE_SUPERSEDE=
set XL_TEXTURE_PENDING=0
run\xstest.exe --supersede >run\xstest_supersede_control2.txt && (echo xstest --supersede passed with XL_TEXTURE_PENDING=0: the test proves nothing & exit /b 1)
set XL_TEXTURE_PENDING=
echo xstest --supersede controls (no supersede, no pending): failed as they must
run\xstest.exe --valve >run\xstest_valve.txt || (echo xstest --valve FAILED: see run\xstest_valve.txt & exit /b 1)
set XL_TEXTURE_VALVE=legacy
run\xstest.exe --valve >run\xstest_valve_control.txt && (echo xstest --valve passed with XL_TEXTURE_VALVE=legacy: the test proves nothing & exit /b 1)
set XL_TEXTURE_VALVE=
echo xstest --valve passed and its legacy control failed as expected
run\xstest.exe --vram-target >run\xstest_vram_target.txt || (echo xstest --vram-target FAILED: see run\xstest_vram_target.txt & exit /b 1)
set XL_VRAM_TARGET_MB=0
run\xstest.exe --vram-target >run\xstest_vram_target_control.txt && (echo xstest --vram-target passed with XL_VRAM_TARGET_MB=0: the test proves nothing & exit /b 1)
set XL_VRAM_TARGET_MB=
echo xstest --vram-target passed and its pressure-only control failed as expected
run\xstest.exe --records >run\xstest_records.txt || (echo xstest --records FAILED: see run\xstest_records.txt & exit /b 1)
set XL_TEXTURE_RECORDS_MAX=2048
run\xstest.exe --records >run\xstest_records_bounded.txt || (echo xstest --records bounded FAILED: see run\xstest_records_bounded.txt & exit /b 1)
set XL_TEXTURE_RECORDS_MAX=
set XL_TEXTURE_RECORDS_OLD=1
run\xstest.exe --records >run\xstest_records_control.txt && (echo xstest --records passed with XL_TEXTURE_RECORDS_OLD=1: the test proves nothing & exit /b 1)
set XL_TEXTURE_RECORDS_OLD=
echo xstest --records (and bounded 2,048) passed and its old-table control failed as expected
rem Host textures that went are freed by frames or by a point of the queues with no recording pending, never under a
rem recording that may name them and never by waiting for the GPU under the texture lock (README "The device removal
rem and the stall while the world loads"). Control: the old table (a drain and everything freed at 4,096).
run\xstest.exe --defer >run\xstest_defer.txt || (echo xstest --defer FAILED: see run\xstest_defer.txt & exit /b 1)
echo xstest --defer: passed
set XL_TEXTURE_DEFER_DRAIN=1
run\xstest.exe --defer >run\xstest_defer_control.txt && (echo xstest --defer passed with XL_TEXTURE_DEFER_DRAIN=1: the test proves nothing & exit /b 1)
set XL_TEXTURE_DEFER_DRAIN=
echo xstest --defer control (the old drain at 4,096): failed as it must
rem The host object of a resource the title released under a recording that names it lives until no list can name it.
run\xstest.exe --release >run\xstest_release.txt || (echo xstest --release FAILED: see run\xstest_release.txt & exit /b 1)
echo xstest --release: passed
set XL_RESOURCE_RELEASE_NOW=1
run\xstest.exe --release >run\xstest_release_control.txt && (echo xstest --release passed with XL_RESOURCE_RELEASE_NOW=1: the test proves nothing & exit /b 1)
set XL_RESOURCE_RELEASE_NOW=
echo xstest --release control (released at the call): failed as it must
run\xstest.exe --lists >run\xstest_lists.txt || (echo xstest --lists FAILED: see run\xstest_lists.txt & exit /b 1)
echo xstest --lists: passed
rem Its controls: an allocator reset under an open list leaves the list open (#543), CopyMemoryToMemoryX left out, empty
rem recordings given to the host (#553), a list executed after its allocator's reset given to the host (the device is
rem removed, DXGI_ERROR_INVALID_CALL): each must fail its check.
for %%c in ("XL_LIST_CLOSE_ON_RESET=0" "XL_COPY_MEMORY=0" "XL_EMPTY_LISTS=1" "XL_LIST_HOST_STATE=0") do (
    set "%%~c"
    run\xstest.exe --lists >run\xstest_lists_control.txt && (echo xstest --lists passed with %%~c: the test proves nothing & exit /b 1)
    set XL_LIST_CLOSE_ON_RESET=
    set XL_COPY_MEMORY=
    set XL_EMPTY_LISTS=
    set XL_LIST_HOST_STATE=
)
echo xstest --lists controls (no close on reset, no copy, empty lists given to the host, host list state not looked at): failed as they must
rem The compile gate's memory budget against the real driver, with its control inside (README "Process commit,
rem measured"), and the import-table meter it relies on.
run\pcache_test.exe meter >run\pcache_test_meter.txt || (echo pcache_test meter FAILED: see run\pcache_test_meter.txt & exit /b 1)
run\pcache_test.exe builder-order >run\pcache_test_builder_order.txt || (echo pcache_test builder-order FAILED: see run\pcache_test_builder_order.txt & exit /b 1)
run\pcache_test.exe builder-reserve >run\pcache_test_builder_reserve.txt || (echo pcache_test builder-reserve FAILED: see run\pcache_test_builder_reserve.txt & exit /b 1)
run\pcache_test.exe lane >run\pcache_test_lane.txt || (echo pcache_test lane FAILED: see run\pcache_test_lane.txt & exit /b 1)
run\pcache_test.exe runaway >run\pcache_test_runaway.txt || (echo pcache_test runaway FAILED: see run\pcache_test_runaway.txt & exit /b 1)
run\pcache_test.exe gate >run\pcache_test_gate.txt || (echo pcache_test gate FAILED: see run\pcache_test_gate.txt & exit /b 1)
echo pcache_test meter, lane, runaway, gate (and their controls): passed
:t_d3d_end
if "%XL_T_XCRDAPI%"=="0" goto :t_xcrdapi_end
run\xcrdapi_test.exe >run\xcrdapi_test.txt || (echo xcrdapi_test FAILED: see run\xcrdapi_test.txt & exit /b 1)
echo xcrdapi_test: passed
:t_xcrdapi_end
if "%XL_T_D3D%%XL_T_XMEM%"=="00" goto :t_vram_end
run\detile_test.exe quick >run\detile_test.txt || (echo detile_test FAILED: see run\detile_test.txt & exit /b 1)
echo detile_test quick: passed
set XL_PAGED_PIN=group
run\xmem_vram_test.exe --cycles 3 >run\xmem_vram_test.txt || (echo xmem_vram_test group FAILED: see run\xmem_vram_test.txt & exit /b 1)
set XL_PAGED_PIN=run
run\xmem_vram_test.exe --cycles 3 >run\xmem_vram_test_run_request.txt || (echo xmem_vram_test D30 fallback FAILED: see run\xmem_vram_test_run_request.txt & exit /b 1)
set XL_PAGED_PIN=
echo xmem_vram_test: whole-group mode and the D30 fallback passed
rem D30: a use while a remap of the title is half done (xmem stops the call after 2/3 of 16 pages); its control with
rem regions that never grow at their end must fail (the table UAV and raw SRV of pattern (d) stay null).
run\xmem_vram_test.exe --half-remap >run\xmem_vram_test_half_remap.txt || (echo xmem_vram_test --half-remap FAILED: see run\xmem_vram_test_half_remap.txt & exit /b 1)
set XL_PAGED_GROW=0
run\xmem_vram_test.exe --half-remap --expect-short >run\xmem_vram_test_half_remap_control.txt || (echo D30 control failed to reproduce both missing views & exit /b 1)
set XL_PAGED_GROW=
echo xmem_vram_test --half-remap (D30): passed; control reproduced both missing views
rem srvfix: a raw R9G9B9E5 SRV of an R32_UINT target made before the target's first UAV shows the target (float class,
rem every decoded channel exact); control XL_RAW_TARGET_REALIZE=0 (the null R32_UINT stand-in of before) must fail.
run\xmem_vram_test.exe --raw-target >run\xmem_vram_test_raw_target.txt || (echo xmem_vram_test --raw-target FAILED: see run\xmem_vram_test_raw_target.txt & exit /b 1)
set XL_RAW_TARGET_REALIZE=0
run\xmem_vram_test.exe --raw-target >run\xmem_vram_test_raw_target_control.txt && (set XL_RAW_TARGET_REALIZE=& echo xmem_vram_test --raw-target control passed: the test proves nothing & exit /b 1)
set XL_RAW_TARGET_REALIZE=
echo xmem_vram_test --raw-target: passed; control (null stand-in) failed as it must
rem srvfix2 S2: the raw view binds the target of its own description, not the alias placed first at its address;
rem control XL_TARGET_ALIAS_MATCH=0 (the first live target there) must fail.
set XL_TARGET_ALIAS_MATCH=0
run\xmem_vram_test.exe --raw-target >run\xmem_vram_test_raw_target_alias_control.txt && (set XL_TARGET_ALIAS_MATCH=& echo xmem_vram_test --raw-target alias control passed: the alias case proves nothing & exit /b 1)
set XL_TARGET_ALIAS_MATCH=
echo xmem_vram_test --raw-target alias control (first target at the address): failed as it must
rem A release whose drain timed out (2026-12-02): the title's queue waits on a gate ~3 s while a tile-arena target, a
rem BAR pool, a pinned pool and a page home of work in it go; nothing is released before that work is done (deferred
rem to a point of every queue), no OBJECT_DELETED_WHILE_STILL_IN_USE. Control: XL_DRAIN_TIMEOUT_FREE=1 (release after
rem the timed-out drain, as before) must fail.
run\xmem_vram_test.exe --gated-release >run\xmem_vram_test_gated.txt || (echo xmem_vram_test --gated-release FAILED: see run\xmem_vram_test_gated.txt & exit /b 1)
set XL_DRAIN_TIMEOUT_FREE=1
run\xmem_vram_test.exe --gated-release >run\xmem_vram_test_gated_control.txt && (echo xmem_vram_test --gated-release control passed: the test proves nothing & exit /b 1)
set XL_DRAIN_TIMEOUT_FREE=
echo xmem_vram_test --gated-release: passed; control (release after a timed-out drain) failed as it must
rem The tile-mapping queue behind a gate (2026-12-02): its CPU wait times out (50 ms in the test), the title's next
rem submission waits for it on the GPU, an ended target over the arena stays until that queue has passed its value.
rem Control: XL_MAP_QUEUE_OLD=1 (no GPU wait, as before) must fail.
run\xmem_vram_test.exe --map-gate >run\xmem_vram_test_map_gate.txt || (echo xmem_vram_test --map-gate FAILED: see run\xmem_vram_test_map_gate.txt & exit /b 1)
set XL_MAP_QUEUE_OLD=1
run\xmem_vram_test.exe --map-gate >run\xmem_vram_test_map_gate_control.txt && (echo xmem_vram_test --map-gate control passed: the test proves nothing & exit /b 1)
set XL_MAP_QUEUE_OLD=
rem Second control (drainfix audit S1): XL_MAP_QUEUE_EVENT_WAIT=1 (the auto-reset event wait before the audit) must fail,
rem and at the second gate: its CPU wait ends at once on the first wait's late signal.
set XL_MAP_QUEUE_EVENT_WAIT=1
run\xmem_vram_test.exe --map-gate >run\xmem_vram_test_map_gate_control2.txt && (echo xmem_vram_test --map-gate event control passed: the test proves nothing & exit /b 1)
set XL_MAP_QUEUE_EVENT_WAIT=
findstr /c:"(second gate): CPU waits timed out 0," run\xmem_vram_test_map_gate_control2.txt >nul || (echo xmem_vram_test --map-gate event control failed elsewhere: see run\xmem_vram_test_map_gate_control2.txt & exit /b 1)
echo xmem_vram_test --map-gate: passed; controls (no GPU wait; the event wait) failed as they must
rem XL_TEXTURE_PROBE (development measurement, 2026-12-02): a raw view inside a target placed elsewhere is counted, a raw
rem texture the GPU overwrote without a journal entry is found by the stale probe. Control: XL_TEXTURE_PROBE=0 must fail.
run\xmem_vram_test.exe --texture-probe >run\xmem_vram_test_texture_probe.txt || (echo xmem_vram_test --texture-probe FAILED: see run\xmem_vram_test_texture_probe.txt & exit /b 1)
set XL_TEXTURE_PROBE=0
run\xmem_vram_test.exe --texture-probe >run\xmem_vram_test_texture_probe_control.txt && (echo xmem_vram_test --texture-probe control passed: the test proves nothing & exit /b 1)
set XL_TEXTURE_PROBE=
echo xmem_vram_test --texture-probe: passed; control (the switch off) failed as it must
rem Page homes (Fable audit S2, 2026-12-03): a home a title thread waits for opens before an older, larger one.
rem Control: XL_PAGED_DEMAND=0 (oldest first, as before) must fail.
run\xmem_vram_test.exe --home-priority >run\xmem_vram_test_home_priority.txt || (echo xmem_vram_test --home-priority FAILED: see run\xmem_vram_test_home_priority.txt & exit /b 1)
set XL_PAGED_DEMAND=0
run\xmem_vram_test.exe --home-priority >run\xmem_vram_test_home_priority_control.txt && (echo xmem_vram_test --home-priority control passed: the test proves nothing & exit /b 1)
set XL_PAGED_DEMAND=
echo xmem_vram_test --home-priority: passed; control (oldest first) failed as it must
rem Audit P1 / P2 (2026-12-03): a home a bind wanted opens after waited ones, before older ones (controls: oldest first,
rem wants forgotten); a wait ends when its home went and the id came back (control: any generation, times out).
run\xmem_vram_test.exe --home-want >run\xmem_vram_test_home_want.txt || (echo xmem_vram_test --home-want FAILED: see run\xmem_vram_test_home_want.txt & exit /b 1)
set XL_PAGED_DEMAND=0
run\xmem_vram_test.exe --home-want >run\xmem_vram_test_home_want_control.txt && (set XL_PAGED_DEMAND=& echo xmem_vram_test --home-want control XL_PAGED_DEMAND=0 passed: the test proves nothing & exit /b 1)
set XL_PAGED_DEMAND=
set XL_PAGED_WANT=0
run\xmem_vram_test.exe --home-want >run\xmem_vram_test_home_want_control2.txt && (set XL_PAGED_WANT=& echo xmem_vram_test --home-want control XL_PAGED_WANT=0 passed: the test proves nothing & exit /b 1)
set XL_PAGED_WANT=
findstr /l /c:"FAILED: wanted == 1 && w < a" run\xmem_vram_test_home_want_control2.txt >nul || (echo xmem_vram_test --home-want control XL_PAGED_WANT=0 failed elsewhere & exit /b 1)
echo xmem_vram_test --home-want: passed; controls (oldest first; wants forgotten) failed as they must
run\xmem_vram_test.exe --home-reuse >run\xmem_vram_test_home_reuse.txt || (echo xmem_vram_test --home-reuse FAILED: see run\xmem_vram_test_home_reuse.txt & exit /b 1)
set XL_PAGED_TEST_ANY_GENERATION=1
run\xmem_vram_test.exe --home-reuse >run\xmem_vram_test_home_reuse_control.txt && (set XL_PAGED_TEST_ANY_GENERATION=& echo xmem_vram_test --home-reuse control passed: the test proves nothing & exit /b 1)
set XL_PAGED_TEST_ANY_GENERATION=
findstr /l /c:"FAILED: went == 1 && timeouts == 0" run\xmem_vram_test_home_reuse_control.txt >nul || (echo xmem_vram_test --home-reuse control failed elsewhere & exit /b 1)
echo xmem_vram_test --home-reuse: passed; control (any generation) failed as it must
rem Root views exact or refused by name (branch rootview): a root UAV into a pool still opening waits for it and writes
rem the title's memory; root views that resolve to nothing are left out when read. Control: XL_ROOT_VIEW_ZERO=1 (the
rem zero buffer, as before) must fail; its writes are at most 1 MiB (inside the 8 MiB zero buffer).
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view.txt || (echo xmem_vram_test --root-view FAILED: see run\xmem_vram_test_root_view.txt & exit /b 1)
set XL_ROOT_VIEW_ZERO=1
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_control.txt && (set XL_ROOT_VIEW_ZERO=& echo xmem_vram_test --root-view control passed: the test proves nothing & exit /b 1)
set XL_ROOT_VIEW_ZERO=
findstr /l /c:"FAILED: refused_null == 1" run\xmem_vram_test_root_view_control.txt >nul || (echo xmem_vram_test --root-view control failed elsewhere & exit /b 1)
echo xmem_vram_test --root-view: passed; control (the zero buffer) failed as it must
rem Audit fixes (rootview): the wait's bound is the pool's (control XL_POOL_WAIT_PER_CALL=1, a bound per bind, must
rem fail (g)); placeholders follow the host's root signature (control XL_ROOT_PLACEHOLDER_BY_TITLE=1, the title's pointer,
rem must fail (h)); the opt-in XL_ROOT_VIEW_NULL_READONLY=placeholder passes with its own expectations ((c): a null UAV
rem stays left out; (i): a null SRV read runs on zeros). Audit 2: the bound is the stall's (control XL_POOL_WAIT_PER_POOL=1,
rem a bound per queued pool, must fail (g2)); XL_ROOT_VIEW_NULL_READONLY=placeholder admits null root CBVs only ((l) runs,
rem (i) left out), =placeholder_srv root SRVs too; both pass with their own expectations.
set XL_POOL_WAIT_PER_CALL=1
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_control2.txt && (set XL_POOL_WAIT_PER_CALL=& echo xmem_vram_test --root-view control XL_POOL_WAIT_PER_CALL passed: the test proves nothing & exit /b 1)
set XL_POOL_WAIT_PER_CALL=
findstr /l /c:"FAILED: late == 1" run\xmem_vram_test_root_view_control2.txt >nul || (echo xmem_vram_test --root-view control XL_POOL_WAIT_PER_CALL failed elsewhere & exit /b 1)
set XL_POOL_WAIT_PER_POOL=1
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_control4.txt && (set XL_POOL_WAIT_PER_POOL=& echo xmem_vram_test --root-view control XL_POOL_WAIT_PER_POOL passed: the test proves nothing & exit /b 1)
set XL_POOL_WAIT_PER_POOL=
findstr /l /c:"FAILED: stall_timeouts == 1 && stall_late == kPools - 1" run\xmem_vram_test_root_view_control4.txt >nul || (echo xmem_vram_test --root-view control XL_POOL_WAIT_PER_POOL failed elsewhere & exit /b 1)
set XL_ROOT_PLACEHOLDER_BY_TITLE=1
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_control3.txt && (set XL_ROOT_PLACEHOLDER_BY_TITLE=& echo xmem_vram_test --root-view control XL_ROOT_PLACEHOLDER_BY_TITLE passed: the test proves nothing & exit /b 1)
set XL_ROOT_PLACEHOLDER_BY_TITLE=
findstr /l /c:"FAILED: refused == 1 && ran == 0" run\xmem_vram_test_root_view_control3.txt >nul || (echo xmem_vram_test --root-view control XL_ROOT_PLACEHOLDER_BY_TITLE failed elsewhere & exit /b 1)
set XL_ROOT_VIEW_NULL_READONLY=placeholder
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_readonly.txt || (set XL_ROOT_VIEW_NULL_READONLY=& echo xmem_vram_test --root-view with XL_ROOT_VIEW_NULL_READONLY=placeholder FAILED: see run\xmem_vram_test_root_view_readonly.txt & exit /b 1)
set XL_ROOT_VIEW_NULL_READONLY=placeholder_srv
run\xmem_vram_test.exe --root-view >run\xmem_vram_test_root_view_readonly_srv.txt || (set XL_ROOT_VIEW_NULL_READONLY=& echo xmem_vram_test --root-view with XL_ROOT_VIEW_NULL_READONLY=placeholder_srv FAILED: see run\xmem_vram_test_root_view_readonly_srv.txt & exit /b 1)
set XL_ROOT_VIEW_NULL_READONLY=
echo xmem_vram_test --root-view: audit fixes passed; controls (a bound per bind, a bound per queued pool, placeholders by the title's pointer) failed as they must; XL_ROOT_VIEW_NULL_READONLY=placeholder and =placeholder_srv passed
rem The raw-window directory (xs_raw_window.cpp): raw title addresses through it (BAR, pinned RAM, group and chunk
rem remaps on a closed list, an alias, a hole), and (site4, 2026-12-04) directories published while lists that read
rem earlier ones are in flight on queues the test holds: no wait in ExecuteCommandLists, every list reads the directory
rem of its own submission, headers / home slots / chunk views released behind their readers, a stalled CPU wait names
rem the blocker; lists cut at a wait read one directory in all their parts. Controls: XL_RAW_TEST_EARLY=1 (a table
rem header and its directory copy reused under their readers), =2 (a home slot given another buffer under its readers),
rem =4 (a later part of a cut list takes the directory as it is then), =8 (home slots that leave between the parts of a
rem cut list are not pinned) must fail by lists that read another directory.
run\xmem_vram_test.exe --global-window build\obj\xs\global_window.cdxil >run\xmem_vram_test_global.txt || (echo xmem_vram_test --global-window FAILED: see run\xmem_vram_test_global.txt & exit /b 1)
run\xmem_vram_test.exe --global-window-flight build\obj\xs\global_window.cdxil >run\xmem_vram_test_flight.txt || (echo xmem_vram_test --global-window-flight FAILED: see run\xmem_vram_test_flight.txt & exit /b 1)
findstr /c:"lists that read another directory: 0; 0 failed checks" run\xmem_vram_test_flight.txt >nul || (echo xmem_vram_test --global-window-flight did not reach its end: see run\xmem_vram_test_flight.txt & exit /b 1)
for %%c in (1 2 4 8) do (
    set XL_RAW_TEST_EARLY=%%c
    run\xmem_vram_test.exe --global-window-flight build\obj\xs\global_window.cdxil >run\xmem_vram_test_flight_control%%c.txt && (set XL_RAW_TEST_EARLY=& echo xmem_vram_test --global-window-flight control XL_RAW_TEST_EARLY=%%c passed: the test proves nothing & exit /b 1)
    set XL_RAW_TEST_EARLY=
    findstr /c:"lists that read another directory:" run\xmem_vram_test_flight_control%%c.txt >nul || (echo xmem_vram_test --global-window-flight control XL_RAW_TEST_EARLY=%%c did not reach its end & exit /b 1)
    findstr /c:"lists that read another directory: 0;" run\xmem_vram_test_flight_control%%c.txt >nul && (echo xmem_vram_test --global-window-flight control XL_RAW_TEST_EARLY=%%c failed elsewhere & exit /b 1)
)
echo xmem_vram_test --global-window and --global-window-flight: passed; controls (a header reused, a home slot reused under their readers; a cut list's later part on another directory, its slots not pinned) failed as they must
rem Root views past their run (translator 132, src\shader\README.md "Root views past their run (132)"): a root SRV whose
rem bind resolved 32 bytes (its page's run ends) reads on through the directory: a GPU write earlier in the list, a
rem remap between two submissions of one closed list, an unmapped page (0). Control XL_ROOT_FAR=direct (the program is
rem not routed): the host view reads the next page of the home, the first wrong dword exactly at +32 (the room).
set XL_ROOT_FAR=all
run\xmem_vram_test.exe --root-far build\obj\xs\root_far.cdxil >run\xmem_vram_test_root_far.txt || (set XL_ROOT_FAR=& echo xmem_vram_test --root-far FAILED: see run\xmem_vram_test_root_far.txt & exit /b 1)
set XL_ROOT_FAR=direct
run\xmem_vram_test.exe --root-far build\obj\xs\root_far.cdxil >run\xmem_vram_test_root_far_control.txt && (set XL_ROOT_FAR=& echo xmem_vram_test --root-far control XL_ROOT_FAR=direct passed: the test proves nothing & exit /b 1)
set XL_ROOT_FAR=
findstr /c:"root far (a) P2 written by the GPU earlier in the list: first wrong dword at +32 " run\xmem_vram_test_root_far_control.txt >nul || (echo xmem_vram_test --root-far control failed elsewhere than at +32: see run\xmem_vram_test_root_far_control.txt & exit /b 1)
echo xmem_vram_test --root-far: passed; control (XL_ROOT_FAR=direct) failed at +32 (the room) as it must
rem site4 fix (audit S1-S6): the directory's remaining waits hold none of its locks: a replay waits while another queue's
rem raw submission goes through (the deadlock shape); a replay wait that never ends ends the process by name at
rem XL_RAW_WAIT_LIMIT_S; headers exhausted behind a held queue are refused by name without a wait; more than 64 parts in
rem one host chunk; teardown after idle presents and reactivation; the watch reports a submission stuck inside the
rem directory. Control: XL_RAW_TEST_EARLY=16 (the wait holds the lock, as before) must end by the named failure.
run\xmem_vram_test.exe --global-window-waits build\obj\xs\global_window.cdxil >run\xmem_vram_test_waits.txt || (echo xmem_vram_test --global-window-waits FAILED: see run\xmem_vram_test_waits.txt & exit /b 1)
findstr /c:"global window waits: 0 failed checks" run\xmem_vram_test_waits.txt >nul || (echo xmem_vram_test --global-window-waits did not reach its end: see run\xmem_vram_test_waits.txt & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_waits_limit.log
type nul >"%GULFSTREAM_LOG%"
run\xmem_vram_test.exe --global-window-waits-limit build\obj\xs\global_window.cdxil >run\xmem_vram_test_waits_limit.txt || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-limit FAILED: see run\xmem_vram_test_waits_limit.txt & exit /b 1)
findstr /c:"raw directory: cannot submit safely: a closed recording is executed again" "%GULFSTREAM_LOG%" >nul || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-limit: no named failure in run\xmem_vram_test_waits_limit.log & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_waits_control16.log
type nul >"%GULFSTREAM_LOG%"
set XL_RAW_TEST_EARLY=16
set XL_RAW_WAIT_LIMIT_S=3
run\xmem_vram_test.exe --global-window-waits build\obj\xs\global_window.cdxil >run\xmem_vram_test_waits_control16.txt && (set XL_RAW_TEST_EARLY=& set XL_RAW_WAIT_LIMIT_S=& set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits control XL_RAW_TEST_EARLY=16 passed: the test proves nothing & exit /b 1)
set XL_RAW_TEST_EARLY=
set XL_RAW_WAIT_LIMIT_S=
findstr /c:"raw directory: cannot submit safely: a closed recording is executed again" "%GULFSTREAM_LOG%" >nul || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits control XL_RAW_TEST_EARLY=16 failed, but not by the wait under the lock & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\module_tests.log
echo xmem_vram_test --global-window-waits: passed (replay wait without the lock, header exhaustion, more than 64 parts, teardown, watch); --global-window-waits-limit ended by name; control (the wait under the lock) failed as it must
rem site4 re-audit (2026-12-05): S3 the watch arms its exit before its diagnostics (they hang in the test: only the armed
rem exit ends the child; control XL_RAW_TEST_EARLY=32 without it must not end by name); S2 a directory change after
rem prepare makes the submit path wait without its submit lock (a frame point meanwhile returns at once; control
rem XL_RAW_TEST_EARLY=64 waits under the submit lock and must end by the named failure at XL_RAW_WAIT_LIMIT_S=3).
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_watch_limit.log
type nul >"%GULFSTREAM_LOG%"
run\xmem_vram_test.exe --global-window-watch-limit build\obj\xs\global_window.cdxil >run\xmem_vram_test_watch_limit.txt || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-watch-limit FAILED: see run\xmem_vram_test_watch_limit.txt & exit /b 1)
findstr /c:"the watch's armed exit" "%GULFSTREAM_LOG%" >nul || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-watch-limit: no named armed exit in run\xmem_vram_test_watch_limit.log & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_watch_control32.log
type nul >"%GULFSTREAM_LOG%"
set XL_RAW_TEST_EARLY=32
run\xmem_vram_test.exe --global-window-watch-limit build\obj\xs\global_window.cdxil >run\xmem_vram_test_watch_control32.txt && (set XL_RAW_TEST_EARLY=& set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-watch-limit control XL_RAW_TEST_EARLY=32 passed: the test proves nothing & exit /b 1)
set XL_RAW_TEST_EARLY=
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_waits_locked.log
type nul >"%GULFSTREAM_LOG%"
run\xmem_vram_test.exe --global-window-waits-locked build\obj\xs\global_window.cdxil >run\xmem_vram_test_waits_locked.txt || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-locked FAILED: see run\xmem_vram_test_waits_locked.txt & exit /b 1)
findstr /c:"global window waits (locked): 0 failed checks" run\xmem_vram_test_waits_locked.txt >nul || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-locked did not reach its end: see run\xmem_vram_test_waits_locked.txt & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\xmem_vram_test_waits_locked_control64.log
type nul >"%GULFSTREAM_LOG%"
set XL_RAW_TEST_EARLY=64
set XL_RAW_WAIT_LIMIT_S=3
run\xmem_vram_test.exe --global-window-waits-locked build\obj\xs\global_window.cdxil >run\xmem_vram_test_waits_locked_control64.txt && (set XL_RAW_TEST_EARLY=& set XL_RAW_WAIT_LIMIT_S=& set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-locked control XL_RAW_TEST_EARLY=64 passed: the test proves nothing & exit /b 1)
set XL_RAW_TEST_EARLY=
set XL_RAW_WAIT_LIMIT_S=
findstr /c:"raw directory: cannot submit safely: a closed recording is executed again" "%GULFSTREAM_LOG%" >nul || (set GULFSTREAM_LOG=%~dp0run\module_tests.log& echo xmem_vram_test --global-window-waits-locked control XL_RAW_TEST_EARLY=64 failed, but not by the wait under the submit lock & exit /b 1)
set GULFSTREAM_LOG=%~dp0run\module_tests.log
echo xmem_vram_test --global-window-watch-limit: ended by the armed exit, control (no armed exit) did not; --global-window-waits-locked: passed, control (wait under the submit lock) failed as it must
:t_vram_end
if "%XL_T_XMEM%"=="0" goto :t_xmem_end
rem The title's VirtualProtect reaches the host without PAGE_NOCACHE / PAGE_WRITECOMBINE (2026-12-02; CPU only, < 1 s).
rem Control: XL_MEM_PROTECT_RAW=1 (the raw value, as before: a title view refuses it) must fail.
run\xmem_test.exe test protect_uncached >run\xmem_test_protect.txt || (echo xmem_test protect_uncached FAILED: see run\xmem_test_protect.txt & exit /b 1)
set XL_MEM_PROTECT_RAW=1
run\xmem_test.exe test protect_uncached >run\xmem_test_protect_control.txt && (echo xmem_test protect_uncached control passed: the test proves nothing & exit /b 1)
set XL_MEM_PROTECT_RAW=
echo xmem_test protect_uncached: passed; control (the raw protection) failed as it must
:t_xmem_end
if "%XL_T_LAUNCH%"=="0" goto :t_launch_end
run\xlaunch_test.exe || (echo xlaunch_test FAILED & exit /b 1)
rem gpurun: a nested job does not wait for the lock its parent holds; the exit code passes through.
run\gpurun.exe --cooldown 0 run\gpurun.exe cmd /c exit 7 >nul
if not errorlevel 7 (echo gpurun test FAILED & exit /b 1)
if errorlevel 8 (echo gpurun test FAILED & exit /b 1)
:t_launch_end
set GULFSTREAM_LOG=
rem Ray tracing bench: node test (C++ mirror + HLSL), SDK-built structures, traversal proofs (src\rt\README.md).
if not "%XL_T_RT%"=="0" call src\rt\build_rt.cmd || exit /b 1
rem The quick tier tested only the groups in XL_TIER_TESTS: its last line must not read like a merge build's.
if not "%XL_TIER%"=="quick" goto :tier_full_end
echo quick tier: NOT a merge build; tested %XL_TIER_TESTS% only; built into %~dp0run
exit /b 0
:tier_full_end
echo built into %~dp0run
exit /b 0

rem :desc_control CASE RULES CHECK: xstest --desc CASE with RULES off must fail, by CHECK.
:desc_control
rem xstest --desc %1 with the rule(s) %2 off must fail, by the check %3 (the environment's stalls stay as they are)
set XL_DESCRIPTOR_RULE_OFF=%~2
set "DESC_OUT=%~2"
set "DESC_OUT=run\xstest_desc_%1_off_%DESC_OUT:,=+%.txt"
run\xstest.exe --desc %1 >"%DESC_OUT%"
set rc=%errorlevel%
set XL_DESCRIPTOR_RULE_OFF=
if not "%rc%"=="3" (echo xstest --desc %1 control, rule %~2 off, did not fail & exit /b 1)
findstr /l /c:%3 "%DESC_OUT%" >nul || (echo xstest --desc %1 control, rule %~2 off, failed, but not by %3 & exit /b 1)
echo xstest --desc %1 control (rule %~2 off): failed as it must
exit /b 0

rem :place NAME : run\NAME = build\obj\NAME; a run\NAME in use is renamed to run\NAME.<random>.old first.
:place
copy /y build\obj\%1 run\%1 >nul 2>nul && exit /b 0
set PLACE_OLD=%1.%RANDOM%%RANDOM%.old
move /y run\%1 run\%PLACE_OLD% >nul || (echo cannot place run\%1 & exit /b 1)
copy /y build\obj\%1 run\%1 >nul || (echo cannot place run\%1 & exit /b 1)
exit /b 0
