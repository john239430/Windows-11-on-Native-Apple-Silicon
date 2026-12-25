@echo off
rem SPDX-License-Identifier: MIT
rem Aurora Silicon J514s (MacBook Pro 14" M3 Pro / T6030) Unattended WinPE Installer.
rem Uses ONLY Setup WinPE built-ins (no findstr, no PowerShell, no timeout.exe).
setlocal EnableExtensions EnableDelayedExpansion

set "XLOG=X:\aurora-install.log"
set "SRC="
set "RESDIR="
set "ESP_DRV=S:"
set "WIN_DRV=W:"
set "TARGET_DISK="
set "ESP_PART="
set "WIN_PART="
set "WIM_INDEX=2"
set "FORMAT_ESP=1"
set "ERR=0"

echo ============================================================ >"%XLOG%"
echo Aurora Silicon J514s Automated Windows 11 ARM64 Installer >>"%XLOG%"
echo ============================================================ >>"%XLOG%"
type "%XLOG%"

call :main >>"%XLOG%" 2>&1
set "ERR=!ERRORLEVEL!"

if not "%RESDIR%"=="" (
    copy /y "%XLOG%" "%RESDIR%\install.log" >nul 2>&1
    echo !ERR!>"%RESDIR%\install.result"
)

echo.
echo ============================================================
if "!ERR!"=="0" (
    echo [AURORA] INSTALL SUCCEEDED ^(exit 0^). Shutting down...
) else (
    echo [AURORA] INSTALL FAILED ^(exit !ERR!^). Log tail:
    type "%XLOG%"
    echo [AURORA] Waiting 20 seconds before shutdown...
    ping -n 21 127.0.0.1 >nul
)
echo ============================================================
wpeutil shutdown
exit /b !ERR!

:log
echo [AURORA] %*
echo [AURORA] %* >con
exit /b 0

:main
call :log Starting WinPE initialization ^(wpeinit^)...
wpeinit
echo wpeinit exit=!ERRORLEVEL!

rem Import Aurora test-signing certificate into WinPE trust stores if certutil is present.
if exist "X:\Windows\System32\certutil.exe" (
    if exist "X:\aurora\certs\aurora-j514s-test.cer" (
        call :log Importing aurora-j514s-test.cer into WinPE Root and TrustedPublisher...
        X:\Windows\System32\certutil.exe -addstore Root "X:\aurora\certs\aurora-j514s-test.cer"
        X:\Windows\System32\certutil.exe -addstore TrustedPublisher "X:\aurora\certs\aurora-j514s-test.cer"
    )
)

rem Load internal-boot AppleNvme driver if staged inside WinPE RAMdisk.
if exist "X:\aurora\drivers\AppleNvme\AppleNvme.inf" (
    call :log Loading AppleNvme driver via drvload...
    drvload.exe "X:\aurora\drivers\AppleNvme\AppleNvme.inf"
    echo drvload AppleNvme exit=!ERRORLEVEL!
)

rem Wait up to 20 seconds for WINSRC volume carrying \aurora\config.cmd + install.wim.
call :log Searching for WINSRC staging volume...
for /L %%T in (1,1,10) do (
    if "!SRC!"=="" (
        for %%D in (C D E F G H I J K L M N O P Q R S T U V W Y Z) do (
            if "!SRC!"=="" (
                if exist "%%D:\aurora\config.cmd" (
                    if exist "%%D:\aurora\install.wim" (
                        set "SRC=%%D:"
                    )
                )
            )
        )
        if "!SRC!"=="" (
            echo Waiting for WINSRC volume ^(attempt %%T/10^)...
            ping -n 3 127.0.0.1 >nul
        )
    )
)

if "!SRC!"=="" (
    call :log ERROR: Could not locate WINSRC volume with \aurora\config.cmd and \aurora\install.wim
    echo list volume | diskpart.exe
    exit /b 10
)

call :log Found WINSRC on !SRC!
set "RESDIR=!SRC!\aurora\results"
if not exist "!RESDIR!" mkdir "!RESDIR!"

rem Avoid drive letter collision with WINSRC.
if /I "!SRC!"=="!ESP_DRV!" set "ESP_DRV=Q:"
if /I "!SRC!"=="!WIN_DRV!" set "WIN_DRV=V:"

call "!SRC!\aurora\config.cmd"
if "!DISK_GUID!"=="" (
    call :log ERROR: DISK_GUID missing in !SRC!\aurora\config.cmd
    exit /b 11
)
if "!ESP_OFFSET_BYTES!"=="" (
    call :log ERROR: ESP_OFFSET_BYTES missing in !SRC!\aurora\config.cmd
    exit /b 12
)
if "!WINDOWS_OFFSET_BYTES!"=="" (
    call :log ERROR: WINDOWS_OFFSET_BYTES missing in !SRC!\aurora\config.cmd
    exit /b 13
)

call :log Target DISK_GUID=!DISK_GUID!
call :log Target ESP_GUID=!ESP_GUID! ^(offset=!ESP_OFFSET_BYTES!^)
call :log Target WINDOWS_GUID=!WINDOWS_GUID! ^(offset=!WINDOWS_OFFSET_BYTES!^)
call :log WIM_INDEX=!WIM_INDEX!

rem Step 1: Resolve exact disk index matching DISK_GUID.
call :log Probing GPT disks for DISK_GUID=!DISK_GUID!...
for /L %%K in (0,1,7) do (
    if "!TARGET_DISK!"=="" (
        (
            echo select disk %%K
            echo detail disk
        ) >"X:\dp-disk.txt"
        diskpart.exe /s "X:\dp-disk.txt" >"X:\dp-disk-out.txt" 2>&1
        find.exe /I "!DISK_GUID!" "X:\dp-disk-out.txt" >nul 2>&1
        if not errorlevel 1 (
            set "TARGET_DISK=%%K"
        )
    )
)

if "!TARGET_DISK!"=="" (
    call :log ERROR: No disk matched DISK_GUID=!DISK_GUID!
    echo list disk | diskpart.exe
    exit /b 14
)
call :log Matched DISK_GUID on Disk !TARGET_DISK!

rem Step 2: Resolve exact partition numbers by exact GPT byte offset on Disk !TARGET_DISK!.
call :log Probing partitions on Disk !TARGET_DISK! by byte offset...
for /L %%P in (1,1,16) do (
    (
        echo select disk !TARGET_DISK!
        echo select partition %%P
        echo detail partition
    ) >"X:\dp-part.txt"
    diskpart.exe /s "X:\dp-part.txt" >"X:\dp-part-out.txt" 2>&1
    if "!ESP_PART!"=="" (
        find.exe /I "Offset in Bytes: !ESP_OFFSET_BYTES!" "X:\dp-part-out.txt" >nul 2>&1
        if not errorlevel 1 set "ESP_PART=%%P"
    )
    if "!WIN_PART!"=="" (
        find.exe /I "Offset in Bytes: !WINDOWS_OFFSET_BYTES!" "X:\dp-part-out.txt" >nul 2>&1
        if not errorlevel 1 set "WIN_PART=%%P"
    )
)

if "!ESP_PART!"=="" (
    call :log ERROR: Partition at offset !ESP_OFFSET_BYTES! ^(WINESP^) not found on Disk !TARGET_DISK!
    exit /b 15
)
if "!WIN_PART!"=="" (
    call :log ERROR: Partition at offset !WINDOWS_OFFSET_BYTES! ^(WINDOWS^) not found on Disk !TARGET_DISK!
    exit /b 16
)
if "!ESP_PART!"=="!WIN_PART!" (
    call :log ERROR: ESP_PART and WIN_PART resolved to the same partition !ESP_PART!
    exit /b 17
)
call :log Matched ESP_PART=!ESP_PART! ^(!ESP_DRV!^) and WIN_PART=!WIN_PART! ^(!WIN_DRV!^)

rem Step 3: Prepare matched ESP (format only if FORMAT_ESP=1) and format WINDOWS partition.
set "ESP_LTR=!ESP_DRV:~0,1!"
set "WIN_LTR=!WIN_DRV:~0,1!"
if "!FORMAT_ESP!"=="0" (
    call :log Preserving existing ESP on Disk !TARGET_DISK! Partition !ESP_PART! ^(assign -> !ESP_DRV!^) and formatting Partition !WIN_PART! ^(NTFS WINDOWS -> !WIN_DRV!^)...
    (
        echo select disk !TARGET_DISK!
        echo select partition !ESP_PART!
        echo assign letter=!ESP_LTR!
        echo select partition !WIN_PART!
        echo format fs=ntfs quick label="WINDOWS"
        echo assign letter=!WIN_LTR!
    ) >"X:\dp-format.txt"
) else (
    call :log Formatting Disk !TARGET_DISK! Partition !ESP_PART! ^(FAT32 WINESP -> !ESP_DRV!^) and Partition !WIN_PART! ^(NTFS WINDOWS -> !WIN_DRV!^)...
    (
        echo select disk !TARGET_DISK!
        echo select partition !ESP_PART!
        echo set id=c12a7328-f81f-11d2-ba4b-00a0c93ec93b override
        echo format fs=fat32 quick label="WINESP"
        echo assign letter=!ESP_LTR!
        echo select partition !WIN_PART!
        echo format fs=ntfs quick label="WINDOWS"
        echo assign letter=!WIN_LTR!
    ) >"X:\dp-format.txt"
)
diskpart.exe /s "X:\dp-format.txt"
if errorlevel 1 (
    call :log ERROR: diskpart format/assign failed
    exit /b 20
)

if not exist "!ESP_DRV!\" (
    call :log ERROR: !ESP_DRV! did not mount after format
    exit /b 21
)
if not exist "!WIN_DRV!\" (
    call :log ERROR: !WIN_DRV! did not mount after format
    exit /b 22
)

