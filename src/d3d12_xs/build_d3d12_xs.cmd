@echo off
rem Builds d3d12_xs.dll and its test title into run\. Called by build.cmd (environment and directory are set there);
rem needs the Agility SDK (AGILITY, default C:\gulfstream-work\sdk\agility\build\native), the console SDK's import
rem library (GDKX_LIB, default C:\gulfstream-work\gdkx-ref\sdk\lib), python for the slot-name helper and the shader
rem translator's library build\obj\xshader.lib (build.cmd builds it first).
if "%AGILITY%"=="" set AGILITY=C:\gulfstream-work\sdk\agility\build\native
if "%GDKX_LIB%"=="" set GDKX_LIB=C:\gulfstream-work\gdkx-ref\sdk\lib
set XS=src\d3d12_xs
python tools\xs_slots.py "%GDKX_INC%\d3d12_xs.h" build\obj\xs_slots.inc || exit /b 1
dxc /nologo /T vs_6_0 /E vs /Vn xstest_vs /Fh build\obj\xstest_vs.h %XS%\test\xstest.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E ps /Vn xstest_ps /Fh build\obj\xstest_ps.h %XS%\test\xstest.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E depth_array_cs /Vn xstest_depth_array_cs /Fh build\obj\xstest_depth_array_cs.h %XS%\test\xstest.hlsl >nul || exit /b 1
for %%e in (codes checker classes stencil_write stencil_read depth32) do dxc /nologo /T cs_6_0 /E %%e_cs /Vn xstest_twin_%%e_cs /Fh build\obj\xstest_twin_%%e_cs.h %XS%\test\xstest_twin.hlsl >nul || exit /b 1
dxc /nologo /T vs_6_0 /E quad_vs /Vn xstest_twin_quad_vs /Fh build\obj\xstest_twin_quad_vs.h %XS%\test\xstest_twin.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E quad_ps /Vn xstest_twin_quad_ps /Fh build\obj\xstest_twin_quad_ps.h %XS%\test\xstest_twin.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /Vn xstest_cpu_cs /Fh build\obj\xstest_cpu_cs.h %XS%\test\xstest_cpu.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /Vn xstest_video_cs /Fh build\obj\xstest_video_cs.h %XS%\test\xstest_video.hlsl >nul || exit /b 1
for %%k in (copy count uav tex) do dxc /nologo /T cs_6_0 /E %%k_cs /Vn xstest_lost_%%k /Fh build\obj\xstest_lost_%%k.h %XS%\test\xstest_lost.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E ring_cs /Vn xstest_ring_cs /Fh build\obj\xstest_ring_cs.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cut_cs /Vn xstest_sync_cut /Fh build\obj\xstest_sync_cut.h %XS%\test\xstest_sync.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E slow_cs /Vn xstest_sync_slow /Fh build\obj\xstest_sync_slow.h %XS%\test\xstest_sync.hlsl >nul || exit /b 1
dxc /nologo /T vs_6_0 /E draw_vs /Vn xstest_sync_draw_vs /Fh build\obj\xstest_sync_draw_vs.h %XS%\test\xstest_sync.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E draw_ps /Vn xstest_sync_draw_ps /Fh build\obj\xstest_sync_draw_ps.h %XS%\test\xstest_sync.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E typed_atomic_cs /D XL_TYPED_REFERENCE=1 /Vn xstest_typed_atomic_cs /Fh build\obj\xstest_typed_atomic_cs.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
if "%GDKX_DXC%"=="" set GDKX_DXC=C:\gulfstream-work\gdkx-ref\sdk\devpctools\xdxc.exe
dxc /nologo /T cs_6_0 /E windows_cs /Vn xstest_windows_cs /Fh build\obj\xstest_windows_cs.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_6 /E heap_cs /D XL_WINDOWS_HEAP=1 /Vn xstest_windows_heap /Fh build\obj\xstest_windows_heap.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E wide_cs /D XL_WINDOWS_WIDE=1 /Vn xstest_windows_wide /Fh build\obj\xstest_windows_wide.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
rem xstest --windows case 12: a translated graphics pair (console compiler) with a typed view in a table / from the heap
for %%s in (vs ps) do "%GDKX_DXC%" -T %%s_6_6 -E %%s_typed -DXL_WINDOWS_TYPED=1 -Fo build\obj\xstest_windows_typed_%%s.cso -Vn xstest_windows_typed_%%s -Fh build\obj\xstest_windows_typed_%%s.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
for %%s in (vs ps) do "%GDKX_DXC%" -T %%s_6_6 -E %%s_typed -DXL_WINDOWS_TYPED=1 -DXL_WINDOWS_TYPED_HEAP=1 -Fo build\obj\xstest_windows_typed_heap_%%s.cso -Vn xstest_windows_typed_heap_%%s -Fh build\obj\xstest_windows_typed_heap_%%s.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
rem xstest --windows case 13: graphics channel-class twins (translator 106), a translated pair and a sampled pixel stage
"%GDKX_DXC%" -T vs_6_6 -E vs_gtwins -DXL_WINDOWS_GTWINS=1 -Fo build\obj\xstest_windows_vs_gtwins.cso -Vn xstest_windows_vs_gtwins -Fh build\obj\xstest_windows_vs_gtwins.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
for %%s in (ps_gtwins ps_sampled) do "%GDKX_DXC%" -T ps_6_6 -E %%s -DXL_WINDOWS_GTWINS=1 -Fo build\obj\xstest_windows_%%s.cso -Vn xstest_windows_%%s -Fh build\obj\xstest_windows_%%s.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
rem xstest --windows case 14: compute channel-class twins (translator 104, F1), one translated program
"%GDKX_DXC%" -T cs_6_6 -E cs_ctwins -enable-16bit-types -DXL_WINDOWS_CTWINS=1 -Fo build\obj\xstest_windows_cs_ctwins.cso -Vn xstest_windows_cs_ctwins -Fh build\obj\xstest_windows_cs_ctwins.h %XS%\test\xstest_windows.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E ring_cs -DXL_CONSOLE=1 -Fo build\obj\xstest_ring_console.cso -Vn xstest_ring_console -Fh build\obj\xstest_ring_console.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E ring_wide_cs -DXL_RING_WIDE=1 -Fo build\obj\xstest_ring_wide.cso -Vn xstest_ring_wide -Fh build\obj\xstest_ring_wide.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E atomic_cs -DXL_CONSOLE=1 -Fo build\obj\xstest_atomic_console.cso -Vn xstest_atomic_console -Fh build\obj\xstest_atomic_console.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E outputs_cs -DXL_RAW_OUTPUTS=1 -Fo build\obj\xstest_outputs_console.cso -Vn xstest_outputs_console -Fh build\obj\xstest_outputs_console.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E outputs6_cs -DXL_RAW_OUTPUTS6=1 -Fo build\obj\xstest_outputs6_console.cso -Vn xstest_outputs6_console -Fh build\obj\xstest_outputs6_console.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E typed_cs -DXL_TYPED_OUTPUTS=1 -Fo build\obj\xstest_outputs_typed.cso -Vn xstest_outputs_typed -Fh build\obj\xstest_outputs_typed.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E volume_cs -DXL_VOLUME_CHANNEL=1 -Fo build\obj\xstest_volume_console.cso -Vn xstest_volume_console -Fh build\obj\xstest_volume_console.h %XS%\test\xstest_ring.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E d16_cs -DD16_BYTE_VALUE=64 -enable-16bit-types -Fo build\obj\xstest_d16_console.cso -Vn xstest_d16_console -Fh build\obj\xstest_d16_console.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E d16_cs -DD16_BYTE_VALUE=64 -DD16_WRONG_HALF=1 -enable-16bit-types -Fo build\obj\xstest_d16_half_mutation.cso -Vn xstest_d16_half_mutation -Fh build\obj\xstest_d16_half_mutation.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E d16_byte_cs -DD16_BYTE_VALUE=64 -enable-16bit-types -Fo build\obj\xstest_d16_byte.cso -Vn xstest_d16_byte -Fh build\obj\xstest_d16_byte.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E d16_byte_cs -DD16_BYTE_VALUE=255 -enable-16bit-types -Fo build\obj\xstest_d16_byte_mutation.cso -Vn xstest_d16_byte_mutation -Fh build\obj\xstest_d16_byte_mutation.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E typed_atomic_cs -DD16_TYPED_ATOMIC=1 -DD16_ATOMIC_STEP=1 -enable-16bit-types -Fo build\obj\xstest_d16_atomic.cso -Vn xstest_d16_atomic -Fh build\obj\xstest_d16_atomic.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_2 -E typed_atomic_cs -DD16_TYPED_ATOMIC=1 -DD16_ATOMIC_STEP=2 -enable-16bit-types -Fo build\obj\xstest_d16_atomic_mutation.cso -Vn xstest_d16_atomic_mutation -Fh build\obj\xstest_d16_atomic_mutation.h %XS%\test\xstest_d16.hlsl >nul || exit /b 1
for %%k in (count fill spill) do dxc /nologo /T cs_6_0 /E %%k_cs /Vn xstest_jobs_%%k /Fh build\obj\xstest_jobs_%%k.h %XS%\test\xstest_jobs.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /Vn xstest_onehome_cs /Fh build\obj\xstest_onehome_cs.h %XS%\test\xstest_onehome.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /D UINT_VIEW=1 /Vn xstest_onehome_cs_uint /Fh build\obj\xstest_onehome_cs_uint.h %XS%\test\xstest_onehome.hlsl >nul || exit /b 1
dxc /nologo /T vs_6_0 /E vs /Vn xs_overlay_vs /Fh build\obj\xs_overlay_vs.h %XS%\xs_overlay.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E ps /Vn xs_overlay_ps /Fh build\obj\xs_overlay_ps.h %XS%\xs_overlay.hlsl >nul || exit /b 1
dxc /nologo /T vs_6_0 /E vs /Vn xs_gview_vs /Fh build\obj\xs_gview_vs.h %XS%\xs_gview.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E ps /Vn xs_gview_ps /Fh build\obj\xs_gview_ps.h %XS%\xs_gview.hlsl >nul || exit /b 1
rem xstest --offline: the host-compiled references of test\xstest_offline.hlsl, by the compiler the translator uses (both
rem sides of the comparison from the same code generator); -DXL_HOST: the binding rule's register spaces.
if "%DXC_DIR%"=="" set DXC_DIR=C:\gulfstream-work\sdk\dxc
for %%s in ("vs_6_6 vs_main" "ps_6_6 ps_main" "ms_6_6 ms_main" "ps_6_6 msps_main") do for /f "tokens=1,2" %%a in (%%s) do (
    "%DXC_DIR%\bin\x64\dxc.exe" -nologo -T %%a -E %%b -DXL_HOST=1 -Vn xstest_ref_%%b -Fh build\obj\xstest_ref_%%b.h %XS%\test\xstest_offline.hlsl >nul || exit /b 1
)

