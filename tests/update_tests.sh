#!/bin/bash
# update_tests.sh - packaging/install.sh updating an app: small signed stand-ins for the app, and
# folders in place of GitHub releases. All in a new temporary folder, which the system clears.
set -euo pipefail
cd "$(dirname "$0")/.."
T="$(cd "$(mktemp -d)" && pwd -P)"
export ELECTRA_UPDATES="$T/stage" ELECTRA_OPEN="$T/open.sh" ELECTRA_DOWNLOADS=""
printf '#!/bin/bash\necho "$1" >> "%s/opened"\n' "$T" > "$T/open.sh"
chmod +x "$T/open.sh"
arch="$(uname -m)"
APP="$T/Apps with space/eLecTra.app"
UP="$APP/Contents/Resources/install.sh"
n=0

fail() { echo "FAIL $*" >&2; exit 1; }
has() { [[ "$1" == *"$2"* ]] || fail "$3: got '$1'"; }
version() { plutil -extract CFBundleShortVersionString raw "$1/Contents/Info.plist"; }

make_app() {   # <path> <version> [minimum macOS]
    mkdir -p "$1/Contents/MacOS" "$1/Contents/Resources"
    cp /usr/bin/true "$1/Contents/MacOS/electra-gui"
    sed -e 's/@BUNDLE_ID@/org.electra.test/' -e "s/@VERSION@/$2/" -e "s/@MIN_MACOS@/${3:-15.0}/" \
        packaging/Info.plist > "$1/Contents/Info.plist"
    sed 's#@REPO@#owner/name#' packaging/install.sh > "$1/Contents/Resources/install.sh"
    chmod +x "$1/Contents/Resources/install.sh"
    codesign --force --sign - "$1" 2>/dev/null
}
release() {   # <version> [minimum macOS]: the latest one from now on
    n=$((n + 1))
    DIST="$T/release$n"
    mkdir -p "$DIST"
    make_app "$T/built$n/eLecTra.app" "$@"
    ditto -c -k --keepParent "$T/built$n/eLecTra.app" "$DIST/eLecTra-$arch.zip"
    echo dmg > "$DIST/eLecTra-$1-$arch.dmg"
    (cd "$DIST" && shasum -a 256 ./*.dmg ./*.zip | sed 's# \./# #' > SHA256SUMS)
    ELECTRA_DOWNLOADS="file://$DIST"
}

make_app "$APP" 1.9.0
release 1.9.0
out="$("$UP" --check)"
has "$out" "current 1.9.0" "check"
[[ "$out" != *latest\ * ]] || fail "offered the same version"
release 1.8.5
[[ "$("$UP" --check)" != *latest\ * ]] || fail "offered an older version"
release 1.10.0   # newer, though not in alphabetical order
out="$("$UP" --check)"
has "$out" "latest 1.10.0" "check"
[[ "$out" != *downloaded* ]] || fail "nothing is downloaded yet"

has "$("$UP" --download)" "PROGRESS 100" "download"
[[ "$(version "$APP")" == 1.9.0 ]] || fail "the app changed while it was open"
has "$("$UP" --check)" "downloaded" "check after the download"

sleep 1 &   # the app, still quitting
pid=$!
"$UP" --replace $pid
if kill -0 $pid 2>/dev/null; then fail "replaced before the app quit"; fi
[[ "$(version "$APP")" == 1.10.0 ]] || fail "not replaced"
codesign --verify --deep --strict "$APP" || fail "signature"
[[ ! -e "$T/stage" && "$(cat "$T/opened")" == "$APP" ]] || fail "left files, or did not open the app"

release 1.11.0
echo damaged >> "$DIST/eLecTra-$arch.zip"
if out="$("$UP" --download 2>&1)"; then fail "took a damaged download"; fi
has "$out" "Error: The download is damaged" "damaged"
release 1.11.0 99.0
if out="$("$UP" --download 2>&1)"; then fail "took a version for a later macOS"; fi
has "$out" "needs macOS 99.0" "macOS"
[[ "$("$UP" --check)" != *downloaded* ]] || fail "a refused version counts as downloaded"
ELECTRA_DOWNLOADS="file://$T/nowhere"
if "$UP" --check >/dev/null 2>&1; then fail "no release must be an error"; fi
if out="$("$UP" --download 2>&1)"; then fail "no release must be an error"; fi
has "$out" "Error: The download failed" "offline"

release 1.11.0   # changed after it was checked: the old one stays, and opens again
"$UP" --download >/dev/null
echo x > "$T/stage/eLecTra.app/Contents/Resources/extra"
if "$UP" --replace 999999 2>/dev/null; then fail "installed a changed app"; fi
[[ "$(version "$APP")" == 1.10.0 && "$(wc -l < "$T/opened")" -eq 2 ]] || fail "the old app is not back"
echo "update: ok"
