param(
  [switch]$SkipDeploy
)

$ErrorActionPreference = 'Stop'
if (Test-Path 'C:\msys64\ucrt64\bin') {
  $env:PATH = "C:\msys64\ucrt64\bin;$env:PATH"
}
$root = Split-Path -Parent $MyInvocation.MyCommand.Path
$srcDir = Join-Path $root 'src'
$resDir = Join-Path $root 'res'
$outDir = Join-Path $root 'bin'
$deployDir = 'd:\NCMPortable'

$gppCmd = Get-Command 'g++.exe' -ErrorAction SilentlyContinue
$windresCmd = Get-Command 'windres.exe' -ErrorAction SilentlyContinue
$gpp = if ($gppCmd) { $gppCmd.Source } else { 'C:\msys64\ucrt64\bin\g++.exe' }
$windres = if ($windresCmd) { $windresCmd.Source } else { 'C:\msys64\ucrt64\bin\windres.exe' }

New-Item -ItemType Directory -Path $outDir -Force | Out-Null

Write-Output 'Compiling resource files...'
$hookRes = Join-Path $outDir 'hook.res'
$launcherRes = Join-Path $outDir 'launcher.res'
$managerRes = Join-Path $outDir 'manager.res'

Push-Location $root
try {
  & $windres -c 65001 -I $resDir -i (Join-Path $resDir 'hook.rc') -O coff -o $hookRes
  if ($LASTEXITCODE -ne 0) { throw 'windres hook.rc failed' }
  & $windres -c 65001 -I $resDir -i (Join-Path $resDir 'launcher.rc') -O coff -o $launcherRes
  if ($LASTEXITCODE -ne 0) { throw 'windres launcher.rc failed' }
} finally {
  Pop-Location
}

Write-Output 'Building NCMPortableHook.dll (x64)...'
& $gpp -shared -O2 -std=c++17 -DUNICODE -D_UNICODE `
  -static -static-libgcc -static-libstdc++ `
  -I $srcDir `
  (Join-Path $srcDir 'hook.cpp') `
  $hookRes `
  -o (Join-Path $outDir 'NCMPortableHook.dll') `
  -lole32 -lshell32 -lpsapi -luuid -ladvapi32
if ($LASTEXITCODE -ne 0) { throw 'Hook build failed' }

Write-Output 'Building NCMPortable.exe (x64)...'
& $gpp -O2 -std=c++17 -municode -mwindows -DUNICODE -D_UNICODE `
  -static -static-libgcc -static-libstdc++ `
  -I $srcDir `
  (Join-Path $srcDir 'launcher.cpp') `
  $launcherRes `
  -o (Join-Path $outDir 'NCMPortable.exe') `
  -lshell32
if ($LASTEXITCODE -ne 0) { throw 'Launcher build failed' }

Write-Output 'Preparing embedded 7z.exe + 7z.dll...'
$cache = Join-Path (Split-Path -Parent $root) '_downloads\7z2606'
$hashes = @{
  '7z.exe' = 'DC0493429FE28136FCB177A0E77C9875CBB3B0BFF5F2F8EEBA4DF302E98CEF76'
  '7z.dll' = '500DB9EB17F3C21B729BA41DD02ECFE1823DA05028C7E4BA129084CC74CC364E'
}
if (!(Test-Path "$cache\7z.exe") -or !(Test-Path "$cache\7z.dll")) {
  $archive = Join-Path $outDir '7z2606-x64.exe'
  Invoke-WebRequest -UseBasicParsing 'https://github.com/ip7z/7zip/releases/download/26.06/7z2606-x64.exe' -OutFile $archive
  if ((Get-FileHash $archive).Hash -ne '9B697F65ECC2D9B0152F5EE96D72DDE522A7827690349D9307935DACF40F42EC') {
    throw '7-Zip archive checksum mismatch'
  }
  & 'C:\Program Files\7-Zip\7z.exe' e $archive "-o$cache" 7z.exe 7z.dll -y
  if ($LASTEXITCODE -ne 0) { throw '7-Zip extraction failed' }
  Remove-Item -LiteralPath $archive
}
foreach ($name in $hashes.Keys) {
  $dest = Join-Path $outDir $name
  Copy-Item -LiteralPath (Join-Path $cache $name) -Destination $dest -Force
  if ((Get-FileHash $dest).Hash -ne $hashes[$name]) { throw "$name checksum mismatch" }
}

Write-Output 'Compiling res/manager.rc (embedding NCMPortable.exe + NCMPortableHook.dll + 7z)...'
Push-Location $root
try {
  & $windres -c 65001 -I $resDir -i (Join-Path $resDir 'manager.rc') -O coff -o $managerRes
  if ($LASTEXITCODE -ne 0) { throw 'windres manager.rc failed' }
} finally {
  Pop-Location
}

Write-Output 'Building NCMPortableManager.exe (x64 single-file GUI)...'
& $gpp -O2 -std=c++17 -municode -mwindows -DUNICODE -D_UNICODE `
  -static -static-libgcc -static-libstdc++ `
  -I $srcDir `
  (Join-Path $srcDir 'manager.cpp') `
  $managerRes `
  -o (Join-Path $outDir 'NCMPortableManager.exe') `
  -lcomctl32 -lcomdlg32 -lshell32 -lole32 -lwinhttp -lbcrypt -lversion -lgdi32 -lgdiplus -ldwmapi
if ($LASTEXITCODE -ne 0) { throw 'Manager build failed' }

Remove-Item -Path $hookRes,$launcherRes,$managerRes,(Join-Path $outDir '7z.exe'),(Join-Path $outDir '7z.dll') -ErrorAction SilentlyContinue

if (-not $SkipDeploy -and (Test-Path $deployDir)) {
  foreach ($f in @('NCMPortableHook.dll', 'NCMPortable.exe', 'NCMPortableManager.exe')) {
    try {
      Copy-Item -Path (Join-Path $outDir $f) -Destination $deployDir -Force
    } catch {
      Write-Warning "跳过同步 $f（目标文件正被运行中的便携实例占用，退出后重新同步即可）"
    }
  }
}

Get-ChildItem $outDir | Select-Object Name, Length
