@echo off
rem SPDX-License-Identifier: GPL-2.0-or-later
rem Runs in WinPE: install winvdisks.sys, then for each image of expected.txt (made by make_payload.sh): attach it,
rem compare the disk with the sum QEMU gives, write to it, and see that the writes are there after attaching it again.
rem Then let Windows format and use a virtual disk, keep the disks that parents of differencing images are on attached, and
rem attach one the way it is done at start.
rem RESULT verdict: OK only if every planned check ran and passed; INCOMPLETE if some were skipped.
setlocal enabledelayedexpansion
cd /d %~dp0
if "%1"=="watcher" goto watcher
echo START
set /a passed=0, failed=0, planned=0, skipped=0
rem How :attach attaches: writable, but for an image whose content has not been compared yet.
set write=-w
rem The whole plan is checked before anything is written or installed: every file that the checks need, and ten lines in
rem expected.txt, each of a known kind with its fields, for one of the ten images. That makes 60 checks. Anything else stops here.
for %%n in (disk.raw dyn.vhd fixed.vhd disk.vhdx zlib.qcow2 zstd.qcow2 fsdisk.qcow2 empty.vhdx grow.qcow2 par.sum par-a-base.vhdx par-a-child.vhdx par-b-base.vhdx par-b-mid.vhdx par-b-top.vhdx par-c-base.vhdx par-c-one.vhdx par-c-two.vhdx dup.sum dup-a.qcow2 dup-b.qcow2 dup-c.qcow2) do if not exist %%n (echo FAIL %%n is not there& set /a failed+=1)
set /a lines=0, known=0
for /f "tokens=1-6" %%a in (expected.txt) do (set /a lines+=1& call :line %%a %%b %%c %%d %%e %%f)
for %%n in (disk.raw dyn.vhd fixed.vhd disk.vhdx zlib.qcow2 zstd.qcow2) do call :listed file %%n
for %%n in (1 2 3 4) do call :listed part {77766469-736b-4000-8000-00000000000%%n}
if not "%lines% %known% %failed%"=="10 10 0" (echo FAIL the plan is not complete: %lines% lines in expected.txt, %known% known. Nothing is written& echo RESULT passed=0 failed=1 planned=60 run=0 skipped=60 verdict=FAIL& goto :eof)
reg import cert.reg
wvdctl install winvdisks.inf || goto fail
rem W: goes only where this script puts it: Windows gives new volumes no letter of its own.
mountvol /n || goto fail
rem A folder of this run for the images it makes.
set run=run%random%%random%
rem only-mounted.txt: the part with the partitions that Windows mounts, on its own, while it is worked on. No verdict.
if exist only-mounted.txt goto only_mounted
rem The blocks to run: the words of part.txt next to the output file (vm_parts.sh puts it there); without it all of them.
rem They run in the order of this list, whatever the file says: boot and pending have to be last. Each block stands alone.
set all=files partitions windows growing parents extras boot pending
set size_files=12& set size_partitions=9& set size_windows=3& set size_growing=15
set size_parents=10& set size_extras=7& set size_boot=3& set size_pending=1
set parts=
if defined out if exist %out:~0,2%\part.txt for /f "usebackq tokens=*" %%l in ("%out:~0,2%\part.txt") do set parts=!parts! %%l
if not defined parts set parts=%all%
rem A name that is not one of the list, or one that comes twice, stops the run: what it checks is counted by them.
set unknown=
for %%p in (%parts%) do (
    if not defined size_%%p set unknown=%%p
    if defined run_%%p set unknown=%%p
    set run_%%p=1
)
if defined unknown (echo FAIL part.txt: %unknown%& echo RESULT passed=0 failed=1 planned=0 run=0 skipped=0 verdict=FAIL& goto :eof)
set /a want=0
set blocks=
for %%p in (%all%) do if defined run_%%p (set /a want+=size_%%p& set blocks=!blocks! %%p)
echo BLOCKS%blocks%
for %%p in (%blocks%) do (
    echo BLOCK %%p at !time!
    call :block_%%p
)
echo BLOCK end at %time%
call :watch_end
wvdctl list
set /a ran=passed+failed, missing=planned-skipped-passed
set verdict=OK
if not %skipped%==0 set verdict=INCOMPLETE
if not %missing%==0 set verdict=FAIL
if not %failed%==0 set verdict=FAIL
rem As many as the blocks that were run have: all of them have 60.
if not %planned%==%want% set verdict=FAIL
echo RESULT passed=%passed% failed=%failed% planned=%planned% run=%ran% skipped=%skipped% verdict=%verdict%
goto :eof

:block_files
for /f "tokens=1-5" %%a in (expected.txt) do if %%a==file (set /a planned+=2& call :image %%b %%c %%d)
goto :eof

:block_partitions
set fsdisk=none
call :attach fsdisk.qcow2 && set fsdisk=!id!
rem Windows must have none of its partitions mounted while images on them are written: it has its own cache and map of them,
rem and refuses what is written under it (README). The disk is offline for that. Its volumes have to be there first, so
rem that each is dismounted and its file system closes what it has open; else no image on them is checked.
if not "%fsdisk%"=="none" kdlog wait 5
if not "%fsdisk%"=="none" disksum offline %fsdisk% || (echo FAIL fsdisk: not offline, the images on it are not checked& set /a failed+=1)
for /f "tokens=1-5" %%a in (expected.txt) do if %%a==part (set /a planned+=2& call :image %%b %%c "-p %%d" %%e)
set /a planned+=1
if not "%fsdisk%"=="none" call :mounted %fsdisk%
wvdctl detach %fsdisk% || set /a failed+=1
goto :eof

:block_windows
set /a planned+=1
call :windows
rem The volume that :windows made is what :held uses.
set /a planned+=2
call :held
goto :eof

:block_growing
set /a planned+=15
call :growing
goto :eof

:block_parents
set /a planned+=10
call :parents
goto :eof

:block_extras
set /a planned+=7
call :extras
goto :eof

