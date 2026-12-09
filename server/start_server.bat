@echo off
setlocal EnableDelayedExpansion
cd /d "%~dp0"

set "PY_CMD=C:\Users\nguye\AppData\Local\Programs\Python\Python314\python.exe"
if not exist "%PY_CMD%" set "PY_CMD=python"

for /f "tokens=2 delims=:" %%a in ('ipconfig ^| findstr /C:"IPv4 Address"') do (
    set "RAW_IP=%%a"
    set "RAW_IP=!RAW_IP: =!"
    echo [!RAW_IP!] | findstr /C:"192.168." >nul && set "LAN_IP=!RAW_IP!"
)
if not defined LAN_IP set "LAN_IP=127.0.0.1"

echo ============================================================
echo   Marcus-Robot Gemini Live Server
echo   Web Panel : http://%LAN_IP%:8000
echo   OTA URL   : http://%LAN_IP%:8000/ota/
echo   WebSocket : ws://%LAN_IP%:8000/ws
echo ============================================================
echo.

"%PY_CMD%" -c "import fastapi, uvicorn, websockets, httpx, dotenv" 2>nul
if errorlevel 1 (
    echo [INFO] Installing Python dependencies...
    "%PY_CMD%" -m pip install -r requirements.txt
)

"%PY_CMD%" -m uvicorn app:app --host 0.0.0.0 --port 8000
pause
