#!/bin/sh
set -eu
[ "$CRTOOLS_SCRIPT_ACTION" = post-restore ] || exit 0
printf '%s\n' "$CRTOOLS_INIT_PID" >"$VGPU_MIGRATION_JOB/post-restore.pid"
attempt=0
while [ "$attempt" -lt 200 ]; do
    if [ -f "$VGPU_MIGRATION_JOB/publish-rejected" ]; then exit 42; fi
    if [ -f "$VGPU_MIGRATION_JOB/publish-ready" ]; then exit 0; fi
    attempt=$((attempt + 1))
    sleep .1
done
exit 1
