#!/bin/bash
# Makes the checked copy of the engine and of engine_check inside a Bazel workspace that holds the Rattle checkout
# dependency (see run.sh): the engine's sources with `#![dialect(Rust)]` added, which turns on a run time check of every
# overflow, shift and index, in a package that is also named `engine`.
# Usage: make_checked.sh WORKSPACE_DIR [PREFIX]   (PREFIX, default "checked", is where the copy goes, relative to the
# workspace; run.sh uses engine_check/checked, which is git-ignored)
set -euo pipefail
workspace=${1:?workspace directory}
prefix=${2:-checked}
here=$(cd "$(dirname "$0")" && pwd)
rm -rf "$workspace/$prefix"
mkdir -p "$workspace/$prefix/engine/src" "$workspace/$prefix/engine_check/src"
cp "$here"/../engine/src/*.rt "$workspace/$prefix/engine/src/"
cp "$here"/../engine/BUILD.bazel "$workspace/$prefix/engine/BUILD.bazel"
# the dialect attribute goes on the crate's root
sed -i 's|^#!\[targets("x86_64-linux")\]|#![targets("x86_64-linux")]\n#![dialect(Rust)]|' "$workspace/$prefix/engine/src/lib.rt"
grep -q 'dialect(Rust)' "$workspace/$prefix/engine/src/lib.rt"
cp "$here"/src/main.rs "$workspace/$prefix/engine_check/src/main.rs"
sed "s|\"//engine\"|\"//$prefix/engine\"|" "$here"/BUILD.bazel > "$workspace/$prefix/engine_check/BUILD.bazel"
