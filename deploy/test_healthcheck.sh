#!/bin/bash
set -u

DEPLOY_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PASS=0
FAIL=0

pass() { echo "  [PASS] $1"; PASS=$((PASS + 1)); }
fail() { echo "  [FAIL] $1"; FAIL=$((FAIL + 1)); }
contains() { grep -Fq -- "$2" "$1"; }
not_contains() { ! grep -Fq -- "$2" "$1"; }

echo "Cortrix Docker readiness contract tests"

HEALTHCHECK="$DEPLOY_DIR/healthcheck.sh"
ENTRYPOINT="$DEPLOY_DIR/entrypoint.sh"
SUPERVISOR="$DEPLOY_DIR/supervisord.conf"
MONITOR="$DEPLOY_DIR/health-monitor.sh"
BOOTSTRAP="$DEPLOY_DIR/quickstart-bootstrap.sh"
COMPOSE="$DEPLOY_DIR/docker-compose.yml"

if bash -n "$HEALTHCHECK" && bash -n "$ENTRYPOINT"; then
    pass "healthcheck and entrypoint syntax is valid"
else
    fail "healthcheck or entrypoint syntax is invalid"
fi

if contains "$HEALTHCHECK" '/api/v1/system/health/ready' && \
   contains "$HEALTHCHECK" "if [ \"\$HTTP_CODE\" = \"200\" ]"; then
    pass "healthcheck accepts only the strict readiness endpoint"
else
    fail "healthcheck does not enforce strict readiness"
fi
if not_contains "$HEALTHCHECK" '503)' && not_contains "$HEALTHCHECK" 'degraded-but-serving'; then
    pass "HTTP 503 is not treated as healthy"
else
    fail "healthcheck still treats HTTP 503 as healthy"
fi

for contract in 'CORTRIX_PROFILE:-quickstart' 'CORTRIX_LLM_ENABLED:-false' \
    'CORTRIX_AGENT_ENABLED:-false' 'CORTRIX_QUICKSTART_BOOTSTRAP_ENABLED:-true' \
    'real embedding/reranker asset is missing or unsafe' \
    "rm -f \"\$CORTRIX_QUICKSTART_READY_FILE\"" \
    'is read-only and spc.python_bin does not point at the parser venv'; do
    if contains "$ENTRYPOINT" "$contract"; then
        pass "entrypoint contains $contract"
    else
        fail "entrypoint is missing $contract"
    fi
done

if contains "$ENTRYPOINT" 'CORTRIX_LLM_PROVIDER="disabled"' && \
   contains "$ENTRYPOINT" 'CORTRIX_LLM_API_KEY=""' && \
   contains "$COMPOSE" 'CORTRIX_LLM_ENABLED: "false"'; then
    pass "default QuickStart explicitly disables LLM configuration"
else
    fail "no-LLM default is incomplete"
fi

if bash -n "$MONITOR" && \
   contains "$SUPERVISOR" 'command=/app/scripts/health-monitor.sh' && \
   contains "$MONITOR" '/api/v1/system/health/live' && \
   contains "$MONITOR" 'SUPERVISOR_CONF=/etc/supervisor/conf.d/cortrix.conf' && \
   contains "$MONITOR" 'supervisorctl -c "$SUPERVISOR_CONF" restart cortrix-server' && \
   not_contains "$MONITOR" '503'; then
    pass "health monitor uses liveness and the configured Supervisor control socket"
else
    fail "health monitor liveness or Supervisor control contract is stale"
fi

# --- Health monitor behavior, against stub supervisorctl and curl ---
# The stubs keep their state in files: the server's pid (0 when it is not
# running), its supervisord state, the HTTP code the liveness endpoint answers,
# and one line per check, liveness request and restart. A restart starts the
# server with a new pid, as supervisord would.
STUB_DIR="$(mktemp -d)"
trap 'rm -rf "$STUB_DIR"' EXIT
mkdir -p "$STUB_DIR/bin"
cat > "$STUB_DIR/bin/supervisorctl" <<'STUB'
#!/bin/bash
case "$*" in
    *" pid cortrix-server")
        echo check >> "$STUB_STATE/checks"
        cat "$STUB_STATE/pid" ;;
    *" status cortrix-server") echo "cortrix-server $(cat "$STUB_STATE/state") stub" ;;
    *" restart cortrix-server")
        echo restart >> "$STUB_STATE/restarts"
        next="$(cat "$STUB_STATE/next_pid")"
        echo "$next" > "$STUB_STATE/pid"
        echo $((next + 1)) > "$STUB_STATE/next_pid"
        echo RUNNING > "$STUB_STATE/state" ;;
