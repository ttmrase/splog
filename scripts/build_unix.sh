#!/bin/sh
# Build splog (and splog-cli, splog_enc) on Linux / macOS without CMake. Output: build-cc/ in the repository root.
set -e
R=$(cd "$(dirname "$0")/.." && pwd); B="$R/build-cc"
mkdir -p "$B"
F="-std=c++17 -O2 -I$R/third_party/zstd -I$R/third_party/monocypher"
cc -O2 -c "$R/third_party/zstd/zstd.c" -o "$B/zstd.o"
cc -O2 -std=c99 -c "$R/third_party/monocypher/monocypher.c" -o "$B/mono.o"
cc -O2 -std=c99 -c "$R/third_party/monocypher/monocypher-ed25519.c" -I"$R/third_party/monocypher" -o "$B/mono25519.o"
c++ $F -DSPLOG_EMBED "$R/src/splog_main.cpp" "$R/src/splog_enc.cpp" "$R/src/splog_cli.cpp" "$B/zstd.o" "$B/mono.o" "$B/mono25519.o" -o "$B/splog" -lpthread
c++ $F "$R/src/splog_cli.cpp" "$B/zstd.o" "$B/mono.o" "$B/mono25519.o" -o "$B/splog-cli" -lpthread
c++ $F "$R/src/splog_enc.cpp" "$B/zstd.o" "$B/mono.o" "$B/mono25519.o" -o "$B/splog_enc" -lpthread
echo "ok: $B"
