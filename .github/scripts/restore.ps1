$ErrorActionPreference = 'Stop'
Set-Location "$PSScriptRoot\..\.."

function Get-BuildDependency($Url, $Hash) {
    $file = Join-Path '.cache' ($Url.Split('/')[-1])
    curl.exe --fail --silent --show-error --location --retry 3 --output $file $Url
    if ($LASTEXITCODE -ne 0) { throw "Download failed for $Url" }
    if ((Get-FileHash $file -Algorithm SHA256).Hash -ne $Hash) { throw "Checksum mismatch for $Url" }
    return $file
}

New-Item -ItemType Directory -Force -Path '.cache/sdk', '.deps/sqlite3', '.deps/nlohmann' | Out-Null
$sdk = Get-BuildDependency 'https://www.foobar2000.org/downloads/SDK-2026-10-01.7z' 'D4C55077336FAE81BF8DF0259B5B2748FA45EA84132C656EAD93EB123CBCDC26'
# Windows Server 2022's tar.exe lacks the LZMA codec used by this archive.
& "$env:ProgramFiles\7-Zip\7z.exe" x $sdk '-o.cache/sdk' -y
if ($LASTEXITCODE -ne 0) { throw 'SDK extraction failed' }

$sqlite = Get-BuildDependency 'https://www.sqlite.org/2026/sqlite-amalgamation-3540100.zip' '0A9C8E34352DAD46006AA82836D5383BFF9DC6BC9CE5A60553C05AA30E6AD1F9'
tar.exe -xf $sqlite -C .deps/sqlite3 --strip-components 1
if ($LASTEXITCODE -ne 0) { throw 'SQLite extraction failed' }

$json = Get-BuildDependency 'https://raw.githubusercontent.com/nlohmann/json/v3.12.0/single_include/nlohmann/json.hpp' 'AAF127C04CB31C406E5B04A63F1AE89369FCCDE6D8FA7CDDA1ED4F32DFC5DE63'
Copy-Item $json .deps/nlohmann/json.hpp
