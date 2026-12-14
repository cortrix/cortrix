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
# The stubs keep their state in files: the server's current pid, the HTTP code
# the liveness endpoint answers, and one line per request. A restart gives the
# server a new pid, as supervisord would.
STUB_DIR="$(mktemp -d)"
trap 'rm -rf "$STUB_DIR"' EXIT
cat > "$STUB_DIR/supervisorctl" <<'STUB'
#!/bin/bash
case "$*" in
    *" pid cortrix-server") cat "$STUB_STATE/pid" ;;
    *" restart cortrix-server")
        echo restart >> "$STUB_STATE/restarts"
        echo $(( $(cat "$STUB_STATE/pid") + 1 )) > "$STUB_STATE/pid" ;;
esac
STUB
cat > "$STUB_DIR/curl" <<'STUB'
#!/bin/bash
echo call >> "$STUB_STATE/calls"
printf '%s' "$(cat "$STUB_STATE/live")"
STUB
chmod +x "$STUB_DIR/supervisorctl" "$STUB_DIR/curl"

count_lines() { if [ -f "$1" ]; then wc -l < "$1" | tr -d ' '; else echo 0; fi; }
wait_for_lines() {  # file, minimum line count, timeout in tenths of a second
    local i=0
    while [ "$(count_lines "$1")" -lt "$2" ] && [ "$i" -lt "$3" ]; do
        sleep 0.1
        i=$((i + 1))
    done
}
start_monitor() {  # scenario name, startup grace in seconds, initial liveness code
    export STUB_STATE="$STUB_DIR/$1"
    mkdir -p "$STUB_STATE"
    echo 100 > "$STUB_STATE/pid"
    echo "$3" > "$STUB_STATE/live"
    PATH="$STUB_DIR:$PATH" CORTRIX_HEALTH_MONITOR_INTERVAL_S=0 \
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

TOTAL=$((PASS + FAIL))
echo "Results: $PASS/$TOTAL passed, $FAIL failed"
[ "$FAIL" -eq 0 ]
