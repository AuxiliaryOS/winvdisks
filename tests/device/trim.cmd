@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE instead of test.cmd: TRIM on images on the decrypted userdata. part.txt: {GUID} of userdata; image.txt as for
rem userdata.cmd. trim_guard.sh looks after the files around the image.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
set /a failed=0
reg import cert.reg || set /a failed+=1
pnputil /add-driver wvdufs.inf /install >nul
set rc=%errorlevel%
rem 259: nothing newer to add. 3010: the new driver runs only after a restart.
if %rc%==3010 (echo FAIL wvdufs needs a restart, the old driver is still the one that runs& echo RESULT failed& goto :eof)
if not %rc%==0 if not %rc%==259 set /a failed+=1
wvdctl install winvdisks.inf
set rc=%errorlevel%
if not %rc%==0 (echo FAIL wvdctl install: %rc%, a restart is needed or the driver does not run& echo RESULT failed& goto :eof)
kdlog wait 10
set part=
set image=
set id=
set /p part=<part.txt
set /a lines=0
for /f "tokens=1-4" %%a in (image.txt) do (set /a lines+=1& if "%%d"=="" (set sha=%%a& set size=%%b& set image=%%c))
if not %failed%==0 (echo FAIL install& echo RESULT failed& goto :eof)
rem Without a path the whole partition would be attached, and filled.
if not %lines%==1 set image=
if not defined image (echo FAIL image.txt: not one line of 3 fields& echo RESULT failed& goto :eof)
for /f "tokens=2" %%i in ('wvdctl attach -w -p %part% %image%') do set id=%%i
if not defined id (echo FAIL attach& echo RESULT failed& goto :eof)
set disk=none
for /f %%i in ('disksum find %id%') do set disk=%%i
if %disk%==none (echo FAIL no disk& echo RESULT failed& wvdctl detach %id%& goto :eof)
fsutil behavior query DisableDeleteNotify
disksum trim %id% %sha% %size% && (set result=done) || set result=failed
wvdctl detach %id% || set result=failed
echo RESULT %result%
