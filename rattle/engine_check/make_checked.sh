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
for crate in engine level node occupancy ticket; do
  mkdir -p "$workspace/$prefix/$crate"
  cp -R "$here/../$crate/src" "$workspace/$prefix/$crate/"
  find "$workspace/$prefix/$crate/src" -name '*.rt' -exec python3 "$here/strip_contracts.py" {} +
  sed -E -e "s@\"//(engine|level|node|occupancy|ticket)\"@\"//$prefix/\1\"@g" \
    -e 's|^[[:space:]]*unproved = \[\],$||' \
    -e 's|visibility = |proved = False,\n    visibility = |' \
    "$here/../$crate/BUILD.bazel" > "$workspace/$prefix/$crate/BUILD.bazel"
  # The dialect attribute goes on each crate's root.
  if grep -q '^#!\[targets' "$workspace/$prefix/$crate/src/lib.rt"; then
    sed -i 's|^#!\[targets("x86_64-linux")\]|#![targets("x86_64-linux")]\n#![dialect(Rust)]|' "$workspace/$prefix/$crate/src/lib.rt"
  else
    sed -i '1i #![dialect(Rust)]' "$workspace/$prefix/$crate/src/lib.rt"
  fi
  grep -q 'dialect(Rust)' "$workspace/$prefix/$crate/src/lib.rt"
done
mkdir -p "$workspace/$prefix/engine_check/src"
cp "$here"/src/main.rs "$workspace/$prefix/engine_check/src/main.rs"
sed "s|\"//engine\"|\"//$prefix/engine\"|" "$here"/BUILD.bazel > "$workspace/$prefix/engine_check/BUILD.bazel"
