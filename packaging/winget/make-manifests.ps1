# Writes the winget manifests for a WSM release (package id awakcon1234.WSM), ready to submit to
# https://github.com/microsoft/winget-pkgs (for example with `wingetcreate submit <folder>`).
# Run after the release's WSM-Setup-<version>.exe is uploaded to GitHub:
#
#   .\make-manifests.ps1 -Version 0.2.5 -Installer ..\..\dist\WSM-Setup-0.2.5.exe
#
# The SHA-256 is taken from the local file, which must be the exact file attached to the release.
param(
    [Parameter(Mandatory = $true)][string]$Version,
    [Parameter(Mandatory = $true)][string]$Installer,
    [string]$OutDir = (Join-Path $PSScriptRoot "manifests")
)
$ErrorActionPreference = 'Stop'
if ($Version -notmatch '^[0-9]+(\.[0-9]+){1,3}$') { throw 'Use a plain version such as 0.2.5' }
$sha = (Get-FileHash -Algorithm SHA256 -LiteralPath $Installer).Hash.ToUpperInvariant()
$id = 'awakcon1234.WSM'
$url = "https://github.com/awakcon1234/wsm/releases/download/v$Version/WSM-Setup-$Version.exe"
$dir = Join-Path $OutDir "m\awakcon1234\WSM\$Version"
New-Item -ItemType Directory -Force -Path $dir | Out-Null

@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.version.1.6.0.schema.json
PackageIdentifier: $id
PackageVersion: $Version
DefaultLocale: en-US
ManifestType: version
ManifestVersion: 1.6.0
"@ | Set-Content -Encoding utf8 (Join-Path $dir "$id.yaml")

@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.installer.1.6.0.schema.json
PackageIdentifier: $id
PackageVersion: $Version
Platform:
- Windows.Desktop
MinimumOSVersion: 10.0.19044.0
InstallerType: inno
Scope: user
InstallModes:
- interactive
- silent
- silentWithProgress
InstallerSwitches:
  Silent: /VERYSILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1
  SilentWithProgress: /SILENT /SUPPRESSMSGBOXES /NORESTART /UPGRADE=1
UpgradeBehavior: install
ProductCode: '{FC777B63-3C0A-4B29-9E05-817D50AA8BA9}_is1'
Installers:
- Architecture: x64
  InstallerUrl: $url
  InstallerSha256: $sha
ManifestType: installer
ManifestVersion: 1.6.0
"@ | Set-Content -Encoding utf8 (Join-Path $dir "$id.installer.yaml")

@"
# yaml-language-server: `$schema=https://aka.ms/winget-manifest.defaultLocale.1.6.0.schema.json
PackageIdentifier: $id
PackageVersion: $Version
PackageLocale: en-US
Publisher: awakcon1234
PublisherUrl: https://github.com/awakcon1234
PackageName: WSM
PackageUrl: https://github.com/awakcon1234/wsm
License: Proprietary
ShortDescription: Windows Subsystem for macOS - run macOS apps in their own windows on Windows.
Description: WSM manages a virtualized macOS runtime in the background and shows Mac apps in their own Windows windows, with Start menu shortcuts, clipboard sharing and access to Windows drives.
Tags:
- macos
- virtualization
- wsl
ReleaseNotesUrl: https://github.com/awakcon1234/wsm/releases/tag/v$Version
ManifestType: defaultLocale
ManifestVersion: 1.6.0
"@ | Set-Content -Encoding utf8 (Join-Path $dir "$id.locale.en-US.yaml")

Write-Host "winget manifests written to $dir (SHA-256 $sha)"
