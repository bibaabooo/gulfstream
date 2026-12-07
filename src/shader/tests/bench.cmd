@echo off
rem Own-HLSL test bench of the shader translator. For every tests\*.hlsl:
rem   console compiler (SDK, on this PC) -> console container -> xshader translate (in-process DXC) -> DXIL,
rem   the same HLSL -> host DXC -> DXIL (with -DXL_HOST: a test may give the host a wave-size-independent
rem   wording of what the console code computes with its 64-lane waves),
rem   then both run on the host GPU with the same inputs and the title's root arguments (xshader_gputest).
rem Each compute test runs in the model the translator picks and again forced into the wave model, the paired form and
rem the hybrid form (README.md 11.11).
rem Usage: bench.cmd <work folder outside the tree>      (containers and listings are SDK output: never commit)
rem   GDKX_DXC  the console SDK's compiler on PC (xdxc.exe or the Scarlett dxc.exe), default below
rem   HOST_DXC  the PC dxc.exe (the public release in sdk\dxc)
rem A test's first lines may say:  // dispatch X Y Z     and     // ulps N   (float outputs, u1)   // gpu <gputest options>
rem                                    // console <options for the console compiler only>
setlocal enabledelayedexpansion
if "%~1"=="" (echo usage: bench.cmd ^<work folder^> & exit /b 64)
if "%GDKX_DXC%"=="" set GDKX_DXC=C:\gulfstream-work\gdkx-ref\sdk\devpctools\xdxc.exe
if "%HOST_DXC%"=="" set HOST_DXC=C:\gulfstream-work\sdk\dxc\bin\x64\dxc.exe
set RUN=%~dp0..\..\..\run
set W=%~1
if not exist "%W%" mkdir "%W%"
rem the cook runs against the SDK's PC driver: devpctools first on PATH, the cook alone in a folder of its own
if "%GDKX_DEVPC%"=="" set GDKX_DEVPC=C:\gulfstream-work\gdkx-ref\sdk\devpctools
set PATH=%GDKX_DEVPC%;%PATH%
if not exist "%W%\cookrun" mkdir "%W%\cookrun"
copy /y "%RUN%\xshader_cook.exe" "%W%\cookrun\" >nul
rem translator 54 forms (cube sampling, v_cube*, gather offsets, d16 3D / array) also in the forced wave-model runs
rem (the title gets them in the wave model only with this switch: GPU time per dispatch not measured yet)
set XS_IMAGES_WAVE=1
set FAIL=0
set COUNT=0
for %%f in ("%~dp0*.hlsl") do (
    set N=%%~nf
    set D=64 1 1
    set U=0
    for /f "tokens=1,2,3,4,5" %%a in ('findstr /b /c:"// dispatch" "%%f"') do set D=%%c %%d %%e
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// ulps" "%%f"') do set U=%%c
    rem "// gpu <options>": options of xshader_gputest for the views (e.g. --raw t0,u0)
    rem "// offline refused <why>": the ACO cook of this test is refused by name (the bench fails if it translates)
    set OREF=0
    findstr /b /c:"// offline refused" "%%f" >nul && set OREF=1
    rem "// wave refused <why>": the run forced into the wave model must be refused with that reason (a performance gate)
    set WREF=
    for /f "tokens=1,2,3,*" %%a in ('findstr /b /c:"// wave refused" "%%f"') do set WREF=%%d
    set GPUOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// gpu" "%%f"') do set GPUOPT=%%c
    set XOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// console" "%%f"') do set XOPT=%%c
    set LOOKUP=
    if not "!GPUOPT:--runtime-samplers=!"=="!GPUOPT!" set LOOKUP=--runtime-samplers
    rem (translator 132) a root-far test: its compute program routed as a graphics stage is (option 2)
    if not "!GPUOPT:--root-far=!"=="!GPUOPT!" set LOOKUP=--root-far-option 2
    rem (the native compile of a root-far test keeps the direct path by name: its form is not run, xshader_gputest refuses it)
    set FARNATIVE=0
    if not "!GPUOPT:--root-far=!"=="!GPUOPT!" set FARNATIVE=1
    rem "// target cs_6_2": the profile for both compilers (16-bit types need 6.2); their options then go to both
    set TP=cs_6_0
    set HOPT=
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// target" "%%f"') do set TP=%%c
    if not "!TP!"=="cs_6_0" set HOPT=!XOPT!
    "%GDKX_DXC%" -T !TP! -E main !XOPT! "%%f" -Fo "%W%\!N!.cdxil" >nul || (echo !N!: console compiler failed & set FAIL=1)
    rem Checked instruction patches for forms the console compiler does not choose in small shaders.
    set NPATCH=-
    set APATCH=-
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// patch-native" "%%f"') do set NPATCH=%%c
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// patch-offline" "%%f"') do set APATCH=%%c
    if not "!NPATCH!!APATCH!"=="--" (
        python "%~dp0patch_compute.py" "%W%\!N!.cdxil" "!NPATCH!" "!APATCH!" || (echo !N!: instruction patch failed & set FAIL=1)
    )
    "%HOST_DXC%" -nologo -T !TP! -E main -DXL_HOST=1 !HOPT! "%%f" -Fo "%W%\!N!.host.dxil" >nul || (echo !N!: host compiler failed on the original & set FAIL=1)
    rem every compute test also in the per-lane forms of the wave model (src\shader\README.md 11.11-11.13)
    for %%m in (auto wave paired hybrid) do (
        set /a COUNT+=1
        set MODEL=
        if not %%m==auto set MODEL=--model %%m
        set SAMPLE=
        set ASAMPLE=
        set SAMPOPT=!GPUOPT:--cube-t1=--sample-t1!
        if not "!SAMPOPT:--sample-t1=!"=="!SAMPOPT!" (
            set SAMPLE=--sampler-source "%W%\!N!.%%m.hlsl"
            set ASAMPLE=--sampler-source "%W%\!N!.aco.%%m.hlsl"
        )
        "%RUN%\xshader.exe" translate "%W%\!N!.cdxil" -o "%W%\!N!.%%m.hlsl" --dxil "%W%\!N!.%%m.dxil" !MODEL! !LOOKUP! 2>"%W%\!N!.%%m.log"
        set RC=!errorlevel!
        set WSKIP=0
        rem "// wave refused": the wave model's refusal, which its per-lane forms (emissions of its IR) share
        if defined WREF if not "%%m"=="auto" set WSKIP=1
        if !WSKIP!==1 (
            set WOK=0
            if not !RC!==0 findstr /l /c:"!WREF!" "%W%\!N!.%%m.log" >nul && set WOK=1
            if !WOK!==1 (
                echo --- !N! [%%m]: refused, as the test says & set /a COUNT-=1
            ) else (
                echo --- !N! [%%m]: not refused as the test says & type "%W%\!N!.%%m.log" & set FAIL=1
            )
        ) else if not !RC!==0 (
            echo --- !N! [%%m]: NOT TRANSLATED & type "%W%\!N!.%%m.log" & set FAIL=1
        ) else if !FARNATIVE!==1 (
            findstr /c:"root far (132): address words edited" "%W%\!N!.%%m.log" >nul && (echo --- !N! [%%m]: native form on the direct path by name, not run & set /a COUNT-=1) || (echo --- !N! [%%m]: native form without its direct-path reason & type "%W%\!N!.%%m.log" & set FAIL=1)
        ) else (
            rem a per-lane form runs only when its skeleton passes the static check (README.md 11.14: no group waits)
            python -I "%~dp0hybridcheck.py" "%W%\!N!.%%m.hlsl" >"%W%\!N!.%%m.check.log" 2>&1
            rem ... and when its DXIL has no dx.break exit inside a loop that holds a group barrier (README.md 11.16)
            if not errorlevel 1 python -I "%~dp0dxbreakcheck.py" --dxc "%HOST_DXC%" "%W%\!N!.%%m.dxil" >>"%W%\!N!.%%m.check.log" 2>&1
            if errorlevel 1 (
                echo --- !N! [%%m]: SKELETON CHECK FAILED, not run & type "%W%\!N!.%%m.check.log" & set FAIL=1
            ) else (
                for /f "tokens=1,2 delims=," %%p in ('findstr /c:"  model " "%W%\!N!.%%m.log"') do echo --- !N! [%%m]:%%p, dispatch !D!
                "%RUN%\xshader_gputest.exe" "%W%\!N!.%%m.dxil" "%W%\!N!.host.dxil" --dispatch !D! --ulps !U! !GPUOPT! !SAMPLE! >"%W%\!N!.%%m.gputest.log" 2>&1 || set FAIL=1
                findstr /v /c:"adapter" "%W%\!N!.%%m.gputest.log"
            )
        )
        rem the same program as an offline pipeline: the ACO cook xdxc appends (packet, code, stage metadata, the
        rem blobs of DeserializeComputePipelineStateX), translated by xs::translate_offline
        set /a COUNT+=1
        "%RUN%\xshader.exe" offline --accc "%W%\!N!.cdxil" -o "%W%\!N!.aco.%%m.hlsl" --dxil "%W%\!N!.aco.%%m.dxil" !MODEL! !LOOKUP! 2>"%W%\!N!.aco.%%m.log"
        if errorlevel 1 (
            if !OREF!==1 (
                echo --- !N! [offline %%m]: refused, as the test says & type "%W%\!N!.aco.%%m.log" & set /a COUNT-=1
            ) else (
                echo --- !N! [offline %%m]: NOT TRANSLATED & type "%W%\!N!.aco.%%m.log" & set FAIL=1
            )
        ) else if !OREF!==1 (
            echo --- !N! [offline %%m]: translated although the test says it is refused: prove it, then drop the line & set FAIL=1
        ) else (
            python -I "%~dp0hybridcheck.py" "%W%\!N!.aco.%%m.hlsl" >"%W%\!N!.aco.%%m.check.log" 2>&1
            if not errorlevel 1 python -I "%~dp0dxbreakcheck.py" --dxc "%HOST_DXC%" "%W%\!N!.aco.%%m.dxil" >>"%W%\!N!.aco.%%m.check.log" 2>&1
            if errorlevel 1 (
                echo --- !N! [offline %%m]: SKELETON CHECK FAILED, not run & type "%W%\!N!.aco.%%m.check.log" & set FAIL=1
            ) else (
                for /f "tokens=1,2 delims=," %%p in ('findstr /c:"  model " "%W%\!N!.aco.%%m.log"') do echo --- !N! [offline %%m]:%%p, dispatch !D!
                "%RUN%\xshader_gputest.exe" "%W%\!N!.aco.%%m.dxil" "%W%\!N!.host.dxil" --dispatch !D! --ulps !U! !GPUOPT! !ASAMPLE! >"%W%\!N!.aco.%%m.gputest.log" 2>&1 || set FAIL=1
                findstr /v /c:"adapter" "%W%\!N!.aco.%%m.gputest.log"
            )
        )
    )
)
rem GroupIndex with a Z dimension and with a partially occupied final wave.
for %%g in (z partial) do (
    set SHAPE=-DGX=8 -DGY=4 -DGZ=3
    if %%g==partial set SHAPE=-DGX=10 -DGY=10 -DGZ=1
    "%GDKX_DXC%" -T cs_6_0 -E main !SHAPE! "%~dp0group_index.hlsl" -Fo "%W%\group_%%g.cdxil" || exit /b 1
    "%HOST_DXC%" -T cs_6_0 -E main !SHAPE! "%~dp0group_index.hlsl" -Fo "%W%\group_%%g.host.dxil" || exit /b 1
    "%RUN%\xshader.exe" offline --accc "%W%\group_%%g.cdxil" -o "%W%\group_%%g.hlsl" --dxil "%W%\group_%%g.dxil" || exit /b 1
    findstr /l /c:"0xfc0u" "%W%\group_%%g.hlsl" >nul || (echo group_%%g lacks the wave64 group-base mask & exit /b 1)
    "%RUN%\xshader_gputest.exe" "%W%\group_%%g.dxil" "%W%\group_%%g.host.dxil" --dispatch 16 1 1 || exit /b 1
    set /a COUNT+=1
)
python -I "%~dp0single_wave.py" positive "%W%" || exit /b 1
set /a COUNT+=7
rem A divergent neighbour lookup requires paired lanes. Exercise the default cube gate.
set XS_IMAGES_WAVE=
"%GDKX_DXC%" -T cs_6_0 -E main -D__XBOX_ENABLE_WAVE32=1 "%~dp0paired_cube.hlsli" -Fo "%W%\paired_cube.cdxil" || exit /b 1
"%HOST_DXC%" -T cs_6_0 -E main -DXL_HOST=1 "%~dp0paired_cube.hlsli" -Fo "%W%\paired_cube.host.dxil" || exit /b 1
"%RUN%\xshader.exe" offline --accc "%W%\paired_cube.cdxil" --target-rtx5080-62114 -o "%W%\paired_cube.auto.hlsl" --dxil "%W%\paired_cube.dxil" 2>"%W%\paired_cube.log" || exit /b 1
findstr /l /c:"model paired, native wave32" "%W%\paired_cube.log" >nul || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\paired_cube.dxil" "%W%\paired_cube.host.dxil" --dispatch 64 1 1 --cube-t1 --raw u0 --sampler-source "%W%\paired_cube.auto.hlsl" || set FAIL=1
set XS_IMAGES_WAVE=1
set /a COUNT+=1
rem Graphics: tests\gfx\*.hlsl hold a vertex shader vs_main and a pixel shader ps_main. Both are compiled by the
rem console compiler and translated; the pair is drawn next to the host-compiled pair (xshader_gfxtest).
for %%f in ("%~dp0gfx\*.hlsl") do (
    set N=%%~nf
    set /a COUNT+=1
    set BAD=0
    rem a test's line "// gfx <options>" names the bench's resources (see xshader_gfxtest's usage)
    set GOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// gfx" "%%f"') do set GOPT=%%c
    set COOKOPT=
    if defined GOPT set "COOKOPT=!GOPT:--imm-window=!"
    rem "// console <options>": compiler options for both compilers (e.g. -enable-16bit-types)
    set XOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// console" "%%f"') do set XOPT=%%c
    rem "// cook <key=value ...>": pipeline state for the offline run beyond the bench's (xshader_cook's keys)
    set COOK=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// cook" "%%f"') do set COOK=%%c
    rem "// offline only": the pixel container is not translated (a feature only the offline pipelines have); no pair run
    set OFL=0
    findstr /b /c:"// offline only" "%%f" >nul && set OFL=1
    set RFps=
    set RFvs=
    for %%s in (vs ps) do for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// refuse-%%s " "%%f"') do set RF%%s=%%c
    for %%s in (vs ps) do (
        "%GDKX_DXC%" -T %%s_6_6 -E %%s_main !XOPT! "%%f" -Fo "%W%\!N!.%%s.cdxil" >nul || (echo !N!: console compiler failed on %%s_main & set BAD=1)
        "%HOST_DXC%" -nologo -T %%s_6_6 -E %%s_main -DXL_HOST=1 !XOPT! "%%f" -Fo "%W%\!N!.%%s.host.dxil" >nul || (echo !N!: host compiler failed on %%s_main & set BAD=1)
        if not "!OFL!%%s"=="1ps" (
            "%RUN%\xshader.exe" translate "%W%\!N!.%%s.cdxil" -o "%W%\!N!.%%s.hlsl" --dxil "%W%\!N!.%%s.dxil" 2>"%W%\!N!.%%s.log"
            set RC=!errorlevel!
            if defined RF%%s (
                if not !RC!==3 set BAD=1
                findstr /l /c:"!RF%%s!" "%W%\!N!.%%s.log" >nul || set BAD=1
            ) else if not !RC!==0 (type "%W%\!N!.%%s.log" & set BAD=1)
        )
    )
    if !BAD!==1 set FAIL=1
    if defined RFps (
        echo --- !N! [container refusal]
        set /a COUNT-=1
    ) else if !OFL!==1 (
        echo --- !N! [vertex + pixel pair]: skipped, offline only
        set /a COUNT-=1
    ) else if !BAD!==0 (
        echo --- !N! [vertex + pixel pair]
        "%RUN%\xshader_gfxtest.exe" "%W%\!N!.vs.dxil" "%W%\!N!.ps.dxil" "%W%\!N!.vs.host.dxil" "%W%\!N!.ps.host.dxil" !GOPT! --imm "%W%\!N!.vs.hlsl,%W%\!N!.ps.hlsl" || set FAIL=1
    ) else (
        echo --- !N! [vertex + pixel pair]
        set FAIL=1
    )
    rem The same pair as an OFFLINE pipeline (README.md, 2b): the SDK's PC driver builds it with the bench's state and
    rem serialises it (xshader_cook, run from a folder without our d3d12_xs.dll), xs::translate_offline_graphics
    rem translates it, and it is drawn against the same host-compiled pair.
    if !BAD!==0 (
        set /a COUNT+=1
        echo --- !N! [offline pipeline]
        pushd "%W%\cookrun"
        "%W%\cookrun\xshader_cook.exe" "%W%\!N!.ofl" --vs "%W%\!N!.vs.cdxil" --ps "%W%\!N!.ps.cdxil" !COOKOPT! !COOK! >"%W%\!N!.cook.log" 2>&1 || (echo !N!: cook failed & type "%W%\!N!.cook.log" & set FAIL=1)
        popd
        if defined RFps (
            "%RUN%\xshader.exe" offline-gfx "%W%\!N!.ofl" -o "%W%\!N!.ofl" >"%W%\!N!.ofl.log" 2>&1
            if not !errorlevel!==3 set FAIL=1
            for %%s in (vs ps) do if defined RF%%s (
                findstr /r /c:"xshader: %%s: .*!RF%%s!" "%W%\!N!.ofl.log" >nul || set FAIL=1
            )
            set /a COUNT-=1
        ) else (
            "%RUN%\xshader.exe" offline-gfx "%W%\!N!.ofl" -o "%W%\!N!.ofl" >"%W%\!N!.ofl.log" 2>&1 || (echo !N! offline: NOT TRANSLATED & type "%W%\!N!.ofl.log" & set FAIL=1)
            set L=
            if exist "%W%\!N!.ofl.layout" set /p L=<"%W%\!N!.ofl.layout"
            if defined L (
                "%RUN%\xshader_gfxtest.exe" "%W%\!N!.ofl.vs.dxil" "%W%\!N!.ofl.ps.dxil" "%W%\!N!.vs.host.dxil" "%W%\!N!.ps.host.dxil" !GOPT! --layout0 "!L!" --imm "%W%\!N!.ofl.vs.hlsl,%W%\!N!.ofl.ps.hlsl" || set FAIL=1
            ) else (
                "%RUN%\xshader_gfxtest.exe" "%W%\!N!.ofl.vs.dxil" "%W%\!N!.ofl.ps.dxil" "%W%\!N!.vs.host.dxil" "%W%\!N!.ps.host.dxil" !GOPT! --imm "%W%\!N!.ofl.vs.hlsl,%W%\!N!.ofl.ps.hlsl" || set FAIL=1
            )
        )
    )
)
rem A GPU may produce the same picture with an unrestricted depth export. Check the actual DXIL output as well.
for %%s in (ps ofl.ps) do for %%d in (less greater) do (
    set REG=oDepthLE
    if "%%d"=="greater" set REG=oDepthGE
    "%HOST_DXC%" -dumpbin "%W%\depth_%%d.%%s.dxil" >"%W%\depth_%%d.%%s.signature" || set FAIL=1
    findstr /r /c:" !REG! " "%W%\depth_%%d.%%s.signature" >nul || (echo depth_%%d.%%s: missing !REG! output & set FAIL=1)
)
for %%d in (ge le) do (
    python -I "%~dp0pixel_depth.py" check "%W%\depth_promise_%%d.ofl.packet" 2061 || set FAIL=1
    for %%s in (ps.host ofl.ps) do (
        "%HOST_DXC%" -dumpbin "%W%\depth_promise_%%d.%%s.dxil" >"%W%\depth_promise_%%d.%%s.signature" || set FAIL=1
        findstr /r /c:" oDepthLE " "%W%\depth_promise_%%d.%%s.signature" >nul || set FAIL=1
    )
)
rem Mesh pipelines: tests\mesh\*.hlsl hold a mesh shader ms_main and a pixel shader ps_main ("// mesh N": DispatchMesh(N,
rem 1, 1)). The console runs a mesh shader as its geometry stage; only the offline form exists (README.md, 2b): cooked
rem by the SDK's PC driver, translated to a host mesh shader, drawn against the host-compiled pair.
for %%f in ("%~dp0mesh\*.hlsl") do (
    set N=%%~nf
    set /a COUNT+=1
    set BAD=0
    set G=1
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// mesh" "%%f"') do set G=%%c
    set GOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// gfx" "%%f"') do set GOPT=%%c
    rem "// target 6_6": the shader model of both stages (default 6_5; heaps need 6_6)
    set SM=6_5
    for /f "tokens=1,2,3" %%a in ('findstr /b /c:"// target" "%%f"') do set SM=%%c
    set COOK=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// cook" "%%f"') do set COOK=%%c
    "%GDKX_DXC%" -T ms_!SM! -E ms_main "%%f" -Fo "%W%\mesh_!N!.ms.cdxil" >nul || (echo mesh !N!: console compiler failed & set BAD=1)
    "%GDKX_DXC%" -T ps_!SM! -E ps_main "%%f" -Fo "%W%\mesh_!N!.ps.cdxil" >nul || (echo mesh !N!: console compiler failed & set BAD=1)
    "%HOST_DXC%" -nologo -T ms_!SM! -E ms_main -DXL_HOST=1 "%%f" -Fo "%W%\mesh_!N!.ms.host.dxil" >nul || (echo mesh !N!: host compiler failed & set BAD=1)
    "%HOST_DXC%" -nologo -T ps_!SM! -E ps_main -DXL_HOST=1 "%%f" -Fo "%W%\mesh_!N!.ps.host.dxil" >nul || (echo mesh !N!: host compiler failed & set BAD=1)
    echo --- mesh !N! [offline mesh pipeline, !G! groups]
    if !BAD!==0 (
        pushd "%W%\cookrun"
        "%W%\cookrun\xshader_cook.exe" "%W%\mesh_!N!.ofl" --ms "%W%\mesh_!N!.ms.cdxil" --ps "%W%\mesh_!N!.ps.cdxil" !GOPT! !COOK! >"%W%\mesh_!N!.cook.log" 2>&1 || (echo mesh !N!: cook failed & type "%W%\mesh_!N!.cook.log" & set FAIL=1)
        popd
        "%RUN%\xshader.exe" offline-gfx "%W%\mesh_!N!.ofl" -o "%W%\mesh_!N!.ofl" >"%W%\mesh_!N!.ofl.log" 2>&1 || (echo mesh !N!: NOT TRANSLATED & type "%W%\mesh_!N!.ofl.log" & set FAIL=1)
        "%RUN%\xshader_gfxtest.exe" "%W%\mesh_!N!.ofl.vs.dxil" "%W%\mesh_!N!.ofl.ps.dxil" "%W%\mesh_!N!.ms.host.dxil" "%W%\mesh_!N!.ps.host.dxil" !GOPT! --mesh !G! || set FAIL=1
    ) else (
        set FAIL=1
    )
)
rem Fixed native encodings exercise the exact register overlaps and opaque SCC operands.
"%RUN%\xshader_test.exe" "%W%" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E tg_size "%~dp0gpu_proofs.hlsli" -Fo "%W%\tg_size.host.dxil" || exit /b 1
for %%n in (tg_size_lane tg_size_wave) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%n.auto.hlsl" -Fo "%W%\%%n.dxil" || exit /b 1
    echo --- %%n [fixed native code]: dispatch 2 1 1
    "%RUN%\xshader_gputest.exe" "%W%\%%n.dxil" "%W%\tg_size.host.dxil" --dispatch 2 1 1 || set FAIL=1
    set /a COUNT+=1
)
for %%n in (scc cmp) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%n_proof "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%n_proof.host.dxil" || exit /b 1
)
for %%n in (scc_proof_lane scc_proof_wave cmp_proof_wave) do (
    set D=2 1 1
    set REF=scc_proof
    if %%n==cmp_proof_wave set D=1 1 1
    if %%n==cmp_proof_wave set REF=cmp_proof
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%n.auto.hlsl" -Fo "%W%\%%n.dxil" || exit /b 1
    echo --- %%n [fixed native code]: dispatch !D!
    "%RUN%\xshader_gputest.exe" "%W%\%%n.dxil" "%W%\!REF!.host.dxil" --dispatch !D! || set FAIL=1
    set /a COUNT+=1
)
rem The cross-lane classes (DPP16 with fi / bound_ctrl / row and bank masks, DPP8, permlane16/x16 with each OP_SEL,
rem readfirstlane with a partial and an empty EXEC, readlane, writelane, masks as numbers, mbcnt, saveexec) as fixed
rem native code in the wave model and in the paired and hybrid forms (README.md 11.14), wave64 and wave32.
python -I "%~dp0hybridcheck.py" "%W%" || (echo bench: a per-lane translation fails the skeleton check & exit /b 1)
for %%w in (64 32) do (
    for %%p in (dpp_proof dpp8_proof dpp_half_proof lane_proof) do (
        "%HOST_DXC%" -nologo -T cs_6_0 -E %%p -D XLP_W=%%wu "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p%%w.host.dxil" || exit /b 1
        for %%m in (wave paired hybrid) do (
            set TP=cs_6_0
            if %%m==paired set TP=cs_6_6
            "%HOST_DXC%" -nologo -T !TP! -E main -Gis -HV 2021 "%W%\%%p%%w_%%m.auto.hlsl" -Fo "%W%\%%p%%w_%%m.dxil" || exit /b 1
            echo --- %%p%%w [%%m, fixed native code]: dispatch 1 1 1
            "%RUN%\xshader_gputest.exe" "%W%\%%p%%w_%%m.dxil" "%W%\%%p%%w.host.dxil" --dispatch 1 1 1 || set FAIL=1
            set /a COUNT+=1
        )
    )
)
rem Constant lane masks in the lane model (README.md 5.1b, translator 161): lane 0's value through v_readfirstlane.
"%HOST_DXC%" -nologo -T cs_6_0 -E lane0_proof "%~dp0gpu_proofs.hlsli" -Fo "%W%\lane0_proof.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\lane0_proof64_lane.auto.hlsl" -Fo "%W%\lane0_proof64_lane.dxil" || exit /b 1
echo --- lane0_proof64 [lane, fixed native code]: dispatch 1 1 1
"%RUN%\xshader_gputest.exe" "%W%\lane0_proof64_lane.dxil" "%W%\lane0_proof.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E lds_sub_proof "%~dp0gpu_proofs.hlsli" -Fo "%W%\lds_sub_proof.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\lds_sub_proof.auto.hlsl" -Fo "%W%\lds_sub_proof.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\lds_sub_proof.dxil" "%W%\lds_sub_proof.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
rem Four R32_FLOAT depths staged through LDS into eight slices of an R16_UNORM volume.
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\lds_volume.auto.hlsl" -Fo "%W%\lds_volume.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" --volume-proof "%W%\lds_volume.dxil" || set FAIL=1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\volume_class.auto.hlsl" -Fo "%W%\volume_class.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" --volume-classes "%W%\volume_class.dxil" || set FAIL=1
set /a COUNT+=1
set /a COUNT+=1
rem Check the actual boundaries of the PC Radeon reference and v92's emitted quantizer.
"%HOST_DXC%" -T cs_6_0 -E main -Gis "%~dp0volume_thresholds.hlsli" -Fo "%W%\volume_thresholds.native.dxil" || exit /b 1
"%HOST_DXC%" -T cs_6_0 -E main -Gis -DTEST_PACKING=1 -I "%W%" "%~dp0volume_thresholds.hlsli" -Fo "%W%\volume_thresholds.packed.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" --volume-thresholds "%W%\volume_thresholds.native.dxil" radeon || set FAIL=1
"%RUN%\xshader_gputest.exe" --volume-thresholds "%W%\volume_thresholds.packed.dxil" host || set FAIL=1
set /a COUNT+=2
rem Translator 66 (hdrprod, xs_cast.h): all 2^32 R32_UINT patterns through the R9G9B9E5_SHAREDEXP view of a texture made
rem with the device module's castable list; the control (the null view the module made before) must fail.
"%HOST_DXC%" -nologo -T cs_6_0 -E main "%~dp0r9e5_proof.hlsli" -Fo "%W%\r9e5_proof.dxil" || exit /b 1
echo --- r9e5_proof [castable R32_UINT texture, all 2^^32 patterns]
"%RUN%\xshader_gputest.exe" --r9e5-proof "%W%\r9e5_proof.dxil" || set FAIL=1
set /a COUNT+=1
"%RUN%\xshader_gputest.exe" --r9e5-proof "%W%\r9e5_proof.dxil" --null >"%W%\r9e5_null.log" 2>&1
if errorlevel 2 (echo r9e5 control: did not run & type "%W%\r9e5_null.log" & set FAIL=1) else if errorlevel 1 (echo --- r9e5 control [null view]: fails, as it must) else (echo r9e5 control: the null view passed & set FAIL=1)
rem Translator 120 (chain1, README.md 11.24): the short f16 helper bodies are the long ones, exhaustively, on the texts the
rem emitter writes (xl_f16_rne all 2^32, the round-to-odd step 2^32 x 16, the half fma 2^32 x 18 addends); three
rem mutated short forms (clamp, subnormal binade, round-to-odd direction) must fail.
echo --- f16_short_proof [short vs long f16 helpers, exhaustive]
"%RUN%\xshader_gputest.exe" --f16-short-proof || set FAIL=1
set /a COUNT+=1
for %%n in (clamp subn rto) do (
    "%RUN%\xshader_gputest.exe" --f16-short-proof --negative %%n >"%W%\f16_short_%%n.log" 2>&1
    if errorlevel 2 (echo f16 short control %%n: did not run & type "%W%\f16_short_%%n.log" & set FAIL=1) else if errorlevel 1 (echo --- f16 short control [%%n]: fails, as it must) else (echo f16 short control %%n: passed & set FAIL=1)
)
"%HOST_DXC%" -nologo -T cs_6_0 -E lds_sub_bounds "%~dp0gpu_proofs.hlsli" -Fo "%W%\lds_sub_bounds.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\lds_sub_bounds.auto.hlsl" -Fo "%W%\lds_sub_bounds.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\lds_sub_bounds.dxil" "%W%\lds_sub_bounds.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E unread_proof "%~dp0gpu_proofs.hlsli" -Fo "%W%\unread_proof.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\unread_proof.auto.hlsl" -Fo "%W%\unread_proof.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\unread_proof.dxil" "%W%\unread_proof.host.dxil" --dispatch 4 1 1 || set FAIL=1
set /a COUNT+=1
for %%p in (guarded_table guarded_number guarded_scc pathsens_table pathsens_number pathsens_masked_field pathsens_split pathsens_duplicate) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem translator 109: a proven path read before a population count of EXEC: the auto translation (a per-lane form of the
rem wave IR, shader model 6.6) and the wave model, against one reference
"%HOST_DXC%" -nologo -T cs_6_0 -E pathsens_popcount "%~dp0gpu_proofs.hlsli" -Fo "%W%\pathsens_popcount.host.dxil" || exit /b 1
for %%p in (pathsens_popcount pathsens_popcount_wave) do (
    "%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\pathsens_popcount.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem translator 109: the same proofs in the wave model
for %%p in (guarded_number pathsens_table pathsens_number pathsens_masked_field pathsens_split pathsens_duplicate) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p_wave.auto.hlsl" -Fo "%W%\%%p_wave.dxil" || exit /b 1
    copy /y "%W%\%%p.host.dxil" "%W%\%%p_wave.host.dxil" >nul
    "%RUN%\xshader_gputest.exe" "%W%\%%p_wave.dxil" "%W%\%%p.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T vs_6_6 -E vs_main "%~dp0guarded_mrt.hlsli" -Fo "%W%\guarded_mrt.vs.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E ps_main "%~dp0guarded_mrt.hlsli" -Fo "%W%\guarded_mrt.host.dxil" || exit /b 1
for %%p in (guarded_mrt guarded_mrt_budget) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    for %%c in (0 1) do (
        echo --- %%p [read record %%c]
        "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\guarded_mrt.host.dxil" --targets 29,28,28,28,34,28 --depth --consts %%c || set FAIL=1
        set /a COUNT+=1
    )
)
"%HOST_DXC%" -nologo -T cs_6_0 -E d16_uint_view "%~dp0gpu_proofs.hlsli" -Fo "%W%\d16_uint_view.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E high_mask "%~dp0gpu_proofs.hlsli" -Fo "%W%\high_mask.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\high_mask.auto.hlsl" -Fo "%W%\high_mask.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\high_mask.dxil" "%W%\high_mask.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E clamp_u32 "%~dp0gpu_proofs.hlsli" -Fo "%W%\clamp_u32.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\clamp_u32.auto.hlsl" -Fo "%W%\clamp_u32.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\clamp_u32.dxil" "%W%\clamp_u32.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
rem DS_APPEND: a single native atomic and broadcast, including empty and sparse EXEC
"%HOST_DXC%" -nologo -T cs_6_0 -E lds_append_proof "%~dp0gpu_proofs.hlsli" -Fo "%W%\lds_append.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\lds_append_wave.auto.hlsl" -Fo "%W%\lds_append_wave.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\lds_append_paired.auto.hlsl" -Fo "%W%\lds_append_paired.dxil" || exit /b 1
for %%p in (wave paired) do (
    "%RUN%\xshader_gputest.exe" "%W%\lds_append_%%p.dxil" "%W%\lds_append.host.dxil" --dispatch 1 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Exact saved exclusion and guarded VCC, two group paths.
for %%p in (copied_exclusion local_vcc_exclusion) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 2 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem W64 mask-half parallel copies and exact numerical OR masks.
for %%p in (mask_permutation mask_permutation_conflict mask_numeric_or) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    if "%%p"=="mask_permutation" (
        "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 1 1 1 || set FAIL=1
    ) else (
        "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 2 1 1 || set FAIL=1
    )
    set /a COUNT+=1
)
rem W64 minimum-index scheduler; the native test fixture is read-only, the IR exposes its final lane values.
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%~dp0min_waterfall.hlsli" -Fo "%W%\min_waterfall.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\min_waterfall.auto.hlsl" -Fo "%W%\min_waterfall.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\min_waterfall.dxil" "%W%\min_waterfall.host.dxil" --dispatch 1 1 1 --min-waterfall-input || set FAIL=1
set /a COUNT+=1
rem Exact interleaved W64 spill save/restore, including a narrowed EXEC.
for %%p in (mask_spill_gap_save mask_spill_gap_restore mask_spill_gap_both mask_spill_gap_narrow) do (
    set REF=mask_permutation
    if "%%p"=="mask_spill_gap_narrow" set REF=mask_spill_gap_narrow
    "%HOST_DXC%" -nologo -T cs_6_0 -E !REF! "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 1 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Extended native whole-pair / scalar-gap copies (explicit lane CS fixtures).
for %%p in (mask_permutation_low_first mask_copy_only mask_xor_pair mask_xor_pair_opaque mask_spill_gap_scalar mask_spill_gap_vcc spill_perm_combo) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E mask_permutation "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 1 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Native numeric spill snapshots, and exact PC tables parked in VCC.
for %%p in (numeric_spill_low numeric_spill_high pc_vcc_table) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    set GROUPS=2
    if "%%p"=="pc_vcc_table" set GROUPS=1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch !GROUPS! 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Exact loop accumulator restoration, two scalar paths and two iterations.
for %%p in (loop_accumulator_restore) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 2 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Exact VCC-restored descriptor table arguments.
"%HOST_DXC%" -nologo -T cs_6_0 -E vcc_table_ref "%~dp0gpu_proofs.hlsli" -Fo "%W%\vcc_table_ref.dxil" || exit /b 1
for %%p in (vcc_table_pair vcc_table_single_direct_wave vcc_table_single_wave vcc_table_spill_wave) do (
    "%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\vcc_table_ref.dxil" --dispatch 1 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem Uniform scalar PC offsets and lifetime through exact EXEC restore.
for %%p in (pc_scalar_table pc_scalar_dead) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E %%p "%~dp0gpu_proofs.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\%%p.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
)
for %%m in (wave paired) do (
    "%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\pc_scalar_table_%%m.auto.hlsl" -Fo "%W%\pc_scalar_table_%%m.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\pc_scalar_table_%%m.dxil" "%W%\pc_scalar_table.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
)
rem translator 109: s_flbit_i32_b64 in the lane and the wave model
"%HOST_DXC%" -nologo -T cs_6_0 -E flbit64 "%~dp0gpu_proofs.hlsli" -Fo "%W%\flbit64.host.dxil" || exit /b 1
for %%p in (flbit64 flbit64_wave) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\%%p.dxil" "%W%\flbit64.host.dxil" --dispatch 1 1 1 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T cs_6_0 -E register_bank "%~dp0gpu_proofs.hlsli" -Fo "%W%\register_bank.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\register_bank.auto.hlsl" -Fo "%W%\register_bank.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\register_bank.dxil" "%W%\register_bank.host.dxil" --dispatch 64 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\d16_uint_view.auto.hlsl" -Fo "%W%\d16_uint_view.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\d16_uint_view.dxil" "%W%\d16_uint_view.host.dxil" --dispatch 1 1 1 --typed-uav 0 57 || set FAIL=1
set /a COUNT+=1
"%RUN%\xshader_gputest.exe" "%W%\d16_uint_view.dxil" "%W%\d16_uint_view.host.dxil" --dispatch 1 1 1 --typed-uav 0 12 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\d16_fixed_offset.auto.hlsl" -Fo "%W%\d16_fixed_offset.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\d16_fixed_offset.dxil" "%W%\d16_uint_view.host.dxil" --dispatch 1 1 1 --typed-uav 0 57 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E d16_uint_four "%~dp0gpu_proofs.hlsli" -Fo "%W%\d16_uint_four.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\d16_uint_four.auto.hlsl" -Fo "%W%\d16_uint_four.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\d16_uint_four.dxil" "%W%\d16_uint_four.host.dxil" --dispatch 1 1 1 --typed-uav 0 12 || set FAIL=1
set /a COUNT+=1
rem translator 115: d16_x and d16_xyzw through one view, on R16_UINT, RGBA16_UINT and R32_UINT (the title's reset views)
"%HOST_DXC%" -nologo -T cs_6_0 -E d16_mixed_width "%~dp0gpu_proofs.hlsli" -Fo "%W%\d16_mixed_width.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\d16_mixed_width.auto.hlsl" -Fo "%W%\d16_mixed_width.dxil" || exit /b 1
for %%f in (57 12 42) do (
    "%RUN%\xshader_gputest.exe" "%W%\d16_mixed_width.dxil" "%W%\d16_mixed_width.host.dxil" --dispatch 1 1 1 --typed-uav 0 %%f || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T cs_6_0 -E pc_buffer "%~dp0gpu_proofs.hlsli" -Fo "%W%\pc_buffer.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E computed_buffer "%~dp0gpu_proofs.hlsli" -Fo "%W%\computed_buffer.host.dxil" || exit /b 1
for %%m in (lane wave) do (
    for %%t in (pc_buffer computed_buffer) do (
        "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\%%t_%%m.auto.hlsl" -Fo "%W%\%%t_%%m.dxil" || exit /b 1
    )
    "%RUN%\xshader_gputest.exe" "%W%\pc_buffer_%%m.dxil" "%W%\pc_buffer.host.dxil" --dispatch 4 1 1 || set FAIL=1
    set /a COUNT+=1
    for %%b in (global-window global-directory) do (
        "%RUN%\xshader_gputest.exe" "%W%\computed_buffer_%%m.dxil" "%W%\computed_buffer.host.dxil" --dispatch 5 1 1 --%%b || set FAIL=1
        set /a COUNT+=1
    )
)
rem (translator 74) dword loads through descriptor words read as data: runtime FORMAT, swizzle, ADD_TID, per-dword bounds
"%HOST_DXC%" -nologo -T cs_6_6 -E heap_width "%~dp0gpu_proofs.hlsli" -Fo "%W%\heap_width.host.dxil" || exit /b 1
rem Translator 131: empty-wave edge annihilates a stale descriptor word in ORN.
"%HOST_DXC%" -nologo -T cs_6_0 -E empty_join "%~dp0gpu_proofs.hlsli" -Fo "%W%\empty_join.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\empty_join_wave.auto.hlsl" -Fo "%W%\empty_join_wave.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\empty_join_wave.dxil" "%W%\empty_join.host.dxil" --dispatch 2 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\empty_join_nand.auto.hlsl" -Fo "%W%\empty_join_nand.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\empty_join_nand.dxil" "%W%\empty_join.host.dxil" --dispatch 2 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E swept_vcc "%~dp0gpu_proofs.hlsli" -Fo "%W%\swept_vcc.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\swept_vcc.auto.hlsl" -Fo "%W%\swept_vcc.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\swept_vcc.dxil" "%W%\swept_vcc.host.dxil" --dispatch 2 1 1 || set FAIL=1
set /a COUNT+=1
rem Translator 131: a known numerical heap base copied as two scalar words in the wave model.
"%HOST_DXC%" -nologo -T cs_6_6 -E heap_pair_image "%~dp0gpu_proofs.hlsli" -Fo "%W%\heap_pair_image.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\heap_pair_image_wave.auto.hlsl" -Fo "%W%\heap_pair_image_wave.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\heap_pair_image_wave.dxil" "%W%\heap_pair_image.host.dxil" --dispatch 1 1 1 --sample-t1 --gather-levels 42 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_6 -E heap_swap_image "%~dp0gpu_proofs.hlsli" -Fo "%W%\heap_swap_image.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\heap_swap_image.auto.hlsl" -Fo "%W%\heap_swap_image.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\heap_swap_image.dxil" "%W%\heap_swap_image.host.dxil" --dispatch 1 1 1 --sample-t1 --gather-levels 42 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E mask_swap_lane "%~dp0gpu_proofs.hlsli" -Fo "%W%\mask_swap_lane.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\mask_swap_lane.auto.hlsl" -Fo "%W%\mask_swap_lane.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\mask_swap_lane.dxil" "%W%\mask_swap_lane.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\heap_width.auto.hlsl" -Fo "%W%\heap_width.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\heap_width.dxil" "%W%\heap_width.host.dxil" --dispatch 1 1 1 --width-views || set FAIL=1
for %%m in (wave paired hybrid) do (
    "%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\heap_width_%%m.auto.hlsl" -Fo "%W%\heap_width_%%m.dxil" || exit /b 1
    "%RUN%\xshader_gputest.exe" "%W%\heap_width_%%m.dxil" "%W%\heap_width.host.dxil" --dispatch 1 1 1 --width-views || set FAIL=1
    set /a COUNT+=1
)
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E vcc_pair32 "%~dp0gpu_proofs.hlsli" -Fo "%W%\vcc_pair32.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\vcc_pair32.auto.hlsl" -Fo "%W%\vcc_pair32.dxil" || exit /b 1
"%RUN%\xshader_gputest.exe" "%W%\vcc_pair32.dxil" "%W%\vcc_pair32.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T cs_6_0 -E predicate_pair32 "%~dp0gpu_proofs.hlsli" -Fo "%W%\predicate_pair32.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\predicate_pair32.auto.hlsl" -Fo "%W%\predicate_pair32.dxil" || exit /b 1
echo --- predicate_pair32
"%RUN%\xshader_gputest.exe" "%W%\predicate_pair32.dxil" "%W%\predicate_pair32.host.dxil" --dispatch 1 1 1 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_pair32 "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_pair32.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_pair32.auto.hlsl" -Fo "%W%\pixel_pair32.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E sdwa_entry "%~dp0guarded_mrt.hlsli" -Fo "%W%\sdwa_entry.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\sdwa_entry.auto.hlsl" -Fo "%W%\sdwa_entry.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_entry.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_entry.host.dxil" --targets f --consts 0 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E sdwa_tail_reference "%~dp0guarded_mrt.hlsli" -Fo "%W%\sdwa_tail.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\sdwa_tail.auto.hlsl" -Fo "%W%\sdwa_tail.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_tail.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_tail.host.dxil" --targets f --consts 0 || set FAIL=1
set /a COUNT+=1
rem Rejected pixel lanes: one/two opaque dwords, both scalar predecessor paths.
for %%p in (dead_vector_copy dead_vector_pair) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E %%p "%~dp0guarded_mrt.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    for %%c in (0 1) do (
        "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f --consts %%c || set FAIL=1
        set /a COUNT+=1
    )
)
rem Unmodelled entry scalar copies: same dead-lane oracle.
for %%p in (copy pair) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dead_vector_undef_%%p.auto.hlsl" -Fo "%W%\dead_vector_undef_%%p.dxil" || exit /b 1
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\dead_vector_undef_%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\dead_vector_%%p.host.dxil" --targets f --consts 0 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T vs_6_6 -E dead_sample_vs "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_sample.vs.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E dead_sample_reference "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_sample.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dead_sample_overwrite.auto.hlsl" -Fo "%W%\dead_sample.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\dead_sample.vs.dxil" "%W%\dead_sample.dxil" "%W%\dead_sample.vs.dxil" "%W%\dead_sample.host.dxil" --targets f --srv 2d --samplers point --consts 0 || set FAIL=1
set /a COUNT+=1
rem Exact rejected-lane overwrite windows, including native DPP and P1/P2.
for %%p in (dead_byte0 dead_byte1 dead_mixed_pair) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E %%p "%~dp0guarded_mrt.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    for %%c in (0 1) do (
        "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f --consts %%c || set FAIL=1
        set /a COUNT+=1
    )
)
for %%p in (dead_vector_window dead_mix_window dead_alu_window1 dead_alu_window2 dead_alu_window3 dead_alu_window4 dead_alu_window5 dead_alu_window6 dead_alu_window7) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E %%p "%~dp0guarded_mrt.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f --consts 0 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T vs_6_6 -E dead_interp_window_vs "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_interp_window.vs.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E dead_interp_window "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_interp_window.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dead_interp_window.auto.hlsl" -Fo "%W%\dead_interp_window.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\dead_interp_window.vs.dxil" "%W%\dead_interp_window.dxil" "%W%\dead_interp_window.vs.dxil" "%W%\dead_interp_window.host.dxil" --targets f --consts 0 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E dead_sample_window "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_sample_window.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dead_sample_window.auto.hlsl" -Fo "%W%\dead_sample_window.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\dead_sample.vs.dxil" "%W%\dead_sample_window.dxil" "%W%\dead_sample.vs.dxil" "%W%\dead_sample_window.host.dxil" --targets f --srv 2d --samplers point --consts 0 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T vs_6_6 -E interp_taint_vs "%~dp0guarded_mrt.hlsli" -Fo "%W%\interp_taint.vs.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E interp_taint "%~dp0guarded_mrt.hlsli" -Fo "%W%\interp_taint.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\interp_taint.auto.hlsl" -Fo "%W%\interp_taint.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\interp_taint.vs.dxil" "%W%\interp_taint.dxil" "%W%\interp_taint.vs.dxil" "%W%\interp_taint.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_6 -E dead_mask_pair_guard "%~dp0guarded_mrt.hlsli" -Fo "%W%\dead_mask_pair_guard.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dead_mask_pair_guard.auto.hlsl" -Fo "%W%\dead_mask_pair_guard.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\dead_mask_pair_guard.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\dead_mask_pair_guard.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_6 -E sdwa_conversion "%~dp0guarded_mrt.hlsli" -Fo "%W%\sdwa_conversion.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\sdwa_conversion.auto.hlsl" -Fo "%W%\sdwa_conversion.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_conversion.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\sdwa_conversion.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ms_6_6 -E sdwa_conversion_ms "%~dp0guarded_mrt.hlsli" -Fo "%W%\sdwa_conversion_mesh.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ms_6_6 -E main -Gis -HV 2021 "%W%\sdwa_conversion_mesh.auto.hlsl" -Fo "%W%\sdwa_conversion_mesh.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E sdwa_conversion_mesh_ps "%~dp0guarded_mrt.hlsli" -Fo "%W%\sdwa_conversion_mesh.ps.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\sdwa_conversion_mesh.dxil" "%W%\sdwa_conversion_mesh.ps.dxil" "%W%\sdwa_conversion_mesh.host.dxil" "%W%\sdwa_conversion_mesh.ps.dxil" --targets f --consts %%c --mesh 1 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ms_6_6 -E mesh_orphan_number_ms "%~dp0guarded_mrt.hlsli" -Fo "%W%\mesh_orphan_number.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ms_6_6 -E main -Gis -HV 2021 "%W%\mesh_orphan_number.auto.hlsl" -Fo "%W%\mesh_orphan_number.dxil" || exit /b 1
copy /y "%W%\sdwa_conversion_mesh.ps.dxil" "%W%\mesh_orphan_number.ps.dxil" >nul || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\mesh_orphan_number.dxil" "%W%\mesh_orphan_number.ps.dxil" "%W%\mesh_orphan_number.host.dxil" "%W%\mesh_orphan_number.ps.dxil" --targets f --consts 0 --mesh 1 || set FAIL=1
for %%p in (mesh_guarded_primitive mesh_guarded_number_join) do (
    "%HOST_DXC%" -nologo -T ms_6_6 -E %%p_ms "%~dp0guarded_mrt.hlsli" -Fo "%W%\%%p.host.dxil" || exit /b 1
    "%HOST_DXC%" -nologo -T ms_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    copy /y "%W%\sdwa_conversion_mesh.ps.dxil" "%W%\%%p.ps.dxil" >nul || exit /b 1
    for %%c in (0 1) do (
        "%RUN%\xshader_gfxtest.exe" "%W%\%%p.dxil" "%W%\%%p.ps.dxil" "%W%\%%p.host.dxil" "%W%\%%p.ps.dxil" --targets f --consts %%c --mesh 1 || set FAIL=1
        set /a COUNT+=1
    )
)
for %%c in (2 3) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\mesh_guarded_number_join.dxil" "%W%\mesh_guarded_number_join.ps.dxil" "%W%\mesh_guarded_number_join.host.dxil" "%W%\mesh_guarded_number_join.ps.dxil" --targets f --consts %%c --mesh 1 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_logic_spill "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_logic_spill.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_logic_spill.auto.hlsl" -Fo "%W%\pixel_logic_spill.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_logic_spill.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_logic_spill.host.dxil" --targets f || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_mask_permutation "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_perm_high.host.dxil" || exit /b 1
copy /y "%W%\pixel_perm_high.host.dxil" "%W%\pixel_perm_low.host.dxil" >nul || exit /b 1
for %%p in (pixel_perm_high pixel_perm_low) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_spill_gap "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_exec_spill.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_read_spills "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_read_spills.host.dxil" || exit /b 1
copy /y "%W%\pixel_exec_spill.host.dxil" "%W%\pixel_exec_spill_quad.host.dxil" >nul || exit /b 1
for %%p in (pixel_exec_spill pixel_exec_spill_quad) do (
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f --consts 0 || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_read_spills.auto.hlsl" -Fo "%W%\pixel_read_spills.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_read_spills.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_read_spills.host.dxil" --targets f --consts 0 || set FAIL=1
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_guard_loop "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_guard_loop.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_guard_loop.auto.hlsl" -Fo "%W%\pixel_guard_loop.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_guard_loop.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_guard_loop.host.dxil" --targets f --consts %%c || set FAIL=1
)
for %%p in (pixel_reverse_spills pixel_reverse_spills_quad) do (
    copy /y "%W%\pixel_read_spills.host.dxil" "%W%\%%p.host.dxil" >nul || exit /b 1
    "%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\%%p.auto.hlsl" -Fo "%W%\%%p.dxil" || exit /b 1
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\%%p.host.dxil" --targets f --consts 0 || set FAIL=1
)
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E pixel_spill_gap "%~dp0guarded_mrt.hlsli" -Fo "%W%\pixel_spill_gap.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_spill_gap.auto.hlsl" -Fo "%W%\pixel_spill_gap.dxil" || exit /b 1
"%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_spill_gap.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_spill_gap.host.dxil" --targets f --consts 0 || set FAIL=1
set /a COUNT+=1
"%HOST_DXC%" -nologo -T ps_6_6 -E dpp_guard_taint "%~dp0guarded_mrt.hlsli" -Fo "%W%\dpp_guard_taint.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\dpp_guard_taint.auto.hlsl" -Fo "%W%\dpp_guard_taint.dxil" || exit /b 1
for %%c in (0 1) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\dpp_guard_taint.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\dpp_guard_taint.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_0 -E isolated_read "%~dp0guarded_mrt.hlsli" -Fo "%W%\isolated_read.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_0 -E main -Gis -HV 2021 "%W%\isolated_read.auto.hlsl" -Fo "%W%\isolated_read.dxil" || exit /b 1
for %%c in (0 1 2) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\isolated_read.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\isolated_read.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T ps_6_0 -E snorm_export -Gis "%~dp0guarded_mrt.hlsli" -Fo "%W%\snorm_export.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_0 -E main -Gis -HV 2021 "%W%\snorm_export.auto.hlsl" -Fo "%W%\snorm_export.dxil" || exit /b 1
for %%t in (f 56) do for %%c in (0x80017fff 0x80000000 0xffff0001 0x4000c000 0x7ffe8002 0x1234edcc 0x00008000 0x7fff7fff) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\snorm_export.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\snorm_export.host.dxil" --targets %%t --consts %%c || set FAIL=1
    set /a COUNT+=1
)
for %%c in (0 1) do (
    echo --- pixel_pair32 [constant %%c]
    "%RUN%\xshader_gfxtest.exe" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_pair32.dxil" "%W%\guarded_mrt.vs.dxil" "%W%\pixel_pair32.host.dxil" --targets f --consts %%c || set FAIL=1
    set /a COUNT+=1
)
"%HOST_DXC%" -nologo -T cs_6_0 -E vecbuf "%~dp0gpu_proofs.hlsli" -Fo "%W%\vecbuf.host.dxil" || exit /b 1
for %%m in (lane wave) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\vecbuf_%%m.auto.hlsl" -Fo "%W%\vecbuf_%%m.dxil" || exit /b 1
    for %%b in (global-window global-directory) do (
        "%RUN%\xshader_gputest.exe" "%W%\vecbuf_%%m.dxil" "%W%\vecbuf.host.dxil" --dispatch 6 1 1 --%%b || set FAIL=1
        set /a COUNT+=1
    )
)
rem Exact ordered floating minimum through both raw-window forms.
"%HOST_DXC%" -nologo -T cs_6_0 -E global_fmin "%~dp0gpu_proofs.hlsli" -Fo "%W%\global_fmin.host.dxil" || exit /b 1
for %%m in (lane wave paired) do (
    "%HOST_DXC%" -nologo -T cs_6_6 -E main -Gis -HV 2021 "%W%\global_fmin_%%m.auto.hlsl" -Fo "%W%\global_fmin_%%m.dxil" || exit /b 1
    for %%b in (global-window global-directory) do (
        "%RUN%\xshader_gputest.exe" "%W%\global_fmin_%%m.dxil" "%W%\global_fmin.host.dxil" --dispatch 1 1 1 --%%b || set FAIL=1
        set /a COUNT+=1
    )
)
for %%w in (1 2 3 4) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E global_proof -D GLOBAL_WORDS=%%w "%~dp0gpu_proofs.hlsli" -Fo "%W%\global_proof%%w.host.dxil" || exit /b 1
    for %%m in (lane wave) do (
        "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\global_proof%%w_%%m.auto.hlsl" -Fo "%W%\global_proof%%w_%%m.dxil" || exit /b 1
        "%RUN%\xshader_gputest.exe" "%W%\global_proof%%w_%%m.dxil" "%W%\global_proof%%w.host.dxil" --dispatch 1 1 1 --global-window || set FAIL=1
        set /a COUNT+=1
        "%RUN%\xshader_gputest.exe" "%W%\global_proof%%w_%%m.dxil" "%W%\global_proof%%w.host.dxil" --dispatch 1 1 1 --global-directory || set FAIL=1
        set /a COUNT+=1
    )
)
for %%m in (lane wave) do (
    "%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\global_vcc_%%m.auto.hlsl" -Fo "%W%\global_vcc_%%m.dxil" || exit /b 1
    for %%b in (global-window global-directory) do (
        "%RUN%\xshader_gputest.exe" "%W%\global_vcc_%%m.dxil" "%W%\global_proof4.host.dxil" --dispatch 1 1 1 --%%b || set FAIL=1
        set /a COUNT+=1
    )
)
"%HOST_DXC%" -nologo -T cs_6_0 -E raw_cost "%~dp0gpu_proofs.hlsli" -Fo "%W%\raw_cost.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T cs_6_0 -E main -Gis -HV 2021 "%W%\raw_cost_lane.auto.hlsl" -Fo "%W%\raw_cost.dxil" || exit /b 1
for %%m in (global-window global-directory global-directory-large) do (
    "%RUN%\xshader_gputest.exe" "%W%\raw_cost.dxil" "%W%\raw_cost.host.dxil" --dispatch 64 1 1 --%%m --time-loads || set FAIL=1
    set /a COUNT+=1
)
rem Dword views (translator 118, src\d3d12_xs\README.md "Dword views"): the translations' buffer views start 4, 8, 12
rem and 20 bytes into their buffers (the device module writes a title view at any 4-byte start), the table constant
rem buffer's view at --cboff 4..20, root SRV/UAV arguments moved by the same offset; atomics (raw and structured
rem tables, signed min/max: int elements), branch2 (a table constant buffer), spill (root views), loops (one table of
rem both). The control: --views old (a view off 16 bytes null, the rule before 118) must FAIL at 4.
for %%t in (atomics branch2 spill loops) do (
    set D=64 1 1
    for /f "tokens=1,2,3,4,5" %%a in ('findstr /b /c:"// dispatch" "%~dp0%%t.hlsl"') do set D=%%c %%d %%e
    for %%o in (4 8 12 20) do (
        set /a COUNT+=1
        echo --- %%t [dword views at +%%o]
        "%RUN%\xshader_gputest.exe" "%W%\%%t.auto.dxil" "%W%\%%t.host.dxil" --dispatch !D! --view-offset %%o --cboff %%o >"%W%\%%t.view%%o.gputest.log" 2>&1 || (set FAIL=1 & type "%W%\%%t.view%%o.gputest.log")
    )
    set /a COUNT+=1
    "%RUN%\xshader_gputest.exe" "%W%\%%t.auto.dxil" "%W%\%%t.host.dxil" --dispatch !D! --view-offset 4 --cboff 4 --views old >"%W%\%%t.viewold.gputest.log" 2>&1
    if errorlevel 1 (echo --- %%t [control --views old at +4]: failed, as it must) else (echo --- %%t [control --views old at +4]: PASSED, the offsets prove nothing & set FAIL=1)
)
rem f16 transcendentals, the translator's one documented approximation (CONTRIBUTING.md): tests\f16\*.hlsl are not compared
rem with the host's compilation of the same HLSL but measured by xshader_f16test, all 65,536 inputs of each function
rem against a correctly rounded reference (special values bit for bit, rcp / sqrt / rsq exact, log2 / exp2 within 1 ulp).
rem "// f16test <options>": its options; "// container refused <why>": the container's translation is refused by name.
for %%f in ("%~dp0f16\*.hlsl") do (
    set N=f16_%%~nf
    set FOPT=
    for /f "tokens=1,2,*" %%a in ('findstr /b /c:"// f16test" "%%f"') do set FOPT=%%c
    set CREF=
    for /f "tokens=1,2,3,*" %%a in ('findstr /b /c:"// container refused" "%%f"') do set CREF=%%d
    "%GDKX_DXC%" -T cs_6_2 -E main -enable-16bit-types "%%f" -Fo "%W%\!N!.cdxil" >nul || (echo !N!: console compiler failed & set FAIL=1)
    for %%m in (auto wave) do (
        set MODEL=
        if %%m==wave set MODEL=--model wave
        "%RUN%\xshader.exe" translate "%W%\!N!.cdxil" -o "%W%\!N!.%%m.hlsl" --dxil "%W%\!N!.%%m.dxil" !MODEL! 2>"%W%\!N!.%%m.log"
        set RC=!errorlevel!
        if defined CREF (
            if not !RC!==3 (echo --- !N! [%%m]: translated although the test says the container is refused & set FAIL=1)
            findstr /l /c:"!CREF!" "%W%\!N!.%%m.log" >nul || (echo --- !N! [%%m]: not refused as the test says & type "%W%\!N!.%%m.log" & set FAIL=1)
            echo --- !N! [%%m]: container refused, as the test says
        ) else if not !RC!==0 (
            echo --- !N! [%%m]: NOT TRANSLATED & type "%W%\!N!.%%m.log" & set FAIL=1
        ) else (
            set /a COUNT+=1
            echo --- !N! [%%m]
            "%RUN%\xshader_f16test.exe" "%W%\!N!.%%m.dxil" --exact rcp,sqrt,rsq !FOPT! >"%W%\!N!.%%m.f16test.log" 2>&1 || set FAIL=1
            findstr /v /c:"adapter" "%W%\!N!.%%m.f16test.log"
        )
        set /a COUNT+=1
        echo --- !N! [offline %%m]
        "%RUN%\xshader.exe" offline --accc "%W%\!N!.cdxil" -o "%W%\!N!.aco.%%m.hlsl" --dxil "%W%\!N!.aco.%%m.dxil" !MODEL! 2>"%W%\!N!.aco.%%m.log"
        if errorlevel 1 (
            echo NOT TRANSLATED & type "%W%\!N!.aco.%%m.log" & set FAIL=1
        ) else (
            "%RUN%\xshader_f16test.exe" "%W%\!N!.aco.%%m.dxil" --exact rcp,sqrt,rsq !FOPT! >"%W%\!N!.aco.%%m.f16test.log" 2>&1 || set FAIL=1
            findstr /v /c:"adapter" "%W%\!N!.aco.%%m.f16test.log"
        )
    )
)
rem Fixed offline pixel d16 store: entire typed UAV and color are independently exact.
"%HOST_DXC%" -nologo -T vs_6_6 -E vs "%~dp0pixel_d16_uint.hlsli" -Fo "%W%\pixel_d16_uint.vs.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E ps -Gis -HV 2021 "%~dp0pixel_d16_uint.hlsli" -Fo "%W%\pixel_d16_uint.host.dxil" || exit /b 1
"%HOST_DXC%" -nologo -T ps_6_6 -E main -Gis -HV 2021 "%W%\pixel_d16_uint.auto.hlsl" -Fo "%W%\pixel_d16_uint.dxil" || exit /b 1
for %%f in (rgba16 r16 r32) do (
    "%RUN%\xshader_gfxtest.exe" "%W%\pixel_d16_uint.vs.dxil" "%W%\pixel_d16_uint.dxil" "%W%\pixel_d16_uint.vs.dxil" "%W%\pixel_d16_uint.host.dxil" --targets f --d16-buffer %%f || set FAIL=1
    set /a COUNT+=1
)
if %FAIL%==0 (echo bench: all %COUNT% runs passed) else (echo bench: FAILED)
exit /b %FAIL%
