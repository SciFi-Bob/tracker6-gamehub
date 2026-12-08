#!/bin/bash
# Builds the release bundle the LUG Helper (or a user) deploys:
#
#   tools/make-release.sh VERSION [--allow-dirty]
#
# Everything is built from the committed source inside a Ubuntu 24.04
# container (tools/Containerfile.build, glibc 2.39), then packed as
#
#   dist/tracker6-gamehub-VERSION.tar.gz        the bundle
#   dist/tracker6-gamehub-VERSION.tar.gz.sha256 its checksum
#
# The bundle holds the tracker6 script (stamped with VERSION), files/ (the
# built bridge, the driver, the udev rule and the sc-launch.sh lines),
# README.md and SHA256SUMS. The same commit and VERSION give the same bytes.
set -euo pipefail

VERSION=${1:-}
ALLOW_DIRTY=0
[ "${2:-}" = --allow-dirty ] && ALLOW_DIRTY=1
[[ $VERSION =~ ^[0-9]+\.[0-9]+\.[0-9]+([.-][0-9A-Za-z.-]+)?$ ]] || { echo "usage: $0 VERSION [--allow-dirty]   (e.g. 0.1.0)" >&2; exit 1; }

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"
if [ -n "$(git status --porcelain)" ]; then
    if [ "$ALLOW_DIRTY" = 1 ]; then echo "warning: building from uncommitted changes (--allow-dirty)" >&2
    else echo "the tree has uncommitted changes; commit them first (or pass --allow-dirty for a test build)" >&2; exit 1
    fi
fi
COMMIT=$(git rev-parse --short HEAD)
STAMP=$(git log -1 --format=%ct)   # file times in the tarball, so it's reproducible

IMAGE=localhost/tracker6-gamehub-build:ubuntu24.04
NAME=tracker6-gamehub-$VERSION
DIST=$ROOT/dist
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "== build image"
podman build -q -t "$IMAGE" -f tools/Containerfile.build tools >/dev/null

echo "== build from $COMMIT"
# The committed tree only (or the working tree for --allow-dirty), never stray build outputs.
mkdir -p "$WORK/src" "$WORK/out"
if [ "$ALLOW_DIRTY" = 1 ]; then
    git ls-files -co --exclude-standard -z | xargs -0 cp --parents -t "$WORK/src"
else
    git archive HEAD | tar -x -C "$WORK/src"
fi
podman run --rm --network=none -v "$WORK/src:/src:Z" -v "$WORK/out:/out:Z" "$IMAGE" sh -euc '
    T6FEED_LDFLAGS="-static-libstdc++ -static-libgcc" /src/bridge/build.sh
    /src/driver/build.sh
    cp /src/bridge/t6feed /src/bridge/t6start.exe /src/bridge/t6camctl.dll /src/bridge/MediaCaptureClientLib.dll \
       /src/driver/t6cam.sys /src/driver/t6cam.inf /src/udev/60-tobii-tracker6.rules /src/launch/sc-launch-gamehub.sh /out/
    # t6feed must run on glibc 2.39 and need nothing but the C library.
    max=$(objdump -T /out/t6feed | grep -o "GLIBC_[0-9.]*" | sed "s/GLIBC_//" | sort -V | tail -1)
    echo "t6feed: newest glibc symbol $max"
    [ "$(printf "%s\n2.39\n" "$max" | sort -V | tail -1)" = 2.39 ] || { echo "t6feed needs glibc $max > 2.39" >&2; exit 1; }
    objdump -p /out/t6feed | sed -n "s/^ *NEEDED *//p" | tr "\n" " "; echo
    if objdump -p /out/t6feed | grep NEEDED | grep -v -q -E "libc\.so|libm\.so|ld-linux|libdl\.so"; then
        echo "t6feed links more than the C library" >&2; exit 1
    fi
'

echo "== assemble $NAME"
B=$WORK/$NAME
mkdir -p "$B/files"
cp "$WORK/out/"* "$B/files/"
chmod 755 "$B/files/t6feed"
chmod 644 "$B/files/"*.dll "$B/files/"*.exe "$B/files/t6cam."* "$B/files/"*.rules "$B/files/"*.sh
sed "s/^VERSION=.*/VERSION=$VERSION/" tracker6 > "$B/tracker6"
chmod 755 "$B/tracker6"
sed -e "s/@VERSION@/$VERSION/g" -e "s/@COMMIT@/$COMMIT/g" docs/BUNDLE-README.md > "$B/README.md"
(cd "$B" && find . -type f ! -name SHA256SUMS | sed 's|^\./||' | LC_ALL=C sort | xargs sha256sum > SHA256SUMS)
find "$B" -exec touch -h -d "@$STAMP" {} +

mkdir -p "$DIST"
tar --sort=name --owner=0 --group=0 --numeric-owner --mtime="@$STAMP" -C "$WORK" -cf - "$NAME" | gzip -n -9 > "$DIST/$NAME.tar.gz"
(cd "$DIST" && sha256sum "$NAME.tar.gz" > "$NAME.tar.gz.sha256")
echo "== done"
ls -l "$DIST/$NAME.tar.gz"
cat "$DIST/$NAME.tar.gz.sha256"
