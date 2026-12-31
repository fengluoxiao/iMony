#!/bin/sh
# Android display peer state machine, without Android libraries or a Surface.
set -e; cd "$(dirname "$0")/.."; mkdir -p build/tests
clang++ -std=c++20 -DSYSTEM_NEW -Idrivers -Iprotocol \
  -ffunction-sections -fdata-sections -Wl,--gc-sections \
  -Wno-deprecated-volatile tests/screen-sync.cc -pthread -ldl -lm \
  -o build/tests/screen-sync
build/tests/screen-sync
echo "Synchronous Surface replacement and fallback passed"
