@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE in a virtual machine (vm_test.sh), instead of test.cmd: images on the ext4 and the f2fs of a disk. They get smaller when
rem a lot is deleted, and a full file system makes their disk read only. At last Windows has its boot disk on one that gets full.
rem RESULT covers all but that last one, which ends in a bug check: whoever runs this has to see the stop code.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
chcp 437 >nul
reg import cert.reg
wvdctl install winvdisks.inf || (echo RESULT install failed& goto :eof)
rem W: goes only where this script puts it: Windows gives new volumes no letter of its own.
mountvol /n || (echo RESULT install failed: mountvol /n& goto :eof)
kdlog wait 3
set /a passed=0, failed=0, planned=0
set src=X:\Windows\System32\shell32.dll
rem only.txt (vm_test.sh ONLY), "NAME:PARTITION FORMAT...": the only cases of getting smaller to run.
set parts=ext4:101 f2fs:102
set formats=vhdx vhd qcow2
if exist only.txt for /f "tokens=1*" %%a in (only.txt) do (set parts=%%a& set formats=%%b)
rem First: a driver with that fault could end in a bug check at any later point.
call :threads
for %%p in (%parts%) do for /f "tokens=1,2 delims=:" %%a in ("%%p") do for %%f in (%formats%) do (set /a planned+=1& call :shrink %%a %%b %%f)
rem Cases of getting smaller that vm_test.sh left out.
set /a skipped=6-planned, planned+=skipped+3
for %%p in (ext4:101 f2fs:102) do for /f "tokens=1,2 delims=:" %%a in ("%%p") do call :full %%a %%b
set /a ran=passed+failed, missing=planned-skipped-passed
set verdict=OK
if not %skipped%==0 set verdict=INCOMPLETE
if not %missing%==0 set verdict=FAIL
if not %failed%==0 set verdict=FAIL
echo RESULT passed=%passed% failed=%failed% planned=%planned% run=%ran% skipped=%skipped% verdict=%verdict%
if %verdict%==OK call :crash
goto :eof

rem The requests that the driver sends to the disk below must name its own thread, not the one that happened to run, which may
rem have ended when they complete (bug check 0xA where disk events are traced). threadio.c reads from threads that end at once
rem and looks in the disk events at which threads the requests below name. The image is in 64 KiB pieces.
:threads
set bad=
wvdctl create -p {77766469-736b-4000-8000-000000000101} 256M /t/pieces.qcow2 || (echo FAIL threads: create& set /a failed+=1& goto :eof)
call :attach 101 /t/pieces.qcow2 || goto :eof
threadio fill %id% 268435456 || set bad=%bad% fill
kdlog wait 2
threadio read %disk% || set bad=%bad% reads
wvdctl detach %id% || set bad=%bad% detach
wvdctl remove -p {77766469-736b-4000-8000-000000000101} /t/pieces.qcow2 || set bad=%bad% remove
if "%bad%"=="" (echo ok threads& set /a passed+=1) else (echo FAIL threads:%bad%& set /a failed+=1)
goto :eof

rem PARTITION PATH: sets id, disk
:attach
set id=
set disk=none
for /f "tokens=2" %%i in ('wvdctl attach -w -p {77766469-736b-4000-8000-000000000%1} %2') do set id=%%i
if not defined id (echo FAIL %2: attach& set /a failed+=1& exit /b 1)
for /f %%i in ('disksum find %id%') do set disk=%%i
if %disk%==none (echo FAIL %2: no disk& set /a failed+=1& wvdctl detach %id%& exit /b 1)
exit /b 0

rem SIZE: of the disk, which has nothing on it yet
:format
set tag=WVD%random%%random%
set size=%1
call :make > dp.log 2>&1 && call :mine && exit /b 0
type dp.log
echo FAIL no volume
set /a failed+=1
wvdctl detach %id%
exit /b 1

:letter
disksum online %id% && disksum letter %id% %size% %vol% W && call :mine && exit /b 0
echo FAIL W: is not the volume of before
set /a failed+=1
wvdctl detach %id%
exit /b 1

rem One partition on disk id, which has nothing on it and size bytes; NTFS with the label tag on it, and W:. vol is the
rem volume's name. format does not take that, only W:, so what W: is gets asked right before and after.
:make
set vol=
disksum gpt %id% zeros %size% || exit /b 1
for /f %%v in ('disksum volume %id% %size%') do set vol=%%v
if not defined vol exit /b 1
disksum isvolume %id% %size% %vol% || exit /b 1
disksum letter %id% %size% %vol% W || exit /b 1
disksum isletter %id% %size% %vol% W || exit /b 1
format W: /fs:ntfs /q /y /v:%tag% || exit /b 1
disksum isvolume %id% %size% %vol% || exit /b 1
disksum isletter %id% %size% %vol% W
exit /b %errorlevel%

rem Is W: still that volume, and the one that was formatted with the label %tag%? Only then is it written to, or its letter
rem removed.
:mine
disksum isletter %id% %size% %vol% W || exit /b 1
vol W: 2>nul | find /i "%tag%" >nul
exit /b %errorlevel%

:unletter
disksum unletter %id% %size% %vol% W
exit /b %errorlevel%

:leave
call :unletter || set bad=%bad% unletter
wvdctl detach %id% || set bad=%bad% detach
exit /b 0

:mark
wvdctl list
set uses=
for /f "tokens=1-6" %%a in ('wvdctl list') do if %%a==%id% set uses=%%f
if not defined uses (set uses=0& set bad=%bad% no-list)
exit /b 0

rem FILE COPY NAME: puts NAME into bad when they differ, or one cannot be read
:same
call :hash %1 one
call :hash %2 two
if not defined one (set bad=%bad% %3& exit /b 0)
if not "%one%"=="%two%" set bad=%bad% %3
exit /b 0

