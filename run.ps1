# Regenerate (if -Gen), build, and run the recompiled game with a timeout; prints the log tail.
param([switch]$Gen, [int]$Seconds = 30, [int]$Tail = 60)
$env:PATH = "C:\msys64\ucrt64\bin;C:\msys64\usr\bin;$env:PATH"
Set-Location $PSScriptRoot
if ($Gen) {
    make gen vu1 2>&1 | Select-Object -Last 3 | ForEach-Object { "$_" }
}
$errs = make -j16 2>&1 | Where-Object { $_ -match 'error' }
if ($LASTEXITCODE -ne 0) { $errs | Select-Object -First 20; return }
New-Item -ItemType Directory -Force run | Out-Null
Set-Location run
$p = Start-Process ..\build\roadkill.exe -NoNewWindow -PassThru -RedirectStandardOutput out.txt -RedirectStandardError err.txt
if (-not $p.WaitForExit($Seconds * 1000)) { $p.Kill(); "(killed after $Seconds s)" } else { "exit code: $($p.ExitCode)" }
Get-Content out.txt | Select-Object -Last $Tail
Get-Content err.txt | Select-Object -First 10
