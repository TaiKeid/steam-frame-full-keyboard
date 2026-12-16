#!/usr/bin/env bash
# Keep the documented entry point. Parsing release metadata needs Python 3.
set -eu
exec python3 -I "$(dirname -- "$0")/check_upstream.py" "$@"
