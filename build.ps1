# SPDX-License-Identifier: GPL-2.0-or-later
# Build with Visual Studio and the WDK; nothing is signed.
#   build.ps1 host       the host test, x64: OUT\wvdtest.exe
#   build.ps1 winvdisks  the virtual disk bus and its tool, ARM64: OUT\winvdisks.sys, OUT\wvdctl.exe
#   build.ps1 wvdufs     the UFS miniport, ARM64: OUT\wvdufs.sys
#   build.ps1 wvdhide    the filter that hides the disk of the decrypted userdata, ARM64: OUT\wvdhide.sys
#   build.ps1 lunprobe   for the VM test of hidden LUNs only, not delivered, ARM64: OUT\lunprobe.sys
#   build.ps1 latereader for the test of a shutdown that still reads, not delivered, ARM64: OUT\latereader.sys, OUT\latereader.inf
#   build.ps1 package    all drivers, which are delivered together and have one version
param(
    [Parameter(Mandatory)][ValidateSet('host', 'winvdisks', 'wvdufs', 'wvdhide', 'lunprobe', 'latereader', 'package')][string]$Target,
    [string]$Out = "$PSScriptRoot\build"
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
if ($Target -eq 'package') {
    $version = 'winvdisks', 'wvdufs', 'wvdhide' | ForEach-Object {
        $found = Select-String '^\s*DriverVer\s*=\s*(\d+/\d+/\d+)\s*,\s*(\d+\.\d+\.\d+\.\d+)\s*(;.*)?$' "$root\drivers\$_\$_.inf"
        if (@($found).Count -ne 1) { throw "$_.inf has no DriverVer with a date and four numbers, or several" }
        $found.Matches[0].Groups[1].Value + ',' + $found.Matches[0].Groups[2].Value
    }
    if (@($version | Sort-Object -Unique).Count -ne 1) { throw "the INF files have different versions: $($version -join ' ')" }
    if (Test-Path $Out) { throw "$Out exists: what an earlier build left there would be delivered, too" }
    'winvdisks', 'wvdufs', 'wvdhide' | ForEach-Object { & $PSCommandPath $_ -Out $Out }
    return
}
$obj = "$Out\obj-$Target"
$kernel = $Target -ne 'host'

# The writers for ext4 and f2fs are objects that fs/mkkm.sh has made, on Linux. Their manifest has the sums of what they were made
# from: link them only when the sources here are those, and the objects are those. Text is summed without CR, as mkkm.sh does.
function Get-Sum([string]$path) {
    $bytes = [IO.File]::ReadAllBytes($path)
    if ($path -notmatch '\.(obj|bin)$') {
        $latin1 = [Text.Encoding]::GetEncoding(28591)
        $bytes = $latin1.GetBytes($latin1.GetString($bytes).Replace("`r", ''))
    }
    $sha = [Security.Cryptography.SHA256]::Create()
    [BitConverter]::ToString($sha.ComputeHash($bytes)).Replace('-', '').ToLowerInvariant()
}
function Get-Writers {
    $dir = "$root\fs\arm64"
    $manifest = "$dir\manifest.txt"
    $how = 'run fs/mkkm.sh on the present sources and replace fs\arm64 with its folder'
    if (-not (Test-Path -LiteralPath $manifest)) { throw "no $($manifest): $how" }
    $want = @{}
    foreach ($line in [IO.File]::ReadAllLines($manifest)) {
        if ($line -match '^(in|out) ([0-9a-f]{64}) (.+)$') { $want["$($Matches[1]) $($Matches[3])"] = $Matches[2] }
        elseif ($line -like 'compiler *') { Write-Host "writers: $line" }
    }
    # Which files count: as in mkkm.sh
    $files = @(Get-ChildItem "$root\fs\f2", "$root\fs\e4", "$root\fs\shim", "$root\fs\km" -Recurse -File -Force) +
        @(Get-Item "$root\fs\mkkm.sh", "$root\fs\vol*.c", "$root\fs\vol*.h", "$root\core\*.h")
    $have = @{}
    foreach ($f in $files) { $have['in ' + $f.FullName.Substring($root.Length + 1).Replace('\', '/')] = Get-Sum $f.FullName }
    $objects = @(Get-ChildItem "$dir" -File | Where-Object Extension -eq '.obj')
    foreach ($f in $objects) { $have["out $($f.Name)"] = Get-Sum $f.FullName }
    $differ = @(@($want.Keys) + @($have.Keys) | Sort-Object -Unique | Where-Object { $want[$_] -ne $have[$_] })
    if ($differ) { throw "the writers in fs\arm64 do not match; $($how):`n$($differ -join "`n")" }
    if (-not $objects) { throw "no objects in $($dir): $how" }
    $objects.FullName
}
if ($Target -eq 'winvdisks') { $writers = Get-Writers }

New-Item -ItemType Directory -Force $obj | Out-Null
Remove-Item "$obj\*.obj"

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -latest -products * -property installationPath
$kit = "${env:ProgramFiles(x86)}\Windows Kits\10"
$arch = if ($kernel) { 'amd64_arm64' } else { 'amd64' }
$vcvarsArgs = $arch
if ($kernel) {
    $wdkVer = Get-ChildItem "$kit\Include" -Directory -Filter '10.*' -ErrorAction SilentlyContinue |
        Where-Object { Test-Path (Join-Path $_.FullName 'km\ntddk.h') } |
        Sort-Object { [version]$_.Name } -Descending |
        Select-Object -First 1 -ExpandProperty Name
    if ($wdkVer) { $vcvarsArgs = "$arch $wdkVer" }
}
cmd /c "`"$vs\VC\Auxiliary\Build\vcvarsall.bat`" $vcvarsArgs >nul && set" | ForEach-Object {
    if ($_ -match '^([^=]+)=(.*)$') { Set-Item "env:$($Matches[1])" $Matches[2] }
}
$sdk = $env:WindowsSDKVersion.TrimEnd('\')
$inc = "$kit\Include\$sdk"
$userInclude = $env:INCLUDE

function Invoke-Tool([string]$tool, [string[]]$arguments) {
    & $tool @arguments
    if ($LASTEXITCODE) { throw "$tool failed" }
}

# The properties of a file. Their version has to be that of the drivers.
$header = [IO.File]::ReadAllText("$root\include\wvd_version.h")
$version = [regex]::Match($header, 'WVD_VERSION_STRING "([\d.]+)"').Groups[1].Value
if ([regex]::Match($header, 'WVD_VERSION_NUMBERS ([\d,]+)').Groups[1].Value -ne $version.Replace('.', ',')) {
    throw "the two versions in include\wvd_version.h differ"
}
foreach ($inf in 'winvdisks\winvdisks.inf', 'wvdufs\wvdufs.inf', 'wvdhide\wvdhide.inf') {
    if ([IO.File]::ReadAllText("$root\drivers\$inf") -notmatch "(?m)^DriverVer\s*=\s*[\d/]+,$([regex]::Escape($version))\s*$") {
        throw "DriverVer in $inf is not $version, as include\wvd_version.h says"
    }
}
function Get-Properties([string]$rc) {
    $res = "$obj\$([IO.Path]::GetFileNameWithoutExtension($rc)).res"
    Invoke-Tool rc @('/nologo', "/I$inc\um", "/I$inc\shared", "/I$root\include", "/fo$res", "$root\$rc") | Out-Host
    $res
}
$common = '/nologo', '/c', '/O2', '/Zi', "/Fd$obj\wvd.pdb", "/Fo$obj\", '/utf-8'
if ($kernel) {
    if (-not (Test-Path "$inc\km\ntddk.h")) { throw "no WDK headers in $inc" }
    $env:INCLUDE = "$env:VCToolsInstallDir\include;$inc\km;$inc\shared;$inc\ucrt"
    $common += '/kernel', '/D_ARM64_', '/DARM64', '/D_WIN32_WINNT=0x0A00', '/DNTDDI_VERSION=0x0A00000C', '/DNDEBUG'
} else {
    $common += '/MT', '/DWVD_TESTING'
}
$kmlink = '/nologo', '/DEBUG', '/driver', '/subsystem:native,10.0', '/nodefaultlib', '/incremental:no', '/opt:ref', '/opt:icf',
          '/machine:arm64', "/libpath:$kit\Lib\$sdk\km\arm64"

if ($Target -eq 'wvdufs') {
    # Two files of drivers\wvdufs are changed ones of winufs. After a change to another version bring them up to it, and put its sum here.
    [string[]]$sums = Get-ChildItem "$root\external\winufs\src", "$root\external\winufs\include" -Recurse -File | ForEach-Object {
        $_.FullName.Substring("$root\external\winufs\".Length).Replace('\', '/') + ' ' + (Get-Sum $_.FullName).ToLower() }
    [Array]::Sort($sums, [StringComparer]::Ordinal)
    $sum = [BitConverter]::ToString([Security.Cryptography.SHA256]::Create().ComputeHash([Text.Encoding]::ASCII.GetBytes($sums -join "`n"))).Replace('-', '')
    if ($sum -ne '5c3a892313c9c2c666a84fafde8a7e8b0017d6ba9f10f5da7003feb4b392ef28') { throw "external\winufs is not the version this was made for: $sum" }
    # drivers\wvdufs, and of winufs the files that have no changed one there: its SMC is not used. As in its own build it may
    # import only storport.sys, so that it can serve as a dump driver: no stack cookies.
    $src = Get-ChildItem "$root\external\winufs\src\*.c" | Where-Object Name -notin 'uke_ufs_smc.c', 'uke_ufs_storport.c', 'uke_ufs_hwinit.c'
    $flags = @('/W3', '/GS-', '/Zl', '/std:c11', '/DUKE_KERNEL_BUILD=1') + $common
    Invoke-Tool cl ($flags + $src.FullName + (Get-ChildItem "$root\drivers\wvdufs\*.c").FullName)
    & cl /nologo /EP /TC /D_ARM64_ "$root\drivers\wvdufs\smc_arm64.asm" | Set-Content "$obj\smc_arm64.asm"
    if ($LASTEXITCODE) { throw 'preprocessing smc_arm64.asm failed' }
    Invoke-Tool armasm64 @('-nologo', '-o', "$obj\smc_arm64.obj", "$obj\smc_arm64.asm")
    $res = Get-Properties 'drivers\wvdufs\wvdufs.rc'
    Invoke-Tool link ($kmlink + '/entry:DriverEntry', "/OUT:$Out\wvdufs.sys", 'storport.lib' + (Get-ChildItem "$obj\*.obj").FullName + $res)
    Copy-Item "$root\drivers\wvdufs\wvdufs.inf" $Out
    return
}

if ($Target -eq 'wvdhide') {
    Invoke-Tool cl (@('/W4', '/WX', '/wd4201', '/wd4214', '/wd4324') + $common + "$root\drivers\wvdhide\wvdhide.c" + "$root\drivers\wvdhide\lun.c")
    $res = Get-Properties 'drivers\wvdhide\wvdhide.rc'
    Invoke-Tool link ($kmlink + '/entry:GsDriverEntry', "/OUT:$Out\wvdhide.sys", 'BufferOverflowFastFailK.lib',
                      'ntoskrnl.lib', 'hal.lib', 'libcntpr.lib' + (Get-ChildItem "$obj\*.obj").FullName + $res)
    Copy-Item "$root\drivers\wvdhide\wvdhide.inf" $Out
    return
}

if ($Target -eq 'lunprobe') {
    Invoke-Tool cl (@('/W4', '/WX', '/wd4201', '/wd4214', '/wd4324') + $common + "$root\tests\device\lunprobe.c")
    Invoke-Tool link ($kmlink + '/entry:GsDriverEntry', "/OUT:$Out\lunprobe.sys", 'BufferOverflowFastFailK.lib',
                      'ntoskrnl.lib', 'hal.lib', 'libcntpr.lib' + (Get-ChildItem "$obj\*.obj").FullName)
    return
}

if ($Target -eq 'latereader') {
    Invoke-Tool cl (@('/W4', '/WX', '/wd4201', '/wd4214', '/wd4324') + $common + "$root\tests\device\latereader\latereader.c")
    Invoke-Tool link ($kmlink + '/entry:GsDriverEntry', "/OUT:$Out\latereader.sys", 'BufferOverflowFastFailK.lib',
                      'ntoskrnl.lib', 'hal.lib', 'libcntpr.lib' + (Get-ChildItem "$obj\*.obj").FullName)
    Copy-Item "$root\tests\device\latereader\latereader.inf" $Out
    return
}

$core = (Get-ChildItem "$root\core\*.c" | Where-Object { $kernel -or $_.Name -notlike 'plat_km*' }).FullName
$zlib = 'adler32', 'inffast', 'inflate', 'inftrees' | ForEach-Object { "$root\external\zlib\$_.c" }
$zstd = 'common\entropy_common', 'common\error_private', 'common\fse_decompress', 'common\xxhash', 'common\zstd_common',
        'decompress\huf_decompress', 'decompress\zstd_ddict', 'decompress\zstd_decompress',
        'decompress\zstd_decompress_block' | ForEach-Object { "$root\external\zstd\lib\$_.c" }
$zdefs = '/DZ_SOLO', '/DNO_GZIP', '/DHAVE_MEMCPY', "/I$root\external\zlib", "/I$root\external\zstd\lib"
Invoke-Tool cl (@('/W4', '/WX') + $common + $zdefs + $core)
Invoke-Tool cl (@('/W1', '/FIstring.h') + $common + $zdefs + $zlib)
Invoke-Tool cl (@('/W1', "/FI$root\core\zstd_port.h", '/DZSTD_LEGACY_SUPPORT=0', '/DDEBUGLEVEL=0', '/DXXH_NAMESPACE=ZSTD_', '/DXXH_NO_STDLIB') + $common + $zstd)

if ($Target -eq 'host') {
    Invoke-Tool cl (@('/W4', '/WX') + $common + "$root\tests\host\wvdtest.c" + "$root\tests\host\no_writers.c")
    Invoke-Tool link (@('/nologo', '/DEBUG', "/OUT:$Out\wvdtest.exe") + (Get-ChildItem "$obj\*.obj").FullName)
} else {
    # 4201, 4214, 4324: the WDK headers
    Invoke-Tool cl (@('/W4', '/WX', '/wd4201', '/wd4214', '/wd4324', '/D_NO_CRT_STDIO_INLINE') + $common + (Get-ChildItem "$root\drivers\winvdisks\*.c").FullName)
    $res = Get-Properties 'drivers\winvdisks\winvdisks.rc'
    # $writers: the objects for ext4 and f2fs, checked above
    Invoke-Tool link ($kmlink + '/entry:GsDriverEntry', "/OUT:$Out\winvdisks.sys", 'BufferOverflowFastFailK.lib',
                      'ntoskrnl.lib', 'hal.lib', 'wdmsec.lib', 'libcntpr.lib' + (Get-ChildItem "$obj\*.obj").FullName + $writers + $res)
    Copy-Item "$root\drivers\winvdisks\winvdisks.inf" $Out
    $env:INCLUDE = $userInclude
    New-Item -ItemType Directory -Force "$obj\ctl" | Out-Null
    $res = Get-Properties 'tools\wvdctl\wvdctl.rc'
    Invoke-Tool cl @('/nologo', '/W4', '/WX', '/O2', '/MT', '/utf-8', "/Fo$obj\ctl\", "/Fe$Out\wvdctl.exe", $res,
                     "$root\tools\wvdctl\wvdctl.c", "$root\core\strerror.c", 'ole32.lib', 'setupapi.lib', 'newdev.lib', 'advapi32.lib', 'cfgmgr32.lib')
    foreach ($tool in 'disksum', 'kdlog', 'bench', 'threadio') {
        Invoke-Tool cl @('/nologo', '/W4', '/WX', '/O2', '/MT', '/utf-8', "/Fo$obj\ctl\", "/Fe$Out\$tool.exe",
                         "$root\tests\device\$tool.c", 'bcrypt.lib', 'advapi32.lib')
    }
}
