[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Msi,
    [Parameter(Mandatory)][uri]$InstallerUrl,
    [Parameter(Mandatory)][string]$Output
)
$ErrorActionPreference = 'Stop'
if ($InstallerUrl.Scheme -ne 'https') { throw 'HTTPS installer URL required' }
$Msi = (Resolve-Path $Msi).Path
$installer = New-Object -ComObject WindowsInstaller.Installer
$db = $installer.OpenDatabase($Msi, 0)
function Get-MsiProperty([string]$Name) {
    $view = $db.OpenView("SELECT ``Value`` FROM ``Property`` WHERE ``Property``='$Name'")
    try {
        [void]$view.Execute()
        $record = $view.Fetch()
        if (!$record) { throw "Missing MSI property: $Name" }
        $record.StringData(1)
    } finally { [void]$view.Close() }
}
$productCode = Get-MsiProperty 'ProductCode'
$releaseVersion = Get-MsiProperty 'METADESK_RELEASE_VERSION'
$Version = Get-MsiProperty 'ProductVersion'
if ($Version -eq '0.0.0') { throw 'Development MSIs are not for winget distribution' }
if ($Version -cnotmatch '^[0-9]+\.[0-9]+\.[0-9]+$') { throw 'Invalid MSI ProductVersion' }
$hash = (Get-FileHash $Msi -Algorithm SHA256).Hash
New-Item -ItemType Directory -Force $Output | Out-Null
$Output = (Resolve-Path $Output).Path
$utf8 = New-Object System.Text.UTF8Encoding($false)
$header = "PackageIdentifier: ChrisDaley.Metadesk`nPackageVersion: $Version"
$content = @"
$header
DefaultLocale: en-US
ManifestType: version
ManifestVersion: 1.6.0
"@
[IO.File]::WriteAllText((Join-Path $Output 'ChrisDaley.Metadesk.yaml'), $content.Replace("`r`n","`n").TrimEnd() + "`n", $utf8)
$content = @"
$header
PackageLocale: en-US
Publisher: Chris Daley
PackageName: Metadesk
License: MIT
ShortDescription: Nostr-native remote desktop host and client
ReleaseNotes: Metadesk $releaseVersion
ManifestType: defaultLocale
ManifestVersion: 1.6.0
"@
[IO.File]::WriteAllText((Join-Path $Output 'ChrisDaley.Metadesk.locale.en-US.yaml'), $content.Replace("`r`n","`n").TrimEnd() + "`n", $utf8)
$content = @"
$header
InstallerType: wix
Scope: user
MinimumOSVersion: 10.0.22000.0
UpgradeBehavior: install
Commands:
- metadesk-host
- metadesk-client
Installers:
- Architecture: arm64
  InstallerUrl: $($InstallerUrl.AbsoluteUri)
  InstallerSha256: $hash
  ProductCode: '$productCode'
ManifestType: installer
ManifestVersion: 1.6.0
"@
[IO.File]::WriteAllText((Join-Path $Output 'ChrisDaley.Metadesk.installer.yaml'), $content.Replace("`r`n","`n").TrimEnd() + "`n", $utf8)
