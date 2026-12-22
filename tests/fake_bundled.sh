#!/bin/bash
# Stands in for the electra inside the app: the first download fails, the second one works
state="${TMPDIR:-/tmp}/fake_bundled"
case "$1" in
    --check) [[ -f "$state.ready" ]] || { echo "missing latex 210"; echo "missing model 147"; exit 1; } ;;
    --setup)
        echo "PROGRESS 10 Downloading the speech model (36 of 147 MB)"
        if [[ ! -f "$state.failed" ]]; then
            touch "$state.failed"
            echo "Error: could not download the speech model. Check the connection and try again."
            exit 1
        fi
        sleep 1.5
        echo "PROGRESS 60 Downloading LaTeX (70 of 210 MB)"
        sleep 1.5
        touch "$state.ready"
        echo "PROGRESS 100 Ready" ;;
esac
