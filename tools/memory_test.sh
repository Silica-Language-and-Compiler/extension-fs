#!/usr/bin/env bash
# Builds and runs memory_test.c: the C wrapper when memory runs out. Works in a new folder.
#   tools/memory_test.sh [silica_fs.c]
set -euo pipefail
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
wrapper="${1:-$root/src/dangerous_exposure_source/fs/silica_fs.c}"
wrapper="$(cd "$(dirname "$wrapper")" && pwd -P)/$(basename "$wrapper")"
work="$(mktemp -d "${TMPDIR:-/tmp}/silica-fs-memory.XXXXXX")"
trap 'rm -rf "$work"' EXIT
"${CC:-cc}" -Wall -Wextra -DSILICA_FS_C="\"$wrapper\"" -o "$work/memory_test" "$root/tools/memory_test.c"
mkdir "$work/run"
cd "$work/run"
"$work/memory_test"
