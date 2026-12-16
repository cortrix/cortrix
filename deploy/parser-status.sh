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

# Read spc.python_bin as the server does: from the spc mapping of the YAML
# document (block or flow style, quoted or plain key). When the key is absent
# the server uses python3; when it is present, even empty, the server uses it.
CONFIGURED="$(python3 - "$CONFIG" <<'PY' 2>/dev/null
import sys

import yaml

try:
    with open(sys.argv[1], encoding="utf-8") as stream:
        document = yaml.safe_load(stream)
except (OSError, yaml.YAMLError):
    document = None
spc = document.get("spc") if isinstance(document, dict) else None
if isinstance(spc, dict) and "python_bin" in spc:
    value = spc["python_bin"]
    print("set:" + ("" if value is None else str(value)))
PY
)"
case "$CONFIGURED" in
    set:*) PYTHON="${CONFIGURED#set:}" ;;
    *) PYTHON=python3 ;;
esac

if [ -n "$PYTHON" ] && "$PYTHON" -c "import docling" >/dev/null 2>&1; then
    echo ok
else
    echo unavailable
fi