esac
STUB
cat > "$STUB_DIR/bin/curl" <<'STUB'
#!/bin/bash
echo call >> "$STUB_STATE/calls"
printf '%s' "$(cat "$STUB_STATE/live")"
STUB
chmod +x "$STUB_DIR/bin/supervisorctl" "$STUB_DIR/bin/curl"

count_lines() { if [ -f "$1" ]; then wc -l < "$1" | tr -d ' '; else echo 0; fi; }
wait_for_lines() {  # file, minimum line count, timeout in tenths of a second
    local i=0
    while [ "$(count_lines "$1")" -lt "$2" ] && [ "$i" -lt "$3" ]; do
        sleep 0.1
        i=$((i + 1))
    done
}
# scenario name, startup grace in seconds, liveness code, [pid], [supervisord state]
start_monitor() {
    export STUB_STATE="$STUB_DIR/$1"
    mkdir -p "$STUB_STATE"
    echo "${4:-100}" > "$STUB_STATE/pid"
    echo "${5:-RUNNING}" > "$STUB_STATE/state"
    echo 200 > "$STUB_STATE/next_pid"
    echo "$3" > "$STUB_STATE/live"
    PATH="$STUB_DIR/bin:$PATH" CORTRIX_HEALTH_MONITOR_INTERVAL_S=0 \
        CORTRIX_SERVER_STARTUP_GRACE_S="$2" bash "$MONITOR" > "$STUB_STATE/log" 2>&1 &
    MONITOR_PID=$!
}
stop_monitor() { kill "$MONITOR_PID" 2>/dev/null; wait "$MONITOR_PID" 2>/dev/null; }

# A server still loading its models is not restarted during the grace period.
start_monitor starting 600 000
wait_for_lines "$STUB_STATE/calls" 20 50
stop_monitor
if [ "$(count_lines "$STUB_STATE/calls")" -ge 20 ] && [ "$(count_lines "$STUB_STATE/restarts")" -eq 0 ]; then
    pass "health monitor leaves a starting server alone during the startup grace period"
else
    fail "health monitor restarted a starting server ($(count_lines "$STUB_STATE/restarts") restarts in $(count_lines "$STUB_STATE/calls") checks)"
fi

# A server that answered and then stops answering is restarted once; the new
# process then gets its own grace period instead of a restart loop.
start_monitor answered 600 200
wait_for_lines "$STUB_STATE/calls" 5 50
echo 000 > "$STUB_STATE/live.tmp" && mv "$STUB_STATE/live.tmp" "$STUB_STATE/live"
wait_for_lines "$STUB_STATE/restarts" 1 50
CALLS_AT_RESTART="$(count_lines "$STUB_STATE/calls")"
wait_for_lines "$STUB_STATE/calls" $((CALLS_AT_RESTART + 20)) 50
stop_monitor
if [ "$(count_lines "$STUB_STATE/restarts")" -eq 1 ] && \
   contains "$STUB_STATE/log" 'cortrix-server liveness failed (HTTP 000), requesting restart'; then
    pass "health monitor restarts a server that stopped answering, once"
else
    fail "health monitor did not restart a failed server exactly once ($(count_lines "$STUB_STATE/restarts") restarts)"
fi

# A server that never answers is restarted when its grace period runs out.
start_monitor never-answers 1 000
wait_for_lines "$STUB_STATE/restarts" 1 50
stop_monitor
if [ "$(count_lines "$STUB_STATE/restarts")" -ge 1 ] && \
   contains "$STUB_STATE/log" 'did not answer liveness within 1s of starting (HTTP 000), requesting restart'; then
    pass "health monitor restarts a server that never answers once the grace period runs out"
else
    fail "health monitor never restarted a server that did not answer within the grace period"
fi

# A server supervisord has given up on (FATAL) is restarted once; the new
# process then gets its startup grace period.
start_monitor fatal 600 000 0 FATAL
wait_for_lines "$STUB_STATE/restarts" 1 50
CHECKS_AT_RESTART="$(count_lines "$STUB_STATE/checks")"
wait_for_lines "$STUB_STATE/checks" $((CHECKS_AT_RESTART + 20)) 50
stop_monitor
if [ "$(count_lines "$STUB_STATE/restarts")" -eq 1 ] && \
   contains "$STUB_STATE/log" 'cortrix-server is FATAL, requesting restart'; then
    pass "health monitor restarts a server that supervisord gave up on (FATAL), once"
