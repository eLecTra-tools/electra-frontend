#!/bin/bash
# try_release.sh <dist folder> - installs a release with its install.sh into a temporary folder and
# makes notes from a spoken test lecture with it (a script stands in for the AI tool)
set -euo pipefail
DIST="$(cd "$1" && pwd)"
T="$(mktemp -d)"
trap 'rm -rf "${T:?}"' EXIT
mkdir -p "$T/Applications" "$T/slides" "$T/config/eLecTra"
export ELECTRA_HOME="$T/home" XDG_CONFIG_HOME="$T/config"

INSTALLER="$DIST/install.sh"
[[ -f "$INSTALLER" ]] || INSTALLER="$(dirname "$0")/install.sh"
ELECTRA_DOWNLOADS="file://$DIST" ELECTRA_APPLICATIONS="$T/Applications" bash "$INSTALLER" > "$T/install.log" 2>&1 || { cat "$T/install.log" >&2; exit 1; }
APP="$T/Applications/eLecTra.app"
B="$APP/Contents/Resources/backend/eLecTra.sh"
"$B" --setup | tail -1   # as the app does on first use
"$B" --check

"$APP/Contents/MacOS/electra-gui" --export-icon "$T/icon.png"   # starts: every library is found
for h in "ffmpeg -version" "gs --version" "whisper-cli --help"; do
    "$APP/Contents/Helpers/${h%% *}" "${h#* }" >/dev/null 2>&1 || { echo "FAIL ${h%% *} does not run" >&2; exit 1; }
done

cat > "$T/writer.sh" <<'EOS'
#!/bin/bash
cat > "$(dirname "$0")/prompt.txt"
if grep -q '^You are the editor' "$(dirname "$0")/prompt.txt"; then   # the chapters of a document
    printf 'CHAPTER Optimization\nSECTION Descent | L01.1.0\n'
    exit 0
fi
sed -n '/^\\documentclass/,/^\\begin{document}/p' "$(dirname "$0")/prompt.txt" | awk '{ print } /begin{document}/ { exit }'
cat <<'TEX'
\chapter{Gradient descent}
\begin{definition}The \textbf{gradient} $\nabla f$ points uphill.\end{definition}
\begin{examessential}[Step size]Choose $\eta$ with care.\end{examessential}
\begin{tikzpicture}\draw[-{Stealth}] (0,0) -- (2,1) node[right] {$\eta$};\end{tikzpicture}
\end{document}
TEX
EOS
chmod +x "$T/writer.sh"
printf 'LLM_CLI=custom\nLLM_COMMAND=%s\nLLM_PROMPT_MODE=stdin\n' "$T/writer.sh" > "$T/config/eLecTra/config"
say -v Samantha -o "$T/voice.aiff" "Today we study gradient descent. The gradient points uphill, so we take small steps in the opposite direction."
"$APP/Contents/Helpers/ffmpeg" -v error -f lavfi -i color=c=navy:s=320x180:r=10 -i "$T/voice.aiff" -shortest -pix_fmt yuv420p "$T/lecture.mp4"
# Ghostscript as the backend runs it, with the app's own files
gs() { (SCRIPT_DIR="$(dirname "$B")" && source "$SCRIPT_DIR/environment.sh" && command gs "$@"); }
init="$(gs -q -dNODISPLAY -dBATCH -c '(gs_init.ps) findlibfile { exch == pop } { (none) == } ifelse')"
[[ "$init" == *"/eLecTra.app/Contents/Resources/ghostscript/"* ]] || { echo "FAIL Ghostscript uses files outside the app: $init" >&2; exit 1; }
gs -q -dNOPAUSE -dBATCH -sDEVICE=pdfwrite -sOutputFile="$T/slides/deck.pdf" \
    -c "/Helvetica findfont 30 scalefont setfont 72 500 moveto (Gradient descent step size) show showpage"
"$B" -c "Test" -s "$T/slides" -o "$T/out" "$T/lecture.mp4" > "$T/log" 2>&1 || { tail -30 "$T/log" >&2; exit 1; }
[[ -s "$T/out/lecture.pdf" ]] || { echo "FAIL no notes" >&2; tail -30 "$T/log" >&2; exit 1; }
grep -q '"total_slides": 1' "$T/slides/.slides_index.json" || { echo "FAIL the slides were not read" >&2; tail -30 "$T/log" >&2; exit 1; }
grep -qi "gradient" "$T/out/generated/lecture/lecture.txt" || { echo "FAIL transcription" >&2; exit 1; }
"$B" -c "Test" -o "$T/out" --document "All of it" --notes "$T/out/generated/lecture/lecture.tex" > "$T/doc.log" 2>&1 || { tail -30 "$T/doc.log" >&2; exit 1; }
[[ -s "$T/out/All of it.pdf" ]] && ! grep -q "Warning" "$T/doc.log" || { echo "FAIL no document" >&2; tail -30 "$T/doc.log" >&2; exit 1; }
codesign --verify --deep --strict "$APP"   # it did not write into itself

# the same app as an older version updates itself to this release
new="$(plutil -extract CFBundleShortVersionString raw "$APP/Contents/Info.plist")"
plutil -replace CFBundleShortVersionString -string 0.0.1 "$APP/Contents/Info.plist"
codesign --force --sign - "$APP" 2>/dev/null
export ELECTRA_DOWNLOADS="file://$DIST" ELECTRA_UPDATES="$T/update" ELECTRA_OPEN=true
UP="$APP/Contents/Resources/install.sh"
"$UP" --check | grep -qx "latest $new" || { echo "FAIL the update is not found" >&2; exit 1; }
"$UP" --download | tail -1
"$UP" --replace 999999
[[ "$(plutil -extract CFBundleShortVersionString raw "$APP/Contents/Info.plist")" == "$new" ]] || { echo "FAIL not updated" >&2; exit 1; }
codesign --verify --deep --strict "$APP"
"$APP/Contents/MacOS/electra-gui" --export-icon "$T/icon2.png"
echo "release: installs, runs, writes notes and documents, and updates ($(command -v pdflatex >/dev/null && echo "this Mac's LaTeX" || echo "its own LaTeX"))"