rem The boot disk and the disk that it is on stay attached.
:block_boot
set /a planned+=3
call :boot
goto :eof

rem What it does leaves Windows wanting a restart.
:block_pending
set /a planned+=1
call :pending
goto :eof

:fail
echo RESULT install failed
goto :eof
:only_mounted
set fsdisk=none
call :attach fsdisk.qcow2 && set fsdisk=!id!
if not "%fsdisk%"=="none" kdlog wait 5
if not "%fsdisk%"=="none" disksum offline %fsdisk% || (echo FAIL fsdisk: not offline, the images on it are not checked& set /a failed+=1)
for /f "tokens=1-5" %%a in (expected.txt) do if %%a==part call :image %%b %%c "-p %%d" %%e
if not "%fsdisk%"=="none" call :mounted %fsdisk%
wvdctl detach %fsdisk%
echo detach of fsdisk: exit %errorlevel%
echo RESULT only-mounted passed=%passed% failed=%failed% verdict=PARTIAL
goto :eof

rem ATTACH-ARGUMENTS: sets id and drive
:attach
set id=
set drive=none
for /f "tokens=2" %%i in ('wvdctl attach %write% %*') do set id=%%i
if not defined id (echo FAIL %*: attach& set /a failed+=1& exit /b 1)
for /f %%i in ('disksum find %id%') do set drive=%%i
if %drive%==none (echo FAIL %*: no disk& set /a failed+=1& wvdctl detach %id%& exit /b 1)
exit /b 0

rem SUM SIZE IMAGE [PATH]
:image
rem After the first image that failed, none is attached or written any more.
if not %failed%==0 goto :eof
set args=%~3
if "%~x3"==".raw" set args=-f raw %3
if not "%4"=="" set args=%args% "%~4"
if not "%4"=="" set args=%args:Virtual_Disks=Virtual Disks%
rem Read only first: nothing can be written to an image before it has been seen to be the one that is meant.
set write=
call :attach %args% || (set write=-w& goto :eof)
set write=-w
call :sum
if not "%sum%"=="%1 %2" (echo FAIL %args%: read: %sum%& set /a failed+=1& wvdctl detach %id%& goto :eof)
echo ok %args%: read
set /a passed+=1
wvdctl detach %id% || (echo FAIL %args%: detach& set /a failed+=1& goto :eof)
call :attach %args% || goto :eof
set new=
disksum write %id% %1 %2 %random% 150 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set new=%%h %%i
if not defined new (type sum.txt& echo FAIL %args%: write& set /a failed+=1& wvdctl detach %id%& goto :eof)
wvdctl detach %id% || (echo FAIL %args%: detach& set /a failed+=1)
call :attach %args% || goto :eof
call :sum
if "%sum%"=="%1 %2" set new=nothing was written
if "%sum%"=="%new%" (echo ok %args%: write& set /a passed+=1) else (echo FAIL %args%: write: %new%, then %sum%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL %args%: detach& set /a failed+=1)
goto :eof

rem ID: the disk with a partition for each file system. With it online, Windows mounts the NTFS and the FAT32 one. An image on
rem those is then not written, and each in the one way that is meant: the NTFS one is refused for the log that Windows has not
rem replayed, the FAT32 one attaches and its write fails. The image files themselves, read through Windows, are the same before
rem and after, and chkdsk finds both volumes clean.
:mounted
set bad=
set fsid=%1
rem What the FAT32 image reads as, for the write that is to fail: nothing is written to a disk that does not read as it should.
call :content 4 before4
if not defined before4 set bad=%bad% fat-image-unread
rem Online, Windows mounts the two volumes, with automount off, too. It names them nowhere then, so they are taken by their
rem devices, each asked which disk it is on.
set online=
disksum online %1 && set online=1
kdlog wait 5
set /a volumes=0
for /l %%n in (1,1,31) do call :find_image %%n
rem Only with both volumes of this disk mounted is anything said by a write that fails: else nothing is checked or written.
if not defined online set bad=%bad% not-checked-not-online
if not %volumes%==2 set bad=%bad% not-checked-images-found-%volumes%
if defined bad goto mounted_judged
wvdctl attach -w -p {77766469-736b-4000-8000-000000000003} "/Virtual Disks/Windows.vhdx" > out.txt 2>&1
type out.txt
findstr /x /c:"attach: unsupported image feature" out.txt > nul || set bad=%bad% ntfs-not-refused-for-its-log
for /f "tokens=2" %%i in ('findstr /b /c:"disk " out.txt') do wvdctl detach %%i
call :write_under_windows
kdlog wait 5
for /l %%n in (1,1,%volumes%) do call :check_image %%n
:mounted_judged
disksum offline %1 || set bad=%bad% offline
if not defined bad (echo ok mounted by Windows: not written, and clean& set /a passed+=1) else (echo FAIL mounted by Windows:%bad%& set /a failed+=1)
goto :eof

rem DEVICE-NUMBER: if the volume \Device\HarddiskVolumeN is on the disk fsid and has the image, the number and the sum of
rem the image file are kept
:find_image
disksum ondisk %fsid% \\?\GLOBALROOT\Device\HarddiskVolume%1\ || goto :eof
set sum=
disksum "\\?\GLOBALROOT\Device\HarddiskVolume%1\Virtual Disks\Windows.vhdx" > sum.txt 2>&1 || goto :eof
for /f "tokens=1,2" %%h in (sum.txt) do set sum=%%h %%i
if not defined sum goto :eof
set /a volumes+=1
set "volume_!volumes!=%1"
set "sum_!volumes!=!sum!"
echo volume !volumes!: HarddiskVolume%1
echo volume !volumes! image before: !sum!
goto :eof

