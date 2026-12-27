#!/bin/bash
# stream_tests.sh - plays a test lecture from tests/slow_http.py through faults, in real time, all
# scenarios at once (about a minute). Used by `make test-stream`.
#
#   tests/stream_tests.sh <test_stream binary> <lecture.mp4> [<test_thumb binary>]
set -u
BIN="$1"
VIDEO="$2"
THUMB="${3:-}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
TMP="$(mktemp -d "${TMPDIR:-/tmp}/electra-stream.XXXXXX")"
SERVERS=()
cleanup() {
    for p in "${SERVERS[@]}"; do kill "$p" 2>/dev/null; done
    wait 2>/dev/null
}
trap cleanup EXIT

SIZE=$(wc -c < "$VIDEO")
DUR=$(ffprobe -v error -show_entries format=duration -of csv=p=0 "$VIDEO")
RATE=$(python3 -c "print(int($SIZE / $DUR))")   # bytes a second the lecture needs
LIMIT=$(python3 -c "print(int($DUR * 1.6 + 15))")

# server <name> <slow_http options...>: starts one, its port in $TMP/<name>.port
server() {
    local name="$1"; shift
    python3 "$HERE/slow_http.py" "${FILE:-$VIDEO}" "$@" > "$TMP/$name.port" &
    SERVERS+=($!)
}
url() {
    local name="$1"
    for _ in $(seq 50); do [[ -s "$TMP/$name.port" ]] && break; sleep 0.1; done
    echo "http://127.0.0.1:$(cat "$TMP/$name.port")/lecture.mp4"
}

server hang    --rate $((RATE * 2)) --hang-at $((SIZE * 2 / 5))    # the connection stops sending at 40%
server dips    --rate $((RATE * 5 / 2)) --dip 8,20,0.15            # long slow patches, enough on average
server close   --rate $((RATE * 2)) --close-at $((SIZE * 2 / 5))   # the server closes the connection early
server refuse  --rate $((RATE * 2)) --refuse-at $((SIZE * 2 / 5))  # the link expires (403)
server slow    --rate $((RATE / 2))                                # a seek on a slow connection
# as Webex records: fragments of many seconds, listed in "sidx", with all their video before all their audio.
# After a light one, megabytes lie between the two
ffmpeg -v error -y -f lavfi -i "color=c=navy:size=640x360:rate=25,noise=alls=40:allf=t:enable='gte(t,10)'" -f lavfi \
    -i sine=frequency=440:sample_rate=48000 -t 40 -c:v libx264 -preset ultrafast -crf 34 -g 250 -keyint_min 250 -sc_threshold 0 \
    -pix_fmt yuv420p -c:a aac -b:a 128k -movflags +empty_moov+default_base_moof+frag_keyframe+global_sidx "$TMP/blocks.mp4"
FILE="$TMP/blocks.mp4" server blocks --rate 1500000 --latency 0.2
if [[ -n $THUMB ]]; then
    # as Webex records: frames listed fragment by fragment ("sidx" lists the fragments); and without that list
    ffmpeg -v error -y -i "$VIDEO" -c copy -movflags +dash+global_sidx+frag_keyframe "$TMP/frag.mp4"
    ffmpeg -v error -y -i "$VIDEO" -c copy -movflags +empty_moov+default_base_moof+frag_keyframe "$TMP/nolist.mp4"
    FILE="$TMP/frag.mp4" server frag --rate $((RATE * 20)) --latency 0.2
    FILE="$TMP/nolist.mp4" server nolist --rate $((RATE * 20)) --latency 0.2
fi
[[ -n $THUMB ]] && server thumb --rate $((RATE * 20)) --latency 0.2 # seek bar previews from a distant server

# scenario <name> <test_stream options...>
NAMES=()
scenario() {
    local name="$1"; shift
    "$BIN" "$(url "$name")" "$@" > "$TMP/$name.out" 2>&1 &
    NAMES+=("$name:$!")
}
scenario hang   "$LIMIT" --finish --max-stops 0
scenario dips   "$LIMIT" --finish --max-stops 3 --max-gaps 6
scenario close  "$LIMIT" --finish --max-stops 0
scenario refuse "$LIMIT" --fail
scenario blocks 60 --finish --max-stops 0 --max-waiting 5
scenario slow   12 --seek 4:$(python3 -c "print(int($DUR * 0.7))") --max-seek 3
if [[ -n $THUMB ]]; then   # each picture within 1.5 s, while the player reads ahead from the same server
    for name in thumb frag nolist; do
        max=1.5; [[ $name == nolist ]] && max=5   # searched for, not looked up
        "$THUMB" "$(url $name)" 5 30 12 20 --max $max --near 4 > "$TMP/$name.out" 2>&1 &
        NAMES+=("$name:$!")
    done
fi

failed=0
for entry in "${NAMES[@]}"; do
    name="${entry%%:*}"
    pid="${entry##*:}"
    if wait "$pid"; then status=ok; else status=FAILED; failed=1; fi
    printf '%-7s %-6s %s\n' "$name" "$status" "$(grep -E '^(stream|thumb):' "$TMP/$name.out")"
    [[ $status == ok ]] || grep '^FAIL' "$TMP/$name.out" | sed 's/^/        /'
done
[[ $failed == 0 ]] && echo "stream: all scenarios passed" || echo "stream: some scenarios failed (logs in $TMP)"
exit $failed
