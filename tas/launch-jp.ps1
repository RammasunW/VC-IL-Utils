[CmdletBinding()]
param(
    [string] $GameDirectory = 'E:\GTAVCjpcopy',
    [string] $SavestateDirectory = 'E:\GTA Vice City Savestates',
    [switch] $SavestateWindowed,
    [switch] $DiskCheckpointLoads,
    [ValidateSet('Default', 'Framed', 'Borderless')][string] $GameWindowStyle = 'Default',
    [ValidateRange(-32768, 32767)][int] $GameWindowX,
    [ValidateRange(-32768, 32767)][int] $GameWindowY,
    [switch] $Control,
    [switch] $PrepareOnly,
    [switch] $ResultJson,
    [switch] $CheckpointRng,
    [switch] $DriveTest,
    [switch] $RetailReplayTest,
    [string] $FromRun,
    [switch] $FreshTest,
    [switch] $FixedMenu,
    [switch] $OpeningTest,
    [string] $OpeningTrace,
    [string] $OpeningClockLog,
    [ValidateRange(0, 1000)] [int] $OpeningRetakeFrame,
    [ValidateRange(1, 300)] [int] $OpeningSkipFrame,
    [switch] $RecordMovie,
    [string] $ResumeCheckpoint,
    [switch] $PreciseMouse,
    [switch] $LockCursorWhileStepping,
    [string] $Movie,
    [ValidateRange(1, 1000)]
    [int] $BatchFrames,
    [ValidateRange(1, 100000)]
    [int] $NativeDialogueFrom,
    [string] $ClockTrace,
    [string] $Draft,
    [string] $ControlTrace,
    [ValidateRange(1, 100000)]
    [int] $PreviewFrame,
    [switch] $PreviewWithoutBlur,
    [switch] $PreviewWithoutFade,
    [switch] $Retake,
    [switch] $TraceMission,
    [switch] $ConstantRng,
    [switch] $NoRestore,
    [switch] $NoDonorRestore,
    [switch] $TraceScriptCommands,
    [switch] $MissionAudioClock,
    [ValidateRange(1, 100000)]
    [int] $TraceRngFrame,
    [switch] $TraceRngMismatch,
    [ValidateRange(1, 1000)]
    [int] $TraceStreamingFrame,
    [ValidateRange(1, 1000)]
    [int] $SampleStreamingFrame,
    [ValidateRange(1, 1000)]
    [int] $TraceStreamingCountdown,
    [ValidateCount(1, 2)]
    [ValidateRange(1, 1000)]
    [int[]] $TraceStreamingGate,
    [ValidateRange(1, 1000)]
    [int] $TraceStreamingIO,
    [switch] $AllowUserSettingsChange,
    [switch] $AllowPluginChanges
)

$ErrorActionPreference = 'Stop'
if ($ResultJson) { [Console]::OutputEncoding = [Text.UTF8Encoding]::new($false) }
$experimentalPatches = Test-Path -LiteralPath (Join-Path $PSScriptRoot 'build\experimental-optional-patches.v1') -PathType Leaf
$crossPluginReplay = Test-Path -LiteralPath (Join-Path $PSScriptRoot 'build\experimental-cross-plugin-replay.v1') -PathType Leaf
$patchFiles = @('d3d8.dll', 'ddraw.dll', 'SpeedrunSilentPatchVC.asi', 'SpeedrunSilentPatchVC.ini')
$positionGameWindow = $PSBoundParameters.ContainsKey('GameWindowX')
if ($positionGameWindow -ne $PSBoundParameters.ContainsKey('GameWindowY')) {
    throw 'Specify both -GameWindowX and -GameWindowY to place the game window.'
}
$customGameWindow = $positionGameWindow -or $GameWindowStyle -ne 'Default'