rem FILE NAME: NAME gets the sum and length of FILE, and stays undefined if it cannot be read
:hash
set %2=
disksum %1 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set %2=%%h %%i
exit /b 0

rem NAME PARTITION FORMAT: 1.8 GB more or less, in files between which small ones stay. 512-byte sectors, as QEMU reads no vhdx with others; :full and :crash have 4096.
:shrink
set bad=
wvdctl create -b 512 -p {77766469-736b-4000-8000-000000000%2} 3G /t/s.%3 || (echo FAIL shrink %1 %3: create& set /a failed+=1& goto :eof)
call :attach %2 /t/s.%3 || goto :eof
call :format 3221225472 || goto :eof
for /l %%i in (1,1,22) do (
    copy /y /b %src%+%src%+%src%+%src%+%src%+%src% W:\big%%i.bin >nul || set bad=!bad! copy
    copy /y X:\Windows\System32\ntdll.dll W:\keep%%i.bin >nul
)
call :hash W:\big22.bin sum
if not defined sum set bad=%bad% sum
disksum flush \\.\W: || set bad=%bad% flush
call :mark
set before=%uses%
for /l %%i in (1,1,21) do del W:\big%%i.bin
echo deleted %1 %3
rem Go on using it while it gets smaller.
for /l %%i in (1,1,20) do (
    copy /y %src% W:\again.bin >nul || set bad=!bad! copy-again%%i
    call :same %src% W:\again.bin again%%i
    kdlog wait 1
)
call :mark
rem Windows tells by and by what it does not need, and an emulated machine is slow.
for /l %%i in (1,1,30) do if !uses! gtr 700 (kdlog wait 5& call :mark)
if not %uses% lss %before% set bad=%bad% not-smaller
set /a less=before-uses
if %less% lss 1000 set bad=%bad% only-%less%-less
for /l %%i in (1,1,22) do call :same X:\Windows\System32\ntdll.dll W:\keep%%i.bin keep%%i
call :hash W:\big22.bin now
if not "%now%"=="%sum%" set bad=%bad% content
call :leave
call :attach %2 /t/s.%3 || goto :eof
call :letter || goto :eof
chkdsk W: > c.txt 2>&1 || (type c.txt& set bad=%bad% chkdsk)
call :hash W:\big22.bin now
if not "%now%"=="%sum%" set bad=%bad% content2
call :leave
if "%bad%"=="" (echo ok shrink %1 %3& set /a passed+=1) else (echo FAIL shrink %1 %3:%bad%& set /a failed+=1)
goto :eof

rem NAME PARTITION
:full
set bad=
rem Room to give back when the partition is full: only then can the disk be used again.
wvdctl create -p {77766469-736b-4000-8000-000000000%2} 256M /t/ballast.img || (echo FAIL full %1: ballast& set /a failed+=1& goto :eof)
wvdctl create -p {77766469-736b-4000-8000-000000000%2} 20G /t/full.vhdx || (echo FAIL full %1: create& set /a failed+=1& goto :eof)
call :attach %2 /t/full.vhdx || goto :eof
call :format 21474836480 || goto :eof
copy /y %src% W:\first.bin >nul || set bad=%bad% copy
kdlog wait 8
if exist full.txt del full.txt
for /l %%i in (1,1,60) do if not exist full.txt copy /y /b %src%+%src%+%src%+%src%+%src%+%src% W:\big%%i.bin >nul 2>&1 || echo %%i > full.txt
if exist full.txt (set /p at=<full.txt& echo full at file !at!) else set bad=%bad% never-full
kdlog wait 3
wvdctl list > list.txt
type list.txt
rem A copy can fail for another reason: the disk has to be read only now.
findstr /b /c:"%id%  " list.txt | find "  read-only" >nul || set bad=%bad% not-read-only
call :leave
wvdctl remove -p {77766469-736b-4000-8000-000000000%2} /t/ballast.img || set bad=%bad% ballast
call :attach %2 /t/full.vhdx || goto :eof
call :letter || goto :eof
call :same %src% W:\first.bin content
chkdsk W: > c.txt 2>&1 || (type c.txt& set bad=%bad% chkdsk)
call :leave
wvdctl remove -p {77766469-736b-4000-8000-000000000%2} /t/full.vhdx || set bad=%bad% remove
if "%bad%"=="" (echo ok full %1& set /a passed+=1) else (echo FAIL full %1:%bad%& set /a failed+=1)
goto :eof

rem The disk that is attached at the start counts as that of the system.
:crash
wvdctl create -p {77766469-736b-4000-8000-000000000102} 20G /t/boot.vhdx || (echo FAIL crash: create& goto :eof)
wvdctl boot -w -p {77766469-736b-4000-8000-000000000102} /t/boot.vhdx || (echo FAIL crash: configure& wvdctl boot off& goto :eof)
pnputil /restart-device /deviceid ROOT\winvdisks || (echo FAIL crash: restart& wvdctl boot off& goto :eof)
kdlog wait 5
set id=
set many=
for /f "tokens=1" %%i in ('wvdctl list ^| find "/t/boot.vhdx"') do (
    if defined id set many=1
    set id=%%i
)
if not defined id (echo FAIL crash: no boot disk& goto :eof)
if defined many (echo FAIL crash: two boot disks& goto :eof)
set disk=none
for /f %%i in ('disksum find %id%') do set disk=%%i
if %disk%==none (echo FAIL crash: no disk& goto :eof)
call :format 21474836480 || goto :eof
echo CRASH expected now
for /l %%i in (1,1,60) do copy /y /b %src%+%src%+%src%+%src%+%src%+%src% W:\big%%i.bin >nul 2>&1
echo FAIL no crash
goto :eof
