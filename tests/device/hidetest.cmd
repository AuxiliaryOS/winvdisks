@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE in a virtual machine (hide_vm_test.sh), as test.cmd. A SCSI disk with the vendor and product of the decrypted
rem userdata disk: first it is there as any disk is, then wvdhide.sys goes on it, and only winvdisks.sys can use it.
rem A value that cannot be read is "unread", and no check passes with it.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
rem The PE may be in any language (the one in use is Chinese, code page 936): no check reads a word of a tool of Windows.
set /a passed=0, failed=0, planned=24
set part={77766469-736b-4000-8000-0000000000e1}
set image=/winvdisks/data.vhdx
set sum=unread
for /f "tokens=1,2" %%h in (expected.txt) do set sum=%%h& set size=%%i
call :is64 sum || (echo RESULT no expected.txt& goto :eof)
reg import cert.reg
mountvol /n || (echo RESULT mountvol /n failed& goto :eof)

rem Without the filter: everything sees it. What the later checks see gone has to be seen here.
rem The stand-in on virtio-scsi: its driver is loaded into the running PE, so it comes late; nothing about the order.
if exist vioscsi.inf drvload X:\wvd\vioscsi.inf
if exist vioscsi.inf kdlog wait 10
call :look before
rem Without the stand-in disk, as the drivers know it, there is nothing to test: the hardware ID that wvdhide.inf names, the
rem vendor and product that both drivers compare, and a drive that opens.
set standin=
findstr /i /c:"SCSI\\DiskClassFunAndroid_userdata" stack-before.txt >nul && findstr /c:"ClassFun Android userdata" list-before.txt >nul && call :isnum userdata && set standin=1
if not defined standin (
    echo ENVIRONMENT: no stand-in disk, no result
    echo RESULT verdict=ENVIRONMENT
    goto :eof
)
call :isnum userdata && (call :ok there-openable) || (call :no there-openable)
if "%errors%"=="0" (call :ok there-no-open-error) else (call :no there-no-open-error)
if "%filter%"=="no" (call :ok there-unfiltered) else (call :no there-unfiltered)
set disks_before=%disks%
set opened_before=%opened%
set listed_before=%listed%
set volumes_before=%volumes%

wvdctl install winvdisks.inf || (echo RESULT winvdisks install failed& goto :eof)
kdlog wait 3
call :loaded winvdisks
call :content before-filter
pnputil /add-driver wvdhide.inf /install
kdlog wait 15
call :loaded wvdhide
call :look after
if "%userdata%"=="none" (call :ok gone-openable) else (call :no gone-openable)
call :oneless disks "%disks_before%" gone-interface
call :oneless opened "%opened_before%" gone-drive
call :oneless listed "%listed_before%" gone-diskpart
call :oneless volumes "%volumes_before%" gone-volume
rem The name \\.\PhysicalDriveN stays. Opening it is refused.
if "%errors%"=="1" (call :ok open-refused) else (call :no open-refused)
if "%filter%"=="yes" (call :ok in-stack) else (call :no in-stack)
if "%reason%"=="hidden" (call :ok reason-hidden) else (call :no reason-hidden)

call :content hidden
call :write
call :busy
call :release
set /a missing=planned-passed
set verdict=OK
if not %missing%==0 set verdict=FAIL
if not %failed%==0 set verdict=FAIL
echo RESULT passed=%passed% failed=%failed% planned=%planned% skipped=0 verdict=%verdict%
goto :eof

:ok
echo ok %1
set /a passed+=1
exit /b 0

:no
echo FAIL %1
set /a failed+=1
exit /b 0

rem VAR: a decimal number
:isnum
echo !%1!| findstr /r /x "[0-9][0-9]*" >nul
exit /b %errorlevel%

rem VAR: 64 characters, as a sum has
:is64
if "!%1:~63,1!"=="" exit /b 1
if not "!%1:~64!"=="" exit /b 1
exit /b 0

rem VAR BEFORE NAME: VAR is one less than BEFORE, both read
:oneless
set now=!%1!
set was=%~2
call :isnum now || (call :no %3& exit /b 0)
call :isnum was || (call :no %3& exit /b 0)
set /a want=was-1
if %now%==%want% (call :ok %3) else (call :no %3)
exit /b 0