if not exist build\obj\xs mkdir build\obj\xs
rem sync_diag_test: the DRED per-part identity and the gate policy (xs_sync_diag.h; README "Gates that do not open"), CPU
rem only, no GPU slot. Its control --unsafe (the old submission timer) must fail.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /Fobuild\obj\xs\ /Fdbuild\obj\xs\ %XS%\test\sync_diag_test.cpp /Fe:run\sync_diag_test.exe || exit /b 1
run\sync_diag_test.exe >run\sync_diag_test.txt || (echo sync_diag_test FAILED: see run\sync_diag_test.txt & exit /b 1)
run\sync_diag_test.exe --unsafe >run\sync_diag_test_unsafe.txt && (echo sync_diag_test --unsafe passed: the gate checks prove nothing & exit /b 1)
echo sync_diag_test: passed, its control failed as it must
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /MP8 /I src\common /I build\obj /I "%AGILITY%\include" ^
   /I "%GDKX_INC%" /I src\shader /Fobuild\obj\xs\ /Fdbuild\obj\xs\ /LD %XS%\xs_core.cpp %XS%\xs_dred_views.cpp %XS%\xs_device.cpp %XS%\xs_list.cpp %XS%\xs_ring.cpp %XS%\xs_windows.cpp %XS%\xs_alias.cpp ^
   %XS%\xs_dxgi.cpp %XS%\xs_pipeline.cpp %XS%\xs_gfxpipe.cpp %XS%\xs_compile.cpp %XS%\xs_census.cpp %XS%\xs_meter.cpp %XS%\xs_xg.cpp %XS%\xs_cost.cpp %XS%\xs_world_profile.cpp %XS%\xs_queue.cpp %XS%\xs_resource.cpp %XS%\xs_twin.cpp %XS%\xs_shader.cpp %XS%\xs_sync.cpp %XS%\xs_cut.cpp %XS%\xs_vram.cpp %XS%\xs_mem.cpp %XS%\xs_paged.cpp %XS%\xs_home.cpp %XS%\xs_raw_window.cpp %XS%\xs_texture.cpp %XS%\xs_translate.cpp %XS%\xs_pcache.cpp %XS%\xs_capture.cpp %XS%\xs_overlay.cpp %XS%\xs_gview.cpp %XS%\xs_framedump.cpp %XS%\xs_timing.cpp %XS%\xs_detile.cpp %XS%\xs_kmt.cpp /Fe:run\d3d12_xs.dll ^
   /link /DEF:%XS%\d3d12_xs.def /IMPLIB:build\obj\xs\d3d12_xs_ours.lib dxgi.lib dxguid.lib user32.lib build\obj\xmem.lib build\obj\xshader.lib windowscodecs.lib ole32.lib psapi.lib synchronization.lib onecore.lib || exit /b 1

