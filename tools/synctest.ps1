# Sync test: run two copies of the game at once in sync mode with the same scripted input, then find the first VBLANK where their
# memory differs. Each copy gets its own folder and an empty save folder.
param([int]$Seconds = 110, [string]$In1, [string]$In2, [int]$Pads = 2, [string]$DumpAt = '', [int]$Every = 1, [switch]$One, [int]$Sync = 1, [int]$JitterB = 0, [string]$ViewA = '', [string]$ViewB = '', [string]$Ranges = '')
$sp = (Resolve-Path "$PSScriptRoot\..").Path + '\synctest'; $exe = (Resolve-Path "$PSScriptRoot\..\build\test\roadkill.exe").Path
$env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
$env:RK_SYNC = "$Sync"; Remove-Item env:RK_JITTER, env:RK_VIEW -ErrorAction SilentlyContinue; if ($Ranges) { $env:RK_SYNCLOG_RANGES = $Ranges } else { Remove-Item env:RK_SYNCLOG_RANGES -ErrorAction SilentlyContinue }
$env:RK_MUTE = '1'; $env:RK_NOMOVIE = '1'; $env:RK_PADS = "$Pads"; $env:RK_INPUT = $In1; $env:RK_INPUT2 = $In2
$env:RK_SYNCLOG_EVERY = "$Every"; if ($DumpAt) { $env:RK_SYNCDUMP = $DumpAt } else { Remove-Item env:RK_SYNCDUMP -ErrorAction SilentlyContinue }
Remove-Item env:RK_SHOTS, env:RK_INPUT3, env:RK_INPUT4, env:RK_PADTRACE -ErrorAction SilentlyContinue
$procs = @()
foreach ($n in $(if ($One) { @('A') } else { @('A', 'B') })) {
    $d = "$sp\sync$n"; Remove-Item -Recurse -Force $d -ErrorAction SilentlyContinue; New-Item -ItemType Directory -Force "$d\card" | Out-Null
    Copy-Item "$PSScriptRoot\..\run\roadkill.cfg" $d -ErrorAction SilentlyContinue
    $env:RK_MEMCARD = "$d\card"; $env:RK_SYNCLOG = "$d\sync.txt"
    if ($n -eq 'B' -and $JitterB -gt 0) { $env:RK_JITTER = "$JitterB" }
    $v = if ($n -eq 'A') { $ViewA } else { $ViewB }; if ($v) { $env:RK_VIEW = $v } else { Remove-Item env:RK_VIEW -ErrorAction SilentlyContinue }
    $procs += Start-Process $exe -WorkingDirectory $d -NoNewWindow -PassThru -RedirectStandardOutput "$d\out.txt" -RedirectStandardError "$d\err.txt"
}
Start-Sleep -Seconds $Seconds
foreach ($p in $procs) { if (-not $p.HasExited) { $p.Kill() } else { "copy exited early: $($p.ExitCode)" } }
Start-Sleep -Milliseconds 500
if ($One) { return }
$a = Get-Content "$sp\syncA\sync.txt"; $b = Get-Content "$sp\syncB\sync.txt"
$n = [math]::Min($a.Count, $b.Count); "lines: A $($a.Count)  B $($b.Count)"
for ($i = 0; $i -lt $n; $i++) {
    if ($a[$i] -ne $b[$i]) {
        $x = $a[$i].Split(' '); $y = $b[$i].Split(' ')
        $diff = @(); for ($k = 2; $k -lt $x.Count; $k++) { if ($x[$k] -ne $y[$k]) { $diff += $(if ($k -eq $x.Count - 1) { 'spr' } else { "$($k - 2)MB" }) } }
        "first difference at VBLANK $($x[0]) (line $i): $($diff -join ' ')"
        $later = 0; for ($j = $i; $j -lt $n; $j++) { if ($a[$j] -ne $b[$j]) { $later++ } }
        "lines that differ from there on: $later of $($n - $i)"
        return
    }
}
"no difference in $n VBLANKs"


