@echo off
rem Build with llvm-mingw / MinGW-w64 (clang++ or g++ on PATH), or MSVC (cl) from a Developer Prompt.
setlocal
cd /d "%~dp0"
if not exist bin mkdir bin

where clang++ >nul 2>nul && (
  clang++ -O2 -s -static -municode -mwindows -fno-exceptions -fno-rtti -std=c++17 src\main.cpp -o bin\ThreeFingerDrag.exe -lhid -lshell32 -luser32 -ladvapi32
  goto :done
)
where g++ >nul 2>nul && (
  g++ -O2 -s -static -municode -mwindows -fno-exceptions -fno-rtti -std=c++17 src\main.cpp -o bin\ThreeFingerDrag.exe -lhid -lshell32 -luser32 -ladvapi32
  goto :done
)
where cl >nul 2>nul && (
  cl /nologo /O2 /EHs-c- /GR- /DUNICODE /D_UNICODE src\main.cpp /Fe:bin\ThreeFingerDrag.exe /link /SUBSYSTEM:WINDOWS hid.lib shell32.lib user32.lib advapi32.lib
  goto :done
)
echo No C++ compiler found (clang++, g++ or cl).
exit /b 1
:done
if errorlevel 1 (echo Build FAILED & exit /b 1)
echo Built bin\ThreeFingerDrag.exe