rem Step 4: Apply Windows 11 IoT Enterprise ARM64 image.
call :log Applying !SRC!\aurora\install.wim ^(Index !WIM_INDEX!^) to !WIN_DRV!\ ...
dism.exe /Apply-Image /ImageFile:"!SRC!\aurora\install.wim" /Index:!WIM_INDEX! /ApplyDir:!WIN_DRV!\
if errorlevel 1 (
    call :log ERROR: dism /Apply-Image failed
    exit /b 30
)

if not exist "!WIN_DRV!\Windows\System32\winload.efi" (
    call :log ERROR: winload.efi missing after Apply-Image
    exit /b 31
)

rem Step 5: Inject AppleNvme (internal-boot SART3) offline into DriverStore.
call :log Injecting AppleNvme internal-boot driver offline...
dism.exe /Image:!WIN_DRV!\ /Add-Driver /Driver:"!SRC!\aurora\drivers\AppleNvme\AppleNvme.inf" /ForceUnsigned
if errorlevel 1 (
    call :log ERROR: Failed to inject AppleNvme offline
    exit /b 40
)

rem Step 6: Inject all remaining baseline PnP drivers offline.
if exist "!SRC!\aurora\drivers\pnp" (
    call :log Injecting baseline PnP drivers offline ^(Serial, SMC, KbdBacklight, MTP, AOP^)...
    dism.exe /Image:!WIN_DRV!\ /Add-Driver /Driver:"!SRC!\aurora\drivers\pnp" /Recurse /ForceUnsigned
    if errorlevel 1 (
        call :log ERROR: Failed to inject baseline PnP drivers offline
        exit /b 41
    )
)

