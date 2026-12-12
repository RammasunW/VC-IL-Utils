[CmdletBinding()]
param(
    [ValidateSet('observe', 'prove', 'clock', 'input', 'play', 'control', 'fresh')][string] $Mode = 'observe',
    [string] $Trace,
    [string] $RunDirectory,
    [switch] $Background,
    [ValidateRange(0, 2147483647)][int] $RestoreGameMs,
    [string] $GameDirectory = 'E:\GTAVCjpcopy',
    [switch] $CheckpointRng,
    [switch] $FixedMenu,
    [switch] $WaitForWindow
)

$ErrorActionPreference = 'Stop'
if ($Background -and $Mode -notin 'control', 'fresh') {
    throw 'Background mode is available for the interactive controller and fresh-launch test.'
}
if ($CheckpointRng -and $Mode -ne 'control') {
    throw 'Checkpoint RNG restoration is available for the interactive controller.'
}
if ($FixedMenu -and $Mode -ne 'fresh') {
    throw 'Fixed menu inputs are available for the fresh-launch test.'
}
if ($WaitForWindow -and (!$FixedMenu -or !$Background)) {
    throw 'Waiting for the game window requires the background fixed-menu test.'
}
$gamePath = (Resolve-Path -LiteralPath (Join-Path $GameDirectory 'gta-vc.exe')).ProviderPath
$target = $gamePath
if (!$WaitForWindow) {
    $game = @(Get-Process -Name 'gta-vc' -ErrorAction SilentlyContinue | Where-Object Path -eq $gamePath)
    if ($game.Count -ne 1) {
        throw "Expected one running Vice City process at $gamePath."
    }
    $target = $game[0].Id
}
$fingerprint = & (Join-Path $PSScriptRoot 'inspect-exe.ps1') -Path $gamePath
if ($fingerprint.Target -ne 'JP Capcom 2004 reference image') {
    throw "Unsupported executable: $gamePath ($($fingerprint.SHA256))"
}

$build = Join-Path $PSScriptRoot 'build'
$dll = Join-Path $build 'tas-jp-probe.dll'
if ($Mode -eq 'play') {
    if (!$Trace) { throw 'Pass a gameplay TSV with -Trace.' }
    $arguments = @($game[0].Id, $dll, $Mode, (Resolve-Path -LiteralPath $Trace).ProviderPath)
    if ($PSBoundParameters.ContainsKey('RestoreGameMs')) { $arguments += $RestoreGameMs }
    & (Join-Path $build 'tas-probe.exe') @arguments
} elseif ($Mode -in 'control', 'fresh') {
    if (!$RunDirectory) { throw 'Pass -RunDirectory from the launch-jp.ps1 result.' }
    $run = (Resolve-Path -LiteralPath $RunDirectory).ProviderPath
    $manifest = Get-Content -LiteralPath (Join-Path $run 'manifest.json') -Raw | ConvertFrom-Json
    if ($manifest.Game -ne $gamePath) { throw 'This run directory belongs to a different executable.' }
    $controlLog = Join-Path $run ($Mode + '-' + (Get-Date -Format 'yyyyMMdd-HHmmss-fff') + '.log')
    $nativeMode = if ($WaitForWindow -and $manifest.OpeningTest) { 'fresh-opening-wait' } `
        elseif ($WaitForWindow) { 'fresh-fixed-wait' } elseif ($FixedMenu) { 'fresh-fixed' } else { $Mode }
    $arguments = @($target, $dll, $nativeMode)
    $backgroundArgs = '"{0}" "{1}" {2}' -f $target, $dll, $nativeMode
    if ($Mode -eq 'control') {
        $providerLog = (Resolve-Path -LiteralPath (Join-Path $run 'savestate.log')).ProviderPath
        $arguments += $providerLog
        $backgroundArgs += ' "{0}"' -f $providerLog
    } elseif (!$Trace) {
        throw 'Pass the staged fresh-launch TSV with -Trace.'
    }
    if ($CheckpointRng) {
        $arguments += 'checkpoint-rng'
        $backgroundArgs += ' checkpoint-rng'
    }
    if ($Mode -eq 'control' -and $manifest.PreciseMouse) {
        $arguments += 'precise-mouse'
        $backgroundArgs += ' precise-mouse'
    }
    if ($Trace) {
        $driveTrace = (Resolve-Path -LiteralPath $Trace).ProviderPath
        if ($Mode -eq 'fresh' -and (Get-FileHash -LiteralPath $driveTrace).Hash -ne $manifest.FreshTraceSHA256) {
            throw 'The fresh-launch trace does not match the run manifest.'
        }
        $arguments += $driveTrace
        $backgroundArgs += ' "{0}"' -f $driveTrace
    }
    if ($nativeMode -eq 'fresh-opening-wait' -and $manifest.OpeningClockSHA256) {
        $clockLog = Join-Path $run 'opening-clock.log'
        if ((Get-FileHash -LiteralPath $clockLog).Hash -ne $manifest.OpeningClockSHA256) {
            throw 'The opening clock log does not match the run manifest.'
        }
        $arguments += $clockLog
        $backgroundArgs += ' "{0}"' -f $clockLog
        if ($manifest.PSObject.Properties['OpeningRetakeFrame']) {
            $arguments += $manifest.OpeningRetakeFrame
            $backgroundArgs += ' {0}' -f $manifest.OpeningRetakeFrame
        }
    }
    if ($Background) {
        $errorLog = [IO.Path]::ChangeExtension($controlLog, '.err')
        $controller = Start-Process -FilePath (Join-Path $build 'tas-probe.exe') `
            -ArgumentList $backgroundArgs `
            -WindowStyle Hidden -RedirectStandardOutput $controlLog -RedirectStandardError $errorLog -PassThru
        [pscustomobject]@{ ControllerId = $controller.Id; ControlLog = $controlLog; ControlErrorLog = $errorLog }
        return
    }
    Write-Host "Control log will be saved to $controlLog"
    & (Join-Path $build 'tas-probe.exe') @arguments |
        Tee-Object -FilePath $controlLog
} else {
    & (Join-Path $build 'tas-probe.exe') $game[0].Id $dll $Mode
}
exit $LASTEXITCODE