function Get-PluginFiles([string] $Root, $TrackedGameFiles) {
    # Keep discovery in sync with the desktop opening reference selector.
    $binaryExtensions = @('.asi', '.dll', '.cxx')
    $configExtensions = @('.ini', '.cfg', '.json', '.toml', '.xml', '.yaml', '.yml')
    $rootFiles = @(Get-ChildItem -LiteralPath $Root -File -Force)
    $binaryNames = @($rootFiles | Where-Object Extension -in $binaryExtensions | ForEach-Object BaseName)
    $files = @($rootFiles | Where-Object {
        $_.Extension -in $binaryExtensions -or $_.Name -in 'global.ini', 'wndmode.ini' -or
        ($_.Extension -in $configExtensions -and $_.BaseName -in $binaryNames)
    })
    foreach ($folder in 'scripts', 'plugins', 'update', 'modloader') {
        $path = Join-Path $Root $folder
        if (Test-Path -LiteralPath $path -PathType Container) {
            $files += @(Get-ChildItem -LiteralPath $path -File -Recurse -Force | Where-Object {
                $_.Extension -in $binaryExtensions -or $_.Extension -in $configExtensions
            })
        }
    }
    $hashes = [ordered]@{}
    $relativeOffset = $Root.TrimEnd('\', '/').Length + 1
    foreach ($file in ($files | Sort-Object FullName)) {
        $relative = $file.FullName.Substring($relativeOffset)
        if (!$TrackedGameFiles.Contains($relative)) {
            $hashes[$relative] = (Get-FileHash -LiteralPath $file.FullName).Hash
        }
    }
    return $hashes
}

function Get-PluginDifferences($Recorded, $Installed) {
    $recordedNames = if ($Recorded) { @($Recorded.PSObject.Properties.Name) }
    foreach ($name in (@($recordedNames) + @($Installed.Keys) | Sort-Object -Unique)) {
        $recordedHash = if ($Recorded) { $Recorded.$name }
        if ($recordedHash -ne $Installed[$name]) { $name }
    }
}

function Read-MissionClockClip([string] $Path) {
    $file = [IO.BinaryReader]::new([IO.File]::OpenRead($Path))
    try {
        $ascii = [Text.Encoding]::ASCII
        if ($ascii.GetString($file.ReadBytes(4)) -cne 'RIFF') { throw "Expected a RIFF clip at $Path" }
        $riffEnd = 8L + $file.ReadUInt32()
        if ($ascii.GetString($file.ReadBytes(4)) -cne 'WAVE' -or $riffEnd -gt $file.BaseStream.Length) {
            throw "Invalid WAVE header at $Path"
        }
        $samples = $rate = $channels = $format = $waveData = $blockAlign = $bits = 0
        while ($file.BaseStream.Position + 8 -le $riffEnd) {
            $chunk = $ascii.GetString($file.ReadBytes(4))
            $size = $file.ReadUInt32()
            $end = $file.BaseStream.Position + [long]$size + ($size % 2)
            if ($end -gt $riffEnd) { throw "Invalid WAVE chunk at $Path" }
            if ($chunk -ceq 'fmt ' -and $size -ge 16) {
                $format = $file.ReadUInt16()
                $channels = $file.ReadUInt16()
                $rate = $file.ReadUInt32()
                $null = $file.ReadUInt32()
                $blockAlign = $file.ReadUInt16()
                $bits = $file.ReadUInt16()
            } elseif ($chunk -ceq 'fact' -and $size -ge 4) {
                $samples = $file.ReadUInt32()
            } elseif ($chunk -ceq 'data') {
                $waveData = $size
            }
            $file.BaseStream.Position = $end
        }
        if ($format -eq 1 -and $bits -in 8, 16 -and $blockAlign -eq $bits / 8 -and $waveData % $blockAlign -eq 0) {
            $samples = $waveData / $blockAlign
        } elseif ($format -ne 0x11) {
            throw "Expected PCM or IMA ADPCM mission audio at $Path"
        }
        if ($channels -ne 1 -or !$samples -or !$rate -or !$waveData) {
            throw "Invalid mono mission audio sample count at $Path"
        }
        return [pscustomobject]@{
            Frames = [int][Math]::Ceiling(30.0 * $samples / $rate)
            SHA256 = (Get-FileHash -LiteralPath $Path).Hash
        }
    } finally {
        $file.Dispose()
    }
}

function Get-JpMissionAudioFiles([string] $Executable) {
    # The fingerprint is checked before reading these two tables in the JP .data section.
    $bytes = [IO.File]::ReadAllBytes($Executable)
    $dataDelta = 0x681000 - 0x27EC00
    $labels = 0x6AD580 - $dataDelta
    $files = 0x69AFA8 - $dataDelta
    $encoding = [Text.Encoding]::ASCII
    $result = [ordered]@{}
    for ($i = 0; $i -lt 1121; $i++) {
        $label = [BitConverter]::ToUInt32($bytes, $labels + 8 * $i) - $dataDelta
        $id = [BitConverter]::ToUInt32($bytes, $labels + 8 * $i + 4)
        if ($label -lt 0x27EC00 -or $label + 9 -gt 0x2DA800 -or $id -lt 103 -or $id -gt 1223) {
            throw 'Invalid JP mission audio table.'
        }
        $name = $encoding.GetString($bytes, $label, 9).Split([char]0)[0].ToLowerInvariant()
        $path = $encoding.GetString($bytes, $files + 25 * $id, 25).Split([char]0)[0]
        if ($name -cnotmatch '^[a-z0-9_]{1,8}$' -or $path -notmatch '^AUDIO\\[A-Z0-9_]{1,14}\.WAV$' -or
            $result.Contains($name)) {
            throw "Invalid JP mission audio entry $name ($id)."
        }
        $result.Add($name, $path)
    }
    return $result
}

$controller = $null
$controlReady = $false
$openingRetake = $PSBoundParameters.ContainsKey('OpeningRetakeFrame')
if ($openingRetake -and (!$OpeningTest -or !$OpeningClockLog)) {
    throw 'An opening retake requires -OpeningTest and a verified -OpeningClockLog.'
}
if (($OpeningTrace -or $OpeningSkipFrame -or $OpeningClockLog) -and !$OpeningTest) {
    throw 'Opening input and clock options require -OpeningTest.'
}
if ($OpeningTrace -and $OpeningSkipFrame) {
    throw 'Use either a custom opening trace or a single opening skip frame.'
}
if ($OpeningTest) {
    $FreshTest = [switch]$true
    $FixedMenu = [switch]$true
}
if ($Control -and $PrepareOnly) {
    throw 'Use -Control for a live session or -PrepareOnly for staging.'
}
$sourceRun = $null
if ($Movie -and (!$FromRun -or $Movie -notin 'movie.vctas', 'branch.vctas')) {
    throw 'Use -FromRun and choose movie.vctas or branch.vctas.'
}
if ($BatchFrames -and (!$Movie -or $Draft -or ($PreviewFrame -and !$Retake) -or $ClockTrace -or
    ($TraceRngFrame -and !$Retake) -or $TraceStreamingFrame -or $SampleStreamingFrame -or
    $TraceStreamingCountdown -or $TraceStreamingGate -or $TraceStreamingIO)) {
    throw 'Use -BatchFrames with a saved movie replay. Use -TraceMission for mission diagnostics.'
}
if ($NativeDialogueFrom -and (!$Movie -or !$BatchFrames -or $PreviewFrame -or $Retake -or $MissionAudioClock)) {
    throw 'Use -NativeDialogueFrom with a saved movie and -BatchFrames for a continuous dialogue measurement.'
}
if ($ClockTrace) {
    if (!$Movie) { throw 'Use -ClockTrace with -FromRun and -Movie.' }
    $ClockTrace = (Resolve-Path -LiteralPath $ClockTrace).ProviderPath
    if (!(Test-Path -LiteralPath $ClockTrace -PathType Leaf)) {
        throw 'Choose a completed drive log for -ClockTrace.'
    }
}
if ($Draft) {
    if ($Movie -or [IO.Path]::GetExtension($Draft) -ne '.vctdraft') {
        throw 'Choose a .vctdraft file with -Draft alone.'
    }
    $Draft = (Resolve-Path -LiteralPath $Draft).ProviderPath
    if (!$FromRun) { $FromRun = Split-Path -LiteralPath $Draft }
}
if ($ControlTrace) {
    if (!$Movie -or !$Retake) {
        throw 'Use -ControlTrace with -Movie and -Retake to blind-replay the extracted controls after the checkpoint.'
    }
    $ControlTrace = (Resolve-Path -LiteralPath $ControlTrace).ProviderPath
    if (!(Test-Path -LiteralPath $ControlTrace -PathType Leaf)) {
        throw 'Choose a control trace TSV for -ControlTrace.'
    }
}
if ($ConstantRng -and ($RetailReplayTest -or $OpeningTest)) {
    throw 'Use -ConstantRng only for live play, a manual recording, or a checkpoint retake. It reseeds the game RNG, so it cannot be combined with the retail-replay test or the opening test.'
}
if ($ConstantRng -and ($Movie -or $Draft)) {
    Write-Warning 'Constant RNG reseeds the game generator, so recorded RNG digests will mismatch on replay. Use this only to probe determinism, not to verify a movie.'
}
if ($PreviewFrame -and !$Draft -and !$Movie) {
    throw 'Use -PreviewFrame with -Draft or with a timed -Movie replay.'
}
if ($PreviewFrame -gt 1000 -and (!$BatchFrames -or !$Retake)) {
    throw 'Use -Retake with -BatchFrames to preview beyond frame 1000.'
}
if ($PreviewWithoutBlur -and (!$PreviewFrame -or !$Movie)) {
    throw 'Use -PreviewWithoutBlur with -Movie and -PreviewFrame.'
}
if ($PreviewWithoutFade -and ($Draft -or $DriveTest -or (!$RecordMovie -and !$Movie -and !$openingRetake))) {
    throw 'Use -PreviewWithoutFade with a manual recording, saved movie, or NoSSU opening retake.'
}
if ($Retake -and (!$Movie -or !$PreviewFrame -or $PreviewFrame -ge 100000 -or $PreviewWithoutBlur -or $ClockTrace)) {
    throw 'Use -Retake with recorded timing and mission audio. Choose a preview frame that leaves room to record.'
}
if ($TraceMission -and !$openingRetake -and (!$Movie -and (!$RecordMovie -or $DriveTest))) {
    throw 'Use -TraceMission with -Movie or a manual -RecordMovie session.'
}
if (($RecordMovie -or $openingRetake) -and !$DriveTest -and !$PSBoundParameters.ContainsKey('MissionAudioClock')) {
    $MissionAudioClock = [switch]$true
}
if ($MissionAudioClock -and !$Retake -and !$openingRetake -and (!$RecordMovie -or $DriveTest -or $Movie -or $Draft)) {
    throw 'Use -MissionAudioClock with -Retake or a manual -RecordMovie session.'
}
$replayMovie = $Movie -or $Draft
if ($TraceRngMismatch -and (!$RecordMovie -or $DriveTest -or $TraceRngFrame)) {
    throw 'Use -TraceRngMismatch with manual -RecordMovie. Choose either -TraceRngMismatch or -TraceRngFrame.'
}
if ($TraceRngFrame -and ((!$replayMovie -and (!$RecordMovie -or $DriveTest)) -or
    ($PreviewFrame -and !$Retake -and $TraceRngFrame -gt $PreviewFrame))) {
    throw 'Choose an RNG trace frame in a manual recording, movie replay or draft replay.'
}
if ($TraceStreamingFrame -and (!$replayMovie -or ($PreviewFrame -and $TraceStreamingFrame -gt $PreviewFrame))) {
    throw 'Choose a streaming trace frame within a -Movie or -Draft replay.'
}
if ($SampleStreamingFrame -and (!$replayMovie -or $TraceStreamingFrame -or ($PreviewFrame -and $SampleStreamingFrame -gt $PreviewFrame))) {
    throw 'Choose a single streaming sample within a -Movie or -Draft replay.'
}
if ($TraceStreamingCountdown -and (!$replayMovie -or $TraceStreamingFrame -or $SampleStreamingFrame -or
    ($PreviewFrame -and $TraceStreamingCountdown -gt $PreviewFrame))) {
    throw 'Choose a streaming countdown target within a -Movie or -Draft replay.'
}
if ($TraceStreamingGate -and (!$replayMovie -or $TraceStreamingFrame -or $SampleStreamingFrame -or
    $TraceStreamingCountdown -or ($PreviewFrame -and ($TraceStreamingGate -gt $PreviewFrame)))) {
    throw 'Choose one or two streaming gate frames within a -Movie or -Draft replay.'
}
if ($TraceStreamingIO -and (!$replayMovie -or ($PreviewFrame -and $TraceStreamingIO -gt $PreviewFrame))) {
    throw 'Choose a streaming I/O trace endpoint within a -Movie or -Draft replay.'
}
if ($AllowUserSettingsChange -and !$replayMovie) {
    throw 'Use -AllowUserSettingsChange with -Movie or -Draft.'
}
if ($AllowPluginChanges -and (!$crossPluginReplay -or !$Movie -or $Retake -or $PreviewFrame)) {
    throw 'Use -AllowPluginChanges for playback of a saved movie in the cross-plugin experiment.'
}
if ($PreciseMouse -and (!$RecordMovie -or $DriveTest)) {
    throw 'Use -PreciseMouse with -RecordMovie for manual recording.'
}
if ($RecordMovie) {
    if ($FromRun -or $FreshTest) {
        throw 'Record a movie in its own checkpoint session.'
    }
    $Control = [switch](!$PrepareOnly)
    $CheckpointRng = [switch]$true
}
if ($ResumeCheckpoint -and (!$RecordMovie -or $DriveTest -or $replayMovie)) {
    throw 'Use -ResumeCheckpoint with -RecordMovie and the .v1 file beside an archived TAS snapshot.'
}
if ($RetailReplayTest) {
    if ($RecordMovie -or $DriveTest -or $FreshTest -or $replayMovie) {
        throw 'Use -RetailReplayTest with a fresh checkpoint or a prior retail test run.'
    }
    $Control = [switch](!$PrepareOnly)
    $CheckpointRng = [switch]$true
}
if ($FixedMenu -and !$FreshTest) {
    throw 'Use -FixedMenu with -FreshTest.'
}
if ($FreshTest) {
    if ($FromRun -or $CheckpointRng -or $DriveTest) {
        throw 'Use -FreshTest for the run that starts from New Game.'
    }
    $Control = [switch](!$PrepareOnly)
    if ($openingRetake) { $CheckpointRng = [switch]$true }
}
if ($FromRun) {
    $sourceRun = (Resolve-Path -LiteralPath $FromRun).ProviderPath
    $requiredFiles = @('manifest.json', 'savestates\slot01.sast', 'checkpoint.v1')
    if ($replayMovie) {
        $requiredFiles += 'movie-configuration.json'
        if ($Movie) { $requiredFiles += $Movie }
    } elseif ($RetailReplayTest) {
        $requiredFiles += 'retail-replay-test.v1'
    } else {
        $requiredFiles += 'drive.tsv'
    }
    $missing = @($requiredFiles | Where-Object { !(Test-Path -LiteralPath (Join-Path $sourceRun $_) -PathType Leaf) })
    if ($missing.Count) {
        throw "This run has no complete saved recording at $sourceRun. Missing $($missing -join ', '). Use the RunDirectory from a completed export."
    }
    $sourceManifest = Get-Content -LiteralPath (Join-Path $sourceRun 'manifest.json') -Raw | ConvertFrom-Json
    if ($RetailReplayTest -and (!$sourceManifest.RetailReplayTest -or
        (Get-Content -LiteralPath (Join-Path $sourceRun 'retail-replay-test.v1') -Raw).Trim() -cne 'VCTASJP-RETAIL-TEST1')) {
        throw 'Choose a source run from the 53-update retail replay test.'
    }
    if ($replayMovie) {
        $sourceConfiguration = Join-Path $sourceRun 'movie-configuration.json'
        $sourceConfigurationHash = (Get-FileHash -LiteralPath $sourceConfiguration).Hash
        if ($sourceConfigurationHash -ne $sourceManifest.MovieConfigurationSHA256) {
            throw 'The saved movie configuration does not match the source run manifest.'
        }
    }
    $Control = [switch](!$PrepareOnly)
    $CheckpointRng = [switch]$true
    $DriveTest = [switch](!$replayMovie -and !$RetailReplayTest)
}
if ($CheckpointRng -and !$Control -and !$sourceRun -and !$RecordMovie -and !$RetailReplayTest -and !$openingRetake) {
    throw 'Use -CheckpointRng with -Control.'
}
if ($DriveTest -and !$Control -and !$sourceRun -and !$RecordMovie) {
    throw 'Use -DriveTest with -Control.'
}
if ($customGameWindow -and !$PrepareOnly) { $Control = [switch]$true }
if ($Control) {
    if (Get-Process -Name 'gta-vc' -ErrorAction SilentlyContinue) {
        throw 'Close the running Vice City session before starting a new controlled session.'
    }
    foreach ($name in 'tas-probe.exe', 'tas-jp-probe.dll') {
        if (!(Test-Path -LiteralPath (Join-Path $PSScriptRoot "build\$name") -PathType Leaf)) {
            throw 'Build the x86 TAS probe before launching the interactive session.'
        }
    }
}
$game = (Resolve-Path -LiteralPath (Join-Path $GameDirectory 'gta-vc.exe')).ProviderPath
$fingerprint = & (Join-Path $PSScriptRoot 'inspect-exe.ps1') -Path $game
if ($fingerprint.Target -ne 'JP Capcom 2004 reference image') {
    throw "Unsupported executable: $game ($($fingerprint.SHA256))"
}
$gameRoot = Split-Path -LiteralPath $game
$gameFiles = [ordered]@{}
foreach ($name in (@('gta-vc.exe') + $patchFiles + @('Mss32.dll', 'data\main.scm'))) {
    $path = Join-Path $gameRoot $name
    if ($experimentalPatches -and $name -in $patchFiles -and !(Test-Path -LiteralPath $path -PathType Leaf)) {
        continue
    }
    $gameFiles[$name] = (Get-FileHash -LiteralPath $path).Hash
}
$pluginFiles = if ($experimentalPatches) { Get-PluginFiles $gameRoot $gameFiles } else { [ordered]@{} }
$hasSpeedrunSilentPatch = $gameFiles.Contains('SpeedrunSilentPatchVC.asi') -or
    [bool]($pluginFiles.Keys | Where-Object { [IO.Path]::GetFileName($_) -eq 'SpeedrunSilentPatchVC.asi' } | Select-Object -First 1)
$patchDifferences = @(
    if ($experimentalPatches -and $sourceRun) {
        foreach ($name in $patchFiles) {
            if ($sourceManifest.GameFiles.$name -ne $gameFiles[$name]) { $name }
        }
    }
)
$pluginDifferences = @(if ($sourceRun) { Get-PluginDifferences $sourceManifest.PluginFiles $pluginFiles })
$sourcePluginDifferences = $patchDifferences + $pluginDifferences
if ($sourcePluginDifferences.Count) {
    if (!$AllowPluginChanges) {
        if ($patchDifferences.Count) {
            throw "The imported run has a different graphics or patch configuration for $($patchDifferences[0])."
        }
        throw "The imported run has a different plugin configuration for $($pluginDifferences[0]). Use the recording's plugin setup."
    }
    Write-Warning "Trying the recording with different plugin files: $($sourcePluginDifferences -join ', '). Frame verification still applies."
}

$userSettings = [ordered]@{}
$settingsChanged = @()
$settingsRoot = Join-Path ([Environment]::GetFolderPath('MyDocuments')) 'GTA Vice City User Files'
foreach ($name in 'gta_vc.set', 'SpeedrunSilentPatchVC.WindowedMode.ini') {
    $path = Join-Path $settingsRoot $name
    if (Test-Path -LiteralPath $path -PathType Leaf) {
        $userSettings[$name] = (Get-FileHash -LiteralPath $path).Hash
    }
    # SSP saves desktop position separately from the gameplay and graphics settings in gta_vc.set.
    if ($sourceRun -and $name -eq 'gta_vc.set' -and $sourceManifest.UserSettings.$name -ne $userSettings[$name]) {
        $settingsChanged += $name
    }
}
if ($settingsChanged.Count) {
    $settingsMessage = "User settings differ from the source run for $($settingsChanged -join ', '). Keep the original game resolution."
    if ($replayMovie -and !$AllowUserSettingsChange) {
        throw "$settingsMessage Use -AllowUserSettingsChange to try replay with the current settings."
    }
    Write-Warning $settingsMessage
}

# Each run keeps its own launcher log and snapshots in the ignored build tree.
$runDirectory = Join-Path $PSScriptRoot ('build\jp-' + [guid]::NewGuid().ToString('N'))
$null = New-Item -ItemType Directory -Path $runDirectory
$launcherName = 'GTAVC-Savestates.exe'
foreach ($name in $launcherName, 'savestate.dll') {
    Copy-Item -LiteralPath (Join-Path $SavestateDirectory $name) -Destination $runDirectory
}

$launcherConfig = Get-Content -LiteralPath (Join-Path $SavestateDirectory 'savestate.ini') -Raw
foreach ($setting in 'Game', 'Folder', 'Windowed') {
    if ([regex]::Matches($launcherConfig, "(?m)^$setting=[^\r\n]*").Count -ne 1) {
        throw "Expected exactly one $setting setting in savestate.ini."
    }
}
$launcherConfig = [regex]::Replace($launcherConfig, '(?m)^Game=[^\r\n]*', { "Game=$game" })
$launcherConfig = $launcherConfig -creplace '(?m)^Folder=[^\r\n]*', 'Folder='
$windowed = [int] $SavestateWindowed.IsPresent
$sspWindowed = $false
if ($customGameWindow) {
    $sspIni = Join-Path $gameRoot 'SpeedrunSilentPatchVC.ini'
    $sspWindowed = $hasSpeedrunSilentPatch -and $gameFiles.Contains('ddraw.dll') -and
        $gameFiles.Contains('SpeedrunSilentPatchVC.ini') -and
        (Select-String -LiteralPath $sspIni -Pattern '^\s*WindowedMode\s*=\s*(?:1|2|Framed|Borderless)\s*(?:[;#].*)?$' -Quiet)
}
if (!$PSBoundParameters.ContainsKey('SavestateWindowed')) {
    if ($experimentalPatches -and !$hasSpeedrunSilentPatch) { $windowed = 1 }
    if ($customGameWindow) { $windowed = [int](!$sspWindowed) }
}
$launcherConfig = $launcherConfig -creplace '(?m)^Windowed=[^\r\n]*', "Windowed=$windowed"
$stagedProviderIni = Join-Path $runDirectory 'savestate.ini'
Set-Content -LiteralPath $stagedProviderIni -Value $launcherConfig -Encoding Ascii

$manifest = [ordered]@{
    Game = $game
    CheckpointRng = $CheckpointRng.IsPresent
    GameFiles = $gameFiles
    UserSettings = $userSettings
    SavestateFiles = [ordered]@{}
    SavestateWindowed = [bool]$windowed
}
if ($experimentalPatches) {
    $manifest.ExperimentalOptionalPatches = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'confine-cursor.v1') -Value 'VCTASJP-CURSOR1' -Encoding Ascii
    $manifest.ConfineCursor = $true
}
if ($LockCursorWhileStepping) {
    Set-Content -LiteralPath (Join-Path $runDirectory 'lock-step-cursor.v1') -Value 'VCTASJP-CURSOR1' -Encoding Ascii
    $manifest.LockCursorWhileStepping = $true
}
if ($customGameWindow) {
    $style = @{ Default = 0; Framed = 1; Borderless = 2 }[$GameWindowStyle]
    $windowOptions = 'VCTASJP-WINDOW1 {0} {1} {2} {3} {4}' -f $style, [int]$positionGameWindow, $GameWindowX, $GameWindowY, [int]$sspWindowed
    Set-Content -LiteralPath (Join-Path $runDirectory 'game-window.v1') -Value $windowOptions -Encoding Ascii
    $manifest.GameWindowStyle = $GameWindowStyle
    if ($positionGameWindow) { $manifest.GameWindowPosition = @{ X = $GameWindowX; Y = $GameWindowY } }
}
if ($pluginFiles.Count) { $manifest.PluginFiles = $pluginFiles }
if ($sourcePluginDifferences.Count) { $manifest.SourcePluginDifferences = $sourcePluginDifferences }
if ($PreciseMouse) { $manifest.PreciseMouse = $true }
if ($RetailReplayTest) {
    $manifest.RetailReplayTest = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'retail-replay-test.v1') -Value 'VCTASJP-RETAIL-TEST1' -Encoding Ascii
}
$driveTrace = $null
if ($FreshTest) {
    $driveTrace = Join-Path $runDirectory 'fresh.tsv'
    if ($OpeningTrace) {
        Copy-Item -LiteralPath (Resolve-Path -LiteralPath $OpeningTrace) -Destination $driveTrace
    } else {
        & (Join-Path $PSScriptRoot 'new-drive-trace.ps1') -Neutral -Opening:$OpeningTest -OpeningSkipFrame $OpeningSkipFrame |
            Set-Content -LiteralPath $driveTrace -Encoding Ascii
    }
    $manifest.FreshTraceSHA256 = (Get-FileHash -LiteralPath $driveTrace).Hash
    if ($OpeningClockLog) {
        $clockLog = (Resolve-Path -LiteralPath $OpeningClockLog).ProviderPath
        $clockManifest = Get-Content -LiteralPath (Join-Path (Split-Path -Parent $clockLog) 'manifest.json') -Raw |
            ConvertFrom-Json
        $clockGameMatches = if ($clockManifest.GameFiles.'gta-vc.exe') {
            $clockManifest.GameFiles.'gta-vc.exe' -eq $fingerprint.SHA256
        } else {
            $clockManifest.Game -eq $game
        }
        if (!$clockManifest.OpeningTest -or !$clockGameMatches -or
            $clockManifest.FreshTraceSHA256 -ne $manifest.FreshTraceSHA256) {
            throw 'The opening clock log requires the same JP executable and opening input trace.'
        }
        if ($experimentalPatches) {
            foreach ($name in $patchFiles) {
                if ($clockManifest.GameFiles.$name -ne $manifest.GameFiles[$name]) {
                    throw "The opening clock log was captured with a different graphics or patch configuration for $name."
                }
            }
            $pluginDifference = Get-PluginDifferences $clockManifest.PluginFiles $pluginFiles | Select-Object -First 1
            if ($pluginDifference) {
                throw "The opening clock log was captured with a different plugin configuration for $pluginDifference."
            }
        }
        $stagedClock = Join-Path $runDirectory 'opening-clock.log'
        Copy-Item -LiteralPath $clockLog -Destination $stagedClock
        $manifest.OpeningClockSHA256 = (Get-FileHash -LiteralPath $stagedClock).Hash
    }
    $manifest.FixedMenu = $FixedMenu.IsPresent
    $manifest.OpeningTest = $OpeningTest.IsPresent
    if ($openingRetake) { $manifest.OpeningRetakeFrame = $OpeningRetakeFrame }
    if ($OpeningSkipFrame) { $manifest.OpeningSkipFrame = $OpeningSkipFrame }
} elseif ($DriveTest -and !$sourceRun) {
    $driveTrace = Join-Path $runDirectory 'drive.tsv'
    & (Join-Path $PSScriptRoot 'new-drive-trace.ps1') | Set-Content -LiteralPath $driveTrace -Encoding Ascii
    $manifest.DriveTraceSHA256 = (Get-FileHash -LiteralPath $driveTrace).Hash
}
$priorClockAssets = if ($sourceRun) { $sourceManifest.MissionAudioClockAssets }
if ($MissionAudioClock -or $priorClockAssets) {
    $retailClips = Get-JpMissionAudioFiles $game
    $clockAssets = [ordered]@{}
    $clipNames = [ordered]@{}
    if ($priorClockAssets) {
        foreach ($property in $priorClockAssets.PSObject.Properties) {
            if ($property.Name -cnotmatch '^[a-z0-9_]{1,8}$') {
                throw 'Invalid mission audio name in the source run manifest.'
            }
            $clipNames[$property.Name] = $true
        }
    }
    if ($MissionAudioClock) {
        foreach ($clip in $retailClips.Keys) { $clipNames[$clip] = $true }
    }
    $assetsByPath = @{}
    foreach ($clip in $clipNames.Keys) {
        $file = $retailClips[$clip]
        if (!$file) { throw "Unknown mission audio label in the source run manifest: $clip" }
        if (!$assetsByPath.ContainsKey($file)) {
            $assetsByPath[$file] = Read-MissionClockClip (Join-Path $gameRoot $file)
        }
        $asset = $assetsByPath[$file]
        $prior = if ($priorClockAssets) { $priorClockAssets.PSObject.Properties[$clip] }
        if ($prior -and $prior.Value.SHA256 -ne $asset.SHA256) {
            throw "The saved run used a different mission audio file for $clip ($file)."
        }
        $clockAssets[$clip] = $asset
    }
    $manifest.MissionAudioClockAssets = $clockAssets
    if ($MissionAudioClock) {
        # First positive retail script poll at 30 Hz for each measured JP WAV.
        $measuredFinishFrames = @{
            '98788BBB2C8B6074CF96734AC67705F0C54B5CC75EEBB131C2C8339218887593' = 57
            'E85D54B7C28FB4102E0B65FB24384A5084C8FF7993DED16C5ABE32C582B4B360' = 57
            'D66C102ED958137B45428C7D7903D87088A2DB44550D809574B3FCE8F4A5A2C9' = 101 # mob_11a
            'A451BF0E1DDD88037EDE68051F01CDF342D99FDB8E124D6F11ABD11EF1C62680' = 43  # mob_11b
            '949172FE57451ED89D2756B24007616BD93C32E759F118994EC4E29D6098AA0A' = 146 # mob_11c
            'A863467CDE9BDAC0221ACD184807AB5813621427476A7B5AB08947C528B00868' = 40  # mob_11d
            '79E0347A983BABEEFDD482473B027DFB302C38C069E061FA5942877849B714FE' = 184 # mob_11e
            '111DB0DBA46597EFC25649C171FBD3CBFCD79D8E0E026EE623C95684C80D7EAE' = 33  # mob_11f
        }
        $finishFrames = [ordered]@{}
        foreach ($clip in $clockAssets.Keys) {
            $asset = $clockAssets[$clip]
            $measured = $measuredFinishFrames[$asset.SHA256]
            $finishFrames[$clip] = if ($measured) { $measured } else { $asset.Frames + 1 }
        }
        $manifest.MissionAudioClockFinishFrames = $finishFrames
        $marker = @('VCTASJP-MISSION-CLOCK4 {0}' -f $finishFrames.Count)
        $marker += foreach ($clip in $finishFrames.Keys) { '{0} {1}' -f $clip, $finishFrames[$clip] }
        Set-Content -LiteralPath (Join-Path $runDirectory 'mission-audio-clock.v1') -Value $marker -Encoding Ascii
    }
}
foreach ($name in $launcherName, 'savestate.dll', 'savestate.ini') {
    $manifest.SavestateFiles[$name] = (Get-FileHash -LiteralPath (Join-Path $runDirectory $name)).Hash
}
if ($sourceRun) {
    if ($crossPluginReplay -and $Movie -and $sourceManifest.Game -and $sourceManifest.Game -ne $game) {
        Set-Content -LiteralPath (Join-Path $runDirectory 'rebase-checkpoint-directory.v1') -Value 'VCTASJP-DIR1' -Encoding Ascii
        $manifest.RebaseCheckpointDirectory = $true
    }
    $presentationPluginsChanged = $sourcePluginDifferences | Where-Object {
        [IO.Path]::GetFileName($_) -in 'ddraw.dll', 'SpeedrunSilentPatchVC.asi'
    } | Select-Object -First 1
    $tryOtherWindowMode = ($replayMovie -and $experimentalPatches -and !$hasSpeedrunSilentPatch -and $windowed -eq 1) -or
        ($AllowPluginChanges -and $presentationPluginsChanged) -or ($replayMovie -and $customGameWindow)
    foreach ($category in 'GameFiles', 'SavestateFiles') {
        foreach ($entry in $manifest[$category].GetEnumerator()) {
            if ($AllowPluginChanges -and $category -eq 'GameFiles' -and $entry.Key -in $patchDifferences) { continue }
            $sourceProperty = $sourceManifest.$category.PSObject.Properties[$entry.Key]
            if ($category -eq 'SavestateFiles' -and $entry.Key -eq 'savestate.ini' -and
                $sourceProperty -and $sourceProperty.Value -ne $entry.Value -and
                $sourceManifest.Game -and ($sourceManifest.Game -cne $game -or $tryOtherWindowMode)) {
                $stagedIni = [IO.File]::ReadAllText((Join-Path $runDirectory 'savestate.ini'), [Text.Encoding]::ASCII)
                $sourceIni = [regex]::Replace($stagedIni, '(?m)^Game=[^\r\n]*', { "Game=$($sourceManifest.Game)" })
                $hasher = [Security.Cryptography.SHA256]::Create()
                try {
                    $sourceIniHash = [BitConverter]::ToString($hasher.ComputeHash([Text.Encoding]::ASCII.GetBytes($sourceIni))).Replace('-', '')
                    if ($sourceIniHash -eq $sourceProperty.Value) { continue }
                    if ($tryOtherWindowMode) {
                        # Accept the other presentation mode if all other provider settings match.
                        $sourceIni = $sourceIni -creplace '(?m)^Windowed=[01](?=\r?$)', "Windowed=$(1 - $windowed)"
                        $sourceIniHash = [BitConverter]::ToString($hasher.ComputeHash([Text.Encoding]::ASCII.GetBytes($sourceIni))).Replace('-', '')
                        if ($sourceIniHash -eq $sourceProperty.Value) {
                            $manifest.SourceSavestateWindowModeDiffers = $true
                            continue
                        }
                    }
                } finally { $hasher.Dispose() }
            }
            if (!$sourceProperty -or $sourceProperty.Value -ne $entry.Value) {
                throw "The imported run used a different file for $($entry.Key)."
            }
        }
    }
    $sourceSlot = Join-Path $sourceRun 'savestates\slot01.sast'
    $sourceCheckpoint = Join-Path $sourceRun 'checkpoint.v1'
    $slotHash = (Get-FileHash -LiteralPath $sourceSlot).Hash
    $metadata = (Get-Content -LiteralPath $sourceCheckpoint -Raw).Trim() -split '\s+'
    $legacyCheckpoint = $metadata.Count -eq 13 -and $metadata[0] -ceq 'VCTASC01'
    $streamingCheckpoint = (($metadata.Count -eq 14 -and $metadata[0] -ceq 'VCTASC02') -or
        ($metadata.Count -eq 21 -and $metadata[0] -ceq 'VCTASC03')) -and
        $metadata[13] -match '^[0-9a-f]{8}$'
    if ((!$legacyCheckpoint -and !$streamingCheckpoint) -or $metadata[1] -ne $slotHash) {
        throw 'The imported checkpoint metadata does not match slot 1.'
    }
    $slots = Join-Path $runDirectory 'savestates'
    $null = New-Item -ItemType Directory -Path $slots
    Copy-Item -LiteralPath $sourceSlot -Destination (Join-Path $slots 'slot01.sast')
    Copy-Item -LiteralPath $sourceCheckpoint -Destination (Join-Path $runDirectory 'checkpoint-import.v1')
    if ($replayMovie) {
        $sourceMovie = if ($Draft) { $Draft } else { Join-Path $sourceRun $Movie }
        $stagedMovie = Join-Path $runDirectory 'movie-input.vctas'
        Copy-Item -LiteralPath $sourceMovie -Destination $stagedMovie
        $sourceClips = Join-Path $sourceRun 'retail-clips'
        if (Test-Path -LiteralPath $sourceClips -PathType Container) {
            $clips = @(Get-ChildItem -LiteralPath $sourceClips -File | Where-Object {
                $_.Name -cmatch '^[0-9a-f]{16}\.rep$' -and $_.Length -gt 0 -and $_.Length -le 4MB
            })
            if ($clips.Count) {
                $stagedClips = New-Item -ItemType Directory -Path (Join-Path $runDirectory 'retail-clips')
                foreach ($clip in $clips) {
                    $destination = Join-Path $stagedClips.FullName $clip.Name
                    try { New-Item -ItemType HardLink -Path $destination -Target $clip.FullName -ErrorAction Stop | Out-Null }
                    catch { Copy-Item -LiteralPath $clip.FullName -Destination $destination }
                }
            }
        }
        if ($Draft) {
            $manifest.Draft = $Draft
            $manifest.PreviewFrame = $PreviewFrame
            $draftOptions = 'VCTASJD1 {0} {1}' -f $PreviewFrame, $sourceConfigurationHash
            Set-Content -LiteralPath (Join-Path $runDirectory 'draft-options.v1') -Value $draftOptions -Encoding Ascii
            if (!$PreviewFrame) {
                Copy-Item -LiteralPath $sourceCheckpoint -Destination (Join-Path $runDirectory 'checkpoint.v1')
            }
        } else {
            $manifest.Movie = $Movie
        }
        if ($ControlTrace) {
            $stagedControlTrace = Join-Path $runDirectory 'control-trace.tsv'
            Copy-Item -LiteralPath $ControlTrace -Destination $stagedControlTrace
            $manifest.ControlTraceSHA256 = (Get-FileHash -LiteralPath $stagedControlTrace).Hash
        }
        $manifest.MovieSHA256 = (Get-FileHash -LiteralPath $stagedMovie).Hash
        if ($BatchFrames) {
            $manifest.BatchFrames = $BatchFrames
            Set-Content -LiteralPath (Join-Path $runDirectory 'batch-frames.v1') -Value $BatchFrames -Encoding Ascii
        }
        if ($NativeDialogueFrom) {
            $manifest.NativeDialogueFrom = $NativeDialogueFrom
            Set-Content -LiteralPath (Join-Path $runDirectory 'native-dialogue-frame.v1') -Value $NativeDialogueFrom -Encoding Ascii
        }
        if ($ClockTrace) {
            $stagedClock = Join-Path $runDirectory 'clock-trace.log'
            Copy-Item -LiteralPath $ClockTrace -Destination $stagedClock
            $manifest.ClockTraceSHA256 = (Get-FileHash -LiteralPath $stagedClock).Hash
        }
        if ($PreviewFrame -and $Movie) {
            $manifest.PreviewFrame = $PreviewFrame
            Set-Content -LiteralPath (Join-Path $runDirectory 'clock-preview-frame.v1') -Value $PreviewFrame -Encoding Ascii
        }
        if ($PreviewWithoutBlur) {
            $manifest.PreviewWithoutBlur = $true
            Set-Content -LiteralPath (Join-Path $runDirectory 'preview-without-blur.v1') -Value 'VCTASJP-PREVIEW-BLUR1' -Encoding Ascii
        }
        if ($Retake) {
            $manifest.Retake = $true
            Copy-Item -LiteralPath $sourceCheckpoint -Destination (Join-Path $runDirectory 'checkpoint.v1')
            $timelineCheckpoints = $sourceMovie + '.checkpoints.v1'
            if (Test-Path -LiteralPath $timelineCheckpoints -PathType Leaf) {
                if ((Get-Item -LiteralPath $timelineCheckpoints).Length -le 800096) {
                    Copy-Item -LiteralPath $timelineCheckpoints -Destination (Join-Path $runDirectory 'timeline-checkpoints-import.v1')
                } else {
                    Write-Warning 'The checkpoint marker file is too large and was skipped.'
                }
            }
            $snapshotIndex = $sourceMovie + '.snapshots.v1'
            if ((Test-Path -LiteralPath $snapshotIndex -PathType Leaf) -and
                (Get-Item -LiteralPath $snapshotIndex).Length -le 7400096) {
                $points = @(Get-Content -LiteralPath $snapshotIndex)
                if ($points.Count -gt 1 -and $points[0] -ieq "VCTASJP-SNAPSHOTS1 $($manifest.MovieSHA256)") {
                    $snapshotDirectory = Join-Path $runDirectory 'checkpoint-snapshots'
                    $null = New-Item -ItemType Directory -Path $snapshotDirectory
                    $pointIndex = [System.Collections.Generic.List[string]]::new()
                    $pointIndex.Add($points[0])
                    foreach ($point in ($points | Select-Object -Skip 1)) {
                        if ($point -cnotmatch '^[1-9][0-9]{0,5} ([0-9a-f]{64})$') { continue }
                        $hash = $Matches[1]
                        $snapshot = Join-Path $sourceRun "checkpoint-snapshots\$hash.sast"
                        $pointMetadata = Join-Path $sourceRun "checkpoint-snapshots\$hash.v1"
                        if (!(Test-Path -LiteralPath $snapshot -PathType Leaf) -or
                            !(Test-Path -LiteralPath $pointMetadata -PathType Leaf)) { continue }
                        $target = Join-Path $snapshotDirectory "$hash.sast"
                        if (!(Test-Path -LiteralPath $target -PathType Leaf)) {
                            try { $null = New-Item -ItemType HardLink -Path $target -Target $snapshot -ErrorAction Stop }
                            catch { Copy-Item -LiteralPath $snapshot -Destination $target }
                            Copy-Item -LiteralPath $pointMetadata -Destination $snapshotDirectory
                        }
                        $pointIndex.Add($point)
                    }
                    if ($pointIndex.Count -gt 1) {
                        Set-Content -LiteralPath (Join-Path $runDirectory 'timeline-snapshots-import.v1') -Value $pointIndex -Encoding Ascii
                        # The provider enumerates occupied slots at process startup.
                        # Slot 2 stays disk-only and is replaced with the chosen file when seeking.
                        Copy-Item -LiteralPath $sourceSlot -Destination (Join-Path $slots 'slot02.sast')
                    }
                }
            }
            Set-Content -LiteralPath (Join-Path $runDirectory 'retake.v1') -Value 'VCTASJP-RETAKE1' -Encoding Ascii
        }
        if ($TraceStreamingFrame) {
            $manifest.TraceStreamingFrame = $TraceStreamingFrame
            Set-Content -LiteralPath (Join-Path $runDirectory 'streaming-trace-frame.v1') -Value $TraceStreamingFrame -Encoding Ascii
        }
        if ($SampleStreamingFrame) {
            $manifest.SampleStreamingFrame = $SampleStreamingFrame
            Set-Content -LiteralPath (Join-Path $runDirectory 'streaming-sample-frame.v1') -Value $SampleStreamingFrame -Encoding Ascii
        }
        if ($TraceStreamingCountdown) {
            $manifest.TraceStreamingCountdown = $TraceStreamingCountdown
            Set-Content -LiteralPath (Join-Path $runDirectory 'streaming-countdown-frame.v1') -Value $TraceStreamingCountdown -Encoding Ascii
        }
        if ($TraceStreamingGate) {
            $manifest.TraceStreamingGate = @($TraceStreamingGate | Sort-Object -Unique)
            $gateOptions = $manifest.TraceStreamingGate -join ' '
            Set-Content -LiteralPath (Join-Path $runDirectory 'streaming-gate-frames.v1') -Value $gateOptions -Encoding Ascii
        }
        if ($TraceStreamingIO) {
            $manifest.TraceStreamingIO = $TraceStreamingIO
            Set-Content -LiteralPath (Join-Path $runDirectory 'streaming-io-frame.v1') -Value $TraceStreamingIO -Encoding Ascii
        }
        if ($settingsChanged.Count) { $manifest.AllowUserSettingsChange = $true }
    } elseif (!$RetailReplayTest) {
        $sourceTrace = Join-Path $sourceRun 'drive.tsv'
        $traceHash = (Get-FileHash -LiteralPath $sourceTrace).Hash
        if ($sourceManifest.DriveTraceSHA256 -ne $traceHash) {
            throw 'The imported drive trace does not match the source run manifest.'
        }
        $driveTrace = Join-Path $runDirectory 'drive.tsv'
        Copy-Item -LiteralPath $sourceTrace -Destination $driveTrace
        $manifest.DriveTraceSHA256 = $traceHash
    }
    $manifest.ImportedSlotSHA256 = $slotHash
    $manifest.SourceRun = $sourceRun
    $manifest.SourceSettingsDifferences = $settingsChanged
}
if ($ResumeCheckpoint) {
    $point = (Resolve-Path -LiteralPath $ResumeCheckpoint).ProviderPath
    $snapshot = [IO.Path]::ChangeExtension($point, '.sast')
    if ([IO.Path]::GetExtension($point) -ne '.v1' -or
        !(Test-Path -LiteralPath $point -PathType Leaf) -or (Get-Item -LiteralPath $point).Length -gt 512 -or
        !(Test-Path -LiteralPath $snapshot -PathType Leaf)) {
        throw 'Choose an archived .v1 checkpoint with its matching .sast file.'
    }
    $state = (Get-Content -LiteralPath $point -Raw).Trim() -split '\s+'
    if ($state.Count -ne 21 -or $state[0] -cne 'VCTASC03' -or
        $state[1] -ne (Get-FileHash -LiteralPath $snapshot).Hash) {
        throw 'The checkpoint snapshot and its TAS metadata do not match.'
    }
    $slots = New-Item -ItemType Directory -Path (Join-Path $runDirectory 'savestates')
    Copy-Item -LiteralPath $snapshot -Destination (Join-Path $slots.FullName 'slot01.sast')
    Copy-Item -LiteralPath $point -Destination (Join-Path $runDirectory 'checkpoint-import.v1')
    Copy-Item -LiteralPath $point -Destination (Join-Path $runDirectory 'checkpoint.v1')
    Set-Content -LiteralPath (Join-Path $runDirectory 'resume-checkpoint.v1') -Value 'VCTASJP-RESUME1' -Encoding Ascii
    $manifest.ResumeCheckpoint = $point
    $manifest.ResumeCursor = [long]$state[2]
}
if ($RecordMovie -or $replayMovie -or $openingRetake) {
    $configurationPath = Join-Path $runDirectory 'movie-configuration.json'
    if ($Movie) {
        Copy-Item -LiteralPath $sourceConfiguration -Destination $configurationPath
    } else {
        $encoding = [Text.UTF8Encoding]::new($false)
        $configuration = [ordered]@{
            Adapter = 'JP checkpoint gameplay v1'
            GameFiles = $manifest.GameFiles
            UserSettings = $manifest.UserSettings
            SavestateFiles = $manifest.SavestateFiles
        }
        if ($pluginFiles.Count) { $configuration.PluginFiles = $pluginFiles }
        [IO.File]::WriteAllText($configurationPath, ($configuration | ConvertTo-Json -Compress -Depth 4), $encoding)
    }
    $configurationHash = (Get-FileHash -LiteralPath $configurationPath).Hash
    $settings = 'VCTASJP1 {0} {1}' -f $fingerprint.SHA256, $configurationHash
    Set-Content -LiteralPath (Join-Path $runDirectory 'movie-settings.v1') -Value $settings -Encoding Ascii
    $manifest.MovieConfigurationSHA256 = $configurationHash
}
if ($TraceRngFrame) {
    $manifest.TraceRngFrame = $TraceRngFrame
    Set-Content -LiteralPath (Join-Path $runDirectory 'rng-trace-frame.v1') -Value $TraceRngFrame -Encoding Ascii
}
if ($TraceRngMismatch) {
    $manifest.TraceRngMismatch = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'rng-trace-mismatch.v1') -Value 'VCTASJP-RNG-MISMATCH1' -Encoding Ascii
}
if ($TraceMission) {
    $manifest.TraceMission = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'trace-mission.v1') -Value 'VCTASJP-MISSION-TRACE1' -Encoding Ascii
}
if ($ConstantRng) {
    $manifest.ConstantRng = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'constant-rng.v1') -Value 'VCTASJP-CONSTANT-RNG1' -Encoding Ascii
}
if ($NoRestore) {
    $manifest.NoRestore = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'no-restore.v1') -Value 'VCTASJP-NO-RESTORE1' -Encoding Ascii
}
if ($NoDonorRestore) {
    $manifest.NoDonorRestore = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'no-donor.v1') -Value 'VCTASJP-NO-DONOR1' -Encoding Ascii
}
if ($TraceScriptCommands) {
    $manifest.TraceScriptCommands = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'trace-script-commands.v1') -Value 'VCTASJP-SCRIPT-COMMANDS1' -Encoding Ascii
}
if ($PreviewWithoutFade) {
    $manifest.PreviewWithoutFade = $true
    Set-Content -LiteralPath (Join-Path $runDirectory 'preview-without-fade.v1') -Value 'VCTASJP-PREVIEW-FADE1' -Encoding Ascii
}
if ($DiskCheckpointLoads) {
    # Keep the provider fingerprint tied to the original configuration. The
    # disk loader checks the arena base and used size, not the old reservation.
    $arenaSetting = [regex]::new('(?im)^[ \t]*ArenaMB[ \t]*=[ \t]*(\d+)[ \t]*(?:[;#][^\r\n]*)?(?=\r?$)')
    $arenaMatch = $arenaSetting.Matches($launcherConfig)
    $configuredArenaMB = 0
    if ($arenaMatch.Count -eq 1 -and [int]::TryParse($arenaMatch[0].Groups[1].Value, [ref]$configuredArenaMB) -and
        $configuredArenaMB -gt 128) {
        $usedBytes = 0L
        $knownLayout = $true
        foreach ($folder in 'savestates', 'checkpoint-snapshots') {
            $snapshotFolder = Join-Path $runDirectory $folder
            if (!(Test-Path -LiteralPath $snapshotFolder -PathType Container)) { continue }
            foreach ($snapshotFile in Get-ChildItem -LiteralPath $snapshotFolder -File -Filter '*.sast') {
                $stream = [IO.File]::OpenRead($snapshotFile.FullName)
                try {
                    if ($stream.Length -lt 44) {
                        $knownLayout = $false
                        break
                    }
                    $header = [byte[]]::new(44)
                    if ($stream.Read($header, 0, $header.Length) -ne $header.Length -or
                        [BitConverter]::ToUInt32($header, 0) -ne 0x33535353 -or
                        [BitConverter]::ToUInt32($header, 4) -notin 4, 5 -or
                        [BitConverter]::ToUInt32($header, 8) -ne 2 -or
                        [BitConverter]::ToUInt32($header, 12) -ne 0x40758BC6) {
                        $knownLayout = $false
                        break
                    }
                    $arenaBytes = [Math]::Max([long][BitConverter]::ToUInt32($header, 36),
                        [long][BitConverter]::ToUInt32($header, 40) * 4096)
                    $usedBytes = [Math]::Max($usedBytes, $arenaBytes)
                } finally { $stream.Dispose() }
            }
            if (!$knownLayout) { break }
        }
        if ($knownLayout) {
            # Leave room for later streaming while freeing address space for D3D8.
            $arenaMB = [int][Math]::Min($configuredArenaMB,
                [Math]::Max(128, [Math]::Ceiling($usedBytes / 1MB / 16) * 16 + 32))
            if ($arenaMB -lt $configuredArenaMB) {
                $launcherConfig = $arenaSetting.Replace($launcherConfig, "ArenaMB=$arenaMB", 1)
                $manifest.StagedSavestateArenaMB = $arenaMB
            }
        }
    }
    $labSection = [regex]::new('(?im)^[ \t]*\[Lab\][^\r\n]*(?:\r?\n|$)(?:(?![ \t]*\[)[^\r\n]*(?:\r?\n|$))*')
    $setting = [regex]::new('(?im)^[ \t]*ForceRecreate[ \t]*=[^\r\n]*')
    if ($labSection.IsMatch($launcherConfig)) {
        $launcherConfig = $labSection.Replace($launcherConfig, {
            param($match)
            if ($setting.IsMatch($match.Value)) {
                return $setting.Replace($match.Value, 'ForceRecreate=1')
            }
            return $match.Value.TrimEnd([char[]]"`r`n") +
                "`r`nForceRecreate=1`r`n"
        }, 1)
    } else {
        $launcherConfig = $launcherConfig.TrimEnd([char[]]"`r`n") + "`r`n`r`n[Lab]`r`nForceRecreate=1"
    }
    Set-Content -LiteralPath $stagedProviderIni -Value $launcherConfig -Encoding Ascii
    $manifest.DiskCheckpointLoads = $true
    $manifest.StagedSavestateIniSHA256 = (Get-FileHash -LiteralPath $stagedProviderIni).Hash
    Set-Content -LiteralPath (Join-Path $runDirectory 'disk-checkpoint-loads.v1') -Value 'VCTASJP-DISK1' -Encoding Ascii
}
$manifest | ConvertTo-Json | Set-Content -LiteralPath (Join-Path $runDirectory 'manifest.json') -Encoding UTF8

