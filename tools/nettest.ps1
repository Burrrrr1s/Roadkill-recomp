# Online test on one PC: a host and a client copy of the test exe (build\test), talking UDP over 127.0.0.1.
# Both run in sync mode with the same menu script, so they load the same match. In-match input: $HostIn1/2 for the host,
# $ClientIn1/2 for the client (step 4: the client's own slot is sent to the host). Screenshots come from the client.
# Output: recomp\nettest\host and \client (out.txt, frame_*.bmp, syncdump_*.bin).
param([string]$Menu1, [string]$Menu2, [string]$HostIn1 = '', [string]$HostIn2 = '', [string]$ClientIn1 = '', [string]$ClientIn2 = '', [int]$Seconds = 110, [int]$Port = 27015,
      [string]$HostView = '1', [string]$ClientView = '2', [int]$Shots = 0, [string]$ShotsFrom = '', [string]$DumpAt = '', [switch]$NoNet, [int]$Sync = 1, [int]$Pads = 2, [string]$HostCfg = '', [string]$ClientCfg = '', [switch]$ShotsBoth)
$root = (Resolve-Path "$PSScriptRoot\..").Path; $exe = "$root\build\test\roadkill.exe"
$playing = Get-Process roadkill -ErrorAction SilentlyContinue | Where-Object { $_.Path -ne $exe }
if ($playing) { "the game is running (pid $($playing.Id)): not starting a test"; return }
Remove-Item env:RK_SYNCLOG, env:RK_SYNCLOG_RANGES, env:RK_JITTER, env:RK_INPUT3, env:RK_INPUT4, env:RK_PADTRACE -ErrorAction SilentlyContinue
$env:RK_SYNC = "$Sync"; $env:RK_MUTE = '1'; $env:RK_NOMOVIE = '1'; $env:RK_PADS = "$Pads"
if ($DumpAt) { $env:RK_SYNCDUMP = $DumpAt } else { Remove-Item env:RK_SYNCDUMP -ErrorAction SilentlyContinue }
$procs = @()
foreach ($role in 'host', 'client') {
    $d = "$root\nettest\$role"; Remove-Item -Recurse -Force $d -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force "$d\card" | Out-Null
    Copy-Item "$root\run\roadkill.cfg" $d -ErrorAction SilentlyContinue
    $cfg = if ($role -eq 'host') { $HostCfg } else { $ClientCfg }   # online settings from the cfg (menu path) instead of RK_NET
    if ($cfg) { [IO.File]::WriteAllText("$d\roadkill.cfg", (($cfg -split ';') -join "`n") + "`n") }
    $env:RK_MEMCARD = "$d\card"
    if ($role -eq 'host') {
        $env:RK_NET = "host:127.0.0.1:$Port"; $env:RK_VIEW = $HostView
        $env:RK_INPUT = (@($Menu1, $HostIn1) | Where-Object { $_ }) -join ','; $env:RK_INPUT2 = (@($Menu2, $HostIn2) | Where-Object { $_ }) -join ','
        if ($ShotsBoth -and $Shots) { $env:RK_SHOTS = "$Shots"; if ($ShotsFrom) { $env:RK_SHOTS_FROM = $ShotsFrom } } else { Remove-Item env:RK_SHOTS, env:RK_SHOTS_FROM -ErrorAction SilentlyContinue }
    } else {
        $env:RK_NET = "client:127.0.0.1:$Port"; $env:RK_VIEW = $ClientView; $env:RK_INPUT = (@($Menu1, $ClientIn1) | Where-Object { $_ }) -join ','; $env:RK_INPUT2 = (@($Menu2, $ClientIn2) | Where-Object { $_ }) -join ','
        if ($Shots) { $env:RK_SHOTS = "$Shots" }; if ($ShotsFrom) { $env:RK_SHOTS_FROM = $ShotsFrom }
    }
    if ($NoNet -or $cfg) { Remove-Item env:RK_NET }
    if ($cfg) { $env:RK_NET_BIND = '127.0.0.1' } else { Remove-Item env:RK_NET_BIND -ErrorAction SilentlyContinue }
    $procs += Start-Process $exe -WorkingDirectory $d -NoNewWindow -PassThru -RedirectStandardOutput "$d\out.txt" -RedirectStandardError "$d\err.txt"
}
Start-Sleep -Seconds $Seconds
foreach ($p in $procs) { if (-not $p.HasExited) { $p.Kill() } else { "a copy exited early: $($p.ExitCode)" } }
Start-Sleep -Milliseconds 500
foreach ($role in 'host', 'client') { "== $role"; Select-String -Path "$root\nettest\$role\out.txt" -Pattern '\[net\]|\[view\]|fatal|BREAK' | Select-Object -Last 6 | ForEach-Object Line }