rem Step 7: Install signed AicHal extension and AppleTso kernel service.
call :log Installing HalExtAppleInterruptController.dll...
copy /b /y "!SRC!\aurora\drivers\aic-hal\HalExtAppleInterruptController.dll" "!WIN_DRV!\Windows\System32\HalExtAppleInterruptController.dll"
if errorlevel 1 (
    call :log ERROR: Failed to copy HalExtAppleInterruptController.dll
    exit /b 42
)

if exist "!SRC!\aurora\drivers\AppleTso\AppleTso.sys" (
    call :log Installing AppleTso.sys...
    copy /b /y "!SRC!\aurora\drivers\AppleTso\AppleTso.sys" "!WIN_DRV!\Windows\System32\drivers\AppleTso.sys"
    if errorlevel 1 (
        call :log ERROR: Failed to copy AppleTso.sys
        exit /b 43
    )
)

rem Step 8: Patch offline SYSTEM hive (AicHal OSEDB, verify AppleNvmeSart3 Start=0, register AppleTso).
call :log Patching offline SYSTEM hive...
reg.exe load HKLM\OFFSYS "!WIN_DRV!\Windows\System32\config\SYSTEM"
if errorlevel 1 (
    call :log ERROR: reg load OFFSYS failed
    exit /b 44
)

