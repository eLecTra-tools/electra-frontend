#!/bin/bash
# Installs (or updates) eLecTra on a Mac:
#
#   curl -fsSL https://github.com/@REPO@/releases/latest/download/install.sh | bash
#
# Puts eLecTra.app in Applications; no administrator password is needed. LaTeX and the speech model,
# which transcribing needs, are not part of it: the app downloads them when it is first used.
#
# The app holds a copy (Contents/Resources) to update itself with (src/update.c):
#   install.sh --check           prints "current <version>", "page <url>" and, when there is a newer one,
#                                "latest <version>" and "downloaded" if it is here already
#   install.sh --download        gets it, printing "PROGRESS <0-100> <what>"
#   install.sh --replace <pid>   when that process is gone, puts it in the app's place and opens it
set -euo pipefail

REPO="@REPO@"
BASE="${ELECTRA_DOWNLOADS:-https://github.com/$REPO/releases/latest/download}"
ARCH="$(uname -m)"
STAGE="${ELECTRA_UPDATES:-$HOME/Library/Caches/eLecTra-update}"

fail() { echo "Error: $*" >&2; exit 1; }
plist() { plutil -extract "$2" raw "$1/Contents/Info.plist" 2>/dev/null; }

# verified <folder>: its zip is the one the release lists
verified() {
    (cd "$1" && grep " eLecTra-$ARCH.zip\$" SHA256SUMS | shasum -a 256 -c - >/dev/null 2>&1)
}

# a list of the release's files, whose disk image names the version
latest_version() {
    curl -fsSL --connect-timeout 10 --max-time 30 "$BASE/SHA256SUMS" | sed -nE "s/^.* eLecTra-([0-9][0-9.]*)-$ARCH\.dmg\$/\1/p"
}

newer() { [[ "$1" != "$2" && "$(printf '%s\n' "$1" "$2" | sort -V | tail -1)" == "$1" ]]; }

check() {
    local app="$1" now new
    now="$(plist "$app" CFBundleShortVersionString)"
    echo "current $now"
    echo "page https://github.com/$REPO/releases/latest"
    new="$(latest_version)"
    [[ -n "$new" ]] || fail "could not look for a new version."
    if newer "$new" "$now"; then
        echo "latest $new"
        if [[ "$(plist "$STAGE/eLecTra.app" CFBundleShortVersionString)" == "$new" ]]; then echo "downloaded"; fi
    fi
}

