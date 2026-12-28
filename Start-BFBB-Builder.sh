#!/usr/bin/env sh
set -eu
SCRIPT_DIR="$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)"
cd "$SCRIPT_DIR"

if ! command -v python3 >/dev/null 2>&1; then
    echo "ERROR: python3 (3.10+) is required." >&2
    exit 1
fi

exec python3 "$SCRIPT_DIR/tools/web_builder.py" "$@"
