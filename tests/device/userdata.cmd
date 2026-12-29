@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE instead of test.cmd: wvdufs.sys with the keys AuxOS hands over. If image.txt is there (SHA-256, size and
rem path of an image on userdata, see userdata_image.sh), writes to that image. If create.txt is there, makes images in its folder. ranges.txt: start and length
rem in MiB and SHA-256 of pieces of the decrypted userdata, as AuxOS reads them. part.txt: {GUID} of userdata.
rem Nothing is written once a check has failed. RESULT verdict: OK only if every planned check ran and passed.
rem round.txt: the number of this round, so that no other run in a log is taken for this one: "ROUND n" after START, "ROUND n
rem END" after RESULT, "CUT ready n". Without it, as before.
rem cut.txt: the power is going to be cut. The screen never says to do it: after verdict OK, that all is written and to wait for
rem the person at the computer, who says when; else not to cut.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
set /a failed=0
set round=
if exist round.txt goto read_round
if not exist cut.txt goto round_ok
rem A cut of the power is only for a round: without its number, no log could be told from that of another run.
echo FAIL cut.txt without round.txt: nothing is done
goto stop_round
:read_round
rem DATE-TIME-HEX, 8, 6 and 6 characters, alone on one line
findstr /v /r /x "[0-9a-f-]*" round.txt >nul && goto bad_round
set /a n=0
for /f %%a in (round.txt) do set /a n+=1
if not %n%==1 goto bad_round
set /p round=<round.txt
if not defined round goto bad_round
if not "!round:~8,1!!round:~15,1!"=="--" goto bad_round
if "!round:~21,1!"=="" goto bad_round
if not "!round:~22!"=="" goto bad_round
set t=!round:~0,8!!round:~9,6!
for %%d in (0 1 2 3 4 5 6 7 8 9) do if defined t set t=!t:%%d=!
if defined t goto bad_round
set t=!round:~16!
if not "!t:-=!"=="!t!" goto bad_round
echo ROUND %round%
goto round_ok
:bad_round
set round=
echo FAIL round.txt is not the number of a round: nothing is done
:stop_round
echo RESULT passed=0 failed=1 verdict=FAIL
call :nocut
goto :eof
:round_ok
reg import cert.reg || (echo FAIL cert.reg& set /a failed+=1)
pnputil /add-driver wvdufs.inf /install
set rc=%errorlevel%
rem 259: nothing newer to add. 3010: the new driver runs only after a restart.
if %rc%==3010 (echo FAIL wvdufs needs a restart, the old driver is still the one that runs& echo RESULT passed=0 failed=1 verdict=FAIL& call :end& call :nocut& goto :eof)
if not %rc%==0 if not %rc%==259 (echo FAIL install wvdufs: %rc%& set /a failed+=1)
wvdctl install winvdisks.inf
set rc=%errorlevel%
if not %rc%==0 (echo FAIL wvdctl install: %rc%, a restart is needed or the driver does not run& echo RESULT passed=0 failed=1 verdict=FAIL& call :end& call :nocut& goto :eof)
kdlog wait 10
pnputil /enum-devices /deviceid ACPI\CLFN0011
rem 1 superblock check and 3 refusals; the image is read and written; 4 images are made and 1 is removed.
set /a passed=0, planned=11, skipped=0
if exist ranges.txt for /f "tokens=1-3" %%a in (ranges.txt) do set /a planned+=1
if not exist image.txt set /a skipped+=2
if not exist create.txt set /a skipped+=5
rem The plan is checked before anything is written.
set /a lines=0, good=0
if exist image.txt for /f "tokens=1-4" %%a in (image.txt) do (set /a lines+=1& if not "%%c"=="" if "%%d"=="" set /a good+=1)
if exist image.txt if not "%lines% %good%"=="1 1" (echo FAIL image.txt: not one line of 3 fields& set /a failed+=1)
set folder=
if exist create.txt set /p folder=<create.txt
if exist create.txt if not defined folder (echo FAIL create.txt names no folder& set /a failed+=1)
rem Before a cut of the power the whole plan has to run: with a part of it left out, nothing is written.
if exist cut.txt if not %skipped%==0 (echo FAIL cut.txt, but image.txt or create.txt is not there& set /a failed+=1)
set drive=none
for /f %%i in ('disksum userdata') do set drive=%%i
if %drive%==none (echo FAIL no decrypted disk& disksum list& echo RESULT passed=0 failed=1 verdict=FAIL& call :end& call :nocut& goto :eof)
echo decrypted userdata: PhysicalDrive%drive%
disksum magic %drive% && set /a passed+=1 || (set /a failed+=1& disksum list)
for /f "tokens=1-3" %%a in (ranges.txt) do (
    set sum=
    for /f "tokens=1" %%h in ('disksum range %drive% %%a %%b') do set sum=%%h
    if not defined sum set sum=unread
    if "!sum!"=="%%c" (echo ok range %%a+%%b& set /a passed+=1) else (echo FAIL range %%a+%%b: !sum!& set /a failed+=1)
)
rem Our own f2fs code on it: a name that is not there, a folder, and an encrypted file or a small one, which it must refuse.
set part=
set /p part=<part.txt
call :refuse "/no such file" "no such file"
call :refuse "/media" "no such file"
call :refuse "/gsi_persistent_data" "unsupported"
if not %failed%==0 (echo FAIL a check failed: nothing is written& goto report)
if exist image.txt for /f "tokens=1-3" %%a in (image.txt) do call :image %%a %%b %%c
if not %failed%==0 goto report
if exist create.txt call :create
:report
rem Every image has to be detached again.
wvdctl list > list.txt || (echo FAIL list& set /a failed+=1)
for /f %%i in (list.txt) do (echo FAIL disk %%i is still attached& set /a failed+=1)
set /a ran=passed+failed, missing=planned-skipped-passed
set verdict=OK
if not %skipped%==0 set verdict=INCOMPLETE
if not %missing%==0 set verdict=FAIL
if not %failed%==0 set verdict=FAIL
echo RESULT passed=%passed% failed=%failed% planned=%planned% run=%ran% skipped=%skipped% verdict=%verdict%
call :end
if not exist cut.txt goto :eof
if %verdict%==OK (call :cut) else call :nocut
goto :eof

