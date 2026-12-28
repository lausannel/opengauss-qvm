#!/usr/bin/env bash
# Basic check (~1-2 minutes): verifies Docker, Direct I/O, openGauss-QVM startup,
# TPC-H SF0.1 loading, and QVM memory context registration.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
IMAGE="${QVM_IMAGE:-ghcr.io/lausannel/opengauss-qvm:ae}"
CONTAINER="qvm-ae-check"
VOLUME="qvm-ae-check-data"

cleanup() {
    if docker ps --format '{{.Names}}' | grep -qx "$CONTAINER"; then
        docker exec -u omm "$CONTAINER" gs_ctl stop -D /var/lib/opengauss/data -m fast -w >/dev/null 2>&1 || true
    fi
    docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
    docker volume rm -f "$VOLUME" >/dev/null 2>&1 || true
}
trap cleanup EXIT

echo "============================================================"
echo "  openGauss-QVM — Basic Check"
echo "============================================================"

# 1. Host environment check
ARCH="$(uname -m)"
OS="$(uname -s)"
if [ "$OS" != "Linux" ] || [ "$ARCH" != "x86_64" ]; then
    echo "[FAIL] Unsupported platform: ${OS} ${ARCH} (requires Linux x86_64)" >&2
    exit 1
fi
echo "[PASS] Platform: ${OS} ${ARCH}"

command -v docker >/dev/null 2>&1 || { echo "[FAIL] docker not found" >&2; exit 1; }
command -v python3 >/dev/null 2>&1 || { echo "[FAIL] python3 not found" >&2; exit 1; }
docker info >/dev/null 2>&1 || { echo "[FAIL] Docker daemon not reachable" >&2; exit 1; }
echo "[PASS] Docker and Python 3 are available"

# 2. Ensure image exists
if ! docker image inspect "$IMAGE" >/dev/null 2>&1; then
    echo "[info] Pulling image $IMAGE ..."
    docker pull "$IMAGE"
fi
echo "[PASS] Image ready: $IMAGE"

# 3. Start clean container with named volume
docker rm -f "$CONTAINER" >/dev/null 2>&1 || true
docker volume rm -f "$VOLUME" >/dev/null 2>&1 || true
docker volume create "$VOLUME" >/dev/null

docker run -d --name "$CONTAINER" \
    --memory=6g \
    -v "${VOLUME}:/var/lib/opengauss/data" \
    "$IMAGE" \
    gaussdb \
    -c max_process_memory=2GB \
    -c shared_buffers=256MB \
    -c cstore_buffers=16MB \
    -c qvm_swap_slice=15 \
    -c qvm_swap_chunk_size=16MB \
    -c swap_cxt_min_size=4MB \
    -c work_mem=512MB \
    -c gs_clean_timeout=0 >/dev/null

READY=0
for i in $(seq 1 90); do
    if docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -tAc "SELECT 1;" >/dev/null 2>&1; then
        READY=1
        echo "[PASS] openGauss-QVM accepts SQL connections (${i}s)"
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
    docker logs "$CONTAINER" 2>&1 | tail -n 50 >&2
    exit 1
fi

# 4. Verify Direct I/O, Coordinator startup, and QVM GUCs
LOGS="$(docker logs "$CONTAINER" 2>&1)"
if ! printf '%s\n' "$LOGS" | grep -q "O_TMPFILE|O_DIRECT write/sync/read check.*OK"; then
    echo "[FAIL] Direct I/O self-check did not pass" >&2
    exit 1
fi
echo "[PASS] Direct I/O verified"

if ! printf '%s\n' "$LOGS" | grep -q "MemCoordinatorMain started"; then
    echo "[FAIL] QVM MemCoordinatorMain thread did not start" >&2
    exit 1
fi
echo "[PASS] QVM MemCoordinatorMain thread started"

MEM_LIMIT="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW enable_memory_limit;")"
MAX_DYN="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW max_dynamic_memory;")"
SLICE="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW qvm_swap_slice;")"
CHUNK="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW qvm_swap_chunk_size;")"
MIN_SZ="$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -X -tAc "SHOW swap_cxt_min_size;")"

if [ "$MEM_LIMIT" != "on" ] || [ "${MAX_DYN:-0}" -le 0 ]; then
    echo "[FAIL] Memory protection inactive (enable_memory_limit=$MEM_LIMIT, max_dynamic_memory=$MAX_DYN)" >&2
    exit 1
fi
echo "[PASS] Memory protection active (max_dynamic_memory=${MAX_DYN} MB, slice=${SLICE}, chunk=${CHUNK}, min_cxt=${MIN_SZ})"

# 5. Load TPC-H SF0.1 and verify sample queries + QVM context registration
bash "${SCRIPT_DIR}/tpch/load_tpch.sh" "$CONTAINER" 0.1 postgres

for q in q03 q18; do
    OUT="$(docker exec -i -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d postgres -v ON_ERROR_STOP=1 -X -q -A -F '|' -t <<EOF
SET query_dop = 1;
SET autoswap_query_priority = 0;
SET enable_nestloop = off;
SET enable_mergejoin = off;
$(cat "${SCRIPT_DIR}/tpch/queries/${q}.sql")
EOF
)"
    ROWS="$(printf '%s\n' "$OUT" | grep -c . || true)"
    if [ "$ROWS" -le 0 ]; then
        echo "[FAIL] TPC-H ${q} returned empty output" >&2
        exit 1
    fi
    echo "[PASS] TPC-H SF0.1 ${q} succeeded (${ROWS} rows)"
done

if ! docker logs "$CONTAINER" 2>&1 | grep -q "register query"; then
    echo "[FAIL] No QVM context registration observed in logs" >&2
    exit 1
fi
echo "[PASS] QVM Virtual Memory Context registration verified"

echo ""
echo "BASIC CHECK: PASS"