rem The Agility SDK's runtime beside the modules: the device factory loads it from .\D3D12\ of the executable.
if not exist run\D3D12 mkdir run\D3D12
copy /y "%AGILITY%\bin\x64\D3D12Core.dll" run\D3D12\ >nul
copy /y "%AGILITY%\bin\x64\d3d12SDKLayers.dll" run\D3D12\ >nul

rem Check the queue creation arguments without starting any GPU work.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I "%AGILITY%\include" /I "%GDKX_INC%" /I %XS% /Fobuild\obj\xs\ /Fdbuild\obj\xs\ %XS%\test\queue_group_test.cpp /Fe:run\queue_group_test.exe || exit /b 1
run\queue_group_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /W3 /MD /Fobuild\obj\xs\ %XS%\test\hang_bounds_test.cpp /Fe:run\hang_bounds_test.exe || exit /b 1
run\hang_bounds_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /W3 /MD /I %XS% /Fobuild\obj\xs\ %XS%\test\grow_test.cpp /Fe:run\grow_test.exe || exit /b 1
run\grow_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /W3 /EHsc /MD /I "%AGILITY%\include" /I "%GDKX_INC%" /I src\common /I build\obj /I %XS% /Fobuild\obj\xs\ %XS%\test\dred_views_test.cpp %XS%\xs_dred_views.cpp /Fe:run\dred_views_test.exe /link dxgi.lib || exit /b 1
run\dred_views_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /fp:precise /EHsc /W3 /MD /I %XS% /Fobuild\obj\xs\ %XS%\test\framedump_formats_test.cpp /Fe:run\framedump_formats_test.exe || exit /b 1
run\framedump_formats_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I %XS% /Fobuild\obj\xs\ %XS%\test\framedump_selection_test.cpp /Fe:run\framedump_selection_test.exe || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I %XS% /Fobuild\obj\xs\ %XS%\test\compact_epoch_test.cpp /Fe:run\compact_epoch_test.exe || exit /b 1
run\compact_epoch_test.exe || exit /b 1
run\framedump_selection_test.exe || exit /b 1