rem NUMBER: the image file of that volume reads as before, and chkdsk, which wants a drive letter, finds the volume clean
:check_image
set sum=
disksum "\\?\GLOBALROOT\Device\HarddiskVolume!volume_%1!\Virtual Disks\Windows.vhdx" > sum.txt 2>&1 && for /f "tokens=1,2" %%h in (sum.txt) do set sum=%%h %%i
if not defined sum (set bad=%bad% image-file-%1-unread) else if not "!sum!"=="!sum_%1!" set bad=%bad% image-file-%1-changed
echo volume %1 image after: !sum!
disksum dos Z !volume_%1! || (set bad=!bad! letter-%1& goto :eof)
chkdsk Z: > chk.txt
set code=!errorlevel!
echo volume %1 chkdsk exit !code!
if not !code!==0 (type chk.txt& set bad=!bad! chkdsk-%1)
disksum undos Z !volume_%1! || set bad=!bad! letter-%1-stays
goto :eof

rem NUMBER NAME: NAME gets what the image on that partition reads as, and stays undefined if it cannot be read
:content
set %2=
set sum=
set id=
wvdctl attach -p {77766469-736b-4000-8000-00000000000%1} "/Virtual Disks/Windows.vhdx" > out.txt 2>&1
type out.txt
for /f "tokens=2" %%i in ('findstr /b /c:"disk " out.txt') do set id=%%i
if not defined id goto :eof
set drive=
for /f %%i in ('disksum find %id%') do set drive=%%i
if not defined drive set drive=none
if not %drive%==none call :sum
wvdctl detach %id% || set bad=%bad% content-detach-%1
if defined sum set "%2=%sum%"
goto :eof

rem The FAT32 image attaches writable while Windows has its volume. The write is what Windows has to refuse, and the message
rem of disksum has to say that it was the write.
:write_under_windows
set id=
wvdctl attach -w -p {77766469-736b-4000-8000-000000000004} "/Virtual Disks/Windows.vhdx" > out.txt 2>&1
type out.txt
for /f "tokens=2" %%i in ('findstr /b /c:"disk " out.txt') do set id=%%i
if not defined id (set bad=%bad% fat-not-attached& goto :eof)
set drive=
for /f %%i in ('disksum find %id%') do set drive=%%i
if not defined drive (set bad=%bad% fat-no-disk& wvdctl detach %id%& goto :eof)
disksum write %id% %before4% 1 50 > w.txt 2>&1
set rc=%errorlevel%
type w.txt
if %rc%==0 set bad=%bad% written-under-Windows
findstr /c:": write error " w.txt > nul || set bad=%bad% no-write-error
rem The detach has to say that the disk is gone and that the last writes may not be in the image, and the disk has to be gone.
wvdctl detach %id% 2> detach.txt
set rc=%errorlevel%
type detach.txt
echo detach after the failed write: exit %rc%
if not %rc%==1 set bad=%bad% detach-status-%rc%
findstr /b /c:"detach: the disk is gone, but the last writes may not be in the image" detach.txt > nul || set bad=%bad% detach-message
set left=
for /f %%i in ('disksum find %id%') do set left=%%i
if not "%left%"=="none" set bad=%bad% disk-not-gone
goto :eof

:sum
set sum=
disksum \\.\PhysicalDrive%drive% > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set sum=%%h %%i
goto :eof

rem Attach at start: restart the bus with a boot disk configured, whose partition turns up later.
:boot
kdlog wait 2
wvdctl boot -p {77766469-736b-4000-8000-000000000001} "/Virtual Disks/Windows.vhdx" || (echo FAIL boot: configure& set /a failed+=1& goto boot_off)
pnputil /enum-devices /deviceid ROOT\winvdisks
pnputil /restart-device /deviceid ROOT\winvdisks
set restart=%errorlevel%
echo restart: %restart%
if not %restart%==0 (echo FAIL boot: restart& set /a failed+=1& goto boot_off)
kdlog wait 2
set fsdisk=none
call :attach fsdisk.qcow2 && set fsdisk=!id!
kdlog wait 3
wvdctl list > list.txt
type list.txt
set boot=
for /f "tokens=1" %%i in ('findstr /c:"Windows.vhdx" list.txt') do set boot=%%i
if not defined boot (echo FAIL boot disk& set /a failed+=1& goto boot_off)
echo ok boot disk
set /a passed+=1
if "%fsdisk%"=="none" goto boot_off
rem While the boot disk is attached, the disk that it is on stays, and it reads as before.
set drive=none
for /f %%i in ('disksum find %boot%') do set drive=%%i
call :sum
set before=%sum%
if not defined before (echo FAIL boot: read& set /a failed+=1& goto boot_off)
rem Only "the disk stays", the driver's busy, is a refusal: a detach that times out or loses writes fails too.
wvdctl detach %fsdisk% 2> detach.txt
set rc=%errorlevel%
type detach.txt
set refused=
if %rc%==1 findstr /b /c:"detach: the disk stays: " detach.txt > nul && set refused=1
if defined refused (echo ok boot: detach is refused& set /a passed+=1) else (echo FAIL boot: detach of the disk of the boot disk was not refused as busy, status %rc%& set /a failed+=1)
call :sum
if "%sum%"=="%before%" (echo ok boot: content& set /a passed+=1) else (echo FAIL boot: content: %before%, then %sum%& set /a failed+=1)
:boot_off
wvdctl boot off || (echo FAIL boot: off& set /a failed+=1)
goto :eof

rem FILE COPY: count into bad when they differ, or one cannot be read
:same
call :hash %1 one
call :hash %2 two
if not defined one (set /a bad+=1& goto :eof)
if not "%one%"=="%two%" set /a bad+=1
goto :eof

rem FILE NAME: NAME gets the sum and length of FILE, and stays undefined if it cannot be read
:hash
set %2=
disksum %1 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set %2=%%h %%i
goto :eof

rem One partition on disk id, which has nothing on it and size bytes; NTFS with the label tag on it, and W:. vol is the
rem volume's name. format does not take that, only W:, so what W: is gets asked right before and after.
:make
set vol=
disksum gpt %id% zeros %size% || exit /b 1
for /f %%v in ('disksum volume %id% %size%') do set vol=%%v
if not defined vol exit /b 1
disksum isvolume %id% %size% %vol% || exit /b 1
disksum letter %id% %size% %vol% W || exit /b 1
disksum isletter %id% %size% %vol% W || exit /b 1
format W: /fs:ntfs /q /y /v:%tag% || exit /b 1
disksum isvolume %id% %size% %vol% || exit /b 1
disksum isletter %id% %size% %vol% W
exit /b %errorlevel%

