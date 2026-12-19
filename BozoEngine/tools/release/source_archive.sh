#!/usr/bin/env bash
# source_archive.sh <commit> <version> <out dir>: BozoEngine-<version>.tar.gz (the tree at <commit> under
# BozoEngine-<version>/, without reference/) and its .sha256, the assets of release v<version>.
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: $0 <commit> <version> <out dir>" >&2; exit 2; }
commit=$1 version=$2 out=$3
name="BozoEngine-$version"
mkdir -p "$out"
out=$(realpath "$out")
root=$(git -C "$(dirname "$0")" rev-parse --show-toplevel)
git -C "$root" archive --format=tar.gz --prefix="$name/" -o "$out/$name.tar.gz" "$commit" -- . ':(exclude)reference'
(cd "$out" && sha256sum "$name.tar.gz" > "$name.tar.gz.sha256" && cat "$name.tar.gz.sha256")
