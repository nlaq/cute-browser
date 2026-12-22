#!/bin/sh
# Builds cutefish-browser-<version>.tar.gz next to this script, with the
# top-level directory name the spec's %autosetup expects.
# Works with GNU tar (Linux, COPR) and bsdtar (macOS).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
ver=$(sed -n 's/^Version:[[:space:]]*//p' "$here/cutefish-browser.spec")
name=cutefish-browser
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
mkdir "$tmp/$name-$ver"
tar -C "$here" -cf - --exclude=.git --exclude=.DS_Store --exclude='*.tar.gz' \
    --exclude='*.src.rpm' --exclude=make-tarball.sh . | tar -C "$tmp/$name-$ver" -xf -
tar -C "$tmp" -czf "$tmp/$name-$ver.tar.gz" "$name-$ver"
mv "$tmp/$name-$ver.tar.gz" "$here/"
echo "$here/$name-$ver.tar.gz"
