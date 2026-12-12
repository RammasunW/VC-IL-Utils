[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $RunDirectory,
    [Parameter(Mandatory)] [ValidateRange(0, 2147483647)] [int] $Frame
)

$ErrorActionPreference = 'Stop'
$run = Get-Item -LiteralPath $RunDirectory
if (!$run.PSIsContainer -or !(Test-Path -LiteralPath (Join-Path $run.FullName 'savestate.log') -PathType Leaf)) {
    throw 'Use the RunDirectory printed by launch-jp.ps1 for the current TAS session.'
}

$target = Join-Path $run.FullName 'seek-frame.txt'
$temporary = Join-Path $run.FullName ('seek-frame-' + [Guid]::NewGuid().ToString('N') + '.tmp')
try {
    [IO.File]::WriteAllText($temporary, $Frame.ToString([Globalization.CultureInfo]::InvariantCulture))
    if ([IO.File]::Exists($target)) {
        [IO.File]::Replace($temporary, $target, [NullString]::Value)
    } else {
        [IO.File]::Move($temporary, $target)
    }
} finally {
    [IO.File]::Delete($temporary)
}

Write-Output "Seek target set to frame $Frame. In frozen gameplay, press Ctrl+F8, then F9 in the indicated slot."