reg.exe add "HKLM\OFFSYS\ControlSet001\Control\OSExtensionDatabase\VEN_APPL&DEV_0008" /v HALExtension /t REG_SZ /d HalExtAppleInterruptController.dll /f
if errorlevel 1 (
    reg.exe unload HKLM\OFFSYS >nul 2>&1
    call :log ERROR: Failed to bind VEN_APPL&DEV_0008 HALExtension
    exit /b 45
)

rem Enforce AppleNvmeSart3 Start=0 (BOOT_START) and verify readback.
reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleNvmeSart3" /v Start /t REG_DWORD /d 0 /f
if errorlevel 1 (
    reg.exe unload HKLM\OFFSYS >nul 2>&1
    call :log ERROR: Failed to enforce AppleNvmeSart3 Start=0
    exit /b 46
)
reg.exe query "HKLM\OFFSYS\ControlSet001\Services\AppleNvmeSart3" /v Start >"!RESDIR!\applenvme-start.txt" 2>&1
find.exe /I "0x0" "!RESDIR!\applenvme-start.txt" >nul 2>&1
if errorlevel 1 (
    reg.exe unload HKLM\OFFSYS >nul 2>&1
    call :log ERROR: AppleNvmeSart3 Start readback is not 0x0
    exit /b 47
)

rem Register AppleTso legacy kernel service (AUTO_START = 2).
if exist "!WIN_DRV!\Windows\System32\drivers\AppleTso.sys" (
    reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleTso" /v Type /t REG_DWORD /d 1 /f
    reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleTso" /v Start /t REG_DWORD /d 2 /f
    reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleTso" /v ErrorControl /t REG_DWORD /d 1 /f
    reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleTso" /v ImagePath /t REG_EXPAND_SZ /d "\SystemRoot\System32\drivers\AppleTso.sys" /f
    reg.exe add "HKLM\OFFSYS\ControlSet001\Services\AppleTso" /v DisplayName /t REG_SZ /d "Apple Silicon Hardware TSO Control" /f
)

reg.exe query "HKLM\OFFSYS\ControlSet001\Control\OSExtensionDatabase\VEN_APPL&DEV_0008" /v HALExtension >"!RESDIR!\aichal-osedb.txt" 2>&1
reg.exe unload HKLM\OFFSYS
if errorlevel 1 (
    call :log ERROR: reg unload OFFSYS failed
    exit /b 48
)

