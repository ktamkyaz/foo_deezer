param(
    [switch]$LiveSearch,
    [switch]$LivePlayback
)

$ErrorActionPreference = 'Stop'
& (Join-Path $PSScriptRoot 'build.ps1')
$vswhere = Join-Path ${env:ProgramFiles(x86)} 'Microsoft Visual Studio\Installer\vswhere.exe'
$msbuild = & $vswhere -latest -products '*' -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -find 'MSBuild\**\Bin\MSBuild.exe' |
    Select-Object -First 1
& $msbuild (Join-Path $PSScriptRoot 'tests\component_tests.vcxproj') /p:Configuration=Release /p:Platform=x64 /m /v:minimal /nologo
if ($LASTEXITCODE -ne 0) { throw 'Test build failed.' }
$hostDirectory = Join-Path $env:ProgramFiles 'foobar2000'
if (-not (Test-Path -LiteralPath (Join-Path $hostDirectory 'shared.dll'))) {
    throw 'Tests require a 64-bit foobar2000 installation in Program Files for shared.dll.'
}
$previousPath = $env:PATH
$previousArl = $env:FOODEEZ_TEST_ARL
try {
    $env:PATH = "$hostDirectory;$previousPath"
    $arlPath = Join-Path $PSScriptRoot '.arl'
    $hasArl = Test-Path -LiteralPath $arlPath
    if ($hasArl) {
        $env:FOODEEZ_TEST_ARL = [System.IO.File]::ReadAllText($arlPath).Trim()
    }
    $data = Join-Path $PSScriptRoot ('out\tests\data-' + [guid]::NewGuid().ToString('N'))
    $testArguments = @($data)
    if ($LiveSearch) { $testArguments += '--live-search' }
    if ($LivePlayback) {
        if (-not $hasArl) { throw 'Live playback test requires the local .arl file.' }
        $testArguments += '--live-playback'
    } elseif ($hasArl) {
        $testArguments += '--live-account'
    }
    & (Join-Path $PSScriptRoot 'out\tests\component_tests.exe') @testArguments
    if ($LASTEXITCODE -ne 0) { throw "Component tests failed with exit code $LASTEXITCODE." }
} finally {
    $env:PATH = $previousPath
    $env:FOODEEZ_TEST_ARL = $previousArl
}

