#!/bin/bash
# session_test.sh <electra-gui> <fixtures folder> - quits the app and starts it again: what was open must be back,
# where it was; files that are gone are left out; a session is also there after the app was killed. All in a new
# temporary folder.
set -euo pipefail
APP="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
FIXTURES="$(cd "$2" && pwd)"
T="$(cd "$(mktemp -d)" && pwd -P)"
mkdir -p "$T/tmp" "$T/config" "$T/materials"
cp -R "$FIXTURES/polimi" "$T/polimi"
cp "$FIXTURES/notes.pdf" "$FIXTURES/slides.pdf" "$FIXTURES/lecture.mp4" "$T/"
cp "$T/notes.pdf" "$T/gone.pdf"

app() {   # <name>, the commands on stdin
    (cd "$T" && cat > "$1.ectl" && TMPDIR="$T/tmp" XDG_CONFIG_HOME="$T/config" ELECTRA_FAKE_POLIMI="$T/polimi" \
        ELECTRA_MATERIALS_DIR="$T/materials" "$APP" --script "$1.ectl" > "$1.out" 2>&1) || {
        echo "FAIL $1" >&2
        grep '"ok":false' "$T/$1.out" >&2 || tail -5 "$T/$1.out" >&2
        exit 1
    }
}

app first <<'E'
window 1130 770
view courses
click "Sign in"
wait-until courses.signed_in == true 5
click "Artificial Neural Networks"
wait-until courses.loading == false 5
click "Lecture 9: Transfer Learning"
wait-until active.kind == video 10
seek 9
pause
open gone.pdf
open lecture.mp4
seek 12
pause
idle
open notes.pdf
idle
zoom 200
page 2
scroll -2
idle
frames 40
open slides.pdf
page 3
idle
frames 10
expect tabs == 6
set output keep
add-video lecture.mp4
option document on
set document "My document"
tab notes
idle
frames 5
quit
E
grep -c . "$T/config/eLecTra/session" >/dev/null || { echo "FAIL no session file" >&2; exit 1; }
rm "$T/gone.pdf"
# as if a region of the lecture had been zoomed
sed -i '' 's/^\(video	0	12\)	0	0.0000	0.0000	0.0000	0.0000/\1	1	0.1000	0.1000	0.4000	0.5000/' "$T/config/eLecTra/session"
grep -q "^video	0	12	1	0.1" "$T/config/eLecTra/session" || { echo "FAIL no video in the session" >&2; exit 1; }
scroll="$(awk -F'\t' '$1 == "pdf" && $2 == 1 { print $6 }' "$T/config/eLecTra/session")"

app second <<'E'
expect tabs == 5
expect view == library
expect active.title == notes
expect active.page == 2
expect active.zoom >= 1.99
expect active.zoom <= 2.01
expect active.fit == false
expect tab.1 == "Artificial Neural Networks and Deep Learning"
expect tab.2 == "Lecture 9: Transfer Learning"
expect tab.3 == lecture
expect tab.4 == notes
expect tab.5 == slides
expect window.w == 1130
expect window.h == 770
expect form.videos == 1
expect form.document == "My document"
expect toast == ""
# the others are where they were too, once shown; videos wait
tab slides
frames 3
expect active.page == 3
expect active.fit == true
tab 3
frames 10
expect active.kind == video
wait-for "zoomed region" 2
expect active.time >= 11.9
expect active.time <= 12.2
expect active.playing == false
# a recording on Webex connects when its tab is shown, and stays paused
expect courses.opening == false
tab "Lecture 9"
wait-until active.kind == video 10
frames 10
expect active.time >= 8.9
expect active.time <= 9.3
expect active.playing == false
play
expect active.playing == true
pause
# Back still knows the places before
expect history > 0
tab notes
frames 5
quit
E
# not moved by a round trip
again="$(awk -F'\t' '$1 == "pdf" && $2 == 1 { print $6 }' "$T/config/eLecTra/session")"
awk -v a="$scroll" -v b="$again" 'BEGIN { exit !(a - b < 1.5 && b - a < 1.5 && a > 10) }' || { echo "FAIL the page moved: $scroll, then $again" >&2; exit 1; }

# the Webex session is over: at the start no window asks for a sign-in, the tab says so
sed -i '' 's/^\(pdf	\)1/\10/; s/^\(stream	\)0/\11/' "$T/config/eLecTra/session"
echo WINDOW > "$T/polimi/stream-rec1.tsv"
app third <<'E'
expect active.kind == loading
wait-until active.error ~ "Sign in" 5
expect courses.signing_in == false
click "button:Try again"
wait-until courses.signing_in == true 5
close
tab lecture
quit
E
# the app is killed after a while: what was open then comes back
printf 'tab notes\nwait 60000\n' > "$T/killed.ectl"
(cd "$T" && TMPDIR="$T/tmp" XDG_CONFIG_HOME="$T/config" ELECTRA_FAKE_POLIMI="$T/polimi" ELECTRA_MATERIALS_DIR="$T/materials" \
    exec "$APP" --script killed.ectl > killed.out 2>&1) &
pid=$!
for _ in $(seq 60); do
    grep -q "^pdf	1	.*notes.pdf" "$T/config/eLecTra/session" 2>/dev/null && break
    sleep 0.5
done
kill -9 $pid
wait $pid 2>/dev/null || true
app fourth <<'E'
expect active.title == notes
expect tabs == 4
expect tab.1 == "Artificial Neural Networks and Deep Learning"
expect beside == ""
# two tabs side by side come back so, each on its side
drag 360 20 330 500
frames 10
expect beside == left
frames 3
quit
E
app fifth <<'E'
expect active.title == notes
expect beside == left
expect beside.title == "Artificial Neural Networks and Deep Learning"
# a second group, and the general one
view courses
click "item:Principles of Programming Languages"
frames 5
click Library
open slides.pdf
frames 5
quit
E
app sixth <<'E'
expect space == Library
expect spaces == 3
expect tabs == 1
expect active.title == slides
click "item:tabs:Artificial Neural Networks and Deep Learning"
expect active.title == notes
expect beside == left
back
expect space == Library
click "item:tabs:Principles of Programming Languages"
frames 5
expect tabs == 1
quit
E
# a session of 1.0, with a course among the other tabs: the course gets its own
printf 'window\t100\t100\t1130\t770\nview\t0\ncourse\t1\t101\tArtificial Neural Networks and Deep Learning\npdf\t0\t1\t1.0000\t0\t0.0\t0.0\t%s\nback\t0.0\t-1.0\t%s\n' \
    "$T/notes.pdf" "$T/notes.pdf" > "$T/config/eLecTra/session"
app seventh <<'E'
expect spaces == 2
expect space == "Artificial Neural Networks and Deep Learning"
expect tabs == 1
back
expect space == Library
expect active.title == notes
quit
E
echo "session: ok"
