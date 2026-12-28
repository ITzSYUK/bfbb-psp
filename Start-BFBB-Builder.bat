@echo off
setlocal
cd /d "%~dp0"

if exist "%~dp0python-embed\python.exe" (
    "%~dp0python-embed\python.exe" "%~dp0tools\web_builder.py" %*
    goto :done
)

where py >nul 2>nul
if %ERRORLEVEL%==0 (
    py -3 "%~dp0tools\web_builder.py" %*
    goto :done
)

where python >nul 2>nul
if %ERRORLEVEL%==0 (
    python "%~dp0tools\web_builder.py" %*
    goto :done
)

echo.
echo [ERROR] Python 3.10+ was not found.
echo Install Python from https://www.python.org/downloads/ and try again.
pause
exit /b 1

:done
if %ERRORLEVEL% neq 0 (
    echo.
    echo BFBB PSP Builder exited with error code %ERRORLEVEL%.
    pause
)
