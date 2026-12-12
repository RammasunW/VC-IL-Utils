[CmdletBinding()]
param(
    [Parameter(Mandatory)][string] $Baseline,
    [Parameter(Mandatory)][string] $Candidate,
    [switch] $Diagnostics,
    [switch] $RelativeClock
)

$ErrorActionPreference = 'Stop'
$relativePattern = [regex]' relativeDigest=([0-9a-f]{16})(?:\s|$)'
function Read-PlayerTrace([string] $Path) {
    $lines = Get-Content -LiteralPath $Path
    $summary = @($lines | Where-Object { $_ -match '^playback frames=(\d+) verified=\1 expected=\1 error=0$' })
    if ($summary.Count -ne 1 -or $summary[0] -notmatch '^playback frames=(\d+) ') {
        throw "Incomplete playback trace: $Path"
    }
    $count = [int] $Matches[1]
    $states = @($lines | Where-Object { $_ -match '^(initial|frame) ' })
    if ($count -lt 1 -or $states.Count -ne $count + 1 -or
        $states[0] -notmatch '^initial -1 [0-9a-f]{16} ') {
        throw "Invalid playback trace: $Path"
    }
    for ($i = 0; $i -lt $count; $i++) {
        if ($states[$i + 1] -notmatch "^frame $i [0-9a-f]{16} ") {
            throw "Missing or invalid frame $i in $Path"
        }
    }
    if ($RelativeClock -and @($states | Where-Object { !$relativePattern.IsMatch($_) }).Count) {
        throw "Relative gameplay digests are missing in $Path"
    }
    return $states
}

$left = @(Read-PlayerTrace $Baseline)
$right = @(Read-PlayerTrace $Candidate)
$common = [Math]::Min($left.Count, $right.Count)
if ($Diagnostics) {
    foreach ($field in 'rngPre', 'rngPost', 'pedsPre', 'pedsPost', 'trafficPre', 'trafficPost', 'contactsPre', 'contactsPost') {
        $pattern = " (?:$field)=(\S+)"
        $difference = $false
        $observed = 0
        $first = if ($field.EndsWith('Pre')) { 1 } else { 0 }
        for ($i = $first; $i -lt $common; $i++) {
            $a = [regex]::Match($left[$i], $pattern)
            $b = [regex]::Match($right[$i], $pattern)
            if ($a.Success -and $b.Success) {
                if ($a.Groups[1].Value -ne 'unavailable' -and $b.Groups[1].Value -ne 'unavailable') {
                    $observed++
                }
                if ($a.Groups[1].Value -ne $b.Groups[1].Value) {
                    $difference = $true
                    $sample = if ($i -eq 0) { 'initial sample' } else { "frame $($i - 1)" }
                    Write-Output "$field differs at $sample ($($a.Groups[1].Value) vs $($b.Groups[1].Value))."
                    break
                }
            }
        }
        if (!$difference) {
            if ($observed -eq $common - $first) { Write-Output "$field agrees over the common trace." }
            elseif ($observed) { Write-Output "$field agrees in $observed of $($common - $first) samples." }
            else { Write-Output "$field is unavailable." }
        }
    }
}
for ($i = 0; $i -lt $common; $i++) {
    if ($RelativeClock) {
        $leftDigest = $relativePattern.Match($left[$i]).Groups[1].Value
        $rightDigest = $relativePattern.Match($right[$i]).Groups[1].Value
    } else {
        $leftDigest = $left[$i].Split(' ')[2]
        $rightDigest = $right[$i].Split(' ')[2]
    }
    if ($leftDigest -ne $rightDigest) {
        if ($i -eq 0) { Write-Output 'Initial gameplay samples differ.' }
        else { Write-Output "First differing frame is $($i - 1)." }
        Write-Output "Baseline $($left[$i])"
        Write-Output "Candidate $($right[$i])"
        exit 1
    }
}
if ($left.Count -ne $right.Count) {
    Write-Output "Trace lengths differ after $([Math]::Min($left.Count, $right.Count) - 1) matching frames."
    exit 1
}
if ($RelativeClock) {
    Write-Output "Initial sample and all $($left.Count - 1) relative-clock frame digests match."
} else {
    Write-Output "Initial sample and all $($left.Count - 1) frame digests match."
}
