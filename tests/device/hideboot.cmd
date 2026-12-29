@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem What the system of hide_boot_test.sh starts, as \wvd\boot.cmd: it runs from an image on the disk that is hidden, or not.
rem It only reports what it finds, and the host judges. What cannot be read is reported as "unread", never as a good value.
setlocal enabledelayedexpansion
cd /d X:\wvd
set step=unread
for /f %%s in (step.txt) do set step=%%s
rem The redirection stands first in every line that writes a value: cmd takes a digit right before ">" as the number of a handle.
> result.txt echo STEP %step%
rem The PE may be in any language: the host judges only lines of our own tools, numbers and names of services.
wpeinit >> result.txt 2>&1
kdlog wait 10

set userdata=unread
disksum userdata > userdata.txt 2>nul
for /f %%n in (userdata.txt) do set userdata=%%n
>> result.txt echo USERDATA %userdata%
disksum list >> result.txt 2>&1
> dp.txt echo list disk
diskpart /s dp.txt >> result.txt 2>&1
mountvol >> result.txt 2>&1
wvdctl list >> result.txt 2>&1

call :driver winvdisks
call :driver wvdhide

rem What wvdhide.sys says about the disk; its key is gone with every start, and there is none without it.
set reason=unread
for /f "tokens=2*" %%a in ('reg query HKLM\SYSTEM\CurrentControlSet\Services\wvdhide\State /v Disk 2^>nul ^| findstr REG_SZ') do set reason=%%b
>> result.txt echo REASON %reason%

rem The load order group of winvdisks, and what is to be attached at a start: an update must not change the latter.
set group=unread
for /f "tokens=2*" %%a in ('reg query HKLM\SYSTEM\CurrentControlSet\Services\winvdisks /v Group 2^>nul ^| findstr REG_SZ') do set group=%%b
>> result.txt echo GROUP %group%
reg query HKLM\SYSTEM\CurrentControlSet\Services\winvdisks\Parameters\Boot > boot.txt 2>nul
>> result.txt echo BOOT-BEGIN
type boot.txt >> result.txt
>> result.txt echo BOOT-END

pnputil /enum-devices /class DiskDrive /ids /stack > stack.txt 2>&1
>> result.txt echo STACKRC %errorlevel%
>> result.txt echo STACK-BEGIN
type stack.txt >> result.txt
>> result.txt echo STACK-END

rem The PE keeps nothing of its registry. For KNOWN=1 of hide_boot_test.sh the host puts these keys back, so that the next start
rem knows the disk already, as an installed Windows does.
reg export HKLM\SYSTEM\CurrentControlSet\Enum\SCSI enum.reg /y >nul 2>&1
reg export HKLM\SYSTEM\CurrentControlSet\Control\Class\{4d36e967-e325-11ce-bfc1-08002be10318} class.reg /y >nul 2>&1

rem Write to the system volume, through the virtual disk and the disk below it, and read it back.
set one=unread
set two=unread
del copy1.bin copy2.bin 2>nul
copy /y /b X:\Windows\System32\ntoskrnl.exe+X:\Windows\System32\shell32.dll copy1.bin >nul && copy /y copy1.bin copy2.bin >nul
if not errorlevel 1 (
    call :sumof copy1.bin one
    call :sumof copy2.bin two
)
>> result.txt echo SUMS %one% %two%

chkdsk X: >> result.txt 2>&1
>> result.txt echo CHKDSK %errorlevel%
>> result.txt echo END
kdlog wait 5
wpeutil shutdown
goto :eof

rem NAME: "DRIVER NAME running SHA" of the file that the service names, "DRIVER NAME absent", or "... unread"
:driver
sc query %1 > sc.txt 2>&1
set rc=%errorlevel%
if %rc%==1060 (>> result.txt echo DRIVER %1 absent& exit /b 0)
set state=unread
if %rc%==0 (findstr /r /c:"STATE *: *4 " sc.txt >nul && set state=running)
set file=
for /f "tokens=2*" %%a in ('sc qc %1 ^| findstr BINARY_PATH_NAME') do set file=%%b
set sha=unread
if defined file (
    set file=!file:\SystemRoot=%SystemRoot%!
    if /i "!file:~0,8!"=="system32" set file=%SystemRoot%\!file!
    call :sumof "!file!" sha
)
>> result.txt echo DRIVER %1 %state% %sha%
exit /b 0

rem FILE NAME: NAME gets the sum of FILE, or "unread"
:sumof
set %2=unread
disksum %1 > sum.txt 2>nul
if errorlevel 1 exit /b 1
for /f "tokens=1" %%h in (sum.txt) do set %2=%%h
exit /b 0
