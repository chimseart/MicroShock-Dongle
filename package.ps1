# Builds the release and zips it: dist\MicroShock-Dongle-<version>-win64.zip, a MicroShock-Dongle folder with the
# program, Slint's DLL, the helper and its driver tool, Intel's firmware, and the licences.
# Run: powershell -ExecutionPolicy Bypass -File package.ps1 [-Version v0.1] [-Cmake <cmake.exe>]
param(
	[string]$Version = 'v0.1',
	[string]$Cmake = 'cmake'
)
$ErrorActionPreference = 'Stop'
$here = Split-Path -Parent $MyInvocation.MyCommand.Path
$build = Join-Path $here 'build-release'

& $Cmake -S $here -B $build -G 'Visual Studio 17 2022' -A x64 "-DJSM_DONGLE_STACK_DIR=$here/helper" "-DPLUGIN_DIR=$here/src/plugin"
if ($LASTEXITCODE) { throw 'configure failed' }
& $Cmake --build $build --config Release --target MicroShockDongle
if ($LASTEXITCODE) { throw 'build failed' }

$stage = Join-Path $here 'dist\MicroShock-Dongle'
Remove-Item -Recurse -Force $stage -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $stage | Out-Null
$release = Join-Path $build 'Release'
Copy-Item (Join-Path $release 'MicroShockDongle.exe'), (Join-Path $release 'slint_cpp.dll'), (Join-Path $release 'GeistMono-OFL.txt') $stage
Copy-Item -Recurse (Join-Path $release 'plugins') $stage
Copy-Item (Join-Path $here 'LICENSE.md'), (Join-Path $here 'README.md') $stage

$zip = Join-Path $here "dist\MicroShock-Dongle-$Version-win64.zip"
Remove-Item -Force $zip -ErrorAction SilentlyContinue
Compress-Archive -Path $stage -DestinationPath $zip
Get-ChildItem -Recurse $stage | Where-Object { -not $_.PSIsContainer } | ForEach-Object { $_.FullName.Substring($stage.Length + 1) }
"wrote $zip"