rem Is W: still that volume, and the one that was formatted with the label %tag%? Only then is it written to, or its letter
rem removed.
:mine
disksum isletter %id% %size% %vol% W || exit /b 1
vol W: 2>nul | find /i "%tag%" >nul
exit /b %errorlevel%

:unletter
disksum unletter %id% %size% %vol% W
exit /b %errorlevel%

rem A disk used as Windows uses one.
:windows
call :attach empty.vhdx || goto :eof
set tag=WVD%random%%random%
set size=419430400
call :make || (echo FAIL windows: no new volume at W:& set /a failed+=1& wvdctl detach %id%& goto :eof)
call :mine || (echo FAIL windows: W: is not the new volume& set /a failed+=1& wvdctl detach %id%& goto :eof)
md W:\t
set /a files=0
for %%f in (X:\Windows\System32\n*.dll X:\Windows\System32\drivers\n*.sys) do (copy /y "%%f" W:\t >nul && set /a files+=1)
echo %files% files copied
call :unletter || (echo FAIL windows: unletter& set /a failed+=1)
wvdctl detach %id% || (echo FAIL windows: detach& set /a failed+=1)
call :attach empty.vhdx || goto :eof
disksum online %id% && disksum letter %id% %size% %vol% W && call :mine || (echo FAIL windows: W: is not the volume of before& set /a failed+=1& wvdctl detach %id%& goto :eof)
set bad=0
for %%f in (X:\Windows\System32\n*.dll X:\Windows\System32\drivers\n*.sys) do call :same "%%f" "W:\t\%%~nxf"
chkdsk W: > chk.txt
set chk=%errorlevel%
type chk.txt
if %files% gtr 10 if %bad%==0 if %chk%==0 (echo ok windows: %files% files& set /a passed+=1& goto windows_end)
echo FAIL windows: %files% files, %bad% differ, chkdsk %chk%
set /a failed+=1
:windows_end
call :unletter || (echo FAIL windows: unletter& set /a failed+=1)
wvdctl detach %id% || (echo FAIL windows: detach& set /a failed+=1)
goto :eof

rem While a file is open on the volume of :windows, a detach is refused and the disk stays as it was; after the file is closed
rem it goes. With -f it goes at once, open file or not.
:held
call :attach empty.vhdx || goto :eof
call :windows_volume || goto :eof
set bad=
copy /y /b X:\Windows\System32\shell32.dll W:\held.bin > nul || set bad=copy
start "" /b cmd /c "kdlog wait 20 > W:\open.txt" >nul 2>&1 <nul
kdlog wait 3
wvdctl detach %id% > out.txt 2> err.txt
set rc=%errorlevel%
type err.txt
if not %rc%==1 set bad=%bad% status-%rc%
findstr /c:"is in use, so it stays" err.txt > nul || set bad=%bad% message
call :mine || set bad=%bad% volume-gone
copy /y /b X:\Windows\System32\ntdll.dll W:\later.bin > nul || set bad=%bad% no-write-after-refusal
kdlog wait 25
call :unletter || set bad=%bad% unletter
wvdctl detach %id% || set bad=%bad% detach-after-close
call :attach empty.vhdx || goto :eof
call :windows_volume || goto :eof
for %%f in (shell32:held ntdll:later) do for /f "tokens=1,2 delims=:" %%a in ("%%f") do call :same X:\Windows\System32\%%a.dll W:\%%b.bin %%b
if not defined bad (echo ok held: refused while open, then detached& set /a passed+=1) else (echo FAIL held:%bad%& set /a failed+=1)
set bad=
start "" /b cmd /c "kdlog wait 20 > W:\open.txt" >nul 2>&1 <nul
kdlog wait 3
wvdctl detach -f %id% || set bad=status
call :attach empty.vhdx || goto :eof
call :windows_volume || goto :eof
chkdsk W: > chk.txt || (type chk.txt& set bad=%bad% chkdsk)
call :unletter || set bad=%bad% unletter
wvdctl detach %id% || set bad=%bad% detach
if not defined bad (echo ok held: pulled with -f& set /a passed+=1) else (echo FAIL held, -f:%bad%& set /a failed+=1)
goto :eof

rem The volume of :windows on disk id, at W: again
:windows_volume
disksum online %id% && disksum letter %id% %size% %vol% W && call :mine && exit /b 0
echo FAIL held: W: is not the volume of before
set /a failed+=1
wvdctl detach %id%
exit /b 1

rem New images on ext4 and f2fs, and one as a file of Windows. All of them grow while they are written.
:growing
call :attach grow.qcow2 || goto :eof
set growing=%id%
md %run% || (echo FAIL growing: folder& set /a failed+=1& wvdctl detach %growing%& goto :eof)
for %%p in (ext4:77766469-736b-4000-8000-000000000101 f2fs:77766469-736b-4000-8000-000000000102) do for /f "tokens=1,2 delims=:" %%a in ("%%p") do (
    for %%f in (vhdx vhd qcow2) do call :grow %%a %%f "-p {%%b}" /disks/%run%/test.%%f
    call :grow %%a raw "-f raw -p {%%b}" /disks/%run%/test.img
)
for %%f in (vhdx vhd qcow2) do call :grow windows %%f "" X:\wvd\%run%\new.%%f
for %%p in (ext4:77766469-736b-4000-8000-000000000101 f2fs:77766469-736b-4000-8000-000000000102) do for /f "tokens=1,2 delims=:" %%a in ("%%p") do call :full %%a %%b
rem What Linux had left on them is as it was.
for %%p in (ext4:77766469-736b-4000-8000-000000000101 f2fs:77766469-736b-4000-8000-000000000102) do for /f "tokens=1,2 delims=:" %%a in ("%%p") do call :kept %%a %%b
wvdctl detach %growing% || (echo FAIL growing: detach& set /a failed+=1)
goto :eof