$launcherId = $null
if (!$PrepareOnly) {
    if ($FixedMenu) {
        $controller = & (Join-Path $PSScriptRoot 'probe-jp.ps1') -Mode fresh -Background `
            -GameDirectory $gameRoot -RunDirectory $runDirectory -Trace $driveTrace -FixedMenu -WaitForWindow
        $watch = [Diagnostics.Stopwatch]::StartNew()
        do {
            $waiting = (Get-Content -LiteralPath $controller.ControlLog -TotalCount 1) -like 'Fixed menu waiting*'
            if ($waiting -or !(Get-Process -Id $controller.ControllerId -ErrorAction SilentlyContinue)) { break }
            Start-Sleep -Milliseconds 20
        } while ($watch.Elapsed.TotalSeconds -lt 5)
        if (!$waiting) {
            $reason = Get-Content -LiteralPath $controller.ControlErrorLog -TotalCount 1
            throw "The controller did not preload the fixed-menu test. $reason Logs are in $runDirectory"
        }
    }
    $launcher = Start-Process -FilePath (Join-Path $runDirectory $launcherName) `
        -WorkingDirectory $runDirectory -ArgumentList ('"{0}"' -f $game) -WindowStyle Hidden -PassThru
    $launcherId = $launcher.Id
    if ($Control) {
        $providerLog = Join-Path $runDirectory 'savestate.log'
        $mode = if ($FreshTest) { 'fresh' } else { 'control' }
        $readyMessage = if ($FreshTest) { 'Fresh test ready*' } else { 'Control attached*' }
        $watch = [Diagnostics.Stopwatch]::StartNew()
        if (!$controller) {
            do {
                $runningGame = @(Get-Process -Name 'gta-vc' -ErrorAction SilentlyContinue |
                    Where-Object { $_.Path -eq $game -and $_.MainWindowHandle -ne 0 })
                if ($runningGame.Count -eq 1 -and (Test-Path -LiteralPath $providerLog -PathType Leaf)) {
                    $options = @{}
                    if ($driveTrace) { $options.Trace = $driveTrace }
                    $controller = & (Join-Path $PSScriptRoot 'probe-jp.ps1') -Mode $mode -Background `
                        -GameDirectory $gameRoot -RunDirectory $runDirectory -CheckpointRng:$CheckpointRng @options
                    break
                }
                Start-Sleep -Milliseconds 250
            } while ($watch.Elapsed.TotalSeconds -lt 30)
        }
        if (!$controller) {
            Write-Warning 'The game window or savestate log was unavailable. The controller did not start.'
        } else {
            $watch.Restart()
            $readyTimeout = if ($FixedMenu -and $experimentalPatches -and
                (!$hasSpeedrunSilentPatch -or !$gameFiles.Contains('ddraw.dll'))) {
                95 # The retail splash movies precede the fixed-menu sequence.
            } elseif ($openingRetake) { 55 } elseif ($FixedMenu) { 30 } else { 4 }
            do {
                $controlReady = if ($openingRetake) {
                    Select-String -LiteralPath $controller.ControlLog -Pattern '^Control attached at the frozen opening\.' -Quiet
                } else {
                    [bool](@(Get-Content -LiteralPath $controller.ControlLog -TotalCount 2) -like $readyMessage)
                }
                if ($controlReady -or !(Get-Process -Id $controller.ControllerId -ErrorAction SilentlyContinue)) { break }
                Start-Sleep -Milliseconds 100
            } while ($watch.Elapsed.TotalSeconds -lt $readyTimeout)
            if (!$controlReady) {
                $reason = Get-Content -LiteralPath $controller.ControlErrorLog -TotalCount 1
                if (!$reason) { $reason = 'The controller has not acknowledged startup.' }
                Write-Warning "$reason Logs are in $runDirectory"
            }
        }
    }
}

$result = [pscustomobject]@{
    Game = $game
    RunDirectory = $runDirectory
    Log = Join-Path $runDirectory 'savestate.log'
    LauncherId = $launcherId
    ControllerId = $controller.ControllerId
    ControlReady = $controlReady
    MissionAudioClock = $MissionAudioClock.IsPresent
    SettingsChanged = ($settingsChanged.Count -gt 0)
    PluginsChanged = ($sourcePluginDifferences.Count -gt 0)
    ControlLog = $controller.ControlLog
    ControlErrorLog = $controller.ControlErrorLog
}
if ($ResultJson) { $result | ConvertTo-Json -Compress } else { $result }
