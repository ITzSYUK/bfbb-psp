#!/usr/bin/env sh
set -eu
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"

if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 (3.10+) is required. Install Python from https://www.python.org/downloads/" >&2
    read -r _
    exit 1
fi

python3 "$SCRIPT_DIR/tools/web_builder.py" "$@"
