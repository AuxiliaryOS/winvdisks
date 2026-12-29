@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE instead of test.cmd, see growbench.sh: how fast an empty image grows when it is written from the front to the end.
rem grow.txt: a line "SHA SIZE PATH" for each image. The first writing of bench.exe, 1 MiB at a time, is the one that makes it grow.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
reg import cert.reg
wvdctl install winvdisks.inf
if not %errorlevel%==0 (echo FAIL wvdctl install: %errorlevel%& echo RESULT failed& goto :eof)
kdlog wait 5
set /a failed=0, ran=0
for /f "tokens=1-3" %%a in (grow.txt) do call :grow %%a %%b %%c
if %ran%==0 set failed=1
if %failed%==0 (echo RESULT done) else echo RESULT failed=%failed%
goto :eof

:grow
set /a ran+=1
set id=
for /f "tokens=2" %%i in ('wvdctl attach -w -f vhdx -p {77766469-736b-4000-9000-000000000001} %3') do set id=%%i
if not defined id (echo FAIL %3: attach& set /a failed+=1& goto :eof)
bench %id% 4096 6 %1 %2 > bench.out
set rc=%errorlevel%
for /f "tokens=*" %%l in ('findstr /c:"seq write" bench.out') do echo GROW %3 %%l
if not %rc%==0 (echo FAIL %3: bench: %rc%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL %3: detach& set /a failed+=1)
goto :eof
