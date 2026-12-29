@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE instead of test.cmd: the speed of images on the decrypted userdata. part.txt: {GUID} of userdata. bench.txt: a
rem line "FORMAT SHA SIZE PATH" for each image: what it contains, which bench.exe checks before it writes to it.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
reg import cert.reg
pnputil /add-driver wvdufs.inf /install >nul
set rc=%errorlevel%
rem 259: nothing newer to add. 3010: the new driver runs only after a restart.
if %rc%==3010 (echo FAIL wvdufs needs a restart, the old driver is still the one that runs& echo RESULT failed& goto :eof)
if not %rc%==0 if not %rc%==259 (echo FAIL install wvdufs: %rc%& echo RESULT failed& goto :eof)
wvdctl install winvdisks.inf
set rc=%errorlevel%
if not %rc%==0 (echo FAIL wvdctl install: %rc%, a restart is needed or the driver does not run& echo RESULT failed& goto :eof)
kdlog wait 10
powercfg /setactive 8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c
set part=
set /p part=<part.txt
set /a failed=0, ran=0
set stop=
for /f "tokens=1-4" %%a in (bench.txt) do if not defined stop call :bench %%a %%b %%c %%d
if %ran%==0 (echo FAIL bench.txt names no image& set /a failed+=1)
if %failed%==0 (echo RESULT done) else echo RESULT failed=%failed%
goto :eof

:bench
set /a ran+=1
set id=
rem Without a path the whole partition would be attached.
if "%4"=="" (echo FAIL %1: bench.txt needs FORMAT SHA SIZE PATH& set /a failed+=1& goto :eof)
for /f "tokens=2" %%i in ('wvdctl attach -w -f %1 -p %part% %4') do set id=%%i
if not defined id (echo FAIL %1: attach& set /a failed+=1& goto :eof)
set disk=none
for /f %%i in ('disksum find %id%') do set disk=%%i
if %disk%==none (echo FAIL %1: no disk& set /a failed+=1& wvdctl detach %id%& goto :eof)
echo %1: PhysicalDrive%disk%
bench %id% 4096 6 %2 %3
set rc=%errorlevel%
rem 1: an I/O error while measuring, the next image is tried. Else but 0: the target is not what was to be written to, or
rem bench did not run: nothing more is done.
if %rc%==1 (echo FAIL %1: bench& set /a failed+=1& wvdctl detach %id%& goto :eof)
if not %rc%==0 (echo FAIL %1: bench: %rc%, the target was not accepted: STOPPED& set /a failed+=1, stop=1& wvdctl detach %id%& goto :eof)
rem The image has another content now: the line for the next run.
set sum=
disksum \\.\PhysicalDrive%disk% > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set sum=%%h %%i
if defined sum (echo bench.txt now: %1 %sum% %4) else (echo FAIL %1: sum& set /a failed+=1)
wvdctl detach %id% || (echo FAIL %1: detach& set /a failed+=1)
goto :eof
