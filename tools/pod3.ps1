# POD3 archive tool (Terminal Reality Infernal Engine) - list / extract.
#   pod3.ps1 list    <file.pod>                 -> prints header + entries
#   pod3.ps1 extract <file.pod> <outDir>        -> writes every entry, preserving its internal path
# Format: see docs\04-pod3-and-formats.md
param(
    [Parameter(Mandatory)][ValidateSet('list', 'extract', 'json')][string]$Command,
    [Parameter(Mandatory)][string]$Pod,
    [string]$OutDir
)
$ErrorActionPreference = 'Stop'

function Read-CString([byte[]]$buf, [int]$off, [int]$max) {
    $end = $off
    while ($end -lt $off + $max -and $end -lt $buf.Length -and $buf[$end] -ne 0) { $end++ }
    return [Text.Encoding]::ASCII.GetString($buf, $off, $end - $off)
}

$fs = [IO.File]::OpenRead((Resolve-Path $Pod))
try {
    $hdr = New-Object byte[] 0x120
    [void]$fs.Read($hdr, 0, 0x120)
    $magic = [Text.Encoding]::ASCII.GetString($hdr, 0, 4)
    if ($magic -ne 'POD3') { throw "not a POD3 archive: magic '$magic'" }
    $h = [ordered]@{
        checksum      = '0x{0:x8}' -f [BitConverter]::ToUInt32($hdr, 0x04)
        comment       = Read-CString $hdr 0x08 80
        fileCount     = [BitConverter]::ToUInt32($hdr, 0x58)
        auditCount    = [BitConverter]::ToUInt32($hdr, 0x5C)
        revision      = [BitConverter]::ToUInt32($hdr, 0x60)
        priority      = [BitConverter]::ToUInt32($hdr, 0x64)
        author        = Read-CString $hdr 0x68 80
        copyright     = Read-CString $hdr 0xB8 80
        indexOffset   = [BitConverter]::ToUInt32($hdr, 0x108)
        unk10C        = '0x{0:x8}' -f [BitConverter]::ToUInt32($hdr, 0x10C)
        namesSize     = [BitConverter]::ToUInt32($hdr, 0x110)
        unk114        = '0x{0:x8}' -f [BitConverter]::ToUInt32($hdr, 0x114)
        unk118        = '0x{0:x8}' -f [BitConverter]::ToUInt32($hdr, 0x118)
        unk11C        = '0x{0:x8}' -f [BitConverter]::ToUInt32($hdr, 0x11C)
    }
    $n = [int]$h.fileCount
    $idx = New-Object byte[] ($n * 20 + $h.namesSize)
    [void]$fs.Seek($h.indexOffset, 'Begin')
    [void]$fs.Read($idx, 0, $idx.Length)
    $namesBase = $n * 20
    $entries = @(for ($i = 0; $i -lt $n; $i++) {
        $o = $i * 20
        [pscustomobject]@{
            name      = Read-CString $idx ($namesBase + [BitConverter]::ToUInt32($idx, $o)) 512
            size      = [BitConverter]::ToUInt32($idx, $o + 4)
            offset    = [BitConverter]::ToUInt32($idx, $o + 8)
            timestamp = [DateTimeOffset]::FromUnixTimeSeconds([BitConverter]::ToUInt32($idx, $o + 12)).UtcDateTime.ToString('yyyy-MM-dd HH:mm')
            checksum  = '0x{0:x8}' -f [BitConverter]::ToUInt32($idx, $o + 16)
        }
    })
    $auditStart = [int64]$h.indexOffset + $idx.Length
    $expectedEnd = $auditStart + 312L * $h.auditCount
    $h['fileLength'] = $fs.Length
    $h['layoutCheck'] = if ($expectedEnd -eq $fs.Length) { 'OK (header+data+index+names+audit = file length)' } else { "MISMATCH: expected end $expectedEnd" }

    switch ($Command) {
        'list' {
            $h.GetEnumerator() | ForEach-Object { '{0,-12} {1}' -f $_.Key, $_.Value }
            $entries | Format-Table -AutoSize | Out-String -Width 220
        }
        'json' { [pscustomobject]@{ header = $h; entries = $entries } | ConvertTo-Json -Depth 4 }
        'extract' {
            if (-not $OutDir) { throw 'extract needs <outDir>' }
            $root = [IO.Path]::GetFullPath($OutDir)
            $buf = New-Object byte[] (1MB)
            foreach ($e in $entries) {
                $rel = $e.name.TrimStart('.', '\', '/') -replace '/', '\'
                $dst = [IO.Path]::GetFullPath((Join-Path $root $rel))
                if (-not $dst.StartsWith($root, [StringComparison]::OrdinalIgnoreCase)) { throw "entry escapes output dir: $($e.name)" }
                [void][IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($dst))
                [void]$fs.Seek($e.offset, 'Begin')
                $out = [IO.File]::Create($dst)
                try {
                    $left = [int64]$e.size
                    while ($left -gt 0) {
                        $r = $fs.Read($buf, 0, [Math]::Min($buf.Length, $left))
                        if ($r -le 0) { throw "short read in $($e.name)" }
                        $out.Write($buf, 0, $r); $left -= $r
                    }
                } finally { $out.Dispose() }
            }
            "extracted $($entries.Count) files to $root"
        }
    }
} finally { $fs.Dispose() }

