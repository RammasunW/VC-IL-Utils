param([Parameter(Mandatory)][string] $Path)

$ErrorActionPreference = 'Stop'
$exe = (Resolve-Path -LiteralPath $Path).ProviderPath
$bytes = [IO.File]::ReadAllBytes($exe)
if ($bytes.Length -lt 64 -or [BitConverter]::ToUInt16($bytes, 0) -ne 0x5A4D) {
    throw 'Expected a DOS/PE executable.'
}
$pe = [BitConverter]::ToInt32($bytes, 60)
if ($pe -lt 64 -or $pe -gt $bytes.Length - 56 -or
    [BitConverter]::ToUInt32($bytes, $pe) -ne 0x4550) {
    throw 'Invalid PE header.'
}
$machine = [BitConverter]::ToUInt16($bytes, $pe + 4)
$timestamp = [BitConverter]::ToUInt32($bytes, $pe + 8)
$optionalSize = [BitConverter]::ToUInt16($bytes, $pe + 20)
if ($machine -ne 0x14C -or $optionalSize -lt 32 -or
    $optionalSize -gt $bytes.Length - $pe - 24 -or
    [BitConverter]::ToUInt16($bytes, $pe + 24) -ne 0x10B) {
    throw 'Expected an x86 PE32 executable.'
}
$base = [BitConverter]::ToUInt32($bytes, $pe + 52)
$sha = [Security.Cryptography.SHA256]::Create()
try {
    $hash = [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-', '')
} finally {
    $sha.Dispose()
}
$target = if ($timestamp -eq 0x40758BC6 -and $base -eq 0x400000 -and
    $hash -eq 'D3415027499D15589A33FEF4ACDE90B940D17FD6D47A5B617D791CC361E5AAF8') {
    'JP Capcom 2004 reference image'
} else {
    'Unknown image'
}
[pscustomobject]@{
    Path = $exe
    Machine = '{0:X4}' -f $machine
    Timestamp = '{0:X8}' -f $timestamp
    ImageBase = '{0:X8}' -f $base
    SHA256 = $hash
    Target = $target
}
