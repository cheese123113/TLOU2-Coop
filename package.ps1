# Packages a release zip: dist\TLOU2-Coop-<Version>-test.zip with the release winmm.dll, the default
# tlou2-coop.ini, INSTALL.txt (its first line gets the version) and the GPL-3.0 LICENSE.
# The GPL needs the license and a pointer to the source to ship with the binary; INSTALL.txt
# carries the source link. Zip entries use "/" paths (no Compress-Archive).
#   .\package.ps1 -Version M3.24
param(
    [Parameter(Mandatory = $true)][string]$Version
)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression
Add-Type -AssemblyName System.IO.Compression.FileSystem

$root  = $PSScriptRoot
$dll   = Join-Path $root "build-ninja-release\bin\winmm.dll"
$ini   = Join-Path $root "dist\tlou2-coop.ini"
$guide = Join-Path $root "dist\INSTALL.txt"
$lic   = Join-Path $root "LICENSE"
foreach ($f in @($dll, $ini, $guide, $lic)) { if (-not (Test-Path $f)) { throw "Missing $f" } }

# the version baked into the DLL (src/coop/version.hpp) must be the one being packaged
$verHpp = Get-Content (Join-Path $root "src\coop\version.hpp") -Raw
if ($verHpp -notmatch 'kName = "([^"]+)"') { throw "No kName in src/coop/version.hpp" }
if ($Matches[1] -ne $Version) { throw "src/coop/version.hpp says $($Matches[1]), not $Version - bump it and rebuild." }
# the updater compares kMajor.kMinor, not the name (M3.135 / M3.136 shipped with 134 and offered themselves as an update)
if ($verHpp -notmatch 'kMajor = (\d+)') { throw "No kMajor in src/coop/version.hpp" }
$num = "M" + $Matches[1]
if ($verHpp -notmatch 'kMinor = (\d+)') { throw "No kMinor in src/coop/version.hpp" }
$num += "." + $Matches[1]
if ($num -ne $Version) { throw "kMajor.kMinor in src/coop/version.hpp says $num, not $Version - bump it and rebuild." }

$zip = Join-Path $root ("dist\TLOU2-Coop-" + $Version + "-test.zip")
if (Test-Path $zip) { throw "$zip already exists - pick a new version." }

# INSTALL.txt with this version in its first line
$lines = [System.IO.File]::ReadAllLines($guide)
$lines[0] = "TLOU2 Campaign Co-op - test build ($Version)"
$guideText = ($lines -join "`r`n") + "`r`n"

$fs = [System.IO.File]::Open($zip, [System.IO.FileMode]::CreateNew)
try {
    $archive = New-Object System.IO.Compression.ZipArchive($fs, [System.IO.Compression.ZipArchiveMode]::Create)
    try {
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $dll, "winmm.dll") | Out-Null
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $ini, "tlou2-coop.ini") | Out-Null
        [System.IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $lic, "LICENSE.txt") | Out-Null
        $entry = $archive.CreateEntry("INSTALL.txt")
        $w = New-Object System.IO.StreamWriter($entry.Open(), (New-Object System.Text.UTF8Encoding($false)))
        $w.Write($guideText); $w.Dispose()
    } finally { $archive.Dispose() }
} finally { $fs.Dispose() }
Write-Host "Packaged $zip"
