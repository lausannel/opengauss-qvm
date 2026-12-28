#!/usr/bin/env bash
set -Eeo pipefail

export GAUSSHOME=/usr/local/opengauss
export PATH="$GAUSSHOME/bin:$PATH"
export LD_LIBRARY_PATH="$GAUSSHOME/lib:$GAUSSHOME/lib/postgresql:${LD_LIBRARY_PATH:-}"
export PGDATA="${PGDATA:-/var/lib/opengauss/data}"
export GAUSSLOG="${GAUSSLOG:-/tmp/gausslog}"
export LANG="${LANG:-C.utf8}"
export LC_ALL="${LC_ALL:-C.utf8}"

GS_PASSWORD="${GS_PASSWORD:-QvmEval@2027}"
GS_NODENAME="${GS_NODENAME:-qvm_node}"
GS_PORT="${GS_PORT:-5432}"
GS_LISTEN_ADDRESSES="${GS_LISTEN_ADDRESSES:-localhost}"

# Allow passing custom non-gaussdb commands directly (e.g., bash, gsql, dbgen)
if [ "$#" -gt 0 ] && [ "${1#-}" = "$1" ] && [ "$1" != "gaussdb" ]; then
    exec "$@"
fi

if [ "${1:-}" = "gaussdb" ]; then
    shift
fi

mkdir -p "$PGDATA" /var/run/opengauss "$GAUSSLOG"
if [ "$(id -u)" = "0" ]; then
    chown -R omm:omm "$PGDATA" /var/run/opengauss "$GAUSSLOG"
fi
chmod 700 "$PGDATA"

run_as_omm() {
    if [ "$(id -u)" = "0" ]; then
        runuser -u omm -- env \
            GAUSSHOME="$GAUSSHOME" \
            PATH="$PATH" \
            LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
            PGDATA="$PGDATA" \
            GAUSSLOG="$GAUSSLOG" \
            LANG="$LANG" \
            LC_ALL="$LC_ALL" \
            "$@"
    else
        "$@"
    fi
}

INIT_MARKER="$PGDATA/.ae_initialized"

if [ ! -f "$INIT_MARKER" ]; then
    if [ -n "$(ls -A "$PGDATA" 2>/dev/null)" ]; then
        echo "[QVM-entrypoint] ERROR: PGDATA ($PGDATA) is non-empty but missing initialization marker ($INIT_MARKER)." >&2
        echo "[QVM-entrypoint] Use a fresh empty directory or named Docker volume for PGDATA." >&2
        exit 1
    fi

    echo "[QVM-entrypoint] Initializing openGauss-QVM cluster in $PGDATA ..."
    run_as_omm bash -c "gs_initdb -D \"$PGDATA\" --nodename=\"$GS_NODENAME\" --locale=C --encoding=UTF8 --pwfile=<(printf '%s\n' \"$GS_PASSWORD\")"

    {
        echo ""
        echo "# --- QVM Artifact Evaluation defaults ---"
        echo "listen_addresses = '$GS_LISTEN_ADDRESSES'"
        echo "port = $GS_PORT"
        echo "unix_socket_directory = '/var/run/opengauss'"
        echo "logging_collector = off"
        echo "log_min_messages = log"
        echo "enable_memory_limit = on"
        echo "enable_thread_pool = off"
        echo "query_dop = 1"
        echo "max_process_memory = 3GB"
        echo "shared_buffers = 256MB"
        echo "cstore_buffers = 16MB"
        echo "work_mem = 512MB"
        echo "swap_cxt_min_size = 4MB"
        echo "max_connections = 200"
    } >> "$PGDATA/postgresql.conf"

    cat > "$PGDATA/pg_hba.conf" <<EOF
local   all             all                                     trust
host    all             all             127.0.0.1/32            sha256
host    all             all             ::1/128                 sha256
EOF

    if [ "$(id -u)" = "0" ]; then
        chown omm:omm "$PGDATA/postgresql.conf" "$PGDATA/pg_hba.conf"
    fi
    chmod 600 "$PGDATA/postgresql.conf" "$PGDATA/pg_hba.conf"

    run_as_omm mkdir -p "$PGDATA/base/pgsql_tmp"
    run_as_omm touch "$INIT_MARKER"
fi

# Verify real O_TMPFILE | O_DIRECT aligned write + fdatasync + read as user omm on base/pgsql_tmp
TMP_SWAP_DIR="$PGDATA/base/pgsql_tmp"
run_as_omm mkdir -p "$TMP_SWAP_DIR"
run_as_omm python3 - "$TMP_SWAP_DIR" <<'PYEOF'
import mmap, os, sys

target_dir = sys.argv[1]
o_tmpfile = getattr(os, "O_TMPFILE", 0o20000000 | os.O_DIRECTORY)
buf_size = 4096
payload = (b"QVM_DIRECT_IO_CHECK_2027" * 200)[:buf_size]

try:
    fd = os.open(target_dir, o_tmpfile | os.O_RDWR | os.O_DIRECT, 0o600)
    try:
        wbuf = mmap.mmap(-1, buf_size)
        wbuf.write(payload)
        written = os.pwrite(fd, wbuf, 0)
        if written != buf_size:
            raise OSError(f"short direct write: {written}/{buf_size}")
        os.fdatasync(fd)
        rbuf = mmap.mmap(-1, buf_size)
        nread = os.preadv(fd, [rbuf], 0)
        if nread != buf_size or rbuf[:buf_size] != payload:
            raise OSError(f"direct I/O readback mismatch ({nread}/{buf_size})")
        wbuf.close()
        rbuf.close()
    finally:
        os.close(fd)
    print(f"[QVM-entrypoint] O_TMPFILE|O_DIRECT write/sync/read check on {target_dir} (as omm): OK", flush=True)
except OSError as e:
    print(
        f"[QVM-entrypoint] ERROR: O_TMPFILE|O_DIRECT failed on {target_dir}: {e}\n"
        f"[QVM-entrypoint] QVM direct-I/O swapping requires PGDATA on a filesystem supporting O_TMPFILE and O_DIRECT "
        f"(e.g., ext4 or xfs, not tmpfs or unsupported overlayfs).\n"
        f"[QVM-entrypoint] Fix: mount a Docker named volume (-v qvm-data:/var/lib/opengauss/data) "
        f"or an empty ext4/xfs host directory.",
        file=sys.stderr,
        flush=True,
    )
    sys.exit(1)
PYEOF

echo "[QVM-entrypoint] Starting openGauss-QVM (gaussdb -D $PGDATA $*) ..."
if [ "$(id -u)" = "0" ]; then
    exec runuser -u omm -- env \
        GAUSSHOME="$GAUSSHOME" \
        PATH="$PATH" \
        LD_LIBRARY_PATH="$LD_LIBRARY_PATH" \
        PGDATA="$PGDATA" \
        GAUSSLOG="$GAUSSLOG" \
        LANG="$LANG" \
        LC_ALL="$LC_ALL" \
        "$GAUSSHOME/bin/gaussdb" -D "$PGDATA" "$@"
else
    exec "$GAUSSHOME/bin/gaussdb" -D "$PGDATA" "$@"
fi
