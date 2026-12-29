@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem What the system of set_realdisk.sh starts, as \wvd\boot.cmd.
cd /d X:\wvd
start /min cmd /c "kdlog wait 1200 & wpeutil reboot"
call real.cmd > result.txt 2>&1
type result.txt | kdlog
kdlog wait 600
wpeutil reboot
