#!/bin/bash
# Makes the checked copy of the engine and of engine_check inside a Bazel workspace that holds the Rattle checkout
# dependency (see run.sh): the engine's sources with `#![dialect(Rust)]` added, which turns on a run time check of every
# overflow, shift and index, in a package that is also named `engine`.
# Usage: make_checked.sh WORKSPACE_DIR [PREFIX] [WIDTH]   (PREFIX, default "checked", is where the copy goes, relative to
# the workspace; run.sh uses engine_check/checked, which is git-ignored. WIDTH, default 16, or 32: the engine, level and
# node of ../rt32 with ../occupancy and ../ticket, and rt32's width.rs.)
set -euo pipefail
workspace=${1:?workspace directory}
prefix=${2:-checked}
width=${3:-16}
here=$(cd "$(dirname "$0")" && pwd)
rm -rf "$workspace/$prefix"
case "$width" in
  16) own="$here/.."; check="$here" ;;
  32) own="$here/../rt32"; check="$here/../rt32/engine_check" ;;
  *) echo "WIDTH must be 16 or 32" >&2; exit 2 ;;
esac
for crate in engine level node occupancy ticket; do
  case "$crate" in
    occupancy|ticket) source_dir="$here/../$crate" ;;
    *) source_dir="$own/$crate" ;;
  esac
  mkdir -p "$workspace/$prefix/$crate"
  cp -R "$source_dir/src" "$workspace/$prefix/$crate/"
  find "$workspace/$prefix/$crate/src" -name '*.rt' -exec python3 "$here/strip_contracts.py" {} +
  sed -E -e "s@\"//(rt32/)?(engine|level|node|occupancy|ticket)\"@\"//$prefix/\2\"@g" \
    -e 's|^[[:space:]]*unproved = \[\],$||' \
    -e '/^[[:space:]]*proved = False,$/d' \
    -e 's|visibility = |proved = False,\n    visibility = |' \
    "$source_dir/BUILD.bazel" > "$workspace/$prefix/$crate/BUILD.bazel"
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
cp "$check"/src/width.rs "$workspace/$prefix/engine_check/src/width.rs"
sed "s|\"//engine\"|\"//$prefix/engine\"|" "$here"/BUILD.bazel > "$workspace/$prefix/engine_check/BUILD.bazel"
