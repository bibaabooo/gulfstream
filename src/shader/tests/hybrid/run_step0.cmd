@echo off
rem Rollout step 0 on the host GPU, stepwise (src\shader\README.md 11.10): the 20:47 "HANG" repro first, then small
rem trip counts, the negative controls that cannot hang, the full cases (1000 dispatches each), the timing. Stops at the
rem first suite that is not as expected. Logs go to the folder given as %1 (outside the tree: xl-scratch).
rem Run ONLY under the GPU slot system, as an exclusive job (stress / timeout probes, CONTRIBUTING.md):
rem   C:\gulfstream-work\gulfstream\run\gpurun.exe --exclusive -- cmd /d /c <tree>\src\shader\tests\hybrid\run_step0.cmd <logdir>
rem The WARP suite (no GPU) runs without gpurun: run\hybrid_step0.exe suite warp
setlocal
if "%~1"=="" (echo usage: run_step0.cmd ^<logdir^> & exit /b 4)
set EXE=%~dp0..\..\..\..\run\hybrid_step0.exe
set OUT=%~1
if not exist "%OUT%" mkdir "%OUT%"
echo start %date% %time% > "%OUT%\step0.status"
for %%s in (repro "hw --quick" neg-hw hw time) do (
  "%EXE%" suite %%~s > "%OUT%\step0-%%~s.log" 2>&1 || (echo %%~s not as expected: stopped >> "%OUT%\step0.status" & exit /b 1)
  echo %%~s ok >> "%OUT%\step0.status"
)
echo all done >> "%OUT%\step0.status"
