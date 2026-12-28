#!/bin/bash
# reload_test.sh <app> <fixtures> - a PDF replaced while it is open (deleted first, or written over) shows its new pages
set -u
APP="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
FIX="$(cd "$2" && pwd)"
T="$(cd "$(mktemp -d)" && pwd -P)"
mkdir -p "$T/tmp" "$T/config"
cp "$FIX/notes.pdf" "$T/doc.pdf"        # 2 pages
cp "$FIX/slides.pdf" "$T/other.pdf"     # 3 pages
cat > "$T/s.ectl" <<'E'
open other.pdf
open doc.pdf
expect active.pages == 2
page 2
idle
echo READY-1
wait-until active.pages == 3 15
idle
expect tabs == 2
expect active.title == doc
expect active.page >= 2
expect toast ~ "has changed"
echo READY-2
wait-until active.pages == 2 15
# not read half written, and nothing happens when it is only deleted
echo READY-3
wait 2500
expect active.pages == 2
expect active.title == doc
# another tab was in front when it changed
tab other
echo READY-4
wait 3000
open doc.pdf
expect active.pages == 3
quit
E
(cd "$T" && TMPDIR="$T/tmp" XDG_CONFIG_HOME="$T/config" exec "$APP" --script s.ectl > out 2>&1) &
pid=$!
ready() { for _ in $(seq 200); do grep -q "READY-$1" "$T/out" 2>/dev/null && return; sleep 0.1; done; }
ready 1; rm "$T/doc.pdf"; sleep 0.5; cp "$FIX/slides.pdf" "$T/doc.pdf"
ready 2; cat "$FIX/notes.pdf" > "$T/doc.pdf"
ready 3; rm "$T/doc.pdf"
ready 4; cp "$FIX/slides.pdf" "$T/doc.pdf"
wait $pid || { grep '"ok":false' "$T/out" >&2; tail -3 "$T/out" >&2; echo "FAIL reload" >&2; exit 1; }
echo "reload: ok"
