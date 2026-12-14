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

# --- QuickStart bootstrap waits as long as the monitor's grace period ---
# A simulated clock: the date stub reads it and the sleep stub advances it, so
# minutes of waiting run in about a second. The liveness stub succeeds once the
# clock reaches LIVE_AT; every other request answers HTTP 500, which stops the
# bootstrap right after the liveness wait.
mkdir -p "$STUB_DIR/clock-bin"
cat > "$STUB_DIR/clock-bin/date" <<'STUB'
#!/bin/bash
if [ "$*" = "+%s" ]; then cat "$BOOT_STATE/clock"; else exec /bin/date "$@"; fi
STUB
cat > "$STUB_DIR/clock-bin/sleep" <<'STUB'
#!/bin/bash
echo $(( $(cat "$BOOT_STATE/clock") + ${1%%.*} )) > "$BOOT_STATE/clock"
STUB
cat > "$STUB_DIR/clock-bin/curl" <<'STUB'
#!/bin/bash
case "$*" in
    */api/v1/system/health/live*) [ "$(cat "$BOOT_STATE/clock")" -ge "$LIVE_AT" ] ;;
    *) printf '500' ;;
esac
STUB
chmod +x "$STUB_DIR/clock-bin/date" "$STUB_DIR/clock-bin/sleep" "$STUB_DIR/clock-bin/curl"
run_bootstrap() {  # scenario name, simulated second at which liveness starts answering
    export BOOT_STATE="$STUB_DIR/$1"
    mkdir -p "$BOOT_STATE"
    echo 0 > "$BOOT_STATE/clock"
    PATH="$STUB_DIR/clock-bin:$PATH" LIVE_AT="$2" \
        CORTRIX_QUICKSTART_READY_FILE="$BOOT_STATE/quickstart/ready.json" \
        bash "$BOOTSTRAP" > "$BOOT_STATE/log" 2>&1
}

# A server that becomes live at second 400, after the old 360-second wait but
# inside the default 600-second grace period, gets past the liveness wait.
run_bootstrap live-at-400 400
if contains "$BOOT_STATE/log" '[quickstart] creating the source-backed demo namespace' && \
   not_contains "$BOOT_STATE/log" 'server liveness did not become available'; then
    pass "QuickStart bootstrap waits for a server that becomes live at second 400"
else
    fail "QuickStart bootstrap gave up before a server that becomes live at second 400"
fi

# A server that never becomes live fails the bootstrap when the wait runs out.
run_bootstrap never-live 100000
if contains "$BOOT_STATE/log" 'server liveness did not become available within 600 seconds' && \
   [ "$(cat "$BOOT_STATE/clock")" -ge 600 ] && [ "$(cat "$BOOT_STATE/clock")" -le 610 ]; then
    pass "QuickStart bootstrap stops waiting for liveness after 600 seconds"
else
    fail "QuickStart bootstrap did not stop waiting for liveness after 600 seconds (clock $(cat "$BOOT_STATE/clock"))"
fi

TOTAL=$((PASS + FAIL))
echo "Results: $PASS/$TOTAL passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
