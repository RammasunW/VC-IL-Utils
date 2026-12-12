[CmdletBinding()]
param([switch] $EnterVehicle, [switch] $Neutral, [switch] $Opening, [ValidateRange(0, 300)] [int] $OpeningSkipFrame)

$separator = "`t"
$keyboard = '00' * 624
$previousKeyboard = $keyboard
$enter = ('00' * 0x25A) + 'ff' + ('00' * (624 - 0x25A - 1))
$mouse = '00' * 15
$previous = '00' * 42
@('timerFrame', 'path', 'userPause', 'codePause', 'keyboardOld', 'keyboardNew',
  'mouseOld', 'mouseNew', 'controllerOld', 'controllerNew') -join $separator
$frames = if ($Opening) { 300 } else { 1000 }
for ($frame = 0; $frame -lt $frames; $frame++) {
    $pad = [byte[]]::new(42)
    if (!$Neutral -and !$Opening) {
        if ($EnterVehicle -and $frame -eq 3) {
            $pad[0x1E] = 255
        }
        if (($frame -ge 100 -and $frame -lt 260) -or ($frame -ge 430 -and $frame -lt 580) -or
            ($frame -ge 730 -and $frame -lt 940)) {
            $pad[0x20] = 255
        }
        if (($frame -ge 275 -and $frame -lt 340) -or ($frame -ge 600 -and $frame -lt 660) -or
            $frame -ge 960) {
            $pad[0x1C] = 255
        }
        if (($frame -ge 160 -and $frame -lt 220) -or ($frame -ge 480 -and $frame -lt 540)) {
            $pad[0] = 40
        }
        if ($frame -ge 800 -and $frame -lt 870) {
            $pad[0] = 216  # -40 as a little-endian signed 16-bit value
            $pad[1] = 255
        }
    }
    $current = [BitConverter]::ToString($pad).Replace('-', '').ToLowerInvariant()
    $pressEnter = if ($OpeningSkipFrame) { $frame + 1 -eq $OpeningSkipFrame } else { $frame -lt 180 -and $frame % 2 -eq 0 }
    $nextKeyboard = if ($Opening -and $pressEnter) { $enter } else { $keyboard }
    @($frame, 'idle', 0, 0, $previousKeyboard, $nextKeyboard, $mouse, $mouse, $previous, $current) -join $separator
    $previousKeyboard = $nextKeyboard
    $previous = $current
}
