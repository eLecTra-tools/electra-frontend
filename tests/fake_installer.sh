#!/bin/bash
# Stands in for the installer inside the app: a newer version, whose first download fails
state="${TMPDIR:-/tmp}"
case "$1" in
    --check) echo "current 1.0.0"; echo "page https://example.invalid/"; echo "latest 1.0.1" ;;
    --download)
        if [[ ! -f "$state/failed" ]]; then
            touch "$state/failed"
            echo "Error: The download failed. Try again."
            exit 1
        fi
        echo "PROGRESS 45 Downloading (80 of 180 MB)"
        sleep 1.5
        echo "PROGRESS 100 Ready" ;;
    --replace)
        while kill -0 "$2" 2>/dev/null; do sleep 0.1; done
        touch "$state/replaced" ;;
esac
