param([string]$Tag = '')
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$header = Get-Content -Raw -LiteralPath "$root/res/version_common.h"
if ($header -notmatch 'NCMP_VER_STR\s+"(\d+\.\d+\.\d+\.\d+)"') { throw 'Missing version' }
$version = [version]$Matches[1]
$expected = 'v' + $version.ToString(3)
if ($Tag -and $Tag -cne $expected) { throw "Expected $expected, got $Tag" }
foreach ($name in 'NCMPortable.exe','NCMPortableHook.dll','NCMPortableManager.exe') {
    $info = (Get-Item -LiteralPath "$root/bin/$name").VersionInfo
    if ($info.FileVersion -ne $version.ToString() -or $info.FileVersionRaw -ne $version -or
        $info.ProductVersion -ne $version.ToString() -or $info.ProductVersionRaw -ne $version) {
        throw "Version mismatch in $name"
    }
    Write-Output "$name $version"
}
