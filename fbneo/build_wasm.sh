#!/usr/bin/env bash
set -e
cd "$(dirname "$0")"

EMSDK_PATH="/Users/stosh/Documents/Source/emsdk"

if ! command -v emcc &>/dev/null; then
    source "$EMSDK_PATH/emsdk_env.sh"
fi

echo "emcc $(emcc --version | head -1)"
exec make -f makefile.wasm -j"$(sysctl -n hw.logicalcpu)" "$@"
