@echo off
rem Build codex-chats with MSVC (Visual Studio or Build Tools 2022, "Desktop development with C++").
rem   build.cmd   -> bin\codex-chats.exe (static CRT). Intermediate .obj files go to %TEMP% and are deleted.
setlocal
cd /d "%~dp0"
where cl >nul 2>nul
if errorlevel 1 (
  for /f "usebackq delims=" %%i in (`"%ProgramFiles(x86)%\Microsoft Visual Studio\Installer\vswhere.exe" -latest -products * -property installationPath`) do set "VS=%%i"
)
if defined VS call "%VS%\VC\Auxiliary\Build\vcvars64.bat" >nul 2>nul
set "OBJ=%TEMP%\codex-chats-obj-%RANDOM%"
mkdir "%OBJ%"
cl /nologo /O2 /MT /utf-8 /W3 /D_CRT_SECURE_NO_WARNINGS /DZSTD_DISABLE_ASM /DZSTD_LEGACY_SUPPORT=0 /DZSTD_MULTITHREAD=0 ^
  /Isrc\zstd /Isrc\zstd\common src\codex_chats.c src\zstd\common\*.c src\zstd\decompress\*.c ^
  /Fo"%OBJ%\\" /Febin\codex-chats.exe shell32.lib >"%OBJ%\log.txt" 2>&1
set RC=%ERRORLEVEL%
if not %RC%==0 type "%OBJ%\log.txt"
rmdir /s /q "%OBJ%"
if %RC%==0 echo built bin\codex-chats.exe
exit /b %RC%