rem The test title: the console header's inline code, linked against the console SDK's OWN import library.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /MP8 /I build\obj /I %XS% /I src\common /I "%GDKX_INC%" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\xstest.cpp %XS%\test\xstest_framedump.cpp %XS%\test\xstest_sync.cpp %XS%\test\xstest_offline.cpp %XS%\test\xstest_volume.cpp %XS%\test\xstest_cpu.cpp %XS%\test\xstest_lost.cpp %XS%\test\xstest_ring.cpp %XS%\test\xstest_windows.cpp %XS%\test\xstest_video.cpp %XS%\test\xstest_jobs.cpp %XS%\test\xstest_onehome.cpp %XS%\test\xstest_lists.cpp %XS%\test\xstest_depth.cpp %XS%\test\xstest_twin.cpp %XS%\test\xstest_d16.cpp %XS%\test\xstest_desc.cpp %XS%\test\xstest_close.cpp /Fe:run\xstest.exe /link "%GDKX_LIB%\d3d12_xs.lib" build\obj\xmem.lib user32.lib || exit /b 1

rem xstest_mw.dll: a middleware module of the test title's package (xstest --jobs: its pipelines are one job group).
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /LD /I "%GDKX_INC%" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\xstest_mw.cpp /Fe:run\xstest_mw.dll /link /IMPLIB:build\obj\xs\xstest_mw.lib "%GDKX_LIB%\d3d12_xs.lib" || exit /b 1

