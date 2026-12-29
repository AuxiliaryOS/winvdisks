@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem make_realdisk.sh puts this on the second disk, with run.txt: the number of its run. boot.cmd calls it: add wvdufs.sys to
rem the system on that disk.
set run=
set /p run=<%~dp0run.txt
echo OFFLINE %~d0
dism /image:%~d0\ /scratchdir:%~dp0tmp /add-driver /driver:%~dp0ufs\wvdufs.inf /forceunsigned
set rc=%errorlevel%
echo OFFLINE run=%run% rc=%rc%
dism /image:%~d0\ /scratchdir:%~dp0tmp /get-drivers
exit /b %rc%
