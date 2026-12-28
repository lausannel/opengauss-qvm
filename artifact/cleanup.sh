#!/usr/bin/env bash
# Cleanup for openGauss-QVM artifact containers and volumes.
set -euo pipefail

CONTAINERS=(qvm-ae-check qvm-ae-func)
VOLUMES=(qvm-ae-check-data qvm-ae-func-data)

for c in "${CONTAINERS[@]}"; do
    if docker ps -a --format '{{.Names}}' | grep -qx "$c"; then
        echo "[cleanup] Stopping and removing container '$c' ..."
        if docker ps --format '{{.Names}}' | grep -qx "$c"; then
            docker exec -u omm "$c" gs_ctl stop -D /var/lib/opengauss/data -m fast -w >/dev/null 2>&1 || true
        fi
        docker rm -f "$c" >/dev/null 2>&1 || true
    fi
done

for v in "${VOLUMES[@]}"; do
    if docker volume ls --format '{{.Name}}' | grep -qx "$v"; then
        echo "[cleanup] Removing volume '$v' ..."
        docker volume rm -f "$v" >/dev/null 2>&1 || true
    fi
done

echo "[cleanup] Done."
