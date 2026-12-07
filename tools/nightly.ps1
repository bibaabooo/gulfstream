# Unattended test and measurement loop (no agent needed; costs nothing but machine time).
#   powershell -NoProfile -ExecutionPolicy Bypass -File tools\nightly.ps1 [-Until "08:45"] [-EveryMinutes 120]
# Each round, in its own worktree C:\gulfstream-work\xl-nightly (detached at main's newest commit, never committed to):
#   build at Idle priority, the shader translator batch over the 826-program corpus, and one game run through xlaunch
#   (pad script, frame capture), with system commit before/after and the display driver's reset events.
# Results: C:\gulfstream-work\xl-scratch\nightly\<stamp>\ (logs) and one line per round in summary.txt.
# Stops before -Until; stops game runs for good after an nvlddmkm 153 event during a run.
param([string]$Until = "08:45", [int]$EveryMinutes = 120, [int]$GameSeconds = 180, [string]$Priority = "Idle")
$ErrorActionPreference = "Continue"
$root = "C:\gulfstream-work"
$tree = "$root\xl-nightly"
$out = "$root\xl-scratch\nightly"
New-Item -ItemType Directory -Force -Path $out | Out-Null
$stop = [datetime]::Today.Add([timespan]::Parse($Until))
if ($stop -lt (Get-Date)) { $stop = $stop.AddDays(1) }
$gameAllowed = $true

function Commit-GiB { [math]::Round((Get-CimInstance Win32_PerfRawData_PerfOS_Memory).CommittedBytes / 1GB, 2) }
function Run-Idle([string]$exe, [string[]]$arguments, [string]$dir, [string]$log) {
    $p = Start-Process $exe -ArgumentList $arguments -WorkingDirectory $dir -NoNewWindow -PassThru `
        -RedirectStandardOutput $log -RedirectStandardError "$log.err"
    $null = $p.Handle   # keeps the process handle, without which ExitCode stays empty after WaitForExit
    try { $p.PriorityClass = $Priority } catch {}
    $p.WaitForExit()
    return $p.ExitCode
}

if (-not (Test-Path "$tree\.git")) { git -C "$root\gulfstream" worktree add --detach $tree main | Out-Null }

while ((Get-Date).AddMinutes(20) -lt $stop) {
    $t0 = Get-Date
    $stamp = $t0.ToString("yyyyMMdd-HHmm")
    $dir = "$out\$stamp"
    New-Item -ItemType Directory -Force -Path $dir | Out-Null
    git -C $tree checkout -q --detach main 2>&1 | Out-Null
    $head = (git -C $tree log --oneline -1) -replace '\s.*', ''

    $build = Run-Idle "cmd.exe" @("/c", "$tree\build.cmd") $tree "$dir\build.log"
    $failed = (Select-String -Path "$dir\build.log" -Pattern "FAILED|error C|error LNK" -ErrorAction SilentlyContinue | Measure-Object).Count

    $batch = "n/a"
    if ($build -eq 0) {
        Run-Idle "$tree\run\xshader.exe" @("batch", "$root\xl-scratch\containers", "--cache", "$dir\shader-cache") "$tree\run" "$dir\batch.log" | Out-Null
        $m = Select-String -Path "$dir\batch.log" -Pattern "(\d+) translated now" | Select-Object -First 1
        if ($m) { $batch = $m.Matches[0].Groups[1].Value }
    }

    # The game's recorded pipelines (the shader engineer's dump), recounted with the newest translator.
    $pipes = "n/a"
    if ($build -eq 0 -and (Test-Path "$root\xl-scratch\shader4\dump")) {
        Run-Idle "$tree\run\xshader.exe" @("pipelines", "$root\xl-scratch\shader4\dump", "--jobs", "16", "--cache", "$dir\pcache", "--list", "$dir\pipelines.tsv") "$tree\run" "$dir\pipelines.log" | Out-Null
        $m = Select-String -Path "$dir\pipelines.log" -Pattern "pipelines: (\d+) made .*, (\d+) translated completely" | Select-Object -Last 1
        if ($m) { $pipes = $m.Matches[0].Groups[2].Value + "/" + $m.Matches[0].Groups[1].Value }
    }

    $game = "skipped"
    if ($build -eq 0 -and $gameAllowed) {
        Copy-Item "$root\gulfstream\run\MicrosoftGame.config" "$tree\run\MicrosoftGame.config" -ErrorAction SilentlyContinue
        $env:GULFSTREAM_PAD_SCRIPT = "$tree\src\input\scripts\start.pad"
        $env:XL_CAPTURE = "1"
        $c0 = Commit-GiB
        $g0 = Get-Date
        Run-Idle "$tree\run\xlaunch.exe" @("--seconds", "$GameSeconds") "$tree\run" "$dir\xlaunch.log" | Out-Null
        Remove-Item Env:GULFSTREAM_PAD_SCRIPT, Env:XL_CAPTURE -ErrorAction SilentlyContinue
        Start-Sleep -Seconds 10
        $c1 = Commit-GiB
        Copy-Item "$tree\run\gulfstream.log" "$dir\gulfstream.log" -ErrorAction SilentlyContinue
        $resets = (Get-WinEvent -FilterHashtable @{LogName='System'; ProviderName='nvlddmkm'; StartTime=$g0} -ErrorAction SilentlyContinue | Measure-Object).Count
        if ($resets -gt 0) { $gameAllowed = $false }
        $exit = (Select-String -Path "$dir\xlaunch.log" -Pattern "exit code (\S+)" | Select-Object -Last 1).Matches.Groups[1].Value
        $lit = Select-String -Path "$dir\gulfstream.log" -Pattern "capture: (\S+) written .* ([0-9.]+) % of pixels not black" -ErrorAction SilentlyContinue |
               ForEach-Object { [double]$_.Matches[0].Groups[2].Value } | Measure-Object -Maximum
        $maxLit = if ($lit.Count) { $lit.Maximum } else { 0 }
        $real = (Select-String -Path "$dir\gulfstream.log" -Pattern "pipelines.*real" -ErrorAction SilentlyContinue | Select-Object -Last 1).Line
        $game = "exit $exit, commit $c0 -> $c1 GiB, nvlddmkm $resets, max lit $maxLit %"
        if ($maxLit -gt 0) { "FIRST PICTURE? round ${stamp}: up to $maxLit % of pixels not black (frames in xl-scratch\pipe\frames)" | Add-Content "$out\summary.txt" }
        if ($real) { $real | Set-Content "$dir\pipelines.txt" }
    }
    $line = "{0} main {1}: build {2} ({3} failure lines), corpus {4}/826, pipelines {5}, game: {6}" -f $stamp, $head, $build, $failed, $batch, $pipes, $game
    $line | Add-Content "$out\summary.txt"

    $next = $t0.AddMinutes($EveryMinutes)
    while ((Get-Date) -lt $next -and (Get-Date).AddMinutes(20) -lt $stop) { Start-Sleep -Seconds 60 }
}
"{0} nightly loop ended (stop time {1})" -f (Get-Date).ToString("yyyyMMdd-HHmm"), $Until | Add-Content "$out\summary.txt"
