@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem What the system of make_bootdisk.sh starts, as \wvd\boot.cmd.
cd /d X:\wvd
echo START > result.txt
set bad=
ver >> result.txt
wpeinit >> result.txt 2>&1
wvdctl list >> result.txt 2>&1 || set bad=1
disksum list >> result.txt 2>&1 || set bad=1
rem Write to the system volume, through the virtual disk, and read it back.
copy /b X:\Windows\System32\ntoskrnl.exe + X:\Windows\System32\shell32.dll copy1.bin >> result.txt || set bad=1
copy copy1.bin copy2.bin >> result.txt || set bad=1
disksum copy1.bin copy2.bin >> result.txt 2>&1 || set bad=1
set one=
set two=
for /f "tokens=1,2" %%h in ('disksum copy1.bin') do set one=%%h %%i
for /f "tokens=1,2" %%h in ('disksum copy2.bin') do set two=%%h %%i
if not "%one%"=="%two%" set bad=1
chkdsk X: >> result.txt 2>&1
rem The same system as the tools made it, on a disk that winvdisks.sys has nothing to do with: for comparison.
for %%d in (C D E F G H) do if exist %%d:\wvd\boot.cmd (echo PRISTINE %%d: >> result.txt& chkdsk %%d: >> result.txt 2>&1)
rem Work on another disk, see make_realdisk.sh.
for %%d in (C D E F G H) do if exist %%d:\wvd\offline.cmd call %%d:\wvd\offline.cmd >> result.txt 2>&1 || set bad=1
if defined bad (echo RESULT failed>> result.txt) else echo RESULT done >> result.txt
kdlog wait 5
wpeutil shutdown
