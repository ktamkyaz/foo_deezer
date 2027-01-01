param([Parameter(Mandatory)][string]$Ref)

$ErrorActionPreference = 'Stop'
$component = Get-Content src/component.cpp -Raw
if ($component -cnotmatch 'DECLARE_COMPONENT_VERSION\("Deezer",\s*"(\d+\.\d+\.\d+)"') {
    throw 'Cannot determine the component version'
}
$version = $Matches[1]
if ($Ref -cne 'refs/heads/master' -and $Ref -cne "refs/tags/v$version") {
    throw "Expected master or tag v$version, got $Ref"
}

$sections = (Get-Content CHANGELOG.md -Raw -Encoding UTF8) -split '(?m)^## +'
$notes = @($sections | Where-Object { $_.StartsWith("$version`n") -or $_.StartsWith("$version`r`n") })
if ($notes.Count -ne 1 -or !$notes[0].Substring($version.Length).Trim()) {
    throw "Expected one nonempty changelog section for $version"
}
New-Item -ItemType Directory -Force out | Out-Null
$notes[0].Substring($version.Length).Trim() | Set-Content out/release-notes.md -Encoding UTF8
"tag=v$version" >> $env:GITHUB_OUTPUT
