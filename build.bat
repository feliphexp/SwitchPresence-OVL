@echo off
echo =========================================
echo   Compilando SwitchPresence-OVL (.ovl)
echo =========================================
subst Z: /D >nul 2>&1
subst Z: "%~dp0."
C:\devkitPro\msys2\usr\bin\bash.exe -l "/z/build_ovl.sh"
set EXITCODE=%ERRORLEVEL%
subst Z: /D >nul 2>&1
if %EXITCODE% EQU 0 (
    echo.
    echo [OK] SwitchPresence-OVL.ovl compilado com sucesso!
) else (
    echo.
    echo [ERRO] Falha na compilacao. Codigo: %EXITCODE%
)
pause
exit /b %EXITCODE%
