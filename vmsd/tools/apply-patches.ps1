[CmdletBinding()]
param(
    [string]$Out = ""
)

$ErrorActionPreference = "Stop"

$root = (Resolve-Path "$PSScriptRoot\..").Path
$patchDir = Join-Path $root "patches"

if ([string]::IsNullOrEmpty($Out)) {
    $Out = Join-Path $root "build\vmsd.c"
}

$temp = Join-Path ([System.IO.Path]::GetTempPath()) ("vmsd_" + [guid]::NewGuid().ToString("N"))

New-Item -ItemType Directory -Path $temp | Out-Null
try {
    Copy-Item (Join-Path $patchDir "base.c") (Join-Path $temp "vmsd.c")

    Push-Location $temp
    try {
        foreach ($patch in (Get-ChildItem $patchDir -Filter "*.patch" | Sort-Object Name)) {
            git apply -p1 $patch.FullName
            if ($LASTEXITCODE -ne 0) {
                throw "git apply fallo en $($patch.Name)"
            }
        }
    } finally {
        Pop-Location
    }

    $outDir = Split-Path -Parent $Out
    if ($outDir) {
        New-Item -ItemType Directory -Path $outDir -Force | Out-Null
    }

    Copy-Item (Join-Path $temp "vmsd.c") $Out -Force
    Write-Output "OK -> $Out"
} finally {
    Remove-Item -Recurse -Force $temp
}