rem Step 9: Stage unattend.xml, SetupComplete.cmd, MTP vendor firmware, and test certificates.
call :log Staging unattend.xml, SetupComplete.cmd, vendorfw, and test certificates...
if exist "!SRC!\aurora\vendorfw\tpmtfw.bin" (
    call :log Staging MTP trackpad/keyboard firmware to W:\Windows\System32\drivers\tpmtfw.bin...
    copy /b /y "!SRC!\aurora\vendorfw\tpmtfw.bin" "!WIN_DRV!\Windows\System32\drivers\tpmtfw.bin"
    if not exist "!WIN_DRV!\Windows\System32\drivers\aurora-firmware\apple" mkdir "!WIN_DRV!\Windows\System32\drivers\aurora-firmware\apple"
    copy /b /y "!SRC!\aurora\vendorfw\tpmtfw.bin" "!WIN_DRV!\Windows\System32\drivers\aurora-firmware\apple\tpmtfw-j514s.bin"
)
if not exist "!WIN_DRV!\Windows\Panther" mkdir "!WIN_DRV!\Windows\Panther"
if exist "!SRC!\aurora\unattend.xml" (
    copy /b /y "!SRC!\aurora\unattend.xml" "!WIN_DRV!\Windows\Panther\unattend.xml"
)
if not exist "!WIN_DRV!\Windows\Setup\Scripts" mkdir "!WIN_DRV!\Windows\Setup\Scripts"
if exist "!SRC!\aurora\SetupComplete.cmd" (
    copy /b /y "!SRC!\aurora\SetupComplete.cmd" "!WIN_DRV!\Windows\Setup\Scripts\SetupComplete.cmd"
)
if not exist "!WIN_DRV!\Aurora\certs" mkdir "!WIN_DRV!\Aurora\certs"
if exist "!SRC!\aurora\certs" (
    copy /b /y "!SRC!\aurora\certs\*.cer" "!WIN_DRV!\Aurora\certs\" >nul 2>&1
)

rem Step 10: Export installed DriverStore copies for host-side hash verification.
copy /b /y "!WIN_DRV!\Windows\System32\HalExtAppleInterruptController.dll" "!RESDIR!\installed-HalExtAppleInterruptController.dll" >nul 2>&1
for /d %%R in ("!WIN_DRV!\Windows\System32\DriverStore\FileRepository\applenvme.inf_arm64_*") do (
    if exist "%%~fR\AppleNvme.sys" copy /b /y "%%~fR\AppleNvme.sys" "!RESDIR!\installed-AppleNvme.sys" >nul 2>&1
    if exist "%%~fR\AppleNvme.inf" copy /b /y "%%~fR\AppleNvme.inf" "!RESDIR!\installed-AppleNvme.inf" >nul 2>&1
)

rem Step 11: Configure UEFI boot files and BCD on WINESP.
call :log Running bcdboot !WIN_DRV!\Windows /s !ESP_DRV! /f UEFI...
bcdboot.exe "!WIN_DRV!\Windows" /s !ESP_DRV! /f UEFI
if errorlevel 1 (
    call :log ERROR: bcdboot failed
    exit /b 50
)

set "BCD=!ESP_DRV!\EFI\Microsoft\Boot\BCD"
call :log Enabling testsigning and nointegritychecks in !BCD!...
bcdedit.exe /store "!BCD!" /set {default} testsigning on
if errorlevel 1 exit /b 51
bcdedit.exe /store "!BCD!" /set {default} nointegritychecks on
if errorlevel 1 exit /b 52
bcdedit.exe /store "!BCD!" /set {default} bootstatuspolicy ignoreallfailures
bcdedit.exe /store "!BCD!" /set {default} recoveryenabled no

rem Record final evidence snapshots onto WINSRC.
bcdedit.exe /store "!BCD!" /enum all /v >"!RESDIR!\bcd-after.txt" 2>&1
dism.exe /Image:!WIN_DRV!\ /Get-Drivers >"!RESDIR!\drivers-after.txt" 2>&1

call :log All offline installation steps completed cleanly!
exit /b 0
