# SPDX-License-Identifier: GPL-2.0-or-later
# What the first logon of full_boot_test.sh runs in a whole Windows: is the disk with the image hidden from all that lists disks, and
# has the system started from it? The report goes to C:\wvd\result.txt, and the machine is shut down.
$ErrorActionPreference = 'Stop'
$out = 'C:\wvd\result.txt'
function say($text) { Add-Content -Encoding ascii $out $text }
function check($name, $good, $what) { if ($good) { say "ok $name" } else { say "FAIL ${name}: $what" } }
Set-Content -Encoding ascii $out "START $((Get-CimInstance Win32_OperatingSystem).Version)"
try {
    $nt = Get-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion'
    say "VALUE windows $($nt.CurrentBuild).$($nt.UBR) partmgr $((Get-Item C:\Windows\System32\drivers\partmgr.sys).VersionInfo.FileVersionRaw)"
    say "VALUE wmi-processor '$((Get-CimInstance Win32_Processor | Select-Object -First 1).Manufacturer)'"
    # What partmgr.sys looks at: the first structure of type 4 in the firmware's table, the text whose number is at offset 7.
    $raw = [byte[]](Get-CimInstance -Namespace root\wmi MSSmBios_RawSMBiosTables).SMBiosData
    $maker = ''
    for ($at = 0; $at + 4 -lt $raw.Length -and $raw[$at] -ne 127; ) {
        $text = $at + $raw[$at + 1]; $end = $text
        while ($end + 1 -lt $raw.Length -and ($raw[$end] -or $raw[$end + 1])) { $end++ }
        if ($raw[$at] -eq 4) { $maker = ([Text.Encoding]::ASCII.GetString($raw, $text, $end - $text) -split "`0")[$raw[$at + 7] - 1]; break }
        $at = $end + 2
    }
    say "VALUE processor '$maker'"
    # A stop and a restart by itself, before this start, is a failure too. 12: started, 41: without a shutdown before, 1001: a stop.
    $starts = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; Id = 12, 41, 1001, 6008 } -ErrorAction SilentlyContinue |
                Where-Object { $_.ProviderName -match 'Kernel-General|Kernel-Power|WER-SystemErrorReporting|BugCheck|EventLog' })
    foreach ($e in $starts) { say "VALUE start-event $($e.TimeCreated.ToString('s')) $($e.ProviderName) $($e.Id)" }
    say "VALUE latereader $((Get-Service latereader -ErrorAction SilentlyContinue).Status)"
    $dumps = @(Get-ChildItem C:\Windows\MEMORY.DMP, C:\Windows\Minidump\*.dmp -ErrorAction SilentlyContinue)
    check 'no-stop' (($starts | Where-Object Id -eq 12) -and -not ($starts | Where-Object Id -ne 12) -and -not $dumps) "see the events, $($dumps.Count) dumps"

    $list = & C:\wvd\wvdctl.exe list | Out-String
    $code = $LASTEXITCODE
    $image = (Get-Content C:\wvd\image.txt -TotalCount 1).Trim()
    $line = $list -replace '\s+', ' '
    say "VALUE image $image in: $line"
    check 'system-on-image' ($code -eq 0 -and $image -and $list.Contains($image)) "$code, not $image"
    $state = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\wvdhide\State' -ErrorAction SilentlyContinue).Disk
    say "VALUE state $state"
    # Only of a trial driver: the characteristics of the top device, ours, the disk's and the PDO when partmgr.sys first read the table.
    $flags = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\wvdhide\State' -ErrorAction SilentlyContinue).Flags
    if ($flags) { say "VALUE flags-at-start $((0, 4, 8, 12 | ForEach-Object { '{0:x}' -f [BitConverter]::ToUInt32($flags, $_) }) -join ' ')" }
    check 'state' ($state -eq 'hidden') $state
    # Written in the first start of all, by the specialize pass of full-unattend.xml. wvdhide.sys makes this key anew in every start.
    $first = (Get-Content C:\wvd\first.txt -ErrorAction SilentlyContinue) -join ' ' -replace '\s+', ' '
    say "VALUE first-state $first"
    check 'first-state' ($first -match 'Disk REG_SZ hidden') $first
    foreach ($n in 'winvdisks', 'wvdhide', 'partmgr') {
        $path = (Get-ItemProperty "HKLM:\SYSTEM\CurrentControlSet\Services\$n").ImagePath -replace '^\\SystemRoot\\', 'C:\Windows\' -replace '^System32\\', 'C:\Windows\System32\'
        say "VALUE file $n $((Get-FileHash $path).Hash.ToLower()) $path"
    }

    # The device itself runs, with the filter: it is hidden, not broken.
    $dev = @(Get-PnpDevice -Class DiskDrive | Where-Object { $_.InstanceId -like '*VEN_CLASSFUN&PROD_ANDROID_USERDATA*' })
    check 'device' ($dev.Count -eq 1 -and $dev[0].Status -eq 'OK') ($dev | Out-String)
    $stack = if ($dev) { (Get-PnpDeviceProperty -InstanceId $dev[0].InstanceId -KeyName 'DEVPKEY_Device_Stack').Data -join ' ' }
    say "VALUE stack $stack"
    check 'filter' ($stack -match 'wvdhide') $stack
    # partmgr.sys is as strict as on a tablet only with a disk that has neither 1 (removable) nor 0x40000 (portable) here.
    foreach ($d in Get-PnpDevice -PresentOnly -Class DiskDrive) {
        $flags = (Get-PnpDeviceProperty -InstanceId $d.InstanceId -KeyName '{a45c254e-df1c-4efd-8020-67d146a850e0} 29').Data
        say ('VALUE characteristics {0:x} {1}' -f [uint32]$flags, $d.InstanceId)
    }

    # The disk with the image is needed as long as ours is on: so it is the last to be turned off.
    $ours = @(Get-PnpDevice -PresentOnly -Class DiskDrive | Where-Object { $_.InstanceId -like 'WINVDISKS*' -or $_.InstanceId -like '*VIRTUAL_DISK*' })
    $needs = if ($ours) { (Get-PnpDeviceProperty -InstanceId $ours[0].InstanceId -KeyName 'DEVPKEY_Device_PowerRelations').Data -join ' ' }
    say "VALUE power-relations $($ours.InstanceId -join ' ') needs: $needs"
    check 'power-relations' ($ours.Count -eq 1 -and $dev -and $needs -eq $dev[0].InstanceId) $needs
    # A page file on C: is only made when all devices on its way have agreed to it.
    $page = @(Get-CimInstance Win32_PageFileUsage)
    foreach ($p in $page) { say "VALUE page-file $($p.Name) $($p.AllocatedBaseSize) MB temporary=$($p.TempPageFile)" }
    check 'page-file' (@($page | Where-Object { $_.Name -like 'C:\pagefile.sys' -and -not $_.TempPageFile }).Count -eq 1) 'see the list'

    # Everything that lists disks: Settings and Disk Management use these, too.
    $disks = @(Get-Disk)
    foreach ($d in $disks) { say "VALUE disk $($d.Number) '$($d.FriendlyName)' $($d.PartitionStyle) offline=$($d.IsOffline) readonly=$($d.IsReadOnly) $($d.Size)" }
    # The encrypted disk is there in every list: one that is empty, or fails, shows nothing about the hidden one.
    check 'get-disk' (($disks | Where-Object FriendlyName -like '*KLUGG8*') -and -not ($disks | Where-Object FriendlyName -like '*Android*')) 'see the list'
    $physical = @(Get-PhysicalDisk)
    foreach ($d in $physical) { say "VALUE physical '$($d.FriendlyName)' canpool=$($d.CanPool) $($d.CannotPoolReason)" }
    check 'physical-disk' (($physical | Where-Object FriendlyName -like '*KLUGG8*') -and -not ($physical | Where-Object FriendlyName -like '*Android*')) 'see the list'
    $wmi = @(Get-CimInstance Win32_DiskDrive)
    foreach ($d in $wmi) { say "VALUE wmi $($d.DeviceID) '$($d.Model)' $($d.Partitions)" }
    check 'wmi' (($wmi | Where-Object Model -like '*KLUGG8*') -and -not ($wmi | Where-Object Model -like '*Android*')) 'see the list'
    'list disk' | Set-Content -Encoding ascii C:\wvd\dp.txt
    $dp = & diskpart /s C:\wvd\dp.txt | Out-String
    if ($LASTEXITCODE) { throw "diskpart: $LASTEXITCODE" }
    $lines = @($dp -split "`n" | Where-Object { $_ -match '\d+\s+[KMGT]?B' }).Count
    say "VALUE diskpart $lines"
    check 'diskpart' ($lines -eq $disks.Count -and $lines -ge 2) "$lines lines, $($disks.Count) disks"
    $volumes = @(Get-Volume)
    foreach ($v in $volumes) { say "VALUE volume '$($v.DriveLetter)' '$($v.FileSystem)' $($v.Size)" }
    check 'no-raw-volume' (($volumes | Where-Object DriveLetter -eq 'C') -and
                           -not ($volumes | Where-Object { $_.DriveLetter -and (-not $_.FileSystem -or $_.FileSystem -eq 'RAW') })) 'a drive that asks to be formatted'

    $open = @(& C:\wvd\disksum.exe drives | ForEach-Object { $_.Trim() } | Where-Object { $_ })
    foreach ($l in $open) { say "VALUE open $l" }
    check 'open-refused' ($LASTEXITCODE -eq 0 -and $open -contains 'refused 1' -and $open -contains 'other 0') "exit $LASTEXITCODE"

    # Looked for anew, by all who can do that: it stays hidden.
    'rescan' | Set-Content -Encoding ascii C:\wvd\dp.txt
    & diskpart /s C:\wvd\dp.txt | Out-Null
    if ($LASTEXITCODE) { throw "diskpart rescan: $LASTEXITCODE" }
    & pnputil /scan-devices | Out-Null
    Update-HostStorageCache
    Start-Sleep 10
    $again = @(Get-Disk | ForEach-Object FriendlyName) + @(Get-PhysicalDisk | ForEach-Object FriendlyName) + @(Get-CimInstance Win32_DiskDrive | ForEach-Object Model)
    say "VALUE after-rescan $($again -join '; ')"
    $state = (Get-ItemProperty 'HKLM:\SYSTEM\CurrentControlSet\Services\wvdhide\State' -ErrorAction SilentlyContinue).Disk
    check 'rescan' ($state -eq 'hidden' -and @($again -like '*KLUGG8*').Count -eq 3 -and -not ($again -like '*Android*')) "$state, see the list"

    # The other disks and the one that the system is on work as ever, and nothing has failed.
    $bad = @(Get-PnpDevice -PresentOnly | Where-Object { $_.Class -in 'DiskDrive', 'Volume', 'SCSIAdapter', 'System' -and $_.Status -eq 'Error' })
    foreach ($b in $bad) { say "VALUE failed $($b.InstanceId) $($b.Problem)" }
    check 'storage-devices' (-not ($bad | Where-Object { $_.InstanceId -match 'SCSI|STORAGE|WINVDISKS' })) ($bad | Out-String)
    $file = "$env:TEMP\copy.bin"
    Copy-Item C:\Windows\System32\shell32.dll $file
    check 'copy' ((Get-FileHash $file).Hash -eq (Get-FileHash C:\Windows\System32\shell32.dll).Hash) 'another content'
    $log = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; Level = 1, 2; ProviderName = 'disk', 'partmgr', 'volmgr', 'Ntfs', 'Microsoft-Windows-Ntfs' } -ErrorAction SilentlyContinue)
    foreach ($e in $log | Select-Object -First 10) { say "VALUE event $($e.ProviderName) $($e.Id)" }
} catch {
    say "FAIL script: $($_.Exception.Message -replace '\s+', ' ')"
}
if (Test-Path C:\wvd\kind.txt) {
    # From now on every start logs on by itself and runs cycle.ps1.
    $key = 'HKLM:\SOFTWARE\Microsoft\Windows NT\CurrentVersion\Winlogon'
    Set-ItemProperty $key AutoAdminLogon '1'
    Set-ItemProperty $key DefaultUserName 'test'
    Set-ItemProperty $key DefaultPassword ''
    Remove-ItemProperty $key AutoLogonCount -ErrorAction SilentlyContinue
    Set-ItemProperty 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Run' wvdcycle 'powershell -NoProfile -ExecutionPolicy Bypass -File C:\wvd\cycle.ps1'
}
say 'END'
Start-Process shutdown.exe '/s /t 5'
