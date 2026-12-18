# Runs work\xenia-game\default.xex in the botw360 Xenia fork (work\xenia-fork) on its own hidden desktop, muted, with
# the build's function map; Xenia's log goes to work\xenia-fork\<Tag>.log, the game's to work\xenia-game\default.log
# (copied to work\xenia-fork\<Tag>.game.log at the end).
# -Capture N saves the guest output every N seconds as work\xenia-fork\<Tag>.frames\capture_<seconds>.png.
# -Game <folder> runs another title's default.xex (vulkan4xenon's test title: work\xenia-v4xtest); -Exe another Xenia
# (the stock oktanon release, to tell the fork's changes apart; it has no --capture_every).
# Usage: xenia_run.ps1 -Tag run3 [-Seconds 120] [-ListAt 60] [-Capture 10] [-Extra "--log_level=3"] [-Game <folder>]
param([Parameter(Mandatory = $true)][string]$Tag, [int]$Seconds = 120, [int]$ListAt = 0, [double]$Capture = 0,
      [string]$Extra = "", [string]$Game = "", [string]$Exe = "")
$root = Split-Path -Parent (Split-Path -Parent $PSScriptRoot)
$fork = Join-Path $root 'work\xenia-fork'
$game = if ($Game) { $Game } else { Join-Path $root 'work\xenia-game' }
$xlog = Join-Path $fork "$Tag.log"
# --enable_host_guest_stack_synchronization=false: Xenia's longjmp support took an rt_call into a function's second
# entry (also a return site of the translated function around it) for a longjmp and jumped to the raw guest address
# (run31); botw360's own longjmps are rare and only cost Xenia some host stack each
# botw360's own: its function map, tail-call scan and code pages written by its pager (another title gets none of them)
$map = if (Test-Path "$game\funcs.bin") {
    "--function_map=`"$game\funcs.bin`" --scan_tail_call_distance=1048576 --writable_code_pages=true --enable_host_guest_stack_synchronization=false "
} else { "" }
$args = "`"$game\default.xex`" --log_file=`"$xlog`" $map$Extra"
if ($Capture -gt 0) {
    $frames = Join-Path $fork "$Tag.frames"
    if (Test-Path $frames) { Remove-Item $frames -Recurse -Force }
    $args += " --capture_every=$Capture --capture_dir=`"$frames`""
}
# the watch (xenia_watch.ps1) ends a run early on a fatal line, a stalled boot or a black or frozen screen
$env:B360_GAMELOG = "$game\default.log"
$env:B360_FRAMES = if ($Capture -gt 0) { Join-Path $fork "$Tag.frames" } else { "" }
& powershell -NoProfile -ExecutionPolicy Bypass -File (Join-Path $PSScriptRoot 'desk_launch.ps1') -Exe $(if ($Exe) { $Exe } else { Join-Path $fork 'xenia_canary.exe' }) `
    -Arguments $args -Seconds $Seconds -ListAt $ListAt -Watch (Join-Path $PSScriptRoot 'xenia_watch.ps1')
if (Test-Path "$game\default.log") {
    Copy-Item "$game\default.log" (Join-Path $fork "$Tag.game.log") -Force
    # how far it got: the first open of each stage pack (BOTW360_LOG_FS=1) and the renderer's start
    $seen = @{}
    Select-String -Path "$game\default.log" -Pattern 'FS open /vol/content/Pack/[^ ]*|the renderer has the display' |
        ForEach-Object {
            $k = ($_.Line -replace '^\[[ 0-9.]+\] ', '') -replace ' \(.*$', ''
            if (-not $seen[$k]) { $seen[$k] = 1; "  milestone " + ($_.Line -replace ' \(\d+ bytes\)', '') }
        }
    & python (Join-Path $PSScriptRoot 'route_progress.py') "$game\default.log"
}
