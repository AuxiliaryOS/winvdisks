# SPDX-License-Identifier: GPL-2.0-or-later
# What every logon of full_boot_test.sh with CYCLES runs, after the first: files of C: are written and read without a pause, and in the
# middle of that the machine restarts or shuts down. One line for each in C:\wvd\cycles.txt. The first line of kind.txt: r or s.
param([switch]$Load)
$ErrorActionPreference = 'Stop'
if ($Load) {
    $file = "C:\wvd\load-$PID.bin"
    $data = New-Object byte[] 4194304
    (New-Object Random $PID).NextBytes($data)
    for ($n = 0; ; $n = ($n + 1) % 32) {
        $s = New-Object IO.FileStream $file, 'OpenOrCreate', 'ReadWrite', 'ReadWrite', 4096, 'WriteThrough'
        $s.Position = [long]$n * $data.Length
        $s.Write($data, 0, $data.Length)
        $s.Close()
        [void][IO.File]::ReadAllBytes("C:\Windows\explorer.exe")
        [IO.File]::AppendAllText("$file.count", 'x')
    }
}
$log = 'C:\wvd\cycles.txt'
$number = 1 + @(Get-Content $log -ErrorAction SilentlyContinue).Count
try {
    # Only what was left behind by starts before this one: 41, 6008: the last one did not end as it should; 1001: a stop.
    $bad = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 41, 1001, 6008 } -ErrorAction SilentlyContinue |
             Where-Object { $_.ProviderName -match 'Kernel-Power|WER-SystemErrorReporting|BugCheck|EventLog' })
    $state = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\wvdhide\State').Disk
    Remove-Item C:\wvd\load-*
    1..3 | ForEach-Object { Start-Process powershell.exe '-NoProfile -ExecutionPolicy Bypass -File C:\wvd\cycle.ps1 -Load' -WindowStyle Hidden }
    Start-Sleep 12
    $blocks = @(Get-ChildItem C:\wvd\load-*.count | ForEach-Object Length)
    $sum = ($blocks | Measure-Object -Sum).Sum
    $page = @(Get-CimInstance Win32_PageFileUsage | Where-Object { $_.Name -like 'C:\pagefile.sys' -and -not $_.TempPageFile }).Count
    $good = $bad.Count -eq 0 -and $state -eq 'hidden' -and $page -eq 1 -and $blocks.Count -eq 3 -and $blocks -notcontains 0
    $text = "$(if ($good) { 'ok' } else { 'FAIL' }) cycle $number ends with /$((Get-Content C:\wvd\kind.txt -TotalCount 1).Trim()), before it: " +
            "$($bad.Count) bad ends, disk $state, $page page file, blocks of 4 MB written: $($blocks -join ' ')"
} catch {
    $text = "FAIL cycle ${number}: $($_.Exception.Message -replace '\s+', ' ')"
}
Add-Content -Encoding ascii $log $text
Start-Process shutdown.exe "/$((Get-Content C:\wvd\kind.txt -TotalCount 1).Trim()) /f /t 0"
