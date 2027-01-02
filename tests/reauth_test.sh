#!/bin/bash
# reauth_test.sh <app> <fixtures> - the session at the university ends: a request is tried again in silence, then the
# sign-in window opens by itself; closed by the user, it stays closed until they ask. Files wait for the sign-in.
set -euo pipefail
APP="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
FIX="$(cd "$2" && pwd)"
T="$(cd "$(mktemp -d)" && pwd -P)"
mkdir -p "$T/tmp" "$T/config"
cp -R "$FIX/polimi" "$T/polimi"
P="$T/polimi"
SOURCES="$(cat "$P/sources-101.tsv")"
start() {   # <name>: the app, with the script on stdin
    cat > "$T/$1.ectl"
    (cd "$T" && TMPDIR="$T/tmp" XDG_CONFIG_HOME="$T/config" ELECTRA_FAKE_POLIMI="$P" ELECTRA_MATERIALS_DIR="$T/materials" exec "$APP" --script "$1.ectl" > "$1.out" 2>&1) &
    PID=$!
}
finish() { wait $PID || { echo "FAIL reauth: $1" >&2; grep '"ok":false' "$T/$1.out" >&2 || tail -3 "$T/$1.out" >&2; exit 1; }; }
ready() { for _ in $(seq 200); do grep -q "$2" "$T/$1.out" 2>/dev/null && return; sleep 0.1; done; }
put() { printf '%s\n' "$1" > "$T/new" && mv "$T/new" "$P/sources-101.tsv"; }
old() { sed -i '' 's/^U	.*/U	1000/' "$T/config/eLecTra/polimi/course-101.tsv"; }   # read long ago: read again when shown

start first <<'E'
view courses
click "button:Sign in"
wait-until courses.signed_in == true 10
click "Artificial Neural Networks and Deep Learning"
wait-until courses.loading == false 10
expect courses.recordings == 3
quit
E
finish first

# one stop at a sign-in page is nothing: the second try goes through, and nobody notices
old; touch "$P/sources-101.tsv.once"
start again <<'E'
wait-until courses.loading == true 5
wait-until courses.loading == false 10
expect courses.need_sign_in == false
expect courses.signing_in == false
expect courses.error == ""
expect courses.updated == true
quit
E
finish again
[[ ! -e "$P/sources-101.tsv.once" ]] || { echo "FAIL reauth: it was not asked" >&2; exit 1; }

# it has really ended: the window opens by itself. Closed, it stays closed, also for quiet checks
old; put WINDOW
start ended <<'E'
wait-until courses.signing_in == true 10
echo OPEN
wait-until courses.signing_in == false 10
wait-until courses.need_sign_in == true 5
expect courses.loading == false
expect courses.error == ""
echo CLOSED
wait 2500
expect courses.signing_in == false
click "button:Sign in"
wait-until courses.signing_in == true 5
echo AGAIN
wait-until courses.loading == false 10
expect courses.need_sign_in == false
expect courses.signing_in == false
expect courses.recordings == 3
quit
E
ready ended OPEN; put CANCELLED
ready ended CLOSED; put WINDOW
ready ended AGAIN; put "$SOURCES"
finish ended

# a file that WeBeep answers with a sign-in page is fetched after it, and opens; one closed window is one failure
touch "$P/slides.pdf.once"
start files <<'E'
click Materials
click "00 - Intro.pdf"
wait-until active.title == "00 - Intro" 10
expect toast !~ "Cannot"
tab "Artificial Neural Networks"
echo NEXT
wait 500
click "item:2025-06-12.pdf"
wait-until toast ~ "Cannot download 2025-06-12.pdf: sign in to WeBeep first" 10
expect courses.busy == 0
wait 1500
expect courses.signing_in == false
quit
E
ready files NEXT; touch "$P/slides.pdf.once"; echo CANCELLED > "$P/courses.tsv"
finish files
echo "reauth: ok"
