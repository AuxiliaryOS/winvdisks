@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem What the PE of make_winpe.sh starts, as \wvd\run.cmd.
cd /d X:\wvd
echo PE | kdlog
wpeinit
rem In a virtual machine (vm_test.sh) a disk takes the output, and the machine ends. outname.txt names the file of this run on
rem it, which exactly one volume has to have. Without outname.txt no volume is written to.
if not exist outname.txt goto device
set /p name=<outname.txt
set /a found=0
for %%d in (C D E F G H I J K L) do if exist %%d:\%name% (set out=%%d:\%name%& set /a found+=1)
if not %found%==1 (echo FAIL %name%: volumes that have it: %found% | kdlog& wpeutil shutdown& goto :eof)
rem The end of the output is not on the disk by itself when Windows powers off: it is flushed, and the last line says how that
rem went. A run without that line did not finish. What the flush says goes into a file of its own, not between the results.
rem All of the output goes through one redirection: the file cannot be opened a second time while something that the test
rem started, or cmd itself, still holds it.
call :run > %out% 2>&1
disksum flush \\.\%out:~0,2% >> %out%.flush 2>&1
wpeutil shutdown
goto :eof
:device
set limit=1200& set after=600
rem cut.txt: somebody is going to cut the power, see userdata.cmd. It must not restart before.
if exist cut.txt (set limit=7200& set after=5400)
start /min cmd /c "kdlog wait %limit% & wpeutil reboot"
call test.cmd 2>&1 | kdlog
kdlog wait %after%
wpeutil reboot
goto :eof
:run
call test.cmd
disksum flush \\.\%out:~0,2% >> %out%.flush 2>&1
echo END flush %errorlevel%
rem That line is only in the cache, and a flush alone has not always brought the new length of the output to the disk:
rem another file is written, then flushed.
>> %out%.flush echo END is written
disksum flush \\.\%out:~0,2% >> %out%.flush 2>&1
exit /b 0
