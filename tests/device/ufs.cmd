@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE instead of test.cmd: let wvdufs.sys take the UFS controller, and only read. sums.txt: SHA-256 and name
rem of partitions, as another system reads them.
setlocal enabledelayedexpansion
cd /d %~dp0
echo START
reg import cert.reg
echo devices with an id of the inbox driver, there must be none:
pnputil /enum-devices /deviceid ACPI\QCOM24A5
echo ours:
pnputil /enum-devices /deviceid ACPI\CLFN0011
pnputil /add-driver wvdufs.inf /install
if %errorlevel%==3010 (echo FAIL wvdufs needs a restart, the old driver is still the one that runs& echo RESULT passed=0 failed=1 planned=0& goto :eof)
kdlog wait 15
pnputil /enum-devices /deviceid ACPI\CLFN0011 /drivers
disksum list
set /a passed=0, failed=0, planned=0
for /f "tokens=1,2" %%a in (sums.txt) do (
    set /a planned+=1
    set sum=
    for /f "tokens=1" %%h in ('disksum part %%b') do set sum=%%h
    if "!sum!"=="%%a" (echo ok %%b& set /a passed+=1) else (echo FAIL %%b: !sum!& set /a failed+=1)
)
if %planned%==0 (echo FAIL sums.txt names no partition& set /a failed+=1)
echo RESULT passed=!passed! failed=!failed! planned=!planned!
