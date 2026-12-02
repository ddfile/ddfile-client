[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Archive,
    [Parameter(Mandatory)] [ValidatePattern('^(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})\.(0|[1-9][0-9]{0,5})$')] [string] $Version,
    [ValidateSet('ddnet', 'tclient', 'bestclient')] [string] $Base = 'tclient',
    [string] $LatestDDNet,
    [string] $LatestTClient,
    [string] $LatestBestClient,
    [string] $OutputPath
)

$ErrorActionPreference = 'Stop'
$archivePath = (Resolve-Path -LiteralPath $Archive).Path
if (!$OutputPath) { $OutputPath = Join-Path (Split-Path -Parent $archivePath) 'update.json' }
if ((Get-Item -LiteralPath $archivePath).Length -gt 256MB) { throw 'The update ZIP is too large.' }

$zip = [IO.Compression.ZipFile]::OpenRead($archivePath)
$root = "DDFile-Client-$Version-win64/"
try {
    $seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::OrdinalIgnoreCase)
    $total = 0L
    foreach ($entry in $zip.Entries) {
        $name = $entry.FullName
        $kind = ($entry.ExternalAttributes -shr 16) -band 0xF000
        if (!$name.StartsWith($root, [StringComparison]::Ordinal) -or
            $name -match '[:\\\x00-\x1f]' -or
            $name -match '/(?:\.|\.\.)(?:/|$)' -or
            $kind -notin 0, 0x4000, 0x8000 -or
            !$seen.Add($name.TrimEnd('/'))) {
            throw "Invalid or duplicate entry in update ZIP: $name"
        }
        $total += $entry.Length
        if ($total -gt 512MB) { throw 'The extracted update would be too large.' }
    }
    foreach ($file in @('DDFile-Client.exe', 'data/ddfile/gui_tee.png')) {
        if (!$seen.Contains($root + $file)) { throw "The ZIP is missing $file." }
    }
} finally {
    $zip.Dispose()
}

$upstream = [ordered]@{}
if ($LatestDDNet) { $upstream.ddnet = $LatestDDNet }
if ($LatestTClient) { $upstream.tclient = $LatestTClient }
if ($LatestBestClient) { $upstream.bestclient = $LatestBestClient }
$manifest = [ordered]@{
    schema   = 1
    version  = $Version
    channel  = "$Base/windows-x64"
    sha256   = (Get-FileHash -LiteralPath $archivePath -Algorithm SHA256).Hash.ToLowerInvariant()
    upstream = $upstream
}

$key = [Security.Cryptography.CngKey]::Open('DDFile.Client.Updates.v1')
try {
    $signer = [Security.Cryptography.ECDsaCng]::new($key)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes(($manifest | ConvertTo-Json -Compress))
        $signature = $signer.SignData($bytes, [Security.Cryptography.HashAlgorithmName]::SHA256,
            [Security.Cryptography.DSASignatureFormat]::IeeeP1363FixedFieldConcatenation)
    } finally {
        $signer.Dispose()
    }
} finally {
    $key.Dispose()
}
[ordered]@{
    manifest  = [Convert]::ToBase64String($bytes)
    signature = [Convert]::ToBase64String($signature)
} | ConvertTo-Json -Compress | Set-Content -LiteralPath $OutputPath -Encoding utf8NoBOM
Write-Output "Signed $Version ($Base) at $OutputPath"
