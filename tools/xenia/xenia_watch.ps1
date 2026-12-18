# desk_launch.ps1 -Watch for Xenia runs: prints a reason to stop early, else nothing. Reads $env:B360_GAMELOG (the
# game's default.log) and $env:B360_FRAMES (the --capture_every PNGs), set by xenia_run.ps1.
# Stops on:
# - a FATAL or [fault] line (before the game's own time limit: the forced exit tears xsdk down under the GPU thread);
# - no renderer by 180 s;
# - a stall: no file opened (BOTW360_LOG_FS=1) and fewer than 10 frames in the last 120 s;
# - with captures, 90 s of black or unchanged pictures while no file opened (a new game's wake-up is dark but loads);
# - the goal: game_data.sav opened, the autosave when the first shrine hands control to the player (host 138.8 s).
param([double]$Elapsed)
$log = $env:B360_GAMELOG
$frames = $env:B360_FRAMES
$text = ""
if (Test-Path $log) {
    try {
        $fs = [IO.File]::Open($log, 'Open', 'Read', 'ReadWrite')
        $text = (New-Object IO.StreamReader($fs)).ReadToEnd()
        $fs.Close()
    } catch { }
}
$cut = $text.IndexOf('time limit reached')
if ($cut -ge 0) { $text = $text.Substring(0, $cut) }
$m = [regex]::Match($text, '(?m)^.*(FATAL:|\[fault\] code).*$')
if ($m.Success) { "fatal: " + $m.Value.Trim(); return }
$m = [regex]::Match($text, '(?m)^\[\s*([\d.]+)\] FS open /vol/save/[^ ]*/game_data\.sav.*$')
if ($m.Success) { "reached gameplay: game_data.sav opened at {0} s of game time" -f $m.Groups[1].Value; return }
if (-not ($text -match 'the renderer has the display')) {
    if ($Elapsed -ge 180) { "no renderer by 180 s (boot stalled)" }
    return
}
# progress history: (elapsed, files opened, frames)
$opens = ([regex]::Matches($text, '\] FS open ')).Count
$fm = [regex]::Matches($text, '\[beat\] \d+s frames (\d+)')
$frameCount = if ($fm.Count) { [int]$fm[$fm.Count - 1].Groups[1].Value } else { 0 }
if (-not $global:B360Hist) { $global:B360Hist = New-Object System.Collections.ArrayList }
[void]$global:B360Hist.Add([pscustomobject]@{ t = $Elapsed; opens = $opens; frames = $frameCount })
function Since([double]$s) {
    # the newest entry at least $s seconds old, or $null
    $old = $null
    foreach ($h in $global:B360Hist) { if ($h.t -le $Elapsed - $s) { $old = $h } }
    return $old
}
$h120 = Since 120
if ($h120 -and $opens -eq $h120.opens -and ($frameCount - $h120.frames) -lt 10) {
    "stalled: no file opened and {0} frames in 120 s" -f ($frameCount - $h120.frames); return
}
if (-not $frames -or -not (Test-Path $frames)) { return }
$h90 = Since 90
if (-not $h90 -or $opens -ne $h90.opens) { return }
$shots = @(Get-ChildItem $frames -Filter 'capture_*.png' | Where-Object { $_.LastWriteTime -ge (Get-Date).AddSeconds(-90) })
if ($shots.Count -lt 4) { return }
$black = @($shots | Where-Object { $_.Length -eq 36970 }).Count -eq $shots.Count
$hashes = @($shots | ForEach-Object { (Get-FileHash $_.FullName -Algorithm MD5).Hash } | Sort-Object -Unique)
if ($black) { "black screen for 90 s with no file opened"; return }
if ($hashes.Count -eq 1) { "picture unchanged for 90 s with no file opened"; return }
