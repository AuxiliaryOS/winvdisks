@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE in a virtual machine (lun_vm_test.sh), as test.cmd. Three SCSI disks have the vendor and product that wvdufs.sys
rem gives the physical LUNs with HideLuns: 1 a good one, 2 with a first partition table that is wrong, 3 without any that can be read.
rem 1 and 2 have never to be seen and to be read through \Device\AuxUfsDisk%%u, 3 has to be there as an ordinary disk. The host judges the numbers.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
reg import cert.reg
mountvol /n
rem The driver is there before the disks, as on a tablet, where it is put into the image: they come with that of virtio-scsi.
call :look before
pnputil /add-driver wvdhide.inf /install
echo ADDED %errorlevel%
drvload X:\wvd\vioscsi.inf
kdlog wait 15
call :look after
reg query HKLM\SYSTEM\CurrentControlSet\Services\wvdhide\State
rem It reads them once and is not loaded afterwards: error 31 is how its start always ends.
sc create lunprobe type= kernel start= demand binPath= X:\wvd\lunprobe.sys
sc start lunprobe
echo PROBE %errorlevel%
type X:\Windows\lunprobe.txt
rem Nobody in user mode, not even SYSTEM, opens the device. By the name of the object, as it has no other.
disksum \\?\GLOBALROOT\Device\AuxUfsDisk0\Partition1
echo USER %errorlevel%
rem Another start: the same again, under the same numbers.
for /f "tokens=*" %%l in ('findstr /i /c:"Prod_UFS_LUN" stack-after.txt') do for %%w in (%%l) do (
    > w.txt echo %%w
    findstr /i /c:"Prod_UFS_LUN" w.txt >nul && pnputil /restart-device "%%w"
)
kdlog wait 10
del X:\Windows\lunprobe.txt
sc start lunprobe
echo AGAIN %errorlevel%
type X:\Windows\lunprobe.txt
call :look again
echo RESULT done
goto :eof

:look
echo -- %1
disksum drives
disksum list
> dp.txt echo list disk
diskpart /s dp.txt
mountvol | findstr /c:"Volume{"
pnputil /enum-devices /class DiskDrive /ids /stack > stack-%1.txt 2>&1
type stack-%1.txt
echo -- %1 done
exit /b 0
