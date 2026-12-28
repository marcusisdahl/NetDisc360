# Makes the console download for a release, in build\:
#   NetDisc360-<version>.7z   NetDisc360.xex, an example NetDisc360.ini (store\),
#                             readme.txt and LICENSE.txt: what goes on the
#                             console. It is the Xbox 360 Homebrew Store's package
#                             too, which the store unpacks into Apps\NetDisc360\
#                             (the folder the server keeps its own console files in).
#   NetDisc360-<version>.ini  the store entry for that 7z (from consolemods.ini).
#   SHA256SUMS.txt            the SHA-256 of NetDisc360.exe, NetDisc360.xex and the
#                             7z, to attach to the release so downloads can be checked.
# The version comes from server\version.h, as for the release (RELEASING.md).
# -Xex is the plugin to package: build\NetDisc360.xex from .\build.ps1, or the release's own.
# -Exe is the server that goes with it, for SHA256SUMS.txt.
param([string]$Xex = 'build\NetDisc360.xex', [string]$Exe = 'build\NetDisc360.exe', [string]$SevenZip)
$ErrorActionPreference = 'Stop'
Push-Location (Split-Path $PSScriptRoot)
try {
    $version = [regex]::Match((Get-Content -Raw server\version.h), '#define NETDISC_VERSION "(\d+\.\d+\.\d+(-[0-9A-Za-z.]+)?)"').Groups[1].Value
    if (!$version) { throw 'No NETDISC_VERSION found in server\version.h.' }
    if (!(Test-Path -LiteralPath $Xex)) { throw "$Xex is missing. Run .\build.ps1 first, or pass -Xex with the release's NetDisc360.xex." }
    if (!(Test-Path -LiteralPath $Exe)) { throw "$Exe is missing. Run .\build.ps1 first, or pass -Exe with the release's NetDisc360.exe." }
    if (!$SevenZip) { $SevenZip = (Get-Command 7z -ErrorAction SilentlyContinue).Source }
    if (!$SevenZip) { $SevenZip = Join-Path $env:ProgramFiles '7-Zip\7z.exe' }
    if (!(Test-Path -LiteralPath $SevenZip)) { throw '7-Zip is needed. Install it, or pass -SevenZip with the path to 7z.exe.' }
    $name = "NetDisc360-$version"
    New-Item -ItemType Directory -Force build | Out-Null
    $out = (Resolve-Path build).Path
    # 7-Zip adds to an archive that exists, so the old files go first.
    foreach ($file in "$out\$name.7z", "$out\$name.ini", "$out\SHA256SUMS.txt") { if (Test-Path -LiteralPath $file) { Remove-Item -LiteralPath $file } }
    $stage = "build\store\$name"
    New-Item -ItemType Directory -Force $stage | Out-Null
    # A folder left from an earlier run may hold files that are no longer packaged.
    Get-ChildItem -LiteralPath $stage | Remove-Item -Recurse -Force
    Copy-Item -LiteralPath $Xex -Destination "$stage\NetDisc360.xex" -Force
    Copy-Item -LiteralPath store\NetDisc360.ini -Destination "$stage\NetDisc360.ini" -Force
    Copy-Item -LiteralPath LICENSE -Destination "$stage\LICENSE.txt" -Force
    (Get-Content -Raw store\readme.txt).Replace('@VERSION@', $version) | Set-Content -NoNewline -Encoding ascii "$stage\readme.txt"
    # The files go at the top of the 7z, with no folder around them: the
    # store unpacks it into the entry's path itself. Default 7-Zip settings
    # (LZMA2), as the 7z files on the ConsoleMods repo use.
    Push-Location $stage
    try { & $SevenZip a -t7z -bso0 "$out\$name.7z" * } finally { Pop-Location }
    if ($LASTEXITCODE) { throw '7-Zip failed on the 7z.' }
    $size = (Get-Item -LiteralPath "$out\$name.7z").Length
    $sizeText = if ($size -ge 1MB) { ($size / 1MB).ToString('0.#', [Globalization.CultureInfo]::InvariantCulture) + 'MB' } else { [string][math]::Ceiling($size / 1KB) + 'KB' }
    (Get-Content -Raw store\consolemods.ini).Replace('@VERSION@', $version).Replace('@SIZE@', $sizeText) | Set-Content -NoNewline -Encoding ascii "$out\$name.ini"
    # sha256sum's format (hash, two spaces, name), which sha256sum -c and
    # 7-Zip's "CRC SHA-256" read; the names are the release's file names.
    $sums = foreach ($file in @(@($Exe, 'NetDisc360.exe'), @($Xex, 'NetDisc360.xex'), @("$out\$name.7z", "$name.7z"))) {
        (Get-FileHash -Algorithm SHA256 -LiteralPath $file[0]).Hash.ToLowerInvariant() + '  ' + $file[1]
    }
    Set-Content -Encoding ascii -LiteralPath "$out\SHA256SUMS.txt" -Value $sums
    Write-Host "Made build\$name.7z ($sizeText), build\$name.ini and build\SHA256SUMS.txt."
    Write-Host "Attach NetDisc360.exe, NetDisc360.xex, the 7z and SHA256SUMS.txt to the GitHub release v$version. The ini's dataurl points at the 7z there."
} finally { Pop-Location }