rem NAME: the service runs, from a file that is the one of the payload
:loaded
set good=
rem The state by its number: 4 is running.
sc query %1 | findstr /r /c:"STATE *: *4 " >nul && set good=1
set file=
for /f "tokens=2*" %%a in ('sc qc %1 ^| findstr BINARY_PATH_NAME') do set file=%%b
set have=unread
set want=unread
if defined file (
    set file=!file:\SystemRoot=%SystemRoot%!
    if /i "!file:~0,8!"=="system32" set file=%SystemRoot%\!file!
    call :sumof "!file!" have
)
call :sumof %1.sys want
call :is64 have || set good=
if not "%have%"=="%want%" set good=
if defined good (call :ok %1-loaded) else (call :no %1-loaded)
exit /b 0

rem FILE VAR: VAR gets the sum of FILE, or "unread"
:sumof
set %2=unread
disksum %1 > sum.txt 2>nul
if errorlevel 1 exit /b 1
for /f "tokens=1" %%h in (sum.txt) do set %2=%%h
exit /b 0

rem Sets userdata: the number of the drive that opens as that disk, "none", or "unread"
:userdata
set userdata=unread
disksum userdata > userdata.txt 2>nul
for /f %%n in (userdata.txt) do set userdata=%%n
exit /b 0

rem NAME: sets userdata; from "disksum drives" disks (with an interface), opened and errors (refused drives); listed (the
rem lines of diskpart that give a size); volumes (of mountvol) and filter (wvdhide in the stack of that disk). diskpart and
rem disksum go through the drives one after the other: the times show whether one hangs.
:look
echo -- %1 %time%
set disks=unread
set opened=unread
set errors=unread
set listed=unread
set volumes=unread
set filter=unread
call :userdata
echo userdata drive: %userdata%
disksum drives > drives-%1.txt 2>&1
set rc=%errorlevel%
type drives-%1.txt
if %rc%==0 for /f "tokens=1,2" %%a in (drives-%1.txt) do (
    if "%%a"=="interfaces" set disks=%%b
    if "%%a"=="opened" set opened=%%b
    if "%%a"=="refused" set errors=%%b
    rem Another error than "refused" is not expected anywhere: nothing of this list is taken then.
    if "%%a"=="other" if not "%%b"=="0" set errors=unread
)
disksum list > list-%1.txt 2>&1
type list-%1.txt
> dp.txt echo list disk
diskpart /s dp.txt > dp-%1.txt 2>&1
set rc=%errorlevel%
type dp-%1.txt
rem By shape, not by word: a disk has a line with a number and a size.
if %rc%==0 findstr /r /c:"[0-9][0-9]* [KMGT]B" dp-%1.txt >nul && for /f %%n in ('findstr /r /c:"[0-9][0-9]* [KMGT]B" dp-%1.txt ^| find /c /v ""') do set listed=%%n
mountvol > mv-%1.txt 2>&1
set rc=%errorlevel%
rem The volume with the output is always there: none at all means that the list was not read.
if %rc%==0 findstr /c:"Volume{" mv-%1.txt >nul && for /f %%n in ('findstr /c:"Volume{" mv-%1.txt ^| find /c /v ""') do set volumes=%%n
pnputil /enum-devices /class DiskDrive /ids /stack > stack-%1.txt 2>&1
set rc=%errorlevel%
type stack-%1.txt
rem Only that disk can have wvdhide: the list has to name the disk for "no" to mean anything.
if %rc%==0 findstr /i /c:"Prod_Android_userdata" stack-%1.txt >nul && set filter=no
if "%filter%"=="no" findstr /i /c:"wvdhide" stack-%1.txt >nul && set filter=yes
set reason=unread
for /f "tokens=2*" %%a in ('reg query HKLM\SYSTEM\CurrentControlSet\Services\wvdhide\State /v Disk 2^>nul ^| findstr REG_SZ') do set reason=%%b
echo disks=%disks% opened=%opened% listed=%listed% volumes=%volumes% errors=%errors% filter=%filter% reason=%reason%
echo -- %1 done %time%
exit /b 0

