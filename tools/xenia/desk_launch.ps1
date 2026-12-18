# Runs a program on its own Win32 desktop, so none of its windows can show on or take focus from the user's desktop.
# Waits up to -Seconds, then ends it (that process only) and prints its exit code.
# -ListAt N: at N seconds, and when the time limit ends it, prints the windows open on that desktop with their text
# (a dialog nobody can see there would otherwise only show as a stalled thread).
# -Watch <script.ps1>: run every 5 s with the elapsed seconds; any output ends the run early with that reason.
# Usage: desk_launch.ps1 -Exe <path> -Arguments "<args>" [-Seconds 120] [-WorkDir <dir>] [-Desktop <name>] [-ListAt N]
#        [-Watch <script.ps1>]
param(
    [Parameter(Mandatory = $true)][string]$Exe,
    [string]$Arguments = "",
    [int]$Seconds = 120,
    [string]$WorkDir = "",
    [string]$Desktop = "botw360-test",
    [int]$ListAt = 0,
    [string]$Watch = ""
)
Add-Type -TypeDefinition @"
using System;
using System.Runtime.InteropServices;
public static class DeskLaunch {
    [DllImport("user32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern IntPtr CreateDesktop(string name, IntPtr device, IntPtr devmode, int flags, uint access, IntPtr sa);
    [DllImport("user32.dll", SetLastError = true)]
    public static extern bool CloseDesktop(IntPtr desktop);
    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    public struct STARTUPINFO {
        public int cb; public string lpReserved; public string lpDesktop; public string lpTitle;
        public int dwX, dwY, dwXSize, dwYSize, dwXCountChars, dwYCountChars, dwFillAttribute, dwFlags;
        public short wShowWindow, cbReserved2; public IntPtr lpReserved2, hStdInput, hStdOutput, hStdError;
    }
    [StructLayout(LayoutKind.Sequential)]
    public struct PROCESS_INFORMATION { public IntPtr hProcess, hThread; public int dwProcessId, dwThreadId; }
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    public static extern bool CreateProcess(string app, string cmd, IntPtr pa, IntPtr ta, bool inherit, uint flags,
                                            IntPtr env, string cwd, ref STARTUPINFO si, out PROCESS_INFORMATION pi);
    [DllImport("kernel32.dll")] public static extern uint WaitForSingleObject(IntPtr h, uint ms);
    [DllImport("kernel32.dll")] public static extern bool TerminateProcess(IntPtr h, uint code);
    [DllImport("kernel32.dll")] public static extern bool GetExitCodeProcess(IntPtr h, out uint code);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
    public delegate bool EnumProc(IntPtr hwnd, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool EnumDesktopWindows(IntPtr desk, EnumProc fn, IntPtr lp);
    [DllImport("user32.dll")] public static extern bool EnumChildWindows(IntPtr parent, EnumProc fn, IntPtr lp);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetWindowText(IntPtr hwnd, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    public static extern int GetClassName(IntPtr hwnd, System.Text.StringBuilder s, int n);
    [DllImport("user32.dll")] public static extern bool IsWindowVisible(IntPtr hwnd);
    [DllImport("user32.dll")] public static extern uint GetWindowThreadProcessId(IntPtr hwnd, out uint pid);
    static string Text(IntPtr h) {
        var s = new System.Text.StringBuilder(1024); GetWindowText(h, s, 1024);
        var c = new System.Text.StringBuilder(256); GetClassName(h, c, 256);
        return "[" + c + "] '" + s.ToString().Replace("\r", " ").Replace("\n", " ") + "'";
    }
    // visible top-level windows of the process, each with its children's text (a message box's message)
    public static string List(IntPtr desk, uint pid) {
        var o = new System.Text.StringBuilder();
        EnumDesktopWindows(desk, (h, lp) => {
            uint p; GetWindowThreadProcessId(h, out p);
            if (p != pid || !IsWindowVisible(h)) return true;
            o.Append("  window " + Text(h) + "\n");
            EnumChildWindows(h, (c, lp2) => {
                var t = Text(c);
                if (!t.EndsWith("''")) o.Append("    " + t + "\n");
                return true;
            }, IntPtr.Zero);
            return true;
        }, IntPtr.Zero);
        return o.Length > 0 ? o.ToString() : "  (no visible windows)\n";
    }
}
"@
$GENERIC_ALL = [uint32]0x10000000
$desk = [DeskLaunch]::CreateDesktop($Desktop, [IntPtr]::Zero, [IntPtr]::Zero, 0, $GENERIC_ALL, [IntPtr]::Zero)
if ($desk -eq [IntPtr]::Zero) { Write-Output "CreateDesktop failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"; exit 2 }
$si = New-Object DeskLaunch+STARTUPINFO
$si.cb = [Runtime.InteropServices.Marshal]::SizeOf($si)
$si.lpDesktop = "WinSta0\$Desktop"
$si.dwFlags = 1          # STARTF_USESHOWWINDOW
$si.wShowWindow = 4      # SW_SHOWNOACTIVATE
$pi = New-Object DeskLaunch+PROCESS_INFORMATION
if (-not $WorkDir) { $WorkDir = Split-Path -Parent $Exe }
$cmd = "`"$Exe`" $Arguments"
if (-not [DeskLaunch]::CreateProcess($Exe, $cmd, [IntPtr]::Zero, [IntPtr]::Zero, $false, 0, [IntPtr]::Zero, $WorkDir,
                                     [ref]$si, [ref]$pi)) {
    Write-Output "CreateProcess failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    [void][DeskLaunch]::CloseDesktop($desk); exit 2
}
Write-Output "started pid $($pi.dwProcessId) on desktop $Desktop"
$t0 = Get-Date
$listed = $ListAt -le 0
$stop = ""
$r = 0x102
while ($r -eq 0x102 -and -not $stop) {
    $elapsed = ((Get-Date) - $t0).TotalSeconds
    if ($elapsed -ge $Seconds) { break }
    $r = [DeskLaunch]::WaitForSingleObject($pi.hProcess, [uint32]([Math]::Min(5000, ($Seconds - $elapsed) * 1000)))
    if ($r -ne 0x102) { break }
    $elapsed = ((Get-Date) - $t0).TotalSeconds
    if (-not $listed -and $elapsed -ge $ListAt) {
        $listed = $true
        Write-Output "windows at $ListAt s:"; Write-Output ([DeskLaunch]::List($desk, [uint32]$pi.dwProcessId)).TrimEnd()
    }
    if ($Watch) { $stop = (& $Watch -Elapsed $elapsed | Out-String).Trim() }
}
if ($r -eq 0x102) {
    Write-Output "windows at the end:"
    Write-Output ([DeskLaunch]::List($desk, [uint32]$pi.dwProcessId)).TrimEnd()
    [void][DeskLaunch]::TerminateProcess($pi.hProcess, 0xDEAD)
    [void][DeskLaunch]::WaitForSingleObject($pi.hProcess, 10000)
    if ($stop) { Write-Output ("stopped after {0:N0} s: {1}" -f ((Get-Date) - $t0).TotalSeconds, $stop) }
    else { Write-Output ("ended after {0:N0} s (time limit)" -f ((Get-Date) - $t0).TotalSeconds) }
} else {
    $code = [uint32]0
    [void][DeskLaunch]::GetExitCodeProcess($pi.hProcess, [ref]$code)
    Write-Output ("exited after {0:N0} s with 0x{1:X8}" -f ((Get-Date) - $t0).TotalSeconds, $code)
}
[void][DeskLaunch]::CloseHandle($pi.hThread)
[void][DeskLaunch]::CloseHandle($pi.hProcess)
[void][DeskLaunch]::CloseDesktop($desk)
