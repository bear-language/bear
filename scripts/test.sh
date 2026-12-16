#!/usr/bin/env bash
set -euo pipefail

# usage: ./run-tests.sh [Debug|DebugWithOpt|RelWithDebInfo|Release]
config="${1:-DebugWithOpt}"

case "$config" in
    Debug|DebugWithOpt|RelWithDebInfo|Release) ;;
    *)
        echo "Invalid config: $config (expected Debug, DebugWithOpt, RelWithDebInfo, or Release)" >&2
        exit 1
        ;;
esac

cmake -S . -B build-test -DCMAKE_BUILD_TYPE="$config" -DTEST=ON
cmake --build build-test -j"$(nproc)"
echo "Running tests..."
./build-test/bearc/bearc-test

