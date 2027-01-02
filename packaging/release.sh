#!/bin/bash
# release.sh - builds what a GitHub release offers, into build/dist:
#   eLecTra-<version>-<arch>.dmg   the app, to drag into Applications
#   eLecTra-<arch>.zip             the same, for install.sh
#   install.sh                     the one-line installer (when the repository is known)
#   SHA256SUMS
#
# The app holds everything but LaTeX and the speech model (downloaded on first use): the electra
# backend, ffmpeg, Ghostscript, whisper-cli, Python and all libraries.
#
#   packaging/release.sh [version]     default: the latest tag (v1.2.3 -> 1.2.3)
#   BACKEND=<dir>       the electra backend repository (default: the folder this one is in)
#   GITHUB_REPOSITORY   owner/name install.sh downloads from (default: the git remote "origin")
#   SIGN_IDENTITY       a "Developer ID Application: ..." to sign with (default: ad hoc)
#   NOTARY_PROFILE      a notarytool keychain profile: notarizes the DMG (needs SIGN_IDENTITY)
#
# Needs: brew install raylib mupdf ffmpeg ghostscript cmake
set -euo pipefail
cd "$(dirname "$0")/.."

ARCH="$(uname -m)"
VERSION="${1:-$(git describe --tags --abbrev=0 2>/dev/null || echo 0.0.0)}"
VERSION="${VERSION#v}"
BACKEND="$(cd "${BACKEND:-..}" && pwd)"
SIGN="${SIGN_IDENTITY:--}"
REPO="${GITHUB_REPOSITORY:-$({ git remote get-url origin 2>/dev/null || true; } | sed -nE 's#.*github\.com[:/](.+/.+)$#\1#p' | sed 's/\.git$//')}"

WHISPER_TAG=v1.9.6
PY_VERSION=3.13.18
PY_TAG=20261215
PY_SHA=d48c41b0e03bb060c3a87e18b00e4b1947671fb0286fa6c9066e1637f40c82c8

[[ "$ARCH" == arm64 ]] || { echo "Releases are for Apple silicon (this Mac is $ARCH)" >&2; exit 1; }
[[ -x "$BACKEND/eLecTra.sh" && -x "$BACKEND/setup.sh" ]] || { echo "No electra backend in $BACKEND (set BACKEND)" >&2; exit 1; }
CACHE="$PWD/build/cache"
DIST="$PWD/build/dist"
mkdir -p "$CACHE" "$DIST"
WORK="$(mktemp -d "$PWD/build/release.XXXXXX")"
trap 'rm -rf "${WORK:?}"' EXIT

echo "== the app $VERSION"
make -j6 app VERSION="$VERSION" >/dev/null
APP="$WORK/dmg/eLecTra.app"
mkdir -p "$WORK/dmg"
ditto build/eLecTra.app "$APP"
RES="$APP/Contents/Resources"
HELPERS="$APP/Contents/Helpers"
mkdir -p "$HELPERS" "$RES/backend"

echo "== the electra backend"
for f in eLecTra.sh environment.sh setup.sh slide_indexer.sh slide_matcher.py latex_validator.py llm_config.py course_book.py book_revision.py player_template.html; do
    cp -p "$BACKEND/$f" "$RES/backend/"
done

echo "== whisper-cli $WHISPER_TAG"   # one static program for every Apple silicon Mac, not tuned to this one
W="$CACHE/whisper-$WHISPER_TAG"
if [[ ! -x "$W/build/bin/whisper-cli" ]]; then
    [[ -d "$W" ]] || git clone -q --depth 1 -b "$WHISPER_TAG" https://github.com/ggml-org/whisper.cpp "$W" 2>/dev/null
    cmake -S "$W" -B "$W/build" -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DCMAKE_OSX_DEPLOYMENT_TARGET=15.0 \
        -DGGML_NATIVE=OFF -DGGML_CPU_ARM_ARCH=armv8.4-a+dotprod+fp16 -DGGML_METAL_EMBED_LIBRARY=ON -DGGML_OPENMP=OFF \
        -DWHISPER_BUILD_TESTS=OFF -DWHISPER_BUILD_SERVER=OFF >"$W.log" 2>&1
    cmake --build "$W/build" --target whisper-cli -j6 >>"$W.log" 2>&1 || { tail -20 "$W.log" >&2; exit 1; }
fi
cp "$W/build/bin/whisper-cli" "$HELPERS/"

echo "== ffmpeg, Ghostscript"
for t in ffmpeg ffprobe gs; do
    p="$(brew --prefix)/bin/$t"
    [[ -x "$p" ]] || { echo "$t is missing: brew install ffmpeg ghostscript" >&2; exit 1; }
    cp -L "$p" "$HELPERS/$t"
    chmod 755 "$HELPERS/$t"
