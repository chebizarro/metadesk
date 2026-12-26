[CmdletBinding()]
param(
    [Parameter(Mandatory)][string]$Stage,
    [Parameter(Mandatory)][string]$Output,
    [string]$Wix = 'wix',
    [string]$Python = 'python',
    [switch]$Sign,
    [string]$CertificateThumbprint,
    [string]$TimestampUrl,
    [string]$SignTool = 'signtool'
)
$ErrorActionPreference = 'Stop'
if (Test-Path $Output) { throw 'Output directory must be new' }
$Stage = (Resolve-Path $Stage).Path
$Output = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Output)
if ($Output.StartsWith($Stage.TrimEnd('\') + '\', [StringComparison]::OrdinalIgnoreCase)) { throw 'Output must be outside stage' }
foreach ($required in 'metadesk-host.exe','metadesk-client.exe','LICENSE','THIRD_PARTY_NOTICES.md','LGPL-SOURCE-OFFER.md','ffmpeg-corresponding-source.tar.gz','runtime-manifest.json','cacert.pem','licenses/cacert-MPL-2.0.txt','source-inputs.json','licenses/nostrc-LICENSE','licenses/lwip-COPYING','licenses/fips-upstream-LICENSE','licenses/libvterm-LICENSE') {
    if (!(Test-Path (Join-Path $Stage $required) -PathType Leaf)) { throw "Incomplete stage: $required" }
}
$manifestPath = Join-Path $Stage 'runtime-manifest.json'
$manifest = Get-Content $manifestPath -Raw | ConvertFrom-Json
if (!$manifest.ca_bundle.sha256 -or
    (Get-FileHash (Join-Path $Stage 'cacert.pem') -Algorithm SHA256).Hash.ToLowerInvariant() -ne $manifest.ca_bundle.sha256) {
    throw 'Uninventoried or modified CA bundle'
}
$lockPath = Join-Path $PSScriptRoot 'sources.lock.json'
if ((Get-FileHash (Join-Path $Stage 'source-inputs.json')).Hash -ne (Get-FileHash $lockPath).Hash) {
    throw 'Staged sources do not match the producer source lock'
}
$lock = Get-Content $lockPath -Raw | ConvertFrom-Json
$node = $manifest.embedded_fips_node
if ($node.linkage -cne 'static' -or $node.library -cne 'libmetadesk-0.dll' -or
    !$manifest.files.'libmetadesk-0.dll' -or $node.source.url -cne $lock.nostrc.url -or
    $node.source.commit -cne $lock.nostrc.commit -or $node.source.tree -cne $lock.nostrc.tree) {
    throw 'Missing embedded FIPS node or mismatch with the locked nostrc source'
}
# stage.py's strip-proof record: libmetadesk's linker map defined
# fips_node_create from libfipsnode-static, and it imports no node DLL.
$nodeProof = $node.link_proof
if (!$nodeProof -or $nodeProof.link_map_sha256 -cnotmatch '^[0-9a-f]{64}$' -or
    $node.archive_sha256 -cnotmatch '^[0-9a-f]{64}$' -or !$nodeProof.defining_object -or
    @($nodeProof.objects) -cnotcontains $nodeProof.defining_object -or
    @($manifest.files.'libmetadesk-0.dll'.imports | Where-Object { $_ -match 'fipsnode' }).Count) {
    throw 'Missing static embedded FIPS node link proof for libmetadesk-0.dll'
}
$vterm = $manifest.static_libraries.libvterm
if ($vterm.linkage -cne 'static' -or $vterm.license_path -cne 'licenses/libvterm-LICENSE' -or
    $vterm.source.url -cne $lock.libvterm.url -or $vterm.source.sha256 -cne $lock.libvterm.sha256) {
    throw 'Missing static libvterm receipt or mismatch with the locked archive'
}
# stage.py's strip-proof record: each executable's linker map defined vterm_new
# from libvterm.a, and its inventoried imports name no libvterm DLL.
foreach ($exe in 'metadesk-host.exe','metadesk-client.exe') {
    $proof = $vterm.link_proof.$exe
    if (!$proof -or $proof.link_map_sha256 -cnotmatch '^[0-9a-f]{64}$' -or
        @($proof.libvterm_objects) -cnotcontains 'vterm.o' -or
        @($manifest.files.$exe.imports | Where-Object { $_ -match 'vterm' }).Count) {
        throw "Missing static libvterm link proof for $exe"
    }
}
$nodePatch = '0001-nip11-use-windows-ca.patch'
$nodePatchPath = "sources/nostrc/$nodePatch"
$nodePatchHash = (Get-FileHash (Join-Path $PSScriptRoot "patches/$nodePatch")).Hash
if ($node.source_patch.path -cne $nodePatchPath -or $node.source_patch.sha256 -ne $nodePatchHash -or
    (Get-FileHash (Join-Path $Stage $nodePatchPath)).Hash -ne $nodePatchHash) {
    throw 'Missing or modified nostrc NIP-11 CA source patch'
}
$glibSource = @($lock.'glib2-recipe'.git_blob_sha1.PSObject.Properties.Name) +
    @('glib-2.90.1.tar.xz','7e69f88480a4bf8d9653efd0310c4c25390a0c8b.patch')
foreach ($name in $glibSource) {
    $relative = "sources/glib2/$name"
    $entry = $manifest.glib_source_files.PSObject.Properties[$relative]
    if (!$entry -or (Get-FileHash (Join-Path $Stage $relative)).Hash -ne $entry.Value) {
        throw "Uninventoried or modified GLib source: $relative"
    }
}
$peFiles = @(Get-ChildItem $Stage -File -Recurse | Where-Object { $_.Extension -in '.exe','.dll' })
if ($peFiles.Count -ne @($manifest.files.PSObject.Properties).Count) { throw 'PE inventory count mismatch' }
foreach ($pe in $peFiles) {
    $relative = $pe.FullName.Substring($Stage.Length + 1)
    $entry = $manifest.files.PSObject.Properties[$relative.ToLowerInvariant()]
    if (!$entry -or (Get-FileHash $pe.FullName -Algorithm SHA256).Hash.ToLowerInvariant() -ne $entry.Value.sha256) { throw "Uninventoried or modified PE: $relative" }
}
# Read the version from the verified payload; there is no MSI version override.
$hostVersion = & "$Stage\metadesk-host.exe" --version
if ($LASTEXITCODE -or $hostVersion -cnotmatch '^metadesk-host ([0-9A-Za-z.-]+)$') { throw 'Cannot read staged host version' }
$Version = $Matches[1]
$MsiVersion = & $Python "$PSScriptRoot\msi_version.py" $Version
if ($LASTEXITCODE) { throw 'Unsupported Windows release version' }
New-Item -ItemType Directory $Output | Out-Null
if ($Sign) {
    if (!$CertificateThumbprint -or !$TimestampUrl) { throw 'Signing requires certificate thumbprint and RFC3161 timestamp URL' }
    # Sign the shipped PE files first; the manifest records the final payload hashes.
    Get-ChildItem $Stage -File | Where-Object { $_.Extension -in '.exe','.dll' } | ForEach-Object {
        & $SignTool sign /sha1 $CertificateThumbprint /s My /fd SHA256 /tr $TimestampUrl /td SHA256 $_.FullName
        if ($LASTEXITCODE) { throw "PE signing failed: $($_.Name)" }
    }
    $manifestPath = Join-Path $Stage 'runtime-manifest.json'
    $manifest = Get-Content $manifestPath -Raw | ConvertFrom-Json
    $manifest.files.PSObject.Properties | ForEach-Object {
        $_.Value.sha256 = (Get-FileHash (Join-Path $Stage $_.Name) -Algorithm SHA256).Hash.ToLowerInvariant()
    }
    $manifest | ConvertTo-Json -Depth 20 | Set-Content $manifestPath -Encoding UTF8
}
& $Python "$PSScriptRoot\harvest.py" $Stage "$Output\Payload.wxs"
if ($LASTEXITCODE) { throw 'Harvest failed' }
& $Wix build -arch arm64 -d "Version=$MsiVersion" -d "ReleaseVersion=$Version" "$PSScriptRoot\Metadesk.wxs" "$Output\Payload.wxs" -o "$Output\metadesk-$Version-arm64.msi"
if ($LASTEXITCODE) { throw 'WiX build failed' }
$msi = "$Output\metadesk-$Version-arm64.msi"
& $Wix msi validate $msi *> "$Output\msi-validation.log"
if ($LASTEXITCODE) { throw "MSI ICE validation failed; see $Output\msi-validation.log" }
Write-Host 'MSI ICE validation passed; validation warnings retained in output log.'
if ($Sign) {
    & $SignTool sign /sha1 $CertificateThumbprint /s My /fd SHA256 /tr $TimestampUrl /td SHA256 $msi
    if ($LASTEXITCODE) { throw 'MSI signing failed' }
    & $SignTool verify /pa /all /v $msi
    if ($LASTEXITCODE) { throw 'MSI signature verification failed' }
} else {
    Write-Host 'DRY RUN: unsigned payload and MSI; no signing store accessed.'
}
Get-FileHash $msi -Algorithm SHA256