rem While a differencing image is attached, the disks that its parents are on stay, and it reads as before. The disks below
rem are NTFS in folders, without a drive letter; their images are VHD, whose small blocks leave room on the RAM disk.
rem The folders, and the children that are not in one of them, are on a disk of their own, V:, as the RAM disk of the PE takes
rem no mount points. The differencing images, par-*.vhdx, are of make_payload.sh: wvdctl makes them only on ext4 and f2fs.
:parents
rem Every command is shown from here on, and a case that hangs is ended: what it hung in is the last one before TIMEOUT.
echo on
set made=
for /f "tokens=1,2" %%h in (par.sum) do set made=%%h %%i
if not defined made (echo FAIL parents: par.sum& set /a failed+=1& echo off& goto :eof)
call :watch "parent in a folder"
set images=%cd%\%run%\par
md %images% || (echo FAIL parents: folder& set /a failed+=1& goto :eof)
call :disk %images%\root.vhd || (echo FAIL parents: the disk of the folders& set /a failed+=1& goto :eof)
set rootid=%id%& set rootvol=%vol%
call :unletter && disksum letter %id% %size% %vol% V || (echo FAIL parents: V:& set /a failed+=1& goto :eof)
set root=V:\par
rem a: the parent is on another disk, reached through the folder that its volume is mounted in.
md %root%\a || (echo FAIL parents: folder& set /a failed+=1& goto parents_end)
call :below %root%\a\mnt am || (echo FAIL parent in a folder: the disk below& set /a failed+=1& goto parents_b)
set under=%id%
copy /b par-a-base.vhdx %root%\a\mnt\base.vhdx > nul || (echo FAIL parent in a folder: the parent& set /a failed+=1& goto parents_b)
copy /b par-a-child.vhdx %root%\a\child.vhdx > nul || (echo FAIL parent in a folder: the child& set /a failed+=1& goto parents_b)
call :attach %root%\a\child.vhdx || goto parents_b
set top=%id%& set topdrive=%drive%
call :refused %under% && (echo ok parent in a folder: detach is refused& set /a passed+=1) || (echo FAIL parent in a folder: detach of the disk below was not refused as busy& set /a failed+=1)
call :reads %topdrive% && (echo ok parent in a folder: content& set /a passed+=1) || (echo FAIL parent in a folder: content: !sum!& set /a failed+=1)
wvdctl detach %top% || (echo FAIL parent in a folder: detach of the child& set /a failed+=1)
mountvol %root%\a\mnt /d
wvdctl detach %under% && (echo ok parent in a folder: released& set /a passed+=1) || (echo FAIL parent in a folder: the disk below stays& set /a failed+=1)
del %images%\am.vhd
rem b: three levels, each image on another disk.
:parents_b
call :watch "three levels"
md %root%\b || (echo FAIL three levels: folder& set /a failed+=1& goto parents_end)
call :below %root%\b\g bg || (echo FAIL three levels: first disk& set /a failed+=1& goto parents_c)
set g=%id%
copy /b par-b-base.vhdx %root%\b\g\base.vhdx > nul || (echo FAIL three levels: the base& set /a failed+=1& goto parents_c)
call :below %root%\b\p bp || (echo FAIL three levels: second disk& set /a failed+=1& goto parents_c)
set p=%id%
copy /b par-b-mid.vhdx %root%\b\p\mid.vhdx > nul || (echo FAIL three levels: the middle one& set /a failed+=1& goto parents_c)
call :below %root%\b\c bc || (echo FAIL three levels: third disk& set /a failed+=1& goto parents_c)
set c=%id%
copy /b par-b-top.vhdx %root%\b\c\top.vhdx > nul || (echo FAIL three levels: the top one& set /a failed+=1& goto parents_c)
call :attach %root%\b\c\top.vhdx || goto parents_c
set top=%id%& set topdrive=%drive%
set bad=
for %%i in (%g% %p% %c%) do call :refused %%i || set bad=!bad! %%i
if not defined bad (echo ok three levels: detach is refused& set /a passed+=1) else (echo FAIL three levels: detach was not refused as busy for%bad%& set /a failed+=1)
call :reads %topdrive% && (echo ok three levels: content& set /a passed+=1) || (echo FAIL three levels: content: !sum!& set /a failed+=1)
set bad=
wvdctl detach %top% || set bad=%bad% top
for %%f in (c p g) do mountvol %root%\b\%%f /d
for %%i in (%c% %p% %g%) do wvdctl detach %%i || set bad=!bad! %%i
if not defined bad (echo ok three levels: released& set /a passed+=1) else (echo FAIL three levels: not released:%bad%& set /a failed+=1)
del %images%\bg.vhd %images%\bp.vhd %images%\bc.vhd
rem c: two children of one parent.
:parents_c
call :watch "two children"
md %root%\c || (echo FAIL two children: folder& set /a failed+=1& goto parents_end)
call :below %root%\c\mnt cm || (echo FAIL two children: the disk below& set /a failed+=1& goto parents_end)
set under=%id%
copy /b par-c-base.vhdx %root%\c\mnt\base.vhdx > nul || (echo FAIL two children: the parent& set /a failed+=1& goto parents_end)
copy /b par-c-one.vhdx %root%\c\one.vhdx > nul || (echo FAIL two children: the first& set /a failed+=1& goto parents_end)
copy /b par-c-two.vhdx %root%\c\two.vhdx > nul || (echo FAIL two children: the second& set /a failed+=1& goto parents_end)
call :attach %root%\c\one.vhdx || goto parents_end
set one=%id%
call :attach %root%\c\two.vhdx || goto parents_end
set two=%id%& set twodrive=%drive%
call :refused %under% && (echo ok two children: detach is refused& set /a passed+=1) || (echo FAIL two children: detach of the disk below was not refused as busy& set /a failed+=1)
wvdctl detach %one% || (echo FAIL two children: detach of the first& set /a failed+=1)
call :refused %under% && (echo ok two children: still refused for the second& set /a passed+=1) || (echo FAIL two children: the disk below was not held for the second& set /a failed+=1)
call :reads %twodrive% && (echo ok two children: content& set /a passed+=1) || (echo FAIL two children: content: !sum!& set /a failed+=1)
wvdctl detach %two% || (echo FAIL two children: detach of the second& set /a failed+=1)
mountvol %root%\c\mnt /d
wvdctl detach %under% && (echo ok two children: released& set /a passed+=1) || (echo FAIL two children: the disk below stays& set /a failed+=1)
del %images%\cm.vhd
:parents_end
del watch.txt
echo off
disksum unletter %rootid% 209715200 %rootvol% V && wvdctl detach %rootid% || (echo FAIL parents: the disk of the folders stays& set /a failed+=1)
del %images%\root.vhd
goto :eof

