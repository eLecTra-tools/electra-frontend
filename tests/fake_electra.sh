#!/bin/bash
# Mimics electra's output for test_core
if [[ "${1:-}" == "--slow" ]]; then
    echo "[Lecture A] >>> [2/5] Transcribing..."
    sleep 30 &
    wait
    exit 0
fi
if [[ "${1:-}" == "--no-speech" ]]; then
    echo "[Quiet Room] >>> [2/5] Transcribing..."
    echo "[Quiet Room] >>> [2/5] No speech found, trying again (temperature 0.6)..."
    echo "[Quiet Room] Error: no speech found in the audio" >&2
    echo "Error: Transcription failed for '/v/Quiet Room.mp4' (exit code: 1)" >&2
    echo "[Lecture B] Error: Whisper stopped (exit code: 3)" >&2
    echo "Error: Transcription failed for '/v/Lecture B.mp4' (exit code: 1)" >&2
    exit 1
fi
echo "ARGS: $*"
echo "[Lecture A] >>> [1/5] Converting to WAV..."
printf 'size=   1kB time=00:00:01\rsize=   2kB time=00:00:02\rsize=   3kB time=00:00:03\n'
echo "[Lecture A] >>> [2/5] Transcribing..."
echo "[Lecture B] >>> [1/5] Audio WAV up-to-date (cached), skipping conversion."
echo "[Lecture A] >>> [4/5] Generating LaTeX with claude..."
echo "[Lecture A] >>> [5/5] Compiling and validating PDF..."
echo "[Lecture A] Requesting LLM repair (attempt 1/2)..."
echo "[Lecture A] Successfully compiled: /tmp/Lecture A.pdf"
echo "[Lecture B] Error: Compilation failed after 2 repair attempts. See log: x.log" >&2
exit 0
