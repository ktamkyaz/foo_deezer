param()
$ErrorActionPreference = 'Stop'
$c = Get-Content (Join-Path $env:TEMP 'ltc_blowfish.c') -Raw

function Get-Constants([string]$text, [string]$anchor) {
    $start = $text.IndexOf($anchor)
    if ($start -lt 0) { throw "anchor not found: $anchor" }
    $end = $text.IndexOf('};', $start)
    $body = $text.Substring($start, $end - $start)
    return @([regex]::Matches($body, '0x([0-9A-Fa-f]{8})') | ForEach-Object { $_.Groups[1].Value.ToLower() })
}

$p = Get-Constants $c 'ORIG_P[16 + 2] ='
$s = Get-Constants $c 'ORIG_S[4][256] ='
if ($p.Count -ne 18) { throw "unexpected P count: $($p.Count)" }
if ($s.Count -ne 1024) { throw "unexpected S count: $($s.Count)" }

$sb = New-Object System.Text.StringBuilder
[void]$sb.AppendLine('// Blowfish P-array and S-boxes: the first 8336 hexadecimal digits of pi.')
[void]$sb.AppendLine('// Public-domain constants, transcribed mechanically from LibTomCrypt (Unlicense).')
[void]$sb.AppendLine('#pragma once')
[void]$sb.AppendLine('#include <array>')
[void]$sb.AppendLine()
[void]$sb.AppendLine('namespace foodeez::crypto {')
[void]$sb.AppendLine()
[void]$sb.AppendLine('inline constexpr uint32_t kBlowfishP[18] = {')
for ($i = 0; $i -lt 18; $i += 4) {
    [void]$sb.AppendLine('    ' + (($p[$i..($i+3)] | ForEach-Object { '0x' + $_ + 'u' }) -join ', ') + ',')
}
[void]$sb.AppendLine('};')
[void]$sb.AppendLine()
[void]$sb.AppendLine('inline constexpr uint32_t kBlowfishS[4][256] = {')
for ($box = 0; $box -lt 4; $box++) {
    [void]$sb.AppendLine('    {')
    for ($i = 0; $i -lt 256; $i += 4) {
        $row = $s[($box * 256 + $i)..($box * 256 + $i + 3)]
        [void]$sb.AppendLine('        ' + (($row | ForEach-Object { '0x' + $_ + 'u' }) -join ', ') + ',')
    }
    [void]$sb.AppendLine('    },')
}
[void]$sb.AppendLine('};')
[void]$sb.AppendLine()
[void]$sb.AppendLine('} // namespace foodeez::crypto')

$target = 'e:\devs\foodeez\src\blowfish_tables.h'
Set-Content -LiteralPath $target -Value $sb.ToString() -Encoding ASCII
Write-Host "wrote $target with P=$($p.Count) S=$($s.Count)"

# MD5 round constants: floor(abs(sin(i + 1)) * 2^32), per RFC 1321.
$md5 = New-Object System.Text.StringBuilder
[void]$md5.AppendLine('#pragma once')
[void]$md5.AppendLine()
[void]$md5.AppendLine('namespace foodeez::crypto {')
[void]$md5.AppendLine()
[void]$md5.AppendLine('inline constexpr uint32_t kMd5RoundConstant[64] = {')
for ($i = 0; $i -lt 64; $i += 4) {
    $row = 0..3 | ForEach-Object {
        '0x{0:x8}u' -f ([uint32][Math]::Floor([Math]::Abs([Math]::Sin($i + $_ + 1)) * 4294967296))
    }
    [void]$md5.AppendLine('    ' + ($row -join ', ') + ',')
}
[void]$md5.AppendLine('};')
[void]$md5.AppendLine()
[void]$md5.AppendLine('inline constexpr int kMd5Shift[64] = {')
[void]$md5.AppendLine('    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,')
[void]$md5.AppendLine('    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,')
[void]$md5.AppendLine('    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,')
[void]$md5.AppendLine('    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,')
[void]$md5.AppendLine('};')
[void]$md5.AppendLine()
[void]$md5.AppendLine('} // namespace foodeez::crypto')
Set-Content -LiteralPath 'e:\devs\foodeez\src\md5_tables.h' -Value $md5.ToString() -Encoding ASCII
Write-Host 'wrote md5 tables'