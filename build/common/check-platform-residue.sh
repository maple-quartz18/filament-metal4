#!/usr/bin/env bash

set -u

repo_root=$(git rev-parse --show-toplevel 2>/dev/null) || {
    echo "error: run this script from inside a Filament git worktree" >&2
    exit 2
}

cd "$repo_root" || exit 2

pattern='(^|[^[:alnum:]_])(android|ios|tvos|emscripten|webgpu|webassembly|wasm|gradle|jni|web)([^[:alnum:]_]|$)'

echo "Scanning tracked text files for platform-build candidates..."
echo "Matches are candidates for manual review, not proof of active build support."

git grep -n -I -i -E "$pattern" -- . \
    ':(exclude)build/common/check-platform-residue.sh' \
    ':(exclude)LICENSE'
result=$?

if [[ $result -eq 0 ]]; then
    echo "Platform-related candidates found; review the matches above." >&2
    exit 1
elif [[ $result -eq 1 ]]; then
    echo "No keyword matches found in tracked text files."
    exit 0
else
    echo "error: git grep failed with status $result" >&2
    exit "$result"
fi