rem IMAGE: a new disk with NTFS on it, at W:. Sets id and vol.
:disk
wvdctl create 200M %1 || exit /b 1
call :attach %1 || exit /b 1
set tag=WVD%random%%random%
set size=209715200
call :make > make.log 2>&1 && call :mine && exit /b 0
type make.log
wvdctl detach %id%
exit /b 1

rem FOLDER NAME: a new disk, NAME.vhd, with NTFS that is mounted in FOLDER. Sets id.
:below
md %1 || exit /b 1
call :disk %images%\%2.vhd || exit /b 1
call :unletter && mountvol %1 %vol% && exit /b 0
echo FAIL %1: not mounted
wvdctl detach %id%
exit /b 1

rem W: taken by another volume, a detach that has to be asked again, the removal of a disk that another one lies on, and
rem partitions that have one GUID.
:extras
echo on
call :watch "drive letter taken"
set images=%cd%\%run%\extra
md %images% || (echo FAIL extras: folder& set /a failed+=1& goto extras_end)
set suma=
set sumb=
for /f "tokens=1,2" %%h in (dup.sum) do if not defined suma (set suma=%%h %%i) else set sumb=%%h %%i
if not defined sumb (echo FAIL extras: dup.sum& set /a failed+=1& goto extras_end)
call :disk %images%\one.vhd || (echo FAIL letter: first disk& set /a failed+=1& goto extras_dup)
set first=%id%& set firstvol=%vol%& set firsttag=%tag%& set firstsize=%size%
wvdctl create 200M %images%\two.vhd || (echo FAIL letter: second disk& set /a failed+=1& goto extras_dup)
call :attach %images%\two.vhd || goto extras_dup
set bad=
disksum gpt %id% zeros %firstsize% || set bad=gpt
set vol=
for /f %%v in ('disksum volume %id% %firstsize%') do set vol=%%v
if not defined vol set bad=%bad% volume
disksum letter %id% %firstsize% %vol% W > letter.txt 2>&1 && set bad=%bad% letter-given
type letter.txt
findstr /c:" is in use and is not disk " letter.txt > nul || set bad=%bad% not-refused-for-being-taken
disksum isletter %first% %firstsize% %firstvol% W || set bad=%bad% first-lost
vol W: 2>nul | find /i "%firsttag%" > nul || set bad=%bad% label
if not defined bad (echo ok letter: W: of another volume is left to it& set /a passed+=1) else (echo FAIL letter:%bad%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL letter: detach& set /a failed+=1)
disksum unletter %first% %firstsize% %firstvol% W || (echo FAIL letter: unletter& set /a failed+=1)
rem A disk that is held open and pulled with -f: the detach gives up after ten seconds; asked again after it was let go, it
rem succeeds.
call :watch "detach asked again"
set drive=
for /f %%i in ('disksum find %first%') do set drive=%%i
if not defined drive (echo FAIL detach asked again: no disk& set /a failed+=1& goto extras_dup)
start "" /b cmd /c "kdlog wait 40 < \\.\PhysicalDrive%drive%" >nul 2>&1
kdlog wait 3
wvdctl detach -f %first% 2> detach.txt
set rc=%errorlevel%
type detach.txt
set bad=
if not %rc%==1 set bad=no-time-out
findstr /b /c:"detach: not finished" detach.txt > nul || set bad=%bad% message
kdlog wait 45
wvdctl detach -f %first% || set bad=%bad% again
call :attach %images%\one.vhd && wvdctl detach !id! || set bad=%bad% attach-after
if not defined bad (echo ok detach asked again& set /a passed+=1) else (echo FAIL detach asked again:%bad%& set /a failed+=1)
:extras_dup
call :watch "removal of the disk below"
set guid={77766469-736b-4000-8000-0000000000d1}
call :attach dup-a.qcow2 || goto extras_end
set under=%id%
set write=
call :attach -p %guid% /child.vhdx || (set write=-w& goto extras_end)
set write=-w
set top=%id%& set topdrive=%drive%
rem Forced, too, it is refused. Not by pnputil: a removal that is refused there leaves the device waiting for a restart.
set bad=
wvdctl detach -f %under% 2> detach.txt
if not errorlevel 1 set bad=detached
type detach.txt
findstr /b /c:"detach: the disk stays: " detach.txt > nul || set bad=%bad% message
wvdctl list > list.txt
findstr /b /c:"%under%  " list.txt > nul || set bad=%bad% gone
call :reads_as %topdrive% "%suma%" || set bad=%bad% content
if not defined bad (echo ok removal of the disk below is refused& set /a passed+=1) else (echo FAIL removal of the disk below:%bad%& set /a failed+=1)
wvdctl detach %top% || (echo FAIL removal: detach of the child& set /a failed+=1)
call :watch "one GUID twice"
call :attach dup-b.qcow2 || goto extras_end
set other=%id%
set bad=
call :not_writable || set bad=not-refused-as-meant
if not defined bad (echo ok one GUID, same size: not writable& set /a passed+=1) else (echo FAIL one GUID, same size: %bad%& set /a failed+=1)
set write=
call :attach -p %guid% /child.vhdx
set write=-w
set bad=
call :reads_as %drive% "%suma%" || call :reads_as %drive% "%sumb%" || set bad=content
if not defined bad (echo ok one GUID: the child and its parent are of one disk& set /a passed+=1) else (echo FAIL one GUID, chain: %bad% !sum!& set /a failed+=1)
wvdctl detach %id% || (echo FAIL one GUID: detach of the child& set /a failed+=1)
wvdctl detach %other% || (echo FAIL one GUID: detach of the second disk& set /a failed+=1)
call :attach dup-c.qcow2 || goto extras_end
set other=%id%
set bad=
call :not_writable || set bad=not-refused-as-meant
if not defined bad (echo ok one GUID, another size: not writable& set /a passed+=1) else (echo FAIL one GUID, another size: %bad%& set /a failed+=1)
wvdctl detach %other% || (echo FAIL one GUID: detach of the smaller disk& set /a failed+=1)
call :attach -p %guid% /child.vhdx || goto extras_end
echo ok one GUID, once there: writable
set /a passed+=1
wvdctl detach %id% || (echo FAIL one GUID: detach of the child& set /a failed+=1)
wvdctl detach %under% || (echo FAIL one GUID: detach of the first disk& set /a failed+=1)
:extras_end
del watch.txt
echo off
goto :eof

