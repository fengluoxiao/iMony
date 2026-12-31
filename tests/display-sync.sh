#!/bin/sh
# The guest display protocol, without Android, a GPU or firmware. Needs Linux and DRM headers.
set -e; cd "$(dirname "$0")/.."; mkdir -p build/tests
clang++ -std=c++20 -DSYSTEM_NEW -Idrivers -Iprotocol -pthread -Wno-deprecated-volatile tests/display-sync.cc -o build/tests/display-sync
for mode in done delayed failed wrong-seq disconnected silent old-peer; do build/tests/display-sync "$mode"; done
echo "Virtio display release and failure cases passed"
