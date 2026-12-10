param(
    [string]$OutDir = (Split-Path $PSScriptRoot -Parent)
)

$ErrorActionPreference = "Stop"
$srcDir = Join-Path $PSScriptRoot "src"
if (-not (Test-Path $OutDir)) {
    New-Item -ItemType Directory -Path $OutDir -Force | Out-Null
}
$outDll = Join-Path $OutDir "version.dll"

$sources = @(
    (Join-Path $srcDir "version_proxy.cpp"),
    (Join-Path $srcDir "mod.cpp")
)
$defFile = Join-Path $srcDir "version.def"

Write-Host "Building $outDll ..."
& g++ -std=c++20 -O2 -s -fno-ident "-ffile-prefix-map=$PSScriptRoot=." `
    -shared -static -static-libgcc -static-libstdc++ `
    -I"$srcDir" $sources "$defFile" -o "$outDll" -lbcrypt -lkernel32 -luser32
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }
Write-Host "Built $outDll successfully ($((Get-Item $outDll).Length) bytes)"
