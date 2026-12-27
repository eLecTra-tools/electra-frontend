#!/bin/bash
# signin_test.sh <electra-gui> <lecture.mp4> <fixtures folder> - a stream whose link expires while it plays,
# when a new link takes a sign-in: the window opens by itself, and the video goes on where it was. Closed by the
# user, it stays closed until they ask. The answers (tests/make_fixtures.sh) change while the app runs; one that
# says WINDOW stands for the sign-in window being open. All in a new temporary folder.
set -euo pipefail
APP="$(cd "$(dirname "$1")" && pwd)/$(basename "$1")"
VIDEO="$(cd "$(dirname "$2")" && pwd)/$(basename "$2")"
FIXTURES="$(cd "$3" && pwd)"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
T="$(mktemp -d)"
mkdir -p "$T/tmp" "$T/config" "$T/materials"
cp -R "$FIXTURES/polimi" "$T/polimi"
ANSWER="$T/polimi/stream-rec1.tsv"
PIDS=()
trap 'for p in "${PIDS[@]}"; do kill "$p" 2>/dev/null || true; done' EXIT

SIZE=$(wc -c < "$VIDEO")
RATE=$((SIZE / 40 * 3))   # three times what the 40 s lecture needs
serve() {   # <name> <slow_http options...>: a server, its link in $URL
    python3 "$HERE/slow_http.py" "$VIDEO" --rate $RATE "${@:2}" > "$T/$1.port" 2>/dev/null &
    PIDS+=($!)
    for _ in $(seq 50); do [[ -s "$T/$1.port" ]] && break; sleep 0.1; done
    URL="http://127.0.0.1:$(cat "$T/$1.port")/lecture.mp4"
}
answer() { printf '%s\n' "$1" > "$T/answer.new" && mv "$T/answer.new" "$ANSWER"; }   # at once: the app reads it
link() { answer "$(printf 'fake://webex/rec1\t%s\t0\t1\t1\t40000\tLecture 9' "$1")"; }

mkfifo "$T/in"
TMPDIR="$T/tmp" XDG_CONFIG_HOME="$T/config" ELECTRA_FAKE_POLIMI="$T/polimi" ELECTRA_MATERIALS_DIR="$T/materials" \
    "$APP" --script - < "$T/in" > "$T/out" 2>&1 &
GUI=$!
PIDS+=($GUI)
exec 3> "$T/in"
sent=0
run() {   # commands, one per argument; waits until all are answered
    for c in "$@"; do echo "$c" >&3; sent=$((sent + 1)); done
    for _ in $(seq 600); do
        [[ $(grep -c '"ok":' "$T/out" || true) -ge $sent ]] && break
        kill -0 $GUI 2>/dev/null || break
        sleep 0.05
    done
    if grep '"ok":false' "$T/out" || [[ $(grep -c '"ok":' "$T/out" || true) -lt $sent ]]; then
        echo "FAIL near: $*" >&2
        tail -5 "$T/out" >&2
        exit 1
    fi
}

serve first --refuse-at $((SIZE / 4))   # the link is refused after 10 s of the lecture
link "$URL"
run 'view courses' 'click "Sign in"' 'wait-until courses.signed_in == true 5' 'click "Artificial Neural Networks"' \
    'wait-until courses.loading == false 5' 'click "Lecture 9: Transfer Learning"' 'wait-until active.kind == video 10' 'expect active.playing == true'

# the link expires, and Webex wants a sign-in: the window opens without being asked for
answer WINDOW
run 'wait-until courses.signing_in == true 15'
# signing in takes longer than what was read ahead: the video waits, it does not run on without picture
run 'wait 13000' 'expect courses.signing_in == true' 'expect active.time < 12' 'expect active.buffering == true' "screenshot $T/window.png"
serve second --refuse-at $((SIZE / 4))
link "$URL"
run 'wait-until active.failed == false 10' 'expect courses.signing_in == false' 'expect active.playing == true' \
    'wait 1500' 'expect active.time > 9' 'expect active.time < 15' 'expect active.buffering == false'

# it breaks again; this time the user closes the window: it does not come back by itself...
answer CANCELLED
run 'wait-until active.failed == true 20' 'wait-until courses.need_sign_in == true 10'
answer WINDOW
run 'wait 7000' 'expect courses.signing_in == false' "screenshot $T/closed.png"
# ...but with the button, and the video goes on
run 'click "button:Sign in"' 'wait-until courses.signing_in == true 5'
serve third
link "$URL"
run 'wait-until active.failed == false 10' 'expect active.playing == true' 'wait 1500' 'expect active.buffering == false'
echo quit >&3
wait $GUI
cp "$T/window.png" "$FIXTURES/shot_signin_window.png"
cp "$T/closed.png" "$FIXTURES/shot_signin_closed.png"
echo "sign-in: ok"
