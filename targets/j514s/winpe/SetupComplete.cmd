@echo off
rem SPDX-License-Identifier: MIT
rem Aurora Silicon J514s first-boot setup verification & test certificate trust.
setlocal EnableExtensions

set "AURORA_DIR=C:\Aurora"
set "LOG=%AURORA_DIR%\firstboot-verify.log"
if not exist "%AURORA_DIR%" mkdir "%AURORA_DIR%"

call :main >"%LOG%" 2>&1
exit /b 0

:main
echo ============================================================
echo Aurora Silicon J514s SetupComplete (First Boot Verification)
echo ============================================================
date /t
time /t

echo.
echo [1/4] Importing Aurora test-signing and WDK HAL certificates...
if exist "%AURORA_DIR%\certs\aurora-j514s-test.cer" (
    certutil.exe -addstore Root "%AURORA_DIR%\certs\aurora-j514s-test.cer"
    certutil.exe -addstore TrustedPublisher "%AURORA_DIR%\certs\aurora-j514s-test.cer"
)
if exist "%AURORA_DIR%\certs\OEM_Root_CA_2017.cer" (
    certutil.exe -addstore Root "%AURORA_DIR%\certs\OEM_Root_CA_2017.cer"
)
if exist "%AURORA_DIR%\certs\OEM_HAL_Extension_Test_Cert_2017.cer" (
    certutil.exe -addstore TrustedPublisher "%AURORA_DIR%\certs\OEM_HAL_Extension_Test_Cert_2017.cer"
)

echo.
echo [2/4] Verifying AppleTso service...
sc.exe query AppleTso
sc.exe start AppleTso

echo.
echo [3/4] Checking AppleNvmeSart3 service and BCD...
sc.exe query AppleNvmeSart3
bcdedit.exe /enum {current}

echo.
echo [4/4] Enumerating third-party drivers and PnP problem devices...
pnputil.exe /enum-drivers
pnputil.exe /enum-devices /problem

echo.
echo SetupComplete finished.
exit /b 0
