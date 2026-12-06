#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Builds web/public/nvdr.wasm, the C decoder for the browser, with clang and
# wasm-ld alone (no Emscripten, no wasi-libc): see web/wasm/libc.c.
set -e
cd "$(dirname "$0")/../.."
OUT=${OUT:-web/public/nvdr.wasm}
TMP=$(mktemp -d)
FLAGS="--target=wasm32 -O3 -msimd128 -mbulk-memory -ffreestanding -nostdlib -DNVDR_WASM
       -Iweb/wasm/include -Isrc/common -Isrc/image -Isrc/video -Isrc/album -Wall -Wno-unused-parameter -Wno-unknown-pragmas
       -ffunction-sections -fdata-sections"
for f in src/image/nvdr.c src/video/nvdrv.c src/common/entropy.c src/common/grain.c src/common/restore.c src/video/mc.c web/wasm/libc.c web/wasm/api.c; do
    ${CLANG:-clang} $FLAGS -c "$f" -o "$TMP/$(basename "$f" .c).o"
done
# Only the API is exported; the linker drops the encoder and everything
# only it calls. No imports may remain.
${WASM_LD:-wasm-ld} --no-entry --gc-sections --export-dynamic -o "$OUT" "$TMP"/*.o
rm -rf "$TMP"
echo "$OUT: $(wc -c < "$OUT") bytes"
