@echo off
rem Build splog.exe (and splog-cli.exe, splog_enc.exe) with LLVM clang on Windows, without CMake.
rem Output: build-clang\ in the repository root.
setlocal
set R=%~dp0..
set B=%R%\build-clang
if not exist "%B%" mkdir "%B%"
set F=-std=c++17 -O2 -D_CRT_SECURE_NO_WARNINGS -I"%R%\third_party\zstd" -I"%R%\third_party\monocypher"
clang -O2 -c "%R%\third_party\zstd\zstd.c" -o "%B%\zstd.o" || goto err
clang -O2 -c "%R%\third_party\monocypher\monocypher.c" -o "%B%\mono.o" || goto err
clang -O2 -I"%R%\third_party\monocypher" -c "%R%\third_party\monocypher\monocypher-ed25519.c" -o "%B%\mono25519.o" || goto err
rem the gui page (gui\) embedded as a header
clang++ -std=c++17 -O2 -D_CRT_SECURE_NO_WARNINGS "%R%\scripts\embed_gui.cpp" -o "%B%\embed_gui.exe" || goto err
if not exist "%B%\generated" mkdir "%B%\generated"
"%B%\embed_gui.exe" "%R%\gui" "%B%\generated\splog_gui_assets.hpp" || goto err
clang++ %F% -D_WIN32_WINNT=0x0A00 -I"%R%\third_party\httplib" -I"%B%\generated" -DSPLOG_EMBED "%R%\src\splog_main.cpp" "%R%\src\splog_enc.cpp" "%R%\src\splog_cli.cpp" "%R%\src\splog_gui.cpp" "%B%\zstd.o" "%B%\mono.o" "%B%\mono25519.o" -lshell32 -lbcrypt -lws2_32 -o "%B%\splog.exe" || goto err
clang++ %F% "%R%\src\splog_cli.cpp" "%B%\zstd.o" "%B%\mono.o" "%B%\mono25519.o" -lshell32 -lbcrypt -o "%B%\splog-cli.exe" || goto err
clang++ %F% "%R%\src\splog_enc.cpp" "%B%\zstd.o" "%B%\mono.o" "%B%\mono25519.o" -lshell32 -lbcrypt -o "%B%\splog_enc.exe" || goto err
echo ok: %B%
exit /b 0
:err
echo build failed
exit /b 1
