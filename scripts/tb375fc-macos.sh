#!/bin/sh
# Run UniXNU against the isolated TB375FC configuration with the local tools.
set -eu

root=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
export PATH="$root/.tools/venv/bin:$root/.tools/bin:$root/.tools/llvm/bin:$root/.tools/platform-tools:$PATH"
stage="$root/local-artifacts/kernel27-rebuild"

if [ -z "${DEVELOPER_DIR:-}" ] && [ -d /Applications/Xcode.app/Contents/Developer ]; then
    export DEVELOPER_DIR=/Applications/Xcode.app/Contents/Developer
fi

cd "$root/UniXNU"
if [ "$#" -eq 0 ]; then
    set -- status --json
fi
exec ./unixnu "$@" -D "$stage/board" --out "$stage/out"