:image
rem Read only first: nothing can be written to an image before it has been seen to be the one that is meant.
call :attach %3 "" read || goto :eof
call :sum
if "%sum%"=="%1 %2" (echo ok %3: read& set /a passed+=1) else (echo FAIL %3: read: %sum%& set /a failed+=1& wvdctl detach %id%& goto :eof)
wvdctl detach %id% || (echo FAIL %3: detach& set /a failed+=1& goto :eof)
call :attach %3 || goto :eof
set new=
disksum write %id% %1 %2 %random% 300 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set new=%%h %%i
if not defined new (type sum.txt& echo FAIL %3: write& set /a failed+=1& wvdctl detach %id%& goto :eof)
disksum sync %id% %new% 200 || (echo FAIL %3: sync& set /a failed+=1& wvdctl detach %id%& goto :eof)
wvdctl detach %id% || (echo FAIL %3: detach& set /a failed+=1& goto :eof)
call :attach %3 || goto :eof
call :sum
if "%sum%"=="%1 %2" set new=nothing was written
if "%sum%"=="%new%" (echo ok %3: write& echo CONTENT %sum%& set /a passed+=1) else (echo FAIL %3: write: %new%, then %sum%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL %3: detach& set /a failed+=1)
goto :eof

:attach
set id=
rem Without a path the whole partition would be attached.
if "%~1"=="" (echo FAIL attach: no image named& set /a failed+=1& exit /b 1)
set write=-w
if "%~3"=="read" set write=
for /f "tokens=2" %%i in ('wvdctl attach %write% %~2 -p %part% %1') do set id=%%i
if not defined id (echo FAIL %1: attach& set /a failed+=1& exit /b 1)
set disk=none
for /f %%i in ('disksum find %id%') do set disk=%%i
if %disk%==none (echo FAIL %1: no disk& set /a failed+=1& wvdctl detach %id%& exit /b 1)
exit /b 0

:sum
set sum=
disksum \\.\PhysicalDrive%disk% > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set sum=%%h %%i
goto :eof

:refuse
wvdctl attach -f raw -p %part% %1 > out.txt 2>&1
type out.txt
find %2 out.txt >nul && (echo ok %~1& set /a passed+=1) || (echo FAIL %~1& set /a failed+=1)
goto :eof

rem New images on userdata, which grow; they stay there for Android to look at.
:create
for %%f in (vhdx vhd qcow2 img) do if !failed!==0 call :new %folder%/made.%%f %%f
if not %failed%==0 goto :eof
wvdctl create -p %part% 64M %folder%/gone.vhdx && wvdctl remove -p %part% %folder%/gone.vhdx && (echo ok remove& set /a passed+=1) || (echo FAIL remove& set /a failed+=1)
goto :eof

:new
wvdctl create -b 512 -p %part% 1G %1 || (echo FAIL %1: create& set /a failed+=1& goto :eof)
set raw=
if "%2"=="img" set raw=-f raw
call :attach %1 "%raw%" || goto :eof
set new=
disksum write %id% zeros 1073741824 %random% 600 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set new=%%h %%i
if not defined new (type sum.txt& echo FAIL %1: write& set /a failed+=1& wvdctl detach %id%& goto :eof)
wvdctl detach %id% || (echo FAIL %1: detach& set /a failed+=1& goto :eof)
call :attach %1 "%raw%" || goto :eof
call :sum
if "%sum%"=="%new%" (echo ok %1: made and written& echo MADE made.%2 %sum%& set /a passed+=1) else (echo FAIL %1: %new%, then %sum%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL %1: detach& set /a failed+=1)
goto :eof

rem After every RESULT: the end of what this round says
:end
if defined round echo ROUND %round% END
exit /b 0

rem Every end of a run that somebody waits for, unless it passed: the screen says so.
:nocut
if exist cut.txt (echo THE TEST FAILED OR IS NOT COMPLETE: DO NOT CUT THE POWER, RESTART NORMALLY)>con
exit /b 0

rem Only here is all of it written, detached and read again. What was detached has to be there after a cut of the power.
:cut
kdlog wait 2
if defined round (echo CUT ready %round%) else echo CUT ready
(echo.& echo ================================================================& echo   ALL IS WRITTEN AND CHECKED. DO NOT TOUCH THE DEVICE YET:& echo   cut the power only when the person at the computer says so& echo ================================================================)>con
goto :eof
