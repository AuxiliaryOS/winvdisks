@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem What realboot.cmd runs on the device. run.txt, from set_realdisk.sh: the number of the run.
set run=
set /p run=<%~dp0run.txt
echo START run=%run%
set bad=
wpeinit
wvdctl list || set bad=1
disksum list || set bad=1
copy /b X:\Windows\System32\ntoskrnl.exe + X:\Windows\System32\shell32.dll copy1.bin || set bad=1
copy copy1.bin copy2.bin || set bad=1
disksum copy1.bin copy2.bin || set bad=1
set one=
set two=
for /f "tokens=1,2" %%h in ('disksum copy1.bin') do set one=%%h %%i
for /f "tokens=1,2" %%h in ('disksum copy2.bin') do set two=%%h %%i
if not "%one%"=="%two%" set bad=1
if defined bad (echo RESULT failed run=%run%) else echo RESULT done run=%run%
