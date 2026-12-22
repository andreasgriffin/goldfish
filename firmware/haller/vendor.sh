#!/usr/bin/env bash
# Copies the Haller engine (directory src/seedsigner/helpers/haller/native of haller-project/seedsigner-haller) into
# lib/haller/native and records its origin in lib/haller/SOURCE.
#   haller/vendor.sh SEEDSIGNER_HALLER_CHECKOUT [COMMIT]      (run from firmware/; COMMIT: default HEAD)
# SOURCE holds the git tree id of the copied directory. A tree id depends only on the files, so it identifies the
# copy whatever the commit that holds it: `git rev-parse COMMIT:src/seedsigner/helpers/haller/native` in the source
# repository gives the same id for a commit with these exact files. haller/tests/test_vendored.py checks that the
# copy in this repository still has that id (no local edit of the vendored files).
set -euo pipefail
src=$1
commit=${2:-HEAD}
here=$(cd "$(dirname "$0")/.." && pwd)
dir=src/seedsigner/helpers/haller/native
tree=$(git -C "$src" rev-parse "$commit:$dir")
dest=$here/lib/haller/native
rm -rf "$dest"
mkdir -p "$dest"
git -C "$src" archive "$commit" "$dir" | tar -x -C "$dest" --strip-components=5
cat > "$here/lib/haller/SOURCE" <<END
repository https://github.com/haller-project/seedsigner-haller
branch haller-2-lite
path $dir
tree $tree
END
echo "lib/haller/native: tree $tree"
