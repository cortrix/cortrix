#!/bin/bash
# Print the document parser status that the server reports on /health
# (entrypoint.sh exports it as CORTRIX_PARSER_STATUS):
#   disabled    - PROFILE=lite or quickstart: the docling/PaddleOCR stack is not
#                 installed on purpose, and plain-text uploads still work
#   ok          - the interpreter the config names (spc.python_bin) imports docling
#   unavailable - PROFILE=full, but that interpreter cannot import docling, so
#                 PDF, Office, HTML and image uploads fail
#
# The check uses the interpreter the server will actually run, not the parser
# venv: a read-only mounted config that still names the system python3 is
# reported as unavailable even when the venv itself is fine.
#
# Usage: parser-status.sh <profile> [config file]
set -u

PROFILE="${1:-}"
CONFIG="${2:-/app/config/cortrix.yaml}"

case "$PROFILE" in
    lite | quickstart)
        echo disabled
        exit 0
        ;;
esac

# spc.python_bin, without quotes or a trailing comment; the server's default is python3.
PYTHON="$(sed -nE "s/^[[:space:]]+python_bin:[[:space:]]*['\"]?([^'\"#[:space:]]+)['\"]?.*$/\1/p" \
    "$CONFIG" 2>/dev/null | head -n 1)"
[ -n "$PYTHON" ] || PYTHON=python3

if "$PYTHON" -c "import docling" >/dev/null 2>&1; then
    echo ok
else
    echo unavailable
fi
