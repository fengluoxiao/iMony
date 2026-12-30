#!/bin/sh
# Build after drivers/build.sh. The guest result is 0 for pass, 2 for incomplete, and nonzero for failure.
set -e
cd "$(dirname "$0")/.."
. tools/env.sh
S=$SYSROOT
T=build/tests
need "the drivers" build/o/drivers/start.o
mkdir -p "$T"
clang++ -target aarch64-linux-musl -nostdinc -nostdinc++ -isystem "$S/cl" -isystem "$S/include" \
    -I"$S/vulkan" -Idrivers -Iprotocol -march=armv8.2-a -mno-outline-atomics -O2 -fPIC -fno-exceptions \
    -fno-rtti -fno-stack-protector -std=c++20 -c tests/venus-smoke.cc -o "$T/venus-smoke.o"
$LINK -pie -z max-page-size=16384 -dynamic-linker /lib/ld-musl-aarch64.so.1 build/o/drivers/start.o "$T/venus-smoke.o" "$S/lib/libc.so" -o "$T/venus-smoke"
