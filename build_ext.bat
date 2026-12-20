@echo off
setlocal

rem Builds src\_gaug.pyd — the CPython extension wrapping gauglanguage.h.
rem
rem Requirements:
rem   - MSYS2 UCRT64 gcc   (C:\msys64\ucrt64\bin\gcc.exe)
rem   - Python headers+libs (C:\Python314 by default; override with PYTHON)
rem   - GaugNew\native\gaug.dll + libgaug.dll.a + ..\gauglanguage.h
rem     (run GaugNew\build_dll.bat first)
rem
rem After building, the Gaug runtime DLLs must sit next to _gaug.pyd —
rem this script copies them from GaugNew\native and the MSYS2 UCRT64 bin.

set "ROOT=%~dp0"
set "GAUG=%GAUG_ROOT%"
if not defined GAUG set "GAUG=C:\Projects\Gaug\GaugNew"
set "PYTHON=%PYTHON%"
if not defined PYTHON set "PYTHON=C:\Python314"
set "GCC=C:\msys64\ucrt64\bin\gcc.exe"
set "PATH=C:\msys64\ucrt64\bin;%PATH%"

if not exist "%GCC%" (
    echo Could not find MSYS2 UCRT64 GCC at "%GCC%".
    exit /b 1
)
if not exist "%GAUG%\native\libgaug.dll.a" (
    echo Missing %GAUG%\native\libgaug.dll.a - run GaugNew\build_dll.bat first.
    exit /b 1
)
if not exist "%PYTHON%\Include\Python.h" (
    echo Missing Python headers at "%PYTHON%\Include" - set PYTHON to your install.
    exit /b 1
)

"%GCC%" -std=c11 -O2 -shared -fPIC ^
    -I"%GAUG%" -I"%GAUG%\native" -I"%PYTHON%\Include" ^
    "%ROOT%src\_gaug.c" ^
    "%GAUG%\native\libgaug.dll.a" ^
    "%PYTHON%\libs\python314.lib" -lm ^
    -o "%ROOT%src\_gaug.pyd"
if errorlevel 1 goto build_failed

rem ---- runtime DLLs next to the .pyd (LOAD_WITH_ALTERED_SEARCH_PATH) ----
copy /y "%GAUG%\native\gaug.dll" "%ROOT%src\" >nul
for %%D in (libcurl-4 zlib1 libbrotlidec libbrotlicommon libzstd libpsl-5 libidn2-0 libunistring-5 libiconv-2 libintl-8 libssh2-1) do (
    copy /y "C:\msys64\ucrt64\bin\%%D.dll" "%ROOT%src\" >nul
)

echo Built: "%ROOT%src\_gaug.pyd"
echo Runtime DLLs copied next to it.
exit /b 0

:build_failed
echo Build failed.
exit /b 1
