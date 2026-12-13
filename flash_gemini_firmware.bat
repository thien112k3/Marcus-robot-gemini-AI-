@echo off
setlocal EnableDelayedExpansion
cd /d "%~dp0"

set "PY_CMD=C:\Users\nguye\AppData\Local\Programs\Python\Python314\python.exe"
if not exist "%PY_CMD%" set "PY_CMD=python"

set "APP_BIN=%~dp0binaries\marcus_gemini_app.bin"
set "ASSETS_BIN=%~dp0binaries\marcus_gemini_assets.bin"
set "FULL_BIN=%~dp0binaries\marcus_gemini_full.bin"

echo ============================================================
echo   Marcus-Robot Gemini Live - Flash Tool (ESP32-S3-CAM)
echo ============================================================
echo.
"%PY_CMD%" -c "import serial.tools.list_ports as lp; ports=[f'{p.device} - {p.description}' for p in lp.comports()]; print('\n'.join(ports) if ports else 'Khong tim thay cong COM nao!')"
echo.
set /p "COM_PORT=Nhap cong COM (vi du COM8): "
if "%COM_PORT%"=="" (
    echo Ban chua nhap cong COM.
    pause
    exit /b 1
)

echo.
echo Chon kieu nap:
echo   [1] Nap nhanh App + Chibi Assets (0x20000 + 0x800000 - GIU NGUYEN Wi-Fi) [Khuyen dung]
echo   [2] Nap day du Full Flash (0x0 - xoa trang va cai lai tu dau)
set /p "MODE=Chon 1 hoac 2 (mac dinh 1): "
if "%MODE%"=="" set "MODE=1"

if "%MODE%"=="2" (
    if not exist "%FULL_BIN%" (
        echo Khong tim thay file %FULL_BIN%
        pause
        exit /b 1
    )
    echo.
    echo Dang nap FULL FLASH len %COM_PORT%...
    "%PY_CMD%" -m esptool --chip esp32s3 --port %COM_PORT% --baud 460800 write-flash -z 0x0 "%FULL_BIN%"
) else (
    if not exist "%APP_BIN%" (
        echo Khong tim thay file %APP_BIN%
        pause
        exit /b 1
    )
    if not exist "%ASSETS_BIN%" (
        echo Khong tim thay file %ASSETS_BIN%
        pause
        exit /b 1
    )
    echo.
    echo Dang nap APP + CHIBI ASSETS (giu nguyen Wi-Fi) len %COM_PORT%...
    "%PY_CMD%" -m esptool --chip esp32s3 --port %COM_PORT% --baud 460800 write-flash -z 0x20000 "%APP_BIN%" 0x800000 "%ASSETS_BIN%"
)

if errorlevel 1 (
    echo.
    echo [LOI] Nap firmware that bai! Hay kiem tra lai cong UART/COM va nut BOOT.
) else (
    echo.
    echo [THANH CONG] Da nap xong! Nhan nut EN/RST tren mach neu mach chua tu khoi dong lai.
)
pause
