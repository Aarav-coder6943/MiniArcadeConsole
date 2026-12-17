# ---------------------------------------------------------------------------
#  assemble.ps1 - join _parts\p1..p9.txt into the single deliverable sketch
#
#  Usage (from the project folder):
#      powershell -ExecutionPolicy Bypass -File _tools\assemble.ps1
#
#  The output MUST be UTF-8 without a BOM: a BOM makes the Arduino builder
#  report "stray '\357' in program".  Line endings are normalised to CRLF.
# ---------------------------------------------------------------------------
$root = Split-Path -Parent $PSScriptRoot
$parts = Get-ChildItem (Join-Path $root '_parts') -Filter 'p*.txt' |
         Sort-Object Name

$enc = New-Object System.Text.UTF8Encoding($false)

$chunks = @()
foreach ($p in $parts) {
    $text = [System.IO.File]::ReadAllText($p.FullName) -replace "`r`n", "`n"
    $text = $text -replace "`n", "`r`n"
    $chunks += $text.TrimEnd("`r", "`n")
}
$all = ($chunks -join "`r`n") + "`r`n"

$targets = @(
    (Join-Path $root 'MiniArcadeConsole\MiniArcadeConsole.ino'),
    (Join-Path $root 'pio_test\src\MiniArcadeConsole.ino')
)
foreach ($t in $targets) {
    [System.IO.Directory]::CreateDirectory((Split-Path -Parent $t)) | Out-Null
    [System.IO.File]::WriteAllText($t, $all, $enc)
    Write-Host ("wrote {0}  ({1} bytes, {2} lines)" -f $t, `
                (Get-Item $t).Length, ($all -split "`r`n").Count)
}
