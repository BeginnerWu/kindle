<#
.SYNOPSIS
    Downloads the newest successful "build-kindle" artifact and unpacks it for
    copying to the Kindle.

.DESCRIPTION
    The build runs on GitHub Actions because this machine has no cross
    compiler. This script removes the click-through: it finds the latest green
    run of the current commit (or of main), fetches the artifact archive and
    extracts it into dist\, so that the result can be dropped straight into
    /mnt/us.

    Authentication: GitHub needs a token to download artifacts, even from a
    public repository. If none is passed, the script asks the git credential
    helper (the same token used for `git push`).

.EXAMPLE
    powershell -ExecutionPolicy Bypass -File tools\download-build.ps1

.EXAMPLE
    # A specific commit, and extract somewhere else
    powershell -ExecutionPolicy Bypass -File tools\download-build.ps1 -Sha 2d5a9a0 -Out G:\
#>

param(
    [string]$Repo = "BeginnerWu/kindle",
    [string]$Branch = "main",
    # Commit prefix; empty means "newest successful run on $Branch".
    [string]$Sha = "",
    [string]$Out = "",
    [string]$Token = ""
)

$ErrorActionPreference = "Stop"
$root = Split-Path -Parent $PSScriptRoot
if (-not $Out) { $Out = Join-Path $root "dist" }

function Get-Token {
    param([string]$Explicit)
    if ($Explicit) { return $Explicit }

    $git = @(
        "$env:ProgramFiles\Git\cmd\git.exe",
        "$env:ProgramFiles\Git\bin\git.exe",
        "D:\Program Files\Git\cmd\git.exe"
    ) | Where-Object { Test-Path $_ } | Select-Object -First 1
    if (-not $git) {
        $cmd = Get-Command git -ErrorAction SilentlyContinue
        if ($cmd) { $git = $cmd.Source }
    }
    if (-not $git) { return "" }

    $env:GIT_TERMINAL_PROMPT = "0"
    $cred = "protocol=https`nhost=github.com`n`n" | & $git credential fill 2>$null
    $pass = ($cred | Where-Object { $_ -like "password=*" }) -replace "^password=", ""
    return $pass
}

function Invoke-GitHub {
    param([string]$Uri, [string]$OutFile)
    $headers = @{ "User-Agent" = "lightreader-build-download" ; "Accept" = "application/vnd.github+json" }
    if ($script:Token) { $headers["Authorization"] = "token $script:Token" }
    if ($OutFile) {
        Invoke-WebRequest $Uri -Headers $headers -UseBasicParsing -OutFile $OutFile
    } else {
        Invoke-RestMethod $Uri -Headers $headers
    }
}

$script:Token = Get-Token $Token
if (-not $script:Token) {
    Write-Warning "No GitHub token found; artifact download will probably fail (it needs actions:read)."
}

Write-Host "Looking for a build of $Repo ($Branch)..."
$runs = (Invoke-GitHub "https://api.github.com/repos/$Repo/actions/runs?branch=$Branch&per_page=30").workflow_runs
$run = $runs | Where-Object {
    $_.name -eq "build-kindle" -and $_.status -eq "completed" -and $_.conclusion -eq "success" -and
    ($Sha -eq "" -or $_.head_sha.StartsWith($Sha))
} | Select-Object -First 1

if (-not $run) {
    throw "No successful build-kindle run found. Open https://github.com/$Repo/actions and check the log."
}

$sha8 = $run.head_sha.Substring(0, 8)
Write-Host ("run #{0}  {1}  {2}  {3}" -f $run.run_number, $sha8, $run.created_at, $run.html_url)

$artifacts = (Invoke-GitHub "https://api.github.com/repos/$Repo/actions/runs/$($run.id)/artifacts").artifacts
$artifact = $artifacts | Where-Object { $_.name -eq "lightreader-kindlepw2" } | Select-Object -First 1
if (-not $artifact) {
    throw "Run #$($run.run_number) has no lightreader-kindlepw2 artifact."
}
Write-Host ("artifact: {0} KB" -f [math]::Round($artifact.size_in_bytes / 1024))

$tmp = Join-Path ([IO.Path]::GetTempPath()) ("lr-artifact-" + $sha8)
Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $tmp | Out-Null

$zip = Join-Path $tmp "artifact.zip"
Write-Host "downloading..."
Invoke-GitHub "https://api.github.com/repos/$Repo/actions/artifacts/$($artifact.id)/zip" $zip

Expand-Archive -Path $zip -DestinationPath $tmp -Force
$tarball = Get-ChildItem $tmp -Filter "lightreader-kindlepw2-*.tar.gz" | Select-Object -First 1
if (-not $tarball) {
    throw "The artifact archive did not contain lightreader-kindlepw2-*.tar.gz"
}

# Keep the real config.ini across downloads: artifacts only carry the example,
# and wiping dist\ used to delete the user's credentials with it.
$oldConfig = Join-Path $Out "extensions\lightreader\config.ini"
$keepConfig = $null
if (Test-Path $oldConfig) {
    $keepConfig = [IO.File]::ReadAllBytes($oldConfig)
}

# bsdtar ships with Windows 10+; it handles .tar.gz directly.
Remove-Item -Recurse -Force $Out -ErrorAction SilentlyContinue
New-Item -ItemType Directory -Force $Out | Out-Null
& tar.exe -xzf $tarball.FullName -C $Out
if ($LASTEXITCODE -ne 0) {
    throw "tar.exe failed with exit code $LASTEXITCODE"
}
if ($null -ne $keepConfig) {
    $newConfig = Join-Path $Out "extensions\lightreader\config.ini"
    [IO.File]::WriteAllBytes($newConfig, $keepConfig)
    Write-Host "kept existing config.ini ($($keepConfig.Length) bytes)"
}

Write-Host ""
Write-Host "Ready. Copy the contents of:" -ForegroundColor Green
Write-Host "  $Out"
Write-Host "(extensions\ and, the first time, nothing else) to the root of the Kindle drive,"
Write-Host "so that you end up with /mnt/us/extensions/lightreader/..."
Get-ChildItem $Out -Recurse -File | ForEach-Object {
    "  " + $_.FullName.Substring($Out.Length + 1) + "  (" + $_.Length + " bytes)"
}
