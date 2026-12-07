@echo off
setlocal

cd /d "%~dp0.." || exit /b 1

if not exist "nob.exe" (
    gcc -std=c99 -Wall -Wextra -Wpedantic nob.c -o nob.exe
    if errorlevel 1 exit /b 1
)

for %%F in (test_*.sqlite test_*.sqlite-shm test_*.sqlite-wal test_*.sqlite-journal) do if exist "%%F" del /q "%%F"
if exist "build\main.exe" del /q "build\main.exe"
if exist "build\main" del /q "build\main"

set "BEFORE=%TEMP%\nostrogotho-before-%RANDOM%-%RANDOM%.txt"
set "AFTER=%TEMP%\nostrogotho-after-%RANDOM%-%RANDOM%.txt"

powershell -NoProfile -Command "$root=(Get-Location).Path; Get-ChildItem -LiteralPath $root -Recurse -File -Filter '*.sqlite*' -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch '\\.git\\' } | ForEach-Object { $_.FullName.Substring($root.Length).TrimStart('\') } | Sort-Object | Set-Content -LiteralPath $env:BEFORE"

nob.exe -test
set "TEST_STATUS=%ERRORLEVEL%"

powershell -NoProfile -Command "$root=(Get-Location).Path; Get-ChildItem -LiteralPath $root -Recurse -File -Filter '*.sqlite*' -ErrorAction SilentlyContinue | Where-Object { $_.FullName -notmatch '\\.git\\' } | ForEach-Object { $_.FullName.Substring($root.Length).TrimStart('\') } | Sort-Object | Set-Content -LiteralPath $env:AFTER"

set "LEAKED="
for /f "usebackq delims=" %%F in (`powershell -NoProfile -Command "Compare-Object (Get-Content -LiteralPath $env:BEFORE) (Get-Content -LiteralPath $env:AFTER) | Where-Object SideIndicator -eq '=>' | ForEach-Object InputObject"`) do (
    if not defined LEAKED (
        echo TEST DB LEAKS:
        set "LEAKED=1"
    )
    echo %%F
)

if exist "%BEFORE%" del /q "%BEFORE%"
if exist "%AFTER%" del /q "%AFTER%"

if defined LEAKED exit /b 1
exit /b %TEST_STATUS%
