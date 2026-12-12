[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $OpeningReference,
    [switch] $ExperimentalOptionalPatches,
    [switch] $ExperimentalCrossPluginReplay,
    [string[]] $ExtraOpeningReferences,
    [string] $OutputPath
)

$ErrorActionPreference = 'Stop'
Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
if (!$OutputPath) {
    $buildName = if ($ExperimentalCrossPluginReplay) { 'ViceCity-TAS-JP-Cross-Plugin-Replay' }
        elseif ($ExperimentalOptionalPatches) { 'ViceCity-TAS-JP-Optional-Patches-Experimental' }
        else { 'ViceCity-TAS-JP' }
    $OutputPath = Join-Path $PSScriptRoot ('build\release\{0}-{1}.zip' -f $buildName, (Get-Date -Format yyyy-MM-dd))
}

if ($ExtraOpeningReferences -and !$ExperimentalOptionalPatches) {
    throw 'Additional opening references require the optional-patches experiment.'
}
if ($ExperimentalCrossPluginReplay -and !$ExperimentalOptionalPatches) {
    throw 'Cross-plugin replay requires the optional-patches experiment.'
}
$references = foreach ($file in ((@($OpeningReference) + $ExtraOpeningReferences) | Where-Object { $_ })) {
    $reference = (Resolve-Path -LiteralPath $file).ProviderPath
    $manifestPath = Join-Path (Split-Path -Parent $reference) 'manifest.json'
    $referenceManifest = Get-Content -LiteralPath $manifestPath -Raw | ConvertFrom-Json
    if (!$referenceManifest.OpeningTest -or $referenceManifest.OpeningSkipFrame -ne 17 -or
        $referenceManifest.PSObject.Properties['OpeningRetakeFrame'] -or
        $referenceManifest.GameFiles.'gta-vc.exe' -ne 'D3415027499D15589A33FEF4ACDE90B940D17FD6D47A5B617D791CC361E5AAF8' -or
        $referenceManifest.FreshTraceSHA256 -ne '37B1DE4F853694EC44B956BA71329C469F1EFE999DEAE327C13C348441FE55F9' -or
        !(Select-String -LiteralPath $reference -Pattern '^playback frames=300 verified=300 expected=300 error=0$' -Quiet)) {
        throw "Choose a verified 300-frame JP opening log with the frame-17 skip. Invalid log: $reference"
    }
    $fixtureManifest = [ordered]@{
        OpeningTest = $true
        OpeningSkipFrame = 17
        FreshTraceSHA256 = $referenceManifest.FreshTraceSHA256
        GameFiles = $referenceManifest.GameFiles
    }
    if ($referenceManifest.PluginFiles) { $fixtureManifest.PluginFiles = $referenceManifest.PluginFiles }
    [pscustomobject]@{ File = $reference; Manifest = $fixtureManifest }
}

$paths = [ordered]@{
    'README.md' = 'SHARING.md'
    'README.zh-CN.md' = 'README.zh-CN.md'
    'launch-jp.ps1' = 'launch-jp.ps1'
    'probe-jp.ps1' = 'probe-jp.ps1'
    'inspect-exe.ps1' = 'inspect-exe.ps1'
    'new-drive-trace.ps1' = 'new-drive-trace.ps1'
    'seek-jp.ps1' = 'seek-jp.ps1'
    'build/tas-launcher.exe' = 'build\tas-launcher.exe'
    'build/tas-launcher.exe.config' = 'build\tas-launcher.exe.config'
    'build/tas-probe.exe' = 'build\tas-probe.exe'
    'build/tas-jp-probe.dll' = 'build\tas-jp-probe.dll'
    'build/tas-inspect.exe' = 'build\tas-inspect.exe'
    'build/tas-compare.exe' = 'build\tas-compare.exe'
}
if ($ExperimentalOptionalPatches) { $paths['OPTIONAL-PATCHES.md'] = 'OPTIONAL-PATCHES.md' }
foreach ($entry in $paths.GetEnumerator()) {
    if (!(Test-Path -LiteralPath (Join-Path $PSScriptRoot $entry.Value) -PathType Leaf)) {
        throw "Missing $($entry.Value). Build the x86 TAS tools before packaging."
    }
}

$output = [IO.Path]::GetFullPath($OutputPath)
if (Test-Path -LiteralPath $output) { throw "Archive already exists at $output." }
$null = New-Item -ItemType Directory -Path (Split-Path -Parent $output) -Force
$temporary = $output + '.' + [guid]::NewGuid().ToString('N') + '.tmp'
try {
    $zip = [IO.Compression.ZipFile]::Open($temporary, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($entry in $paths.GetEnumerator()) {
            $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, (Join-Path $PSScriptRoot $entry.Value), $entry.Key, [IO.Compression.CompressionLevel]::Optimal
            )
        }
        $index = 0
        foreach ($fixture in $references) {
            $fixturePath = if ($index -eq 0) { 'build/opening-reference/' } else { "build/opening-reference-$index/" }
            $null = [IO.Compression.ZipFileExtensions]::CreateEntryFromFile(
                $zip, $fixture.File, ($fixturePath + 'fresh-opening.log'), [IO.Compression.CompressionLevel]::Optimal
            )
            $writer = [IO.StreamWriter]::new($zip.CreateEntry($fixturePath + 'manifest.json').Open(), [Text.UTF8Encoding]::new($false))
            try { $writer.WriteLine(($fixture.Manifest | ConvertTo-Json -Depth 3)) } finally { $writer.Dispose() }
            $index++
        }
        if ($ExperimentalOptionalPatches) {
            $zip.CreateEntry('build/experimental-optional-patches.v1').Open().Dispose()
        }
        if ($ExperimentalCrossPluginReplay) {
            $zip.CreateEntry('build/experimental-cross-plugin-replay.v1').Open().Dispose()
        }
    } finally { $zip.Dispose() }
    [IO.File]::Move($temporary, $output)
} finally {
    if ([IO.File]::Exists($temporary)) { [IO.File]::Delete($temporary) }
}
Get-Item -LiteralPath $output