done

# its own files, which it otherwise looks for in Homebrew (environment.sh points it here)
for d in Resource iccprofiles; do
    ditto "$(brew --prefix ghostscript)/share/ghostscript/$d" "$RES/ghostscript/$d"
done

echo "== Python $PY_VERSION"
PY="$CACHE/cpython-$PY_VERSION-$PY_TAG.tar.gz"
if [[ ! -f "$PY" ]]; then
    curl -fsSL -o "$PY.part" \
        "https://github.com/astral-sh/python-build-standalone/releases/download/$PY_TAG/cpython-$PY_VERSION%2B$PY_TAG-aarch64-apple-darwin-install_only_stripped.tar.gz"
    echo "$PY_SHA  $PY.part" | shasum -a 256 -c - >/dev/null || { echo "The Python download is damaged" >&2; exit 1; }
    mv "$PY.part" "$PY"
fi
# only what the scripts use: no Tk, tests, headers or pip
tar -xzf "$PY" -C "$RES" --exclude '*/test' --exclude '*/idlelib' --exclude '*/tkinter' --exclude '*/turtledemo' \
    --exclude '*/ensurepip' --exclude '*/site-packages' --exclude '*/include' --exclude '*/share' --exclude '*/pkgconfig' \
    --exclude 'python/lib/tcl*' --exclude 'python/lib/tk*' --exclude 'python/lib/itcl*' --exclude 'python/lib/thread*' \
    --exclude 'python/lib/libtcl*' --exclude 'python/lib/libtk*' --exclude '*/_tkinter*' --exclude '*/__pycache__' \
    --exclude 'python/bin/pip*' --exclude 'python/bin/idle*' --exclude 'python/bin/pydoc*' --exclude 'python/bin/*-config'

echo "== libraries"
python3 packaging/bundle_libs.py "$APP"
cp packaging/THIRD-PARTY.txt "$RES/"
if [[ -n "$REPO" ]]; then   # what the app updates itself with
    sed "s#@REPO@#$REPO#" packaging/install.sh > "$RES/install.sh"
    chmod 755 "$RES/install.sh"
fi

# the speech model is downloaded by the app when it is first used, never shipped
if find "$APP" \( -name 'ggml*' -o -name '*.gguf' -o -size +60M \) | grep .; then
    echo "The app must not contain model weights" >&2
    exit 1
fi

echo "== signing (${SIGN/#-/ad hoc})"
opts=(--force --sign "$SIGN")
[[ "$SIGN" == - ]] || opts+=(--options runtime --timestamp)
# inside out: every program and library, then the app
find "$APP/Contents/Frameworks" "$HELPERS" "$RES/python" -type f \( -perm -u+x -o -name '*.dylib' -o -name '*.so' \) -print0 |
    while IFS= read -r -d '' f; do
        if [[ "$(file -b "$f")" == Mach-O* ]]; then codesign "${opts[@]}" "$f" 2>/dev/null; fi
    done
codesign "${opts[@]}" "$APP" 2>/dev/null
codesign --verify --deep --strict "$APP"

echo "== disk image, zip"
DMG="$DIST/eLecTra-$VERSION-$ARCH.dmg"
ditto -c -k --keepParent "$APP" "$DIST/eLecTra-$ARCH.zip"
ln -s /Applications "$WORK/dmg/Applications"
hdiutil create -quiet -ov -volname "eLecTra $VERSION" -srcfolder "$WORK/dmg" -format ULMO "$DMG"
if [[ "$SIGN" != - && -n "${NOTARY_PROFILE:-}" ]]; then
    codesign --sign "$SIGN" --timestamp "$DMG"
    xcrun notarytool submit "$DMG" --keychain-profile "$NOTARY_PROFILE" --wait
    xcrun stapler staple "$DMG"
fi
files=("$(basename "$DMG")" "eLecTra-$ARCH.zip")
if [[ -n "$REPO" ]]; then
    sed "s#@REPO@#$REPO#" packaging/install.sh > "$DIST/install.sh"
    files+=(install.sh)
else
    echo "   (no install.sh: set GITHUB_REPOSITORY=owner/name, or add the git remote)"
fi
(cd "$DIST" && shasum -a 256 "${files[@]}" > SHA256SUMS)
du -sh "$APP" | cut -f1 | sed 's/^/   the app: /'
(cd "$DIST" && ls -lh "${files[@]}" | awk '{ print "   " $5, $9 }')
