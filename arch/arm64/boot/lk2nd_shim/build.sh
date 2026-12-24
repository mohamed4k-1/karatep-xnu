#!/bin/bash
# Build the bare-metal lk2nd -> XNU boot shim for karatep (MSM8937).
set -euo pipefail
DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
OUT=${OUT:-$DIR/build}
mkdir -p "$OUT"

if [ -n "${LLVM_BIN:-}" ]; then
	CC="$LLVM_BIN/clang"
	LD="$LLVM_BIN/ld.lld"
	OBJCOPY="$LLVM_BIN/llvm-objcopy"
elif [ -x /usr/lib/llvm-20/bin/clang ]; then
	CC=/usr/lib/llvm-20/bin/clang
	LD=/usr/lib/llvm-20/bin/ld.lld
	OBJCOPY=/usr/lib/llvm-20/bin/llvm-objcopy
else
	CC=$(command -v clang)
	LD=$(command -v ld.lld)
	OBJCOPY=$(command -v llvm-objcopy)
fi

CFLAGS=(
	-target aarch64-none-elf
	-ffreestanding -nostdlib -fno-builtin -fno-stack-protector
	-fPIE -mstrict-align -march=armv8-a -mno-implicit-float
	-O2 -Wall -Wextra -Werror
)

"$CC" "${CFLAGS[@]}" -c "$DIR/start.S" -o "$OUT/start.o"
"$CC" "${CFLAGS[@]}" -c "$DIR/shim.c" -o "$OUT/shim.o"
"$LD" -T "$DIR/linker.ld" -nostdlib --no-dynamic-linker -o "$OUT/shim.elf" "$OUT/start.o" "$OUT/shim.o"
"$OBJCOPY" -O binary "$OUT/shim.elf" "$OUT/shim.bin"
echo "Built $OUT/shim.bin ($(wc -c < "$OUT/shim.bin") bytes)"