rem NAME: the image on the partition reads as it should
:content
set id=
for /f "tokens=2" %%i in ('wvdctl attach -w -p %part% %image%') do set id=%%i
if not defined id (call :no %1-content& exit /b 0)
set disk=none
for /f %%i in ('disksum find %id%') do set disk=%%i
set got=unread
call :sumof \\.\PhysicalDrive%disk% got
set good=
if "%got%"=="%sum%" set good=1
wvdctl detach %id% || set good=
if defined good (call :ok %1-content) else (call :no %1-content)
exit /b 0

rem Write through the hidden disk, detach, attach: the same must be there.
:write
set id=
for /f "tokens=2" %%i in ('wvdctl attach -w -p %part% %image%') do set id=%%i
if not defined id (call :no written& exit /b 0)
set new=unread
for /f "tokens=1" %%h in ('disksum write %id% %sum% %size% 7 200') do set new=%%h
set good=1
call :is64 new || set good=
if "%new%"=="%sum%" set good=
wvdctl detach %id% || set good=
if not defined good (call :no written& exit /b 0)
call :ok written
set sum=%new%
call :content written-back
echo final-sum %new%
exit /b 0

rem The bus goes, and winvdisks.sys is unloaded: the disk is an ordinary one again, with its volume, without a restart.
:release
pnputil /remove-device /deviceid ROOT\winvdisks
kdlog wait 15
call :look released
call :isnum userdata && (call :ok released-openable) || (call :no released-openable)
if "%volumes%"=="%volumes_before%" (call :ok released-volume) else (call :no released-volume)
if "%reason%"=="visible: winvdisks unloaded" (call :ok reason-released) else (call :no reason-released)
exit /b 0

rem While an image on it is open the disk is not removed by request; afterwards it is, and it is hidden again when it is back.
:busy
set iid=
rem The word that is the instance ID, whatever the words in front of it are.
for /f "tokens=*" %%l in ('findstr /i /c:"Prod_Android_userdata" stack-after.txt') do for %%w in (%%l) do (
    > w.txt echo %%w
    findstr /i /c:"Prod_Android_userdata" w.txt >nul && if not defined iid set "iid=%%w"
)
if not defined iid (call :no disabled& call :no disable-refused& exit /b 0)

rem First with nothing open: stopped at once, not only noted for a restart (3010). While it is, no image on it can be attached;
rem that one can be before and after it is checked by the other parts.
pnputil /disable-device "%iid%"
set rc_off=%errorlevel%
set id=
for /f "tokens=2" %%i in ('wvdctl attach -w -p %part% %image%') do set id=%%i
echo attached while disabled: %id%
set off=1
if defined id (set off=& wvdctl detach !id!)
rem What wvdhide.sys said at the last start of the disk is taken away: only another start brings it back.
reg delete HKLM\SYSTEM\CurrentControlSet\Services\wvdhide\State /v Disk /f
set rc_del=%errorlevel%
pnputil /enable-device "%iid%"
set rc_on=%errorlevel%
echo disable %rc_off% forget %rc_del% enable %rc_on%
set good=1
if not %rc_off%==0 set good=
if not defined off set good=
if defined good (call :ok disabled) else (call :no disabled)
kdlog wait 10
call :look again
set good=1
if not %rc_on%==0 set good=
if not %rc_del%==0 set good=
if not "%userdata%"=="none" set good=
if not "%filter%"=="yes" set good=
if not "%reason%"=="hidden" set good=
if defined good (call :ok hidden-again) else (call :no hidden-again)

rem Then with an image open. pnputil notes it for a restart, and says so with 3010: that is what refused looks like.
set id=
for /f "tokens=2" %%i in ('wvdctl attach -w -p %part% %image%') do set id=%%i
if not defined id (call :no disable-refused& exit /b 0)
pnputil /disable-device "%iid%"
set rc_off=%errorlevel%
echo disable while open %rc_off%
if %rc_off%==3010 (call :ok disable-refused) else (call :no disable-refused)
rem Refused means that nothing has changed: hidden, and the image still attached.
call :userdata
set good=
wvdctl list | findstr /b /c:"%id%  " >nul && set good=1
if not "%userdata%"=="none" set good=
wvdctl detach %id% || set good=
if defined good (call :ok still-there) else (call :no still-there)
rem What was noted for a restart is taken back.
pnputil /enable-device "%iid%"
echo enable after refused %errorlevel%
exit /b 0