rem A disk whose removal Windows has asked for and could not do, as an image on it is open, waits for a restart, and nothing
rem can be opened on it any more: it is as good as gone. A second disk with the same GUID is then the only one there is, and
rem is taken: what it reads as says that it is that one.
:pending
echo on
call :watch "removal pending"
set guid={77766469-736b-4000-8000-0000000000d1}
rem Both sums, as :extras reads them: this block may run without that one.
set suma=
set sumb=
for /f "tokens=1,2" %%h in (dup.sum) do if not defined suma (set suma=%%h %%i) else set sumb=%%h %%i
call :attach dup-a.qcow2 || goto pending_end
set under=%id%
set write=
call :attach -p %guid% /child.vhdx || (set write=-w& goto pending_end)
set write=-w
set top=%id%
set bad=
call :reads_as %drive% "%suma%" || set bad=%bad% image-unread
set instance=
for /f "tokens=*" %%l in ('pnputil /enum-devices /class DiskDrive ^| findstr /i /c:"VIRTUAL_DISK"') do for %%w in (%%l) do (
    > w.txt echo %%w
    findstr /i /e /l /c:"&%under%" w.txt > nul && set "instance=%%w"
)
rem 3010: the removal waits for a restart, which is the state that this is about. Anything else, and it was not reached.
set pending=none
if defined instance (pnputil /remove-device "!instance!"& set pending=!errorlevel!) else set bad=%bad% instance-not-found
if not %pending%==3010 set bad=%bad% removal-not-pending-%pending%
wvdctl detach %top% || set bad=%bad% detach-of-the-image
call :attach dup-b.qcow2 || goto pending_end
set other=%id%
call :attach -p %guid% /child.vhdx || goto pending_end
call :reads_as %drive% "%sumb%" || set bad=%bad% not-the-disk-that-is-there
if not defined bad (echo ok removal pending: the disk that is still there is taken& set /a passed+=1) else (echo FAIL removal pending:%bad%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL removal pending: detach& set /a failed+=1)
wvdctl detach %other% || (echo FAIL removal pending: detach of the second disk& set /a failed+=1)
:pending_end
del watch.txt
echo off
goto :eof

rem The partition of that GUID is there twice: the file reads as one of the two, and attaching it writable is refused for
rem there being two, not for anything else.
:not_writable
set write=
call :attach -p %guid% /child.vhdx || (set write=-w& exit /b 1)
set write=-w
set seen=
call :reads_as %drive% "%suma%" && set seen=1
call :reads_as %drive% "%sumb%" && set seen=1
wvdctl detach %id%
if not defined seen exit /b 1
wvdctl attach -w -p %guid% /child.vhdx > out.txt 2>&1
type out.txt
for /f "tokens=2" %%i in ('findstr /b /c:"disk " out.txt') do (wvdctl detach %%i& exit /b 1)
findstr /x /c:"attach: more than one format or partition matches" out.txt > nul
exit /b %errorlevel%

rem DRIVE "SUM SIZE": does it read as that?
:reads_as
set drive=%1
call :sum
if not defined sum exit /b 1
if "%sum%"=="%~2" exit /b 0
exit /b 1

rem NAME: if this case is still at work after five minutes, what it may hang in is stopped, so that the run goes on. A watcher
rem must not hold the output of this run, or run.cmd cannot write its last line: it gets no handle of ours, and :watch_end waits
rem for it to be gone.
:watch
call :timeouts
set watched=%random%x%random%
>watch.txt echo %watched%
start "" /b cmd /c test.cmd watcher %watched% "%~1" >nul 2>&1 <nul
exit /b 0

rem TOKEN NAME, in a cmd of its own: ends when the run does
:watcher
set /a waited=0
:watcher_wait
if exist watch-end.txt exit /b 0
kdlog wait 2
set /a waited+=1
if %waited% lss 150 goto watcher_wait
findstr /x %2 watch.txt > nul 2>&1 || exit /b 0
>> timeouts.txt echo TIMEOUT: %~3
taskkill /f /im mountvol.exe /im disksum.exe /im format.com /im wvdctl.exe /im pnputil.exe
exit /b 0

rem Each watcher looks every two seconds: after this none is left.
:watch_end
> watch-end.txt echo end
kdlog wait 5
call :timeouts
exit /b 0

:timeouts
if not exist timeouts.txt exit /b 0
type timeouts.txt
del timeouts.txt
exit /b 0

rem ID: detach has to be refused as busy, "the disk stays", and nothing else
:refused
wvdctl detach %1 2> detach.txt
set rc=%errorlevel%
type detach.txt
if not %rc%==1 exit /b 1
findstr /b /c:"detach: the disk stays: " detach.txt > nul
exit /b %errorlevel%

