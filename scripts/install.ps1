<#
.SYNOPSIS
    Installs MicaDB on Windows.

.DESCRIPTION
    MicaDB is a POSIX library: it uses pthreads, pread/pwrite, flock, fsync
    and /dev/urandom, so there is no native Windows build.  This script
    builds and installs it inside a WSL distribution, which is where you
    compile and run the programs that use it.

.EXAMPLE
    irm https://raw.githubusercontent.com/smegasberla/mica-db/master/scripts/install.ps1 | iex

.EXAMPLE
    .\install.ps1 -Prefix '$HOME/.local' -Ref master -Distro Ubuntu
#>
[CmdletBinding()]
param(
    [string]$Prefix = "/usr/local",
    [string]$Ref    = "master",
    [string]$Distro = "",
    [switch]$Keep
)

$ErrorActionPreference = "Stop"

$Repo = "smegasberla/mica-db"
$Url  = "https://raw.githubusercontent.com/$Repo/$Ref/scripts/install.sh"

function Fail([string]$message) {
    Write-Error $message
    exit 1
}

if (-not (Get-Command wsl.exe -ErrorAction SilentlyContinue)) {
    Fail @"
MicaDB needs a POSIX environment.  On Windows that means WSL:

    wsl --install

then run this script again.
"@
}

$distros = @(wsl.exe -l -q 2>$null |
    ForEach-Object { "$_".Trim() } |
    Where-Object { $_ -and ($_ -notmatch '^[\x00-\x1F]+$') })

if ($distros.Count -eq 0) {
    Fail "WSL is installed but no distribution is set up.  Run 'wsl --install' and create one first."
}

$keepFlag = if ($Keep) { " --keep" } else { "" }
$command  = "curl -fsSL '$Url' | sh -s -- --prefix '$Prefix' --ref '$Ref'$keepFlag"

$wslArgs = @()
if ($Distro) { $wslArgs += @("-d", $Distro) }
$wslArgs += @("bash", "-lc", $command)

Write-Host "==> installing MicaDB inside WSL ($($distros -join ', '))"
& wsl.exe @wslArgs
if ($LASTEXITCODE -ne 0) {
    Fail "the installer inside WSL failed with exit code $LASTEXITCODE"
}

Write-Host "==> done.  Compile inside WSL with:"
Write-Host "    cc app.c -I$Prefix/include -L$Prefix/lib -lmica -lpthread"
