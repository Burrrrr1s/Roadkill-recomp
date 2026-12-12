# Infernal Engine package (.PKG) tool - list / extract chunks.
#   pkg.ps1 list    <file.pkg>
#   pkg.ps1 extract <file.pkg> <outDir>     -> <outDir>\<tag>\<index>_<name>.<tag>
# Format (from engine/package.cpp, loader at 0x1e1918):
#   repeated chunk { u32 magic = 0x596f6461 ('Yoda'); u32 tag (big-endian fourcc); u32 size; char name[64]; u8 data[size] }
#   terminated by tag 'NoMo'.
param(
    [Parameter(Mandatory)][ValidateSet('list', 'extract')][string]$Command,
    [Parameter(Mandatory)][string]$Pkg,
    [string]$OutDir
)
$ErrorActionPreference = 'Stop'
$b = [IO.File]::ReadAllBytes((Resolve-Path $Pkg))
$o = 0; $i = 0
$chunks = New-Object System.Collections.Generic.List[object]
while ($o + 0x4C -le $b.Length) {
    if ([BitConverter]::ToUInt32($b, $o) -ne 0x596f6461) { throw ('bad chunk magic at 0x{0:x}' -f $o) }
    $tagBytes = [BitConverter]::GetBytes([BitConverter]::ToUInt32($b, $o + 4))
    $tag = -join ($tagBytes[3..0] | ForEach-Object { [char]$_ })
    $size = [BitConverter]::ToUInt32($b, $o + 8)
    $end = $o + 12; while ($end -lt $o + 0x4C -and $b[$end] -ne 0) { $end++ }
    $name = [Text.Encoding]::ASCII.GetString($b, $o + 12, $end - ($o + 12))
    if ($tag -eq 'NoMo') { break }
    $chunks.Add([pscustomobject]@{ index = $i; tag = $tag; name = $name; size = $size; offset = $o + 0x4C })
    $o += 0x4C + $size; $i++
}
if ($Command -eq 'list') { $chunks | Format-Table -AutoSize | Out-String -Width 200; return }
if (-not $OutDir) { throw 'extract needs <outDir>' }
foreach ($c in $chunks) {
    $safeTag = $c.tag -replace '[^A-Za-z0-9_]', '_'
    $safeName = ($c.name -replace '[\\/:*?"<>|]', '_')
    $dir = Join-Path $OutDir $safeTag
    [void][IO.Directory]::CreateDirectory($dir)
    $path = Join-Path $dir ('{0:d4}_{1}.{2}' -f $c.index, $safeName, $safeTag)
    $fs = [IO.File]::Create($path); try { $fs.Write($b, $c.offset, $c.size) } finally { $fs.Dispose() }
}
"extracted $($chunks.Count) chunks to $OutDir"
