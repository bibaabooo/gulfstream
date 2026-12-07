# console.ps1 [-Out <folder>]: step 4 of docs\raytracing-design.md. Our own trace program (rq_trace.hlsl) compiled by the
# console SDK's compiler with the SDK's traversal headers, in the variants the title's programs come in (ShortStack =
# per-lane, HT = hybrid; wave 32 and 64; candidate loop or not; iteration limit), each disassembled by our
# translator's tool and tried by the translator; the same source compiled for the host with RayQuery. (The HT header
# refuses wave 64: it requires wave 32.)
# The outputs are SDK compiler output: they stay outside the tree (default C:\gulfstream-work\xl-scratch\rt2\console).
# Every tool runs at Idle priority, one at a time (CONTRIBUTING.md).
param([string]$Out = 'C:\gulfstream-work\xl-scratch\rt2\console')
$ErrorActionPreference = 'Stop'
$xdxc = 'C:\gulfstream-work\gdkx-ref\sdk\devpctools\xdxc.exe'
$inc = 'C:\gulfstream-work\gdkx-ref\sdk\include'
$hostdxc = 'C:\gulfstream-work\sdk\dxc\bin\x64\dxc.exe'
$run = Join-Path $PSScriptRoot '..\..\..\run'
$src = Join-Path $PSScriptRoot 'rq_trace.hlsl'
New-Item -ItemType Directory -Force -Path $Out | Out-Null

function Run-Idle([string]$exe, [string[]]$argv, [string]$log) {
    $p = Start-Process -FilePath $exe -ArgumentList $argv -NoNewWindow -PassThru -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $null = $p.Handle  # keeps the exit code readable
    try { $p.PriorityClass = 'Idle' } catch {}
    $p.WaitForExit()
    return $p.ExitCode
}

$variants = [ordered]@{
    'short_w32' = @(); 'short_w64' = @('-DXL_WAVE=64'); 'short_w32_iter' = @('-DXL_ITER_LIMIT');
    'short_w64_iter' = @('-DXL_WAVE=64', '-DXL_ITER_LIMIT'); 'short_w32_noahs' = @('-DXL_NO_AHS');
    'ht_w32' = @('-DXL_HT'); 'ht_w32_iter' = @('-DXL_HT', '-DXL_ITER_LIMIT'); 'ht_w32_noahs' = @('-DXL_HT', '-DXL_NO_AHS')
}
$fail = 0
$lines = @()
foreach ($n in $variants.Keys) {
    $c = "$Out\$n.cdxil"
    $rc = Run-Idle $xdxc (@('-T', 'cs_6_5', '-HV', '2021', '-E', 'main') + $variants[$n] + @('-I', $inc, "`"$src`"", '-Fo', "`"$c`"")) "$Out\$n.compile.txt"
    if ($rc -ne 0) { "{0}: console compiler failed (see {0}.compile.txt[.err])" -f $n; $fail = 1; continue }
    Run-Idle "$run\xshader.exe" @('disasm', "`"$c`"") "$Out\$n.dis.txt" | Out-Null
    $tr = Run-Idle "$run\xshader.exe" @('translate', "`"$c`"", '-o', "`"$Out\$n.xlate.hlsl`"") "$Out\$n.xlate.txt"
    $dis = Get-Content "$Out\$n.dis.txt"
    $ins = ($dis | Where-Object { $_ -match '// [0-9A-F]{12}:' }).Count
    $b32 = ($dis | Select-String -SimpleMatch 'image_bvh_intersect_ray').Count
    $b64 = ($dis | Select-String -SimpleMatch 'image_bvh64_intersect_ray').Count
    $lds = ($dis | Select-String -Pattern '\sds_').Count
    $lane = ($dis | Select-String -Pattern 'v_readlane|v_writelane|v_readfirstlane').Count
    $raw = ($dis | Select-String -Pattern 'global_load|s_load_dword').Count
    $why = (Get-Content "$Out\$n.xlate.txt.err" -ErrorAction SilentlyContinue | Select-Object -First 1)
    $line = "{0,-16} {1,5} instructions, {2} bvh, {3} bvh64, {4,3} LDS, {5,3} lane read/write, {6,3} raw/scalar loads; translator: {7} {8}" -f $n, $ins, $b32, $b64, $lds, $lane, $raw, $(if ($tr -eq 0) { 'translated' } else { 'refused:' }), $(if ($tr -ne 0) { $why } else { '' })
    $line
    $lines += $line
}
$lines | Set-Content "$Out\summary.txt"
$rc = Run-Idle $hostdxc @('-nologo', '-T', 'cs_6_5', '-E', 'main', '-DXL_HOST', "`"$src`"", '-Fo', "`"$Out\host.dxil`"") "$Out\host.compile.txt"
if ($rc -ne 0) { 'host compile failed'; $fail = 1 } else { 'host: host.dxil (RayQuery), the twin bvh_gputest.exe runs against the reference' }
"outputs in $Out"
exit $fail