else
    fail "health monitor did not restart a FATAL server exactly once ($(count_lines "$STUB_STATE/restarts") restarts)"
fi

# A server supervisord is still retrying, or one stopped on purpose, is left alone.
for state in BACKOFF STOPPED; do
    start_monitor "not-running-$state" 600 000 0 "$state"
    wait_for_lines "$STUB_STATE/checks" 20 50
    stop_monitor
    if [ "$(count_lines "$STUB_STATE/checks")" -ge 20 ] && [ "$(count_lines "$STUB_STATE/restarts")" -eq 0 ]; then
        pass "health monitor leaves a $state server to supervisord"
    else
        fail "health monitor restarted a $state server ($(count_lines "$STUB_STATE/restarts") restarts)"
    fi
done

# --- The QuickStart bootstrap keeps waiting for every start the monitor accepts ---
# Both run against one simulated clock, with the defaults (30-second checks,
# 600-second grace period): the date stub reads the clock and the sleep stub
# advances it, so minutes run in about a second. The server process starts at
# second 0 and answers liveness from second LIVE_AT; the monitor first sees it
# at its first check, second 30. Every other request answers SIM_API_CODE
# (HTTP 500 by default), which stops the bootstrap after the namespace request.
# The rest of the bootstrap reads fixed /app and /data paths and runs only in
# the container.
mkdir -p "$STUB_DIR/sim-bin"
cat > "$STUB_DIR/sim-bin/date" <<'STUB'
#!/bin/bash
if [ "$*" = "+%s" ]; then cat "$SIM_STATE/clock"; else exec /bin/date "$@"; fi
STUB
cat > "$STUB_DIR/sim-bin/sleep" <<'STUB'
#!/bin/bash
clock=$(( $(cat "$SIM_STATE/clock") + 10#${1%%.*} ))
echo "$clock" > "$SIM_STATE/clock"
# End a monitor run once the clock passes SIM_LIMIT (the monitor loops forever).
if [ -n "${SIM_LIMIT:-}" ] && [ "$clock" -gt "$SIM_LIMIT" ]; then kill "$PPID"; fi
STUB
cat > "$STUB_DIR/sim-bin/curl" <<'STUB'
#!/bin/bash
case "$*" in
    */api/v1/system/health/live*)
        if [ "$(cat "$SIM_STATE/clock")" -ge "$LIVE_AT" ]; then printf 200; exit 0; fi
        printf 000
        exit 7 ;;
    *) printf '%s' "${SIM_API_CODE:-500}" ;;
esac
STUB
cat > "$STUB_DIR/sim-bin/supervisorctl" <<'STUB'
#!/bin/bash
case "$*" in
    *" pid cortrix-server") cat "$SIM_STATE/pid" ;;
    *" status cortrix-server") echo "cortrix-server RUNNING stub" ;;
    *" restart cortrix-server")
        cat "$SIM_STATE/clock" >> "$SIM_STATE/restarts"
        echo $(( $(cat "$SIM_STATE/pid") + 1 )) > "$SIM_STATE/pid" ;;
esac
STUB
chmod +x "$STUB_DIR/sim-bin/"*
sim_state() {  # scenario name
    export SIM_STATE="$STUB_DIR/$1"
    mkdir -p "$SIM_STATE"
    echo 0 > "$SIM_STATE/clock"
    echo 100 > "$SIM_STATE/pid"
}
monitor_accepts() {  # simulated second at which the server starts answering
    sim_state "monitor-$1"
    # The sleep stub ends the run with SIGTERM; the subshell keeps bash quiet about it.
    (PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT="$1" SIM_LIMIT=$(($1 + 120)) \
        bash "$MONITOR" > "$SIM_STATE/log" 2>&1; true) 2>/dev/null
    [ "$(count_lines "$SIM_STATE/restarts")" -eq 0 ]
}
bootstrap_passes_liveness() {  # simulated second at which the server starts answering
    sim_state "bootstrap-$1"
    PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT="$1" \
        CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
        bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1
    contains "$SIM_STATE/log" '[quickstart] creating the source-backed demo namespace'
}

sim_state bootstrap-auth-enabled
if PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=0 SIM_API_CODE=401 \
    CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
    bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1 &&
   contains "$SIM_STATE/log" '[quickstart] authentication is enabled; skipping the source-backed demo (the bootstrap has no API key)' &&
   [ ! -e "$SIM_STATE/quickstart/ready.json" ]; then
    pass "QuickStart bootstrap skips the demo without writing proof on HTTP 401"