rem DRIVE: does it read as what was put into the parent?
:reads
set drive=%1
call :sum
if not defined sum exit /b 1
if "%sum%"=="%made%" exit /b 0
exit /b 1

rem KIND SHA SIZE IDENTITY [PATH] and nothing after it: a line of expected.txt, counted into known if it is one
:line
if "%4"=="" goto :eof
set h=%2
if "!h:~63,1!"=="" goto :eof
if not "!h:~64!"=="" goto :eof
echo(%2| findstr /r /x "[0-9a-f]*" >nul || goto :eof
echo(%3| findstr /r /x "[1-9][0-9]*" >nul || goto :eof
if not "%6"=="" goto :eof
if "%1"=="file" if "%5"=="" set /a known+=1
if "%1"=="part" if "%5"=="/Virtual_Disks/Windows.vhdx" set /a known+=1
goto :eof

rem KIND IDENTITY: a name or a {GUID} that exactly one line of expected.txt of that kind has to have
:listed
set /a found=0
for /f "tokens=1,4" %%a in (expected.txt) do if "%%a"=="%1" if "%%b"=="%2" set /a found+=1
if not %found%==1 (echo FAIL expected.txt names %1 %2 %found% times& set /a failed+=1)
goto :eof

rem NAME PARTITION: the file kept of make_grow.sh, read as a raw disk
:kept
call :attach -f raw -p {%2} /kept || goto :eof
call :sum
if "%sum%"=="e06df7a48883289510dccd7e3e848aec7f3a3cc706588ec14349934016b1f7cf 1048576" (echo ok kept %1& set /a passed+=1) else (echo FAIL kept %1: %sum%& set /a failed+=1)
wvdctl detach %id% || (echo FAIL kept %1: detach& set /a failed+=1)
goto :eof

rem NAME FORMAT ARGUMENTS PATH
:grow
set bad=
set new=
set sum=
rem Only a file that this has made is written to and removed.
wvdctl create %~3 200M %4 || (echo FAIL grow %1 %2: create& set /a failed+=1& goto :eof)
wvdctl create %~3 200M %4 2>&1 | find "the file exists" >nul || set bad=%bad% twice
call :attach %~3 %4 || goto :eof
disksum write %id% zeros 209715200 %random% 200 > sum.txt && for /f "tokens=1,2" %%h in (sum.txt) do set new=%%h %%i
if not defined new set bad=%bad% write
if "%1"=="windows" goto grow_again
wvdctl remove %~3 %4 2>&1 | find "in use" >nul || set bad=%bad% in-use
:grow_again
wvdctl detach %id% || set bad=%bad% detach
call :attach %~3 %4 || goto :eof
call :sum
if not "%sum%"=="%new%" set bad=%bad% content
wvdctl detach %id% || set bad=%bad% detach
if "%1"=="windows" (del %4 || set bad=%bad% delete) else (wvdctl remove %~3 %4 || set bad=%bad% remove)
if "%bad%"=="" (echo ok grow %1 %2& set /a passed+=1) else (echo FAIL grow %1 %2:%bad%: %new%, then %sum%& set /a failed+=1)
goto :eof

rem NAME PARTITION: more than fits is written to an image. Its disk becomes read only, and what was on it before stays.
:full
set bad=
if exist full.txt del full.txt
rem Room to give back when the partition is full: only then can the disk be used again.
wvdctl create -p {%2} 64M /ballast.img || (echo FAIL full %1: ballast& set /a failed+=1& goto :eof)
wvdctl create -p {%2} 3G /full.vhdx || (echo FAIL full %1: create& set /a failed+=1& goto :eof)
call :attach -p {%2} /full.vhdx || goto :eof
set tag=WVD%random%%random%
set size=3221225472
call :make > make.log 2>&1 || (type make.log& echo FAIL full %1: no new volume at W:& set /a failed+=1& wvdctl detach %id%& goto :eof)
call :mine || (echo FAIL full %1: W: is not the new volume& set /a failed+=1& wvdctl detach %id%& goto :eof)
copy /y X:\Windows\System32\ntoskrnl.exe W:\first.bin >nul || set bad=%bad% copy
rem More than the partition holds. A copy can end well with its data still in the cache, so the disk itself is asked whether
rem it has become read only, after a flush.
set full=
for /l %%i in (1,1,80) do if not defined full (
    copy /y X:\Windows\System32\shell32.dll+X:\Windows\System32\ntoskrnl.exe+X:\Windows\System32\shell32.dll /b W:\big%%i.bin >nul 2>&1
    disksum flush \\.\W: >nul 2>&1
    wvdctl list > list.txt
    findstr /b /c:"%id%  " list.txt | find "  read-only" >nul && set full=%%i
)
if not defined full set bad=%bad% never-full
rem The disk may be offline by now, and W: something else's: it is tried only if it is still this volume.
set mine=
disksum isletter %id% %size% %vol% W && set mine=1
if defined mine (echo x > W:\after.txt 2>nul && set bad=%bad% still-writable)
rem Whether or not that was tried, the disk has to be read only now.
wvdctl list > list.txt
type list.txt
findstr /b /c:"%id%  " list.txt | find "  read-only" >nul || set bad=%bad% not-read-only
if defined mine call :unletter || set bad=%bad% unletter
wvdctl detach %id% || set bad=%bad% detach
wvdctl remove -p {%2} /ballast.img || set bad=%bad% ballast
call :attach -p {%2} /full.vhdx || goto :eof
set bad0=%bad%
set bad=1
disksum online %id% && disksum letter %id% %size% %vol% W && call :mine && (set bad=0& call :same X:\Windows\System32\ntoskrnl.exe W:\first.bin)
if %bad%==0 (set bad=%bad0%) else set bad=%bad0% content
call :unletter || set bad=%bad% unletter2
wvdctl detach %id% || set bad=%bad% detach
wvdctl remove -p {%2} /full.vhdx || set bad=%bad% remove
if "%bad%"=="" (echo ok full %1& set /a passed+=1) else (echo FAIL full %1:%bad%& set /a failed+=1)
goto :eof