rem xmem_vram_test: the real xmem.dll and d3d12_xs.dll through their entry points (unified-memory design D17).
"%GDKX_DXC%" -T cs_6_0 -E main %XS%\test\global_window.hlsl -Fo build\obj\xs\global_window.cdxil >nul || exit /b 1
"%GDKX_DXC%" -T cs_6_0 -E main %XS%\test\root_far.hlsl -Fo build\obj\xs\root_far.cdxil >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /Vn xmem_vram_cs /Fh build\obj\xmem_vram_cs.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E tex_cs /Vn xmem_vram_tex /Fh build\obj\xmem_vram_tex.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E fill_cs /Vn xmem_vram_fill /Fh build\obj\xmem_vram_fill.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E copy_cs /Vn xmem_vram_copy /Fh build\obj\xmem_vram_copy.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cbv_cs /Vn xmem_vram_cbv /Fh build\obj\xmem_vram_cbv.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E r9e5_fill_cs /Vn xmem_vram_r9e5_fill /Fh build\obj\xmem_vram_r9e5_fill.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E r9e5_read_cs /Vn xmem_vram_r9e5_read /Fh build\obj\xmem_vram_r9e5_read.h %XS%\test\xmem_vram_test.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I build\obj /I src\common /I "%GDKX_INC%" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\xmem_vram_test.cpp /Fe:run\xmem_vram_test.exe /link "%GDKX_LIB%\d3d12_xs.lib" build\obj\xmem.lib user32.lib || exit /b 1

rem detile_test: our de-tiler against the console SDK's (xg_xs CopyFromSubresource), byte for byte, and its speed.
if not exist build\obj\xs\dt mkdir build\obj\xs\dt
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I src\common /I %XS% /I "%GDKX_INC%" /Fobuild\obj\xs\dt\ /Fdbuild\obj\xs\dt\ ^
   %XS%\test\detile_test.cpp %XS%\xs_detile.cpp /Fe:run\detile_test.exe || exit /b 1

rem memprobe: a host-only experiment (what the host GPU can read of title memory in place); see README.md.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\memprobe.cpp /Fe:run\memprobe.exe /link d3d12.lib dxgi.lib dxguid.lib || exit /b 1

rem gpumem_probe: M7 of the unified-memory design (GPU and CPU bandwidth through buffers over section heaps).
for %%k in (read write small) do dxc /nologo /T cs_6_0 /E %%k_cs /Vn gpumem_%%k /Fh build\obj\gpumem_%%k.h %XS%\test\gpumem_probe.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I build\obj /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\gpumem_probe.cpp /Fe:run\gpumem_probe.exe /link d3d12.lib dxgi.lib dxguid.lib onecore.lib || exit /b 1

