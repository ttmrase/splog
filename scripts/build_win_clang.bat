@echo off
rem Build splog.exe (and splog-cli.exe, splog_enc.exe) with LLVM clang on Windows, without CMake.
rem Output: build-clang\ in the repository root.
setlocal
set R=%~dp0..
set B=%R%\build-clang
if not exist "%B%" mkdir "%B%"
set F=-std=c++17 -O2 -D_CRT_SECURE_NO_WARNINGS -I"%R%\third_party\zstd"
clang -O2 -c "%R%\third_party\zstd\zstd.c" -o "%B%\zstd.o" || goto err
clang++ %F% -DSPLOG_EMBED "%R%\src\splog_main.cpp" "%R%\src\splog_enc.cpp" "%R%\src\splog_cli.cpp" "%B%\zstd.o" -lshell32 -o "%B%\splog.exe" || goto err
clang++ %F% "%R%\src\splog_cli.cpp" "%B%\zstd.o" -lshell32 -o "%B%\splog-cli.exe" || goto err
clang++ %F% "%R%\src\splog_enc.cpp" "%B%\zstd.o" -lshell32 -o "%B%\splog_enc.exe" || goto err
echo ok: %B%
exit /b 0
:err
echo build failed
exit /b 1