else
    fail "QuickStart bootstrap did not skip the demo cleanly on HTTP 401"
fi

sim_state bootstrap-namespace-error
if ! PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=0 SIM_API_CODE=500 \
    CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
    bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1 &&
   contains "$SIM_STATE/log" 'namespace creation returned HTTP 500'; then
    pass "QuickStart bootstrap still fails on HTTP 500 from namespace creation"
else
    fail "QuickStart bootstrap did not report the namespace creation HTTP 500 failure"
fi

# The monitor's window: first seen at second 30 plus a 600-second grace period.
if monitor_accepts 630 && ! monitor_accepts 631; then
    pass "health monitor accepts a server live by second 630 and restarts one that is not"
else
    fail "health monitor's acceptance window is not first sight (second 30) plus the grace period"
fi

# Every start the monitor accepts also gets past the bootstrap's liveness wait,
# including starts after second 600 that only the monitor's late first look allows.
MISSED=""
for live_at in 400 600 610 620 630; do
    if monitor_accepts "$live_at" && ! bootstrap_passes_liveness "$live_at"; then
        MISSED="$MISSED $live_at"
    fi
done
if [ -z "$MISSED" ]; then
    pass "QuickStart bootstrap keeps waiting for every start the health monitor accepts"
else
    fail "QuickStart bootstrap gave up on starts the health monitor accepted (second$MISSED)"
fi

# A server that never becomes live fails the bootstrap once the grace period
# plus two check intervals has passed.
sim_state bootstrap-never
PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=100000 \
    CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
    bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1
if contains "$SIM_STATE/log" 'server liveness did not become available within 660 seconds' && \
   [ "$(cat "$SIM_STATE/clock")" -ge 660 ] && [ "$(cat "$SIM_STATE/clock")" -le 670 ]; then
    pass "QuickStart bootstrap stops waiting for liveness after 660 seconds"
else
    fail "QuickStart bootstrap did not stop waiting for liveness after 660 seconds (clock $(cat "$SIM_STATE/clock"))"
fi

# Zero-padded settings are read as decimal, not octal: 08 is 8 (not an invalid
# octal number), and 030 is 30 (not 24).
sim_state bootstrap-zero-padded-08
PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=0 CORTRIX_HEALTH_MONITOR_INTERVAL_S=08 \
    CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
    bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1
if contains "$SIM_STATE/log" 'waiting for the Cortrix API (up to 616 seconds)' && \
   contains "$SIM_STATE/log" '[quickstart] creating the source-backed demo namespace'; then
    pass "QuickStart bootstrap reads a check interval of 08 as 8 seconds"
else
    fail "QuickStart bootstrap mishandles a check interval of 08"
fi
sim_state bootstrap-zero-padded-030
PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=100000 CORTRIX_HEALTH_MONITOR_INTERVAL_S=030 \
    CORTRIX_SERVER_STARTUP_GRACE_S=0600 \
    CORTRIX_QUICKSTART_READY_FILE="$SIM_STATE/quickstart/ready.json" \
    bash "$BOOTSTRAP" > "$SIM_STATE/log" 2>&1
if contains "$SIM_STATE/log" 'server liveness did not become available within 660 seconds'; then
    pass "QuickStart bootstrap reads 030 and 0600 as 30 and 600 seconds"
else
    fail "QuickStart bootstrap mishandles zero-padded settings 030 and 0600"
fi
sim_state monitor-zero-padded
(PATH="$STUB_DIR/sim-bin:$PATH" LIVE_AT=631 SIM_LIMIT=751 \
    CORTRIX_HEALTH_MONITOR_INTERVAL_S=030 CORTRIX_SERVER_STARTUP_GRACE_S=0600 \
    bash "$MONITOR" > "$SIM_STATE/log" 2>&1; true) 2>/dev/null
if [ "$(head -n 1 "$SIM_STATE/restarts" 2>/dev/null)" = "630" ]; then
    pass "health monitor reads 030 and 0600 as 30 and 600 seconds"
else
    fail "health monitor mishandles zero-padded settings 030 and 0600 (first restart at second $(head -n 1 "$SIM_STATE/restarts" 2>/dev/null))"
fi

