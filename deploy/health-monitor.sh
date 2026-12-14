#!/bin/bash
# Liveness monitor for cortrix-server, run by supervisord as [program:health-monitor].
#
# Every CORTRIX_HEALTH_MONITOR_INTERVAL_S seconds it asks the server's liveness
# endpoint whether the server is up, and restarts the server through
# supervisorctl when it is not.
#
# A server process only starts listening after it has loaded its models, which
# can take minutes on a slow host. So each server process gets a startup grace
# period: until it has answered liveness once, a failed check does not restart
# it, unless CORTRIX_SERVER_STARTUP_GRACE_S seconds have passed since the
# monitor first saw that process. Once a process has answered, the next failed
# check restarts it.
set -u

SUPERVISOR_CONF=/etc/supervisor/conf.d/cortrix.conf
INTERVAL_S="${CORTRIX_HEALTH_MONITOR_INTERVAL_S:-30}"
STARTUP_GRACE_S="${CORTRIX_SERVER_STARTUP_GRACE_S:-600}"
LIVE_URL="http://127.0.0.1:${CORTRIX_HTTP_PORT:-8420}/api/v1/system/health/live"
case "$INTERVAL_S" in '' | *[!0-9]*) INTERVAL_S=30 ;; esac
case "$STARTUP_GRACE_S" in '' | *[!0-9]*) STARTUP_GRACE_S=600 ;; esac

answered_pid=""   # server process that has answered liveness at least once
seen_pid=""       # server process found by the previous check
seen_at=0         # when the monitor first saw seen_pid (epoch seconds)

while true; do
    sleep "$INTERVAL_S"

    pid="$(supervisorctl -c "$SUPERVISOR_CONF" pid cortrix-server 2>/dev/null)"
    case "$pid" in
        '' | 0 | *[!0-9]*) continue ;;  # not running: supervisord's autorestart owns it
    esac

    now="$(date +%s)"
    if [ "$pid" != "$seen_pid" ]; then
        seen_pid="$pid"
        seen_at="$now"
    fi

    HTTP="$(curl -s -o /dev/null -w '%{http_code}' "$LIVE_URL" 2>/dev/null)"
    if [ "$HTTP" = "200" ]; then
        answered_pid="$pid"
        continue
    fi

    if [ "$pid" = "$answered_pid" ]; then
        echo "[health-monitor] cortrix-server liveness failed (HTTP $HTTP), requesting restart"
    elif [ $((now - seen_at)) -lt "$STARTUP_GRACE_S" ]; then
        continue  # still starting: models may still be loading
    else
        echo "[health-monitor] cortrix-server did not answer liveness within ${STARTUP_GRACE_S}s of starting (HTTP $HTTP), requesting restart"
    fi
    supervisorctl -c "$SUPERVISOR_CONF" restart cortrix-server
done
