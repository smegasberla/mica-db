<#
.SYNOPSIS
    Removes the MicaDB installation created by install.ps1 (inside WSL).

.DESCRIPTION
    MicaDB is a POSIX library, so on Windows it lives inside WSL; this script
    runs the POSIX uninstaller there.

.EXAMPLE
    irm https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/uninstall.ps1 | iex

.EXAMPLE
    .\uninstall.ps1 -Prefix '$HOME/.local' -Distro Ubuntu
#>
[CmdletBinding()]
param(
    [string]$Prefix = "/usr/local",
    [string]$Ref    = "master",
    [string]$Distro = ""
)

$ErrorActionPreference = "Stop"

$Repo = "smegasberla/mica-db"
$Url  = "https://raw.githubusercontent.com/$Repo/$Ref/scripts/uninstall.sh"

function Fail([string]$message) {
    Write-Error $message
    exit 1
}

if (-not (Get-Command wsl.exe -ErrorAction SilentlyContinue)) {
    Fail @"
MicaDB needs a POSIX environment, so on Windows it is installed inside WSL.
WSL was not found: nothing to uninstall.
"@
}

$command  = "curl -fsSL '$Url' | sh -s -- --prefix '$Prefix'"
$wslArgs  = @()
if ($Distro) { $wslArgs += @("-d", $Distro) }
$wslArgs += @("bash", "-lc", $command)

Write-Host "==> removing MicaDB from WSL"
& wsl.exe @wslArgs
if ($LASTEXITCODE -ne 0) {
    Fail "the uninstaller inside WSL failed with exit code $LASTEXITCODE"
}
Write-Host "==> done."
