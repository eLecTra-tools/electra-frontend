#!/bin/bash
# Installs (or updates) eLecTra on a Mac:
#
#   curl -fsSL https://github.com/@REPO@/releases/latest/download/install.sh | bash
#
# Puts eLecTra.app in Applications; no administrator password is needed. LaTeX and the speech model,
# which transcribing needs, are not part of it: the app downloads them when it is first used.
set -euo pipefail

main() {
    local repo="@REPO@" base arch dest
    base="${ELECTRA_DOWNLOADS:-https://github.com/$repo/releases/latest/download}"
    arch="$(uname -m)"
    [[ "$(uname -s)" == Darwin ]] || { echo "eLecTra's installer is for macOS." >&2; exit 1; }
    [[ "$arch" == arm64 ]] || { echo "eLecTra needs a Mac with Apple silicon (M1 or later)." >&2; exit 1; }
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
    curl -fL --progress-bar -o "$tmp/eLecTra-$arch.zip" "$base/eLecTra-$arch.zip"
    curl -fsSL -o "$tmp/SHA256SUMS" "$base/SHA256SUMS"
    (cd "$tmp" && grep " eLecTra-$arch.zip\$" SHA256SUMS | shasum -a 256 -c - >/dev/null) || {
        echo "The download is damaged. Try again." >&2
        exit 1
    }
    ditto -x -k "$tmp/eLecTra-$arch.zip" "$tmp/new"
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

main "$@"
