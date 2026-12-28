#!/usr/bin/env bash
# Generate TPC-H data via dbgen inside the container, load into openGauss-QVM,
# run ANALYZE, and verify table row counts.
set -euo pipefail

CONTAINER="${1:?Usage: load_tpch.sh <container> <sf> [db]}"
SF="${2:-1}"
DB="${3:-postgres}"

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

echo "[tpch] Generating TPC-H SF=${SF} data inside container '${CONTAINER}' ..."
docker exec -u omm "$CONTAINER" bash -euo pipefail -c "
  DATA_DIR=\"/tmp/tpch_sf_${SF}\"
  rm -rf \"\$DATA_DIR\" && mkdir -p \"\$DATA_DIR\"
  cd \"\$DATA_DIR\"
  cp /usr/local/share/tpch/dists.dss .
  dbgen -f -s ${SF}
  # Strip trailing '|' emitted by TPC-H dbgen so openGauss COPY reads exact column count
  for f in *.tbl; do
    sed -i 's/|\$//' \"\$f\"
  done
  ls -lh *.tbl
"

echo "[tpch] Creating schema in database '${DB}' ..."
docker exec -i -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d "$DB" -v ON_ERROR_STOP=1 < "${SCRIPT_DIR}/schema.sql"

echo "[tpch] Loading tables via COPY and running ANALYZE ..."
docker exec -i -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d "$DB" -v ON_ERROR_STOP=1 <<EOF
COPY region   FROM '/tmp/tpch_sf_${SF}/region.tbl'   WITH (FORMAT text, DELIMITER '|');
COPY nation   FROM '/tmp/tpch_sf_${SF}/nation.tbl'   WITH (FORMAT text, DELIMITER '|');
COPY part     FROM '/tmp/tpch_sf_${SF}/part.tbl'     WITH (FORMAT text, DELIMITER '|');
COPY supplier FROM '/tmp/tpch_sf_${SF}/supplier.tbl' WITH (FORMAT text, DELIMITER '|');
COPY partsupp FROM '/tmp/tpch_sf_${SF}/partsupp.tbl' WITH (FORMAT text, DELIMITER '|');
COPY customer FROM '/tmp/tpch_sf_${SF}/customer.tbl' WITH (FORMAT text, DELIMITER '|');
COPY orders   FROM '/tmp/tpch_sf_${SF}/orders.tbl'   WITH (FORMAT text, DELIMITER '|');
COPY lineitem FROM '/tmp/tpch_sf_${SF}/lineitem.tbl' WITH (FORMAT text, DELIMITER '|');
ANALYZE;
EOF

# Remove temporary raw .tbl files inside container to keep disk footprint small
docker exec -u omm "$CONTAINER" rm -rf "/tmp/tpch_sf_${SF}"

echo "[tpch] Verifying table row counts ..."
COUNTS=$(docker exec -u omm "$CONTAINER" gsql -h /var/run/opengauss -p 5432 -d "$DB" -v ON_ERROR_STOP=1 -X -A -F '|' -t -c "
SELECT 'region',   count(*) FROM region
UNION ALL SELECT 'nation',   count(*) FROM nation
UNION ALL SELECT 'part',     count(*) FROM part
UNION ALL SELECT 'supplier', count(*) FROM supplier
UNION ALL SELECT 'partsupp', count(*) FROM partsupp
UNION ALL SELECT 'customer', count(*) FROM customer
UNION ALL SELECT 'orders',   count(*) FROM orders
UNION ALL SELECT 'lineitem', count(*) FROM lineitem;
")
echo "$COUNTS"

python3 - "$SF" "$COUNTS" <<'PYEOF'
import sys

sf = float(sys.argv[1])
actual = {}
for line in sys.argv[2].strip().splitlines():
    if "|" in line:
        t, c = line.split("|", 1)
        actual[t.strip()] = int(c.strip())

# Exact TPC-H spec row counts for fixed-size and linear tables
expected_exact = {
    "region": 5,
    "nation": 25,
    "part": int(round(200000 * sf)),
    "supplier": int(round(10000 * sf)),
    "partsupp": int(round(800000 * sf)),
    "customer": int(round(150000 * sf)),
    "orders": int(round(1500000 * sf)),
}
# Exact deterministic lineitem counts for standard SF0.1 / SF1 / SF10; +-1% tolerance for custom SF
known_lineitem = {0.1: 600572, 1.0: 6001215, 10.0: 59986052}

errors = []
for t, exp in expected_exact.items():
    got = actual.get(t, -1)
    if got != exp:
        errors.append(f"{t}: expected {exp}, got {got}")

got_li = actual.get("lineitem", -1)
if sf in known_lineitem:
    if got_li != known_lineitem[sf]:
        errors.append(f"lineitem: expected {known_lineitem[sf]}, got {got_li}")
else:
    exp_li = int(round(6000000 * sf))
    if abs(got_li - exp_li) > max(1000, int(0.02 * exp_li)):
        errors.append(f"lineitem: expected ~{exp_li}, got {got_li}")

if errors:
    print("[FAIL] TPC-H row count mismatch:", "; ".join(errors), file=sys.stderr)
    sys.exit(1)
print(f"[PASS] TPC-H SF={sf:g} row counts verified (lineitem={got_li:,}).")
PYEOF