rem f16store_test (f16vol): binary32 -> R16G16B16A16_FLOAT typed stores through Texture3D/2D UAVs on the host and on the
rem PC Radeon 1002:13c0 against the functional spec's rule: the proof behind RGBA16F in exact_volume_format. Its kernel is
rem compiled as the translator compiles (xshader_api.cpp: the same DXC, cs_6_6, -Gis, -HV 2021).
"%DXC_DIR%\bin\x64\dxc.exe" -nologo -T cs_6_6 -E cs -Gis -HV 2021 -Vn f16store_cs -Fh build\obj\f16store_cs.h %XS%\test\f16store_test.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I build\obj /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\f16store_test.cpp /Fe:run\f16store_test.exe /link d3d12.lib dxgi.lib || exit /b 1
rem unormstore_test (vol32): binary32 -> R8G8B8A8_UNORM typed stores through Texture3D/2D UAVs on the host and on the PC
rem Radeon 1002:13c0 (every one of the 2^32 words with --all), against the exact round-to-nearest-even conversion.
"%DXC_DIR%\bin\x64\dxc.exe" -nologo -T cs_6_6 -E cs -Gis -HV 2021 -Vn unormstore_cs -Fh build\obj\unormstore_cs.h %XS%\test\unormstore_test.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I build\obj /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\unormstore_test.cpp /Fe:run\unormstore_test.exe /link d3d12.lib dxgi.lib || exit /b 1
rem heap_view_probe (site4 fix, audit S3c): what hangs OpenExistingHeapFromAddress (k views of one section or of k
rem sections, idle or held queue). Host-only; never run by build.cmd: run it manually under gpurun --exclusive.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /Fobuild\obj\xs\ /Fdbuild\obj\xs\ %XS%\test\heap_view_probe.cpp /Fe:run\heap_view_probe.exe /link d3d12.lib dxgi.lib dxguid.lib || exit /b 1
rem dword_probe_test (translator 118, gate T2): the host's side of the dword views, without the module (WARP with GPU-based
rem validation, and the high-performance adapter): stride-4 views at 4/8/12 past 16, ranges, signed atomics, root views,
rem null dword views. Its kernels are compiled as the translator compiles them (cs_6_6, -Gis, -HV 2021).
for %%e in (main mismatch) do "%DXC_DIR%\bin\x64\dxc.exe" -nologo -T cs_6_6 -E %%e_cs -Gis -HV 2021 -Vn xs_dword_probe_%%e -Fh build\obj\dword_probe_%%e.h %XS%\test\dword_probe_test.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I build\obj /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\dword_probe_test.cpp /Fe:run\dword_probe_test.exe /link d3d12.lib dxgi.lib || exit /b 1

rem Assembled heap (P2): host-only. Run manually under gpurun --exclusive.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\assembled_heap_probe.cpp /Fe:run\assembled_heap_probe.exe /link d3d12.lib dxgi.lib onecore.lib psapi.lib || exit /b 1

rem pcache_probe: static samplers through the pipeline library and cached blobs, file replacement under a mapped view,
rem ID3D12ShaderCacheSession, the shader cache support flags (README "Persistent caches").
dxc /nologo /T vs_6_0 /E vs /Vn pcache_probe_vs /Fh build\obj\pcache_probe_vs.h %XS%\test\pcache_probe.hlsl >nul || exit /b 1
dxc /nologo /T ps_6_0 /E ps /Vn pcache_probe_ps /Fh build\obj\pcache_probe_ps.h %XS%\test\pcache_probe.hlsl >nul || exit /b 1
dxc /nologo /T cs_6_0 /E cs /Vn pcache_probe_cs /Fh build\obj\pcache_probe_cs.h %XS%\test\pcache_probe.hlsl >nul || exit /b 1
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /I build\obj /I "%AGILITY%\include" /Fobuild\obj\xs\ /Fdbuild\obj\xs\ ^
   %XS%\test\pcache_probe.cpp /Fe:run\pcache_probe.exe /link d3d12.lib dxgi.lib dxguid.lib || exit /b 1

rem xswarm: builds every pipeline of the title's journal into its pipeline cache before the game starts (idle priority,
rem at most 8 threads; README "Persistent caches"). It loads d3d12_xs.dll beside itself.
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /Fobuild\obj\xs\ /Fdbuild\obj\xs\ %XS%\xswarm.cpp /Fe:run\xswarm.exe || exit /b 1

rem pcache_test: the pipeline cache file and the journal (xs_pcache.cpp, xs_translate.cpp) against the host device, each
rem start a child process. Run: run\pcache_test.exe [case].
dxc /nologo /T cs_6_0 /E cs /Vn pcache_test_cs /Fh build\obj\pcache_test_cs.h %XS%\test\pcache_test.hlsl >nul || exit /b 1
if not exist build\obj\xs\pt mkdir build\obj\xs\pt
cl /nologo /std:c++20 /O2 /EHsc /W3 /MD /DUNICODE /D_UNICODE /MP8 /I src\common /I build\obj /I "%AGILITY%\include" ^
   /I "%GDKX_INC%" /I src\shader /I %XS% /Fobuild\obj\xs\pt\ /Fdbuild\obj\xs\pt\ %XS%\test\pcache_test.cpp %XS%\xs_pcache.cpp %XS%\xs_compile.cpp %XS%\xs_meter.cpp ^
   %XS%\xs_translate.cpp /Fe:run\pcache_test.exe /link dxgi.lib dxguid.lib build\obj\xshader.lib psapi.lib synchronization.lib || exit /b 1
