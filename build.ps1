param(
    [switch]$Rebuild
)

$ErrorActionPreference = 'Stop'
$projectRoot = $PSScriptRoot
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
if (-not (Test-Path -LiteralPath $vswhere)) {
    throw 'Visual Studio Installer was not found. Install Visual Studio 2022 Build Tools with C++ support.'
}

$msbuild = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild\**\Bin\MSBuild.exe' |
    Select-Object -First 1
if (-not $msbuild) {
    throw 'MSBuild with the Visual C++ toolchain was not found.'
}

foreach ($relativePath in @(
    '.cache\sdk\foobar2000\SDK\foobar2000.h',
    '.cache\sdk\foobar2000\shared\shared-x64.lib',
    '.deps\nlohmann\json.hpp',
    '.deps\sqlite3\sqlite3.h'
    '.deps\sqlite3\sqlite3.c'
)) {
    if (-not (Test-Path -LiteralPath (Join-Path $projectRoot $relativePath))) {
        throw "Missing build prerequisite: $relativePath. See README.md; extract the complete foobar2000 SDK, including its import libraries."
    }
}

$target = if ($Rebuild) { 'Rebuild' } else { 'Build' }
& $msbuild (Join-Path $projectRoot 'foodeez.vcxproj') "/t:$target" /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
if ($LASTEXITCODE -ne 0) {
    throw "MSBuild failed with exit code $LASTEXITCODE."
}

Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem
$dll = Join-Path $projectRoot 'out\x64\Release\foo_deezer.dll'
$package = Join-Path $projectRoot 'out\foo_deezer.fb2k-component'
$stream = [System.IO.File]::Open($package, [System.IO.FileMode]::Create)
try {
    $archive = [System.IO.Compression.ZipArchive]::new($stream, [System.IO.Compression.ZipArchiveMode]::Create, $true)
    try {
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
            $archive, $dll, 'x64/foo_deezer.dll', [System.IO.Compression.CompressionLevel]::Optimal
        ) | Out-Null
    } finally {
        $archive.Dispose()
    }
} finally {
    $stream.Dispose()
}

Write-Host "Component DLL: $dll"
Write-Host "Installable package: $package"
