@echo off
setlocal EnableExtensions EnableDelayedExpansion

:: C++ errors in a multiline extern block must report the Lua source line.
:: The sources live in tests\extern_error_line so this check and
:: test-extern-error-line.sh compile exactly the same Lua text.

:: Locate project root and compiler.
set "SCRIPT_DIR=%~dp0"
set "SCRIPT_DIR=%SCRIPT_DIR:~0,-1%"
for %%I in ("%SCRIPT_DIR%\..") do set "ROOT_DIR=%%~fI"

if exist "%ROOT_DIR%\build\bin\Release\clx.exe" (
    set "COMPILER=%ROOT_DIR%\build\bin\Release\clx.exe"
) else if exist "%ROOT_DIR%\build\Release\clx.exe" (
    set "COMPILER=%ROOT_DIR%\build\Release\clx.exe"
) else if exist "%ROOT_DIR%\build\bin\clx.exe" (
    set "COMPILER=%ROOT_DIR%\build\bin\clx.exe"
) else if exist "%ROOT_DIR%\build\clx.exe" (
    set "COMPILER=%ROOT_DIR%\build\clx.exe"
) else if exist "%ROOT_DIR%\bin\clx.exe" (
    set "COMPILER=%ROOT_DIR%\bin\clx.exe"
) else (
    echo [FAIL] extern error line -- compiler not found
    exit /b 1
)

set "SRC_DIR=%SCRIPT_DIR%\extern_error_line"
set "TMP_DIR=%TEMP%\clx-extern-line-%RANDOM%%RANDOM%"

mkdir "%TMP_DIR%" >nul 2>&1
if not exist "%TMP_DIR%" (
    echo [FAIL] extern error line -- could not create temporary directory
    exit /b 1
)

:: The blocks must fail to compile, so the build cache must not hide them.
set "CLX_NO_CACHE=1"

set "FAILED=0"

call :check_line global_block 4
call :check_line local_block 5

rmdir /s /q "%TMP_DIR%" >nul 2>&1

if not "%FAILED%"=="0" (
    echo [FAIL] extern_error_line
    exit /b 1
)

echo [PASS] extern_error_line
exit /b 0

:: check_line: compile one bad block and require an error on the given Lua line
:check_line
set "NAME=%~1"
set "LINE=%~2"
set "SRC=%SRC_DIR%\%NAME%.lua"
set "LOG=%TMP_DIR%\%NAME%.log"
set "BIN=%TMP_DIR%\%NAME%.exe"

"%COMPILER%" "%SRC%" --output "%BIN%" > "%LOG%" 2>&1

if exist "%BIN%" (
    echo [FAIL] extern error line -- %NAME% compiled
    set "FAILED=1"
    goto :eof
)

:: MSVC and clang-cl report name(line), GNU-style compilers report name:line:
findstr /c:"%NAME%.lua:%LINE%:" "%LOG%" >nul 2>&1
if !errorlevel! equ 0 (
    echo [OK]   %NAME% reports line %LINE%
    goto :eof
)

findstr /c:"%NAME%.lua(%LINE%" "%LOG%" >nul 2>&1
if !errorlevel! equ 0 (
    echo [OK]   %NAME% reports line %LINE%
    goto :eof
)

echo [FAIL] extern error line -- %NAME% did not report line %LINE%
type "%LOG%"
set "FAILED=1"
goto :eof