# --- Parser status on /health: the interpreter the config names decides it ---
PARSER_STATUS="$DEPLOY_DIR/parser-status.sh"
CONFIG_YAML="$DEPLOY_DIR/cortrix.yaml"
if bash -n "$PARSER_STATUS" && \
   contains "$ENTRYPOINT" '/app/scripts/parser-status.sh "$CORTRIX_PROFILE" /app/config/cortrix.yaml' && \
   ! grep -F 'is read-only and spc.python_bin' "$ENTRYPOINT" | grep -Fq 'All parsers failed' && \
   not_contains "$CONFIG_YAML" 'All parsers failed' && \
   contains "$ENTRYPOINT" 'PDF and image uploads will fail with CX_ERR_PARSE_FAILED'; then
    pass "entrypoint reports the parser status of the configured interpreter and names the current error"
else
    fail "entrypoint parser status or read-only config warning is stale"
fi

# Stub interpreters: one imports docling, one does not. The PATH stub python3
# stands in for a system Python without the parser stack: it fails the docling
# probe and hands everything else (the script's YAML read) to the real python3.
REAL_PYTHON3="$(command -v python3 || true)"
if [ -z "$REAL_PYTHON3" ] || ! "$REAL_PYTHON3" -c 'import yaml' >/dev/null 2>&1; then
    echo "  [SKIP] parser status behavior (needs python3 with PyYAML, as in the image)"
else
    mkdir -p "$STUB_DIR/py" "$STUB_DIR/py-path"
    cat > "$STUB_DIR/py/with-docling" <<'STUB'
#!/bin/bash
[ "$1" = "-c" ] && [ "$2" = "import docling" ]
STUB
    printf '#!/bin/bash\nexit 1\n' > "$STUB_DIR/py/without-docling"
    cat > "$STUB_DIR/py-path/python3" <<STUB
#!/bin/bash
if [ "\$1" = "-c" ] && [ "\$2" = "import docling" ]; then exit 1; fi
exec "$REAL_PYTHON3" "\$@"
STUB
    chmod +x "$STUB_DIR/py/with-docling" "$STUB_DIR/py/without-docling" "$STUB_DIR/py-path/python3"
    WITH="$STUB_DIR/py/with-docling"
    WITHOUT="$STUB_DIR/py/without-docling"
    check_parser_status() {  # expected status, profile, description, config text
        printf '%s\n' "$4" > "$STUB_DIR/parser-config.yaml"
        local actual
        actual="$(PATH="$STUB_DIR/py-path:$PATH" bash "$PARSER_STATUS" "$2" "$STUB_DIR/parser-config.yaml")"
        if [ "$actual" = "$1" ]; then
            pass "parser status is $1 for profile $2: $3"
        else
            fail "parser status is $actual, expected $1, for profile $2: $3"
        fi
    }
    check_parser_status disabled quickstart "quickstart, even with a working interpreter" \
        "$(printf 'spc:\n  python_bin: %s' "$WITH")"
    check_parser_status disabled lite "lite, even with a working interpreter" \
        "$(printf 'spc:\n  python_bin: %s' "$WITH")"
    check_parser_status ok full "spc.python_bin imports docling" \
        "$(printf 'spc:\n  python_bin: %s' "$WITH")"
    check_parser_status ok full "quoted value with a trailing comment" \
        "$(printf 'spc:\n  python_bin: "%s"  # parser venv' "$WITH")"
    check_parser_status ok full "quoted key" \
        "$(printf 'spc:\n  "python_bin": %s' "$WITH")"
    check_parser_status ok full "flow mapping" \
        "$(printf 'spc: {python_bin: %s, parser_timeout_s: 120}' "$WITH")"
    check_parser_status unavailable full "spc.python_bin does not import docling" \
        "$(printf 'spc:\n  python_bin: %s' "$WITHOUT")"
    check_parser_status unavailable full "flow mapping that does not import docling" \
        "$(printf 'spc: {python_bin: %s}' "$WITHOUT")"
    check_parser_status unavailable full "an earlier python_bin in another section is ignored" \
        "$(printf 'agent:\n  python_bin: %s\nspc:\n  python_bin: %s' "$WITH" "$WITHOUT")"
    check_parser_status unavailable full "python_bin only in another section means the default python3" \
        "$(printf 'agent:\n  python_bin: %s\nspc:\n  parser_timeout_s: 120' "$WITH")"
    check_parser_status unavailable full "the system python3" \
        "$(printf 'spc:\n  python_bin: python3')"
    check_parser_status unavailable full "an empty python_bin" \
        "$(printf 'spc:\n  python_bin: ""')"
fi

TOTAL=$((PASS + FAIL))
echo "Results: $PASS/$TOTAL passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