download() {
    local app="$1" size have pid min
    # opened from the disk image, or where macOS runs a downloaded app that was not moved
    case "$app" in /Volumes/*|*/AppTranslocation/*) fail "Move eLecTra to Applications first." ;; esac
    [[ -w "$app" && -w "$(dirname "$app")" ]] || fail "eLecTra cannot write to $(dirname "$app")."
    rm -rf "${STAGE:?}"
    mkdir -p "$STAGE/new"
    echo "PROGRESS 0 Connecting"
    curl -fsSL -o "$STAGE/SHA256SUMS" "$BASE/SHA256SUMS" 2>/dev/null || fail "The download failed. Try again."
    size="$(curl -fsSLI "$BASE/eLecTra-$ARCH.zip" 2>/dev/null | tr -d '\r' | awk 'tolower($1) == "content-length:" { n = $2 } END { print n + 0 }')" || size=0
    curl -fsSL --speed-limit 1000 --speed-time 60 -o "$STAGE/eLecTra-$ARCH.zip" "$BASE/eLecTra-$ARCH.zip" 2>/dev/null &
    pid=$!
    trap 'kill $pid 2>/dev/null || true' EXIT
    while kill -0 $pid 2>/dev/null; do
        have=$(stat -f %z "$STAGE/eLecTra-$ARCH.zip" 2>/dev/null || echo 0)
        if ((size > 0)); then echo "PROGRESS $((have * 90 / size)) Downloading ($((have / 1000000)) of $((size / 1000000)) MB)"
        else echo "PROGRESS 5 Downloading ($((have / 1000000)) MB)"; fi
        sleep 0.5
    done
    trap - EXIT
    wait $pid || fail "The download failed. Try again."
    echo "PROGRESS 92 Checking"
    verified "$STAGE" || fail "The download is damaged. Try again."
    ditto -x -k "$STAGE/eLecTra-$ARCH.zip" "$STAGE/new"
    rm -f "$STAGE/eLecTra-$ARCH.zip"
    codesign --verify --deep --strict "$STAGE/new/eLecTra.app" 2>/dev/null || fail "The download is damaged. Try again."
    min="$(plist "$STAGE/new/eLecTra.app" LSMinimumSystemVersion)"
    if newer "$min" "$(sw_vers -productVersion)"; then fail "The new version needs macOS $min."; fi
    mv "$STAGE/new/eLecTra.app" "$STAGE/eLecTra.app"   # there only when it is whole
    echo "PROGRESS 100 Ready"
}

replace() {
    local app="$1" pid="$2" new="$STAGE/eLecTra.app" i open="${ELECTRA_OPEN:-open}"
    for ((i = 0; i < 120; i++)); do
        kill -0 "$pid" 2>/dev/null || break
        sleep 0.5
    done
    if ((i == 120)); then exit 1; fi   # it did not quit: the next start offers the update again
    cd /
    if codesign --verify --deep --strict "$new" && rm -rf "${STAGE:?}/old.app" && mv "$app" "$STAGE/old.app"; then
        if mv "$new" "$app"; then
            rm -rf "${STAGE:?}"
            "$open" "$app"
            return
        fi
        rm -rf "${app:?}"   # a half-copied one
        mv "$STAGE/old.app" "$app"
    fi
    rm -rf "${new:?}"   # downloaded again next time
    "$open" "$app"
    exit 1
}

install() {
    local dest
    [[ "$(uname -s)" == Darwin ]] || { echo "eLecTra's installer is for macOS." >&2; exit 1; }
    [[ "$ARCH" == arm64 ]] || { echo "eLecTra needs a Mac with Apple silicon (M1 or later)." >&2; exit 1; }
    if (($(sw_vers -productVersion | cut -d. -f1) < 15)); then
        echo "eLecTra needs macOS 15 or later (this Mac has $(sw_vers -productVersion))." >&2
        exit 1
    fi
    dest="${ELECTRA_APPLICATIONS:-/Applications}"
    [[ -w "$dest" ]] || dest="$HOME/Applications"
    mkdir -p "$dest"
    if pgrep -f "$dest/eLecTra.app/Contents/MacOS/" >/dev/null; then
        echo "eLecTra is open: quit it, then run this again." >&2
        exit 1
    fi

    tmp="$(mktemp -d)"   # not local: the trap runs after main
    trap 'rm -rf "${tmp:?}"' EXIT
    echo "Downloading eLecTra..."
    curl -fL --progress-bar -o "$tmp/eLecTra-$ARCH.zip" "$BASE/eLecTra-$ARCH.zip"
    curl -fsSL -o "$tmp/SHA256SUMS" "$BASE/SHA256SUMS"
    verified "$tmp" || {
        echo "The download is damaged. Try again." >&2
        exit 1
    }
    ditto -x -k "$tmp/eLecTra-$ARCH.zip" "$tmp/new"
    codesign --verify --deep --strict "$tmp/new/eLecTra.app"
    # the new app is whole before the old one goes
    if [[ -e "$dest/eLecTra.app" ]]; then mv "$dest/eLecTra.app" "$tmp/old.app"; fi
    mv "$tmp/new/eLecTra.app" "$dest/eLecTra.app"
    echo "Installed $dest/eLecTra.app"

    cat <<EOF

Ready: open eLecTra from $dest. The first time, it offers to download LaTeX and the speech
model (about 360 MB), which transcribing needs.
To write notes it uses an AI command-line tool of yours (Claude Code, Gemini CLI, ...): choose it in
eLecTra's Settings. Everything else works without one.
EOF
}

main() {
    local app
    if [[ $# == 0 ]]; then
        install
        return
    fi
    app="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd -P)"   # the one this copy is in
    [[ -f "$app/Contents/Info.plist" ]] || fail "this is not the app's copy."
    case "$1" in
        --check) check "$app" ;;
        --download) download "$app" ;;
        --replace) replace "$app" "$2" ;;
        *) fail "unknown option $1" ;;
    esac
}

main "$@"
