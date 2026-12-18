# Where a process's busiest threads spend their time: every -Every ms for -Seconds, suspends each of the -Top threads
# with the most CPU time in the last second just long enough to read its RIP, then counts RIPs by place: generated code
# (Xenia's code cache, 0xA0000000-0xDFFFFFFF), or module+offset (read-only apart from the brief suspends).
# Usage: xenia_sample.ps1 -ProcessId N [-Seconds 30] [-Every 20] [-Top 3] [-Out file]
param([int]$ProcessId, [int]$Seconds = 30, [int]$Every = 20, [int]$Top = 3, [string]$Out = "")
Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class XS {
    [DllImport("kernel32.dll", SetLastError = true)] public static extern IntPtr OpenThread(int access, bool inherit, int id);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern int SuspendThread(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern int ResumeThread(IntPtr h);
    [DllImport("kernel32.dll", SetLastError = true)] public static extern bool GetThreadContext(IntPtr h, IntPtr ctx);
    [DllImport("kernel32.dll")] public static extern bool CloseHandle(IntPtr h);
    [DllImport("kernel32.dll")] public static extern int GetThreadDescription(IntPtr h, out IntPtr desc);
    [DllImport("kernel32.dll")] public static extern IntPtr LocalFree(IntPtr p);
    public static string Name(int tid) {
        IntPtr th = OpenThread(0x0800, false, tid);  // THREAD_QUERY_LIMITED_INFORMATION
        if (th == IntPtr.Zero) return "";
        IntPtr s;
        string n = "";
        if (GetThreadDescription(th, out s) >= 0 && s != IntPtr.Zero) { n = Marshal.PtrToStringUni(s); LocalFree(s); }
        CloseHandle(th);
        return n;
    }
    static IntPtr raw = Marshal.AllocHGlobal(1232 + 16);
    public static ulong Rip(int tid) {
        IntPtr th = OpenThread(0x0002 | 0x0008, false, tid);
        if (th == IntPtr.Zero) return 0;
        IntPtr ctx = new IntPtr((raw.ToInt64() + 15) & ~15L);
        Marshal.WriteInt32(ctx, 0x30, 0x100001);  // CONTEXT_CONTROL (AMD64)
        ulong rip = 0;
        if (SuspendThread(th) >= 0) {
            if (GetThreadContext(th, ctx)) rip = (ulong)Marshal.ReadInt64(ctx, 0xF8);
            ResumeThread(th);
        }
        CloseHandle(th);
        return rip;
    }
}
'@
$p = Get-Process -Id $ProcessId
$mods = $p.Modules | ForEach-Object { [pscustomobject]@{ name = $_.ModuleName; base = [uint64]$_.BaseAddress.ToInt64(); end = [uint64]$_.BaseAddress.ToInt64() + [uint64]$_.ModuleMemorySize } }
function Place([uint64]$a) {
    if ($a -ge [uint64]2684354560 -and $a -lt [uint64]3758096384) { return 'generated code' }
    foreach ($m in $mods) { if ($a -ge $m.base -and $a -lt $m.end) { return ('{0}+0x{1:x}' -f $m.name, ($a - $m.base)) } }
    return ('0x{0:x}' -f $a)
}
$tcounts = @{}
$tcpu = @{}
$counts = @{}
$mcounts = @{}
$total = 0
$prev = @{}
$busy = @()
$t0 = Get-Date
$nextPick = $t0
while (((Get-Date) - $t0).TotalSeconds -lt $Seconds) {
    if ((Get-Date) -ge $nextPick) {
        $p.Refresh()
        $rows = foreach ($t in $p.Threads) {
            $ms = $t.TotalProcessorTime.TotalMilliseconds
            $d = $ms - [double]($prev[$t.Id]); $prev[$t.Id] = $ms
            if ($t0 -ne $nextPick) { $tcpu[$t.Id] = $d + [double]$tcpu[$t.Id] }
            [pscustomobject]@{ id = $t.Id; d = $d }
        }
        $busy = @($rows | Sort-Object d -Descending | Select-Object -First $Top | ForEach-Object { $_.id })
        $nextPick = (Get-Date).AddSeconds(1)
    }
    foreach ($id in $busy) {
        $rip = [XS]::Rip($id)
        if ($rip -eq 0) { continue }
        $pl = Place $rip
        $counts[$pl] = 1 + [int]$counts[$pl]
        $m = ($pl -split '\+')[0]
        $mcounts[$m] = 1 + [int]$mcounts[$m]
        $tk = "$id $pl"
        $tcounts[$tk] = 1 + [int]$tcounts[$tk]
        $total++
    }
    Start-Sleep -Milliseconds $Every
}
$o = @("$total samples of the busiest $Top threads over $Seconds s")
$o += "by module:"
$o += $mcounts.GetEnumerator() | Sort-Object Value -Descending | ForEach-Object { '  {0,6} {1,5:P1} {2}' -f $_.Value, ($_.Value / $total), $_.Key }
$o += "top places:"
$o += $counts.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 40 | ForEach-Object { '  {0,6} {1,5:P1} {2}' -f $_.Value, ($_.Value / $total), $_.Key }
$o += "threads by CPU time (ms over the run), with their top places:"
foreach ($e in ($tcpu.GetEnumerator() | Sort-Object Value -Descending | Select-Object -First 10)) {
    $o += ('  {0,8:N0} ms  thread {1} "{2}"' -f $e.Value, $e.Key, [XS]::Name([int]$e.Key))
    $o += $tcounts.GetEnumerator() | Where-Object { $_.Key -like "$($e.Key) *" } | Sort-Object Value -Descending |
        Select-Object -First 6 | ForEach-Object { '      {0,6} {1}' -f $_.Value, ($_.Key -replace '^\d+ ', '') }
}
if ($Out) { $o | Set-Content -Encoding utf8 $Out }
$o
