# Makes work\xenia-game, the folder Xenia runs botw360 from (game: is the .xex's folder), apart from the USB stage:
# default.xex and data\code.pak from the console build (they go together), the packs and data\code, data\meta as
# hard links to out\stage\botw360's, and its own user\ with botw360.ini and a copy of the shader cache.
# Usage: xenia_game.ps1 [-Build <console build folder>] [-Ini "<NAME=value|NAME=value>"] [-CommitAll] [-KeepSave]
# (without -KeepSave the save folder is cleared: a new game each run)
param(
    [string]$Build = '\\wsl$\CTR360-XSDK\opt\botw360-xsdk\build-xsdk-generated-console',
    [string]$Ini = "",
    [switch]$CommitAll,
    [switch]$KeepSave
)
$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$stage = Join-Path $root 'out\stage\botw360'
$game = Join-Path $root 'work\xenia-game'
New-Item -ItemType Directory -Force (Join-Path $game 'data'), (Join-Path $game 'user') | Out-Null
Copy-Item (Join-Path $Build 'default.xex') (Join-Path $game 'default.xex') -Force
Copy-Item (Join-Path $Build 'code.pak') (Join-Path $game 'data\code.pak') -Force
# the bounds of this build's functions for the fork's --function_map (tools/xsdk/funcmap.py), from the same build
& python (Join-Path $root 'tools\xsdk\funcmap.py') (Join-Path $Build 'botw360') (Join-Path $game 'funcs.bin')
if ($LASTEXITCODE) { throw "funcmap failed" }
# packs, code\ and meta\: hard links (same volume), made once
Get-ChildItem (Join-Path $stage 'data') -Recurse -File | Where-Object { $_.Name -ne 'code.pak' } | ForEach-Object {
    $rel = $_.FullName.Substring((Join-Path $stage 'data').Length + 1)
    $dst = Join-Path (Join-Path $game 'data') $rel
    if (-not (Test-Path $dst)) {
        New-Item -ItemType Directory -Force (Split-Path -Parent $dst) | Out-Null
        New-Item -ItemType HardLink -Path $dst -Target $_.FullName | Out-Null
    }
}
$shaders = Join-Path $game 'user\shaders'
if (Test-Path $shaders) { Remove-Item $shaders -Recurse -Force }
Copy-Item (Join-Path $stage 'user\shaders') $shaders -Recurse
# -CommitAll: for a Xenia without guest fault delivery (the release); the fork runs the console's own memory path
$lines = @('# written by tools/xenia/xenia_game.ps1')
if ($CommitAll) { $lines += 'BOTW360_COMMIT_ALL=1' }
if ($Ini) { $lines += $Ini -split '\|' }
Set-Content -Path (Join-Path $game 'user\botw360.ini') -Value $lines -Encoding ascii
Get-ChildItem (Join-Path $game 'user') -File | Where-Object { $_.Name -ne 'botw360.ini' } | Remove-Item -Force
# a new game each run, as on the host route (with a save, the title's A continues it in the open world)
$save = Join-Path $game 'user\save'
if (-not $KeepSave -and (Test-Path $save)) { Remove-Item $save -Recurse -Force }
if (Test-Path (Join-Path $game 'default.log')) { Remove-Item (Join-Path $game 'default.log') -Force }
$n = (Get-ChildItem $game -Recurse -File).Count
Write-Output "xenia game folder: $game ($n files)"
