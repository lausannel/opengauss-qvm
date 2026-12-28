#!/usr/bin/env bash
# Functional evaluation (~2-5 minutes): loads TPC-H SF1 and runs 8 low-priority +
# 4 high-priority concurrent queries under openGauss-QVM.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="${QVM_IMAGE:-ghcr.io/lausannel/opengauss-qvm:ae}"
CONTAINER="qvm-ae-func"
VOLUME="qvm-ae-func-data"

mkdir -p "${SCRIPT_DIR}/results"

cleanup() {
    if docker ps --format '{{.Names}}' | grep -qx "$CONTAINER"; then
        docker exec -u omm "$CONTAINER" gs_ctl stop -D /var/lib/opengauss/data -m fast -w >/dev/null 2>&1 || true
    fi
    docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
    docker volume rm -f "$VOLUME" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "============================================================"
echo "  openGauss-QVM — Functional Evaluation"
echo "============================================================"

if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "[info] Pulling image $IMAGE ..."
    docker pull "$IMAGE"
fi

printf '\n=== Phase 1: Start openGauss-QVM & Load TPC-H SF=1 ===\n'
docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
docker volume rm -f "$VOLUME" >/dev/null 2>&1 || true
docker volume create "$VOLUME" >/dev/null

docker run -d --name "$CONTAINER" \
    --memory=7g \
    -v "${VOLUME}:/var/lib/opengauss/data" \
    "$IMAGE" \
    gaussdb \
    -c max_process_memory=3GB \
    -c shared_buffers=256MB \
    -c cstore_buffers=16MB \
    -c qvm_swap_slice=15 \
    -c qvm_swap_chunk_size=16MB \
    -c swap_cxt_min_size=4MB \
    -c work_mem=1GB \
    -c gs_clean_timeout=0 >/dev/null

READY=0
for i in $(seq 1 90); do
    if docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -tAc "SELECT 1;" >/dev/null 2>&1; then
        READY=1
        echo "[PASS] openGauss-QVM ready in ${i}s"
        break
    fi
    if ! docker ps --format '{{.Names}}' | grep -qx "$CONTAINER"; then
        echo "[FAIL] Container exited during startup. Last logs:" >&2
        docker logs "$CONTAINER" 2>&1 | tail -n 50 >&2
        exit 1
    fi
    sleep 1
done
if [ "$READY" -ne 1 ]; then
    echo "[FAIL] Timed out waiting for openGauss-QVM readiness" >&2
    exit 1
fi

MAX_DYN="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW max_dynamic_memory;")"
MEM_LIM="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW enable_memory_limit;")"
if [ "$MEM_LIM" != "on" ] || [ "${MAX_DYN:-0}" -le 0 ]; then
    echo "[FAIL] Dynamic memory protection inactive (enable_memory_limit=$MEM_LIM, max_dynamic_memory=$MAX_DYN)" >&2
    exit 1
fi
echo "[PASS] Dynamic memory budget: max_dynamic_memory=${MAX_DYN} MB"

bash "${SCRIPT_DIR}/tpch/load_tpch.sh" "$CONTAINER" 1 postgres

python3 "${SCRIPT_DIR}/workload/run_workload.py"
