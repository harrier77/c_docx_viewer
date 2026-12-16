@echo off
rem ===========================================================================
rem  build_docx2html.bat - builds docx2html.dll (Sistema 1, C puro) incrementale:
rem  gli oggetti aggiornati vengono riusati e, se nulla e' cambiato, anche la
rem  DLL esistente viene riutilizzata cosi' com'e' (niente re-link).
rem  Output in radice repo: docx2html.dll e libdocx2html.a, come litedocx.
rem ===========================================================================
setlocal enabledelayedexpansion

set "MINGW=C:\Users\pr30565\Nim_code\mingw64\bin"
set "GCC=%MINGW%\gcc.exe"
set "HERE=%~dp0"
rem Remove trailing backslash for PowerShell
if "%HERE:~-1%"=="\" set "HERE=%HERE:~0,-1%"
set "ROOT=%HERE%\.."

if not exist "%GCC%" (
    echo [ERRORE] gcc non trovato in "%GCC%"
    exit /b 1
)

powershell -NoProfile -ExecutionPolicy Bypass -File "%~dpn0.ps1" ^
    -Root "%ROOT%" -Gcc "%GCC%" -Here "%HERE%"

exit /b %ERRORLEVEL%
