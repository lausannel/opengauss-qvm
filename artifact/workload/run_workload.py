#!/usr/bin/env python3
"""
Fixed mixed-priority concurrent TPC-H SF1 driver and QVM verifier for openGauss-QVM.
Uses Python 3 standard library only; runs each query in an independent gsql session.
"""
import hashlib
import json
import re
import subprocess
import sys
import threading
import time
from pathlib import Path
from typing import Dict, List, Tuple

ARTIFACT_DIR = Path(__file__).resolve().parent.parent
QUERIES_DIR = ARTIFACT_DIR / "tpch" / "queries"
RESULTS_DIR = ARTIFACT_DIR / "results"

CONTAINER = "qvm-ae-func"
DB = "postgres"
WORK_MEM = "1GB"
TIMEOUT = 600

LOW_JOBS = ["q18", "q21", "q09", "q18", "q21", "q09", "q18", "q21"]
HIGH_JOBS = ["q03", "q10", "q12", "q14"]
HIGH_DELAY_SEC = 1.0
HIGH_STAGGER_SEC = 0.4


def run_cmd(cmd: List[str], input_text: str = None, timeout: int = 300) -> subprocess.CompletedProcess:
    return subprocess.run(
        cmd,
        input=input_text,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        timeout=timeout,
    )


def get_container_logs() -> List[str]:
    proc = run_cmd(["docker", "logs", CONTAINER], timeout=60)
    return ((proc.stdout or "") + (proc.stderr or "")).splitlines()


def get_restart_count() -> int:
    proc = run_cmd(["docker", "inspect", "-f", "{{.RestartCount}}", CONTAINER], timeout=30)
    if proc.returncode != 0:
        return -1
    return int(proc.stdout.strip() or "0")


def normalize_sql_output(raw: str) -> str:
    lines = [line.strip() for line in raw.splitlines() if line.strip() != ""]
    return "\n".join(lines) + ("\n" if lines else "")


def hash_text(text: str) -> str:
    return hashlib.sha256(text.encode("utf-8")).hexdigest()


def run_single_query(query_sql: str, priority: int) -> Tuple[int, str, str, float]:
    preamble = (
        f"SET query_dop = 1;\n"
        f"SET work_mem = '{WORK_MEM}';\n"
        f"SET autoswap_query_priority = {priority};\n"
        f"SET enable_nestloop = off;\n"
        f"SET enable_mergejoin = off;\n"
    )
    cmd = [
        "docker", "exec", "-i", "-u", "omm", CONTAINER,
        "gsql", "-h", "/var/run/opengauss", "-p", "5432", "-d", DB,
        "-v", "ON_ERROR_STOP=1", "-X", "-q", "-A", "-F", "|", "-t",
    ]
    t0 = time.monotonic()
    try:
        proc = run_cmd(cmd, input_text=preamble + query_sql + "\n", timeout=TIMEOUT)
        return proc.returncode, proc.stdout, proc.stderr, time.monotonic() - t0
    except subprocess.TimeoutExpired as exc:
        return 124, "", f"TIMEOUT after {TIMEOUT}s: {exc}", time.monotonic() - t0


CXT_DISPLAY_NAMES = {
    "join": "HashBatchContext",
    "agg": "AggContext",
    "hashtable": "TupleHashTable",
    "sort": "CallerTuples",
}


def parse_qvm_logs(lines: List[str]) -> Dict:
    re_coord_start = re.compile(r"MemCoordinatorMain started")
    re_register = re.compile(r"register query (\d+), userPriority (\d+)")
    re_unregister = re.compile(
        r"unregister query (\d+), runtime (\d+) ms, totalPauseTime (\d+) ms, totalPauseCount (\d+), priority (\d+)"
    )
    re_swap_out = re.compile(r"(\d+): Swap out mmapFd\[([^\]]+)\] (\d+), time: (\d+) ms, .*?size (\d+)")
    re_swap_in = re.compile(r"(\d+): Swap in mmapFd\[([^\]]+)\] (\d+), time: (\d+) ms, .*?size (\d+)")
    re_sys_avail = re.compile(r"System memory available: swap in (\d+)")

    coord_restarts = 0
    registered = []
    unregistered = []
    swap_out_events = []
    swap_in_events = []
    sys_avail_swap_ins = 0
    error_lines = []

    for line in lines:
        if re_coord_start.search(line):
            coord_restarts += 1
        m = re_register.search(line)
        if m:
            registered.append({"short_id": int(m.group(1)), "priority": int(m.group(2))})
        m = re_unregister.search(line)
        if m:
            unregistered.append({
                "short_id": int(m.group(1)),
                "runtime_ms": int(m.group(2)),
                "pause_time_ms": int(m.group(3)),
                "pause_count": int(m.group(4)),
                "priority": int(m.group(5)),
            })
        m = re_swap_out.search(line)
        if m:
            swap_out_events.append({
                "short_id": int(m.group(1)),
                "cxt_type": m.group(2),
                "fd": int(m.group(3)),
                "time_ms": int(m.group(4)),
                "size_bytes": int(m.group(5)),
            })
        m = re_swap_in.search(line)
        if m:
            swap_in_events.append({
                "short_id": int(m.group(1)),
                "cxt_type": m.group(2),
                "fd": int(m.group(3)),
                "time_ms": int(m.group(4)),
                "size_bytes": int(m.group(5)),
            })
        m = re_sys_avail.search(line)
        if m:
            sys_avail_swap_ins += int(m.group(1))
        if any(tok in line for tok in ("FATAL:", "PANIC:", "ERROR:", "out of memory", "OUT_OF_LOGICAL_MEMORY")):
            error_lines.append(line)

    swap_out_bytes = sum(e["size_bytes"] for e in swap_out_events)
    swap_in_bytes = sum(e["size_bytes"] for e in swap_in_events)
    low_paused = [u for u in unregistered if u["priority"] == 0 and u["pause_count"] > 0]
    hp_victims = [u for u in unregistered if u["priority"] > 0 and u["pause_count"] > 0]
    total_pause_events = sum(u["pause_count"] for u in unregistered)
    unmatched_registrations = max(0, len(registered) - len(unregistered))

    return {
        "coord_restarts_during_window": coord_restarts,
        "registered_count": len(registered),
        "unregistered_count": len(unregistered),
        "unmatched_registrations": unmatched_registrations,
        "total_pause_events": total_pause_events,
        "paused_low_priority_queries": len(low_paused),
        "high_priority_victims": len(hp_victims),
        "swap_out_chunks": len(swap_out_events),
        "swap_in_ops": len(swap_in_events),
        "swap_out_bytes": swap_out_bytes,
        "swap_in_bytes": swap_in_bytes,
        "sys_avail_swap_in_count": sys_avail_swap_ins,
        "swap_out_contexts": sorted({CXT_DISPLAY_NAMES.get(e["cxt_type"], e["cxt_type"]) for e in swap_out_events}),
        "error_or_oom_lines": error_lines,
        "unregistered_details": unregistered,
    }


def main() -> int:
    ref_dir = RESULTS_DIR / "reference"
    ref_dir.mkdir(parents=True, exist_ok=True)

    all_unique = sorted(set(LOW_JOBS + HIGH_JOBS))
    sql_map: Dict[str, str] = {}
    for qname in all_unique:
        qpath = QUERIES_DIR / f"{qname}.sql"
        if not qpath.is_file():
            print(f"[FAIL] Missing query file: {qpath}", file=sys.stderr)
            return 1
        sql_map[qname] = qpath.read_text(encoding="utf-8")

    # Phase 2: Serial reference run (zero contention)
    print(f"\n=== Phase 2: Serial Reference Run ({len(all_unique)} TPC-H queries, SF=1) ===", flush=True)
    pre_serial_logs = len(get_container_logs())
    ref_hashes: Dict[str, str] = {}

    for qname in all_unique:
        rc, out, err, elapsed = run_single_query(sql_map[qname], priority=0)
        if rc != 0:
            print(f"[FAIL] Serial query {qname} failed (rc={rc}): {err}", file=sys.stderr)
            return 1
        norm = normalize_sql_output(out)
        h = hash_text(norm)
        nrows = len(norm.splitlines())
        ref_hashes[qname] = h
        (ref_dir / f"{qname}.out").write_text(norm, encoding="utf-8")
        print(f"  [REF] {qname}: {elapsed:6.2f}s | rows={nrows:4d} | hash={h[:16]}...", flush=True)

    serial_qvm = parse_qvm_logs(get_container_logs()[pre_serial_logs:])
    print(
        f"  Serial phase QVM check: registered={serial_qvm['registered_count']}, "
        f"swap_out_bytes={serial_qvm['swap_out_bytes']}",
        flush=True,
    )

    # Phase 3: Concurrent mixed-priority workload under QVM
    print(
        f"\n=== Phase 3: Concurrent Mixed-Priority Workload "
        f"(SF=1, {len(LOW_JOBS)} low-priority + {len(HIGH_JOBS)} high-priority) ===",
        flush=True,
    )
    print(f"  Low-priority jobs  (priority=0): {', '.join(LOW_JOBS)}", flush=True)
    print(f"  High-priority jobs (priority=1): {', '.join(HIGH_JOBS)}", flush=True)

    pre_stress_logs = len(get_container_logs())
    pre_restarts = get_restart_count()

    barrier = threading.Barrier(len(LOW_JOBS))
    results: List[Dict] = []
    results_lock = threading.Lock()
    t_stress_start = time.monotonic()

    def worker_fn(job_id: str, qname: str, priority: int, use_barrier: bool, delay: float) -> None:
        if use_barrier:
            try:
                barrier.wait(timeout=30)
            except threading.BrokenBarrierError:
                pass
        if delay > 0:
            time.sleep(delay)
        rc, out, err, elapsed = run_single_query(sql_map[qname], priority=priority)
        norm = normalize_sql_output(out)
        h = hash_text(norm)
        matched = (rc == 0) and (h == ref_hashes[qname])
        rec = {
            "job_id": job_id,
            "query": qname,
            "priority": priority,
            "rc": rc,
            "elapsed_sec": round(elapsed, 3),
            "rows": len(norm.splitlines()),
            "hash": h,
            "expected_hash": ref_hashes[qname],
            "sql_match": matched,
            "stderr": err.strip()[:500] if err else "",
        }
        with results_lock:
            results.append(rec)
            status = "OK" if matched else ("ERR" if rc != 0 else "MISMATCH")
            prio_lbl = "HP" if priority > 0 else "LP"
            print(
                f"  [{status:8s}] {job_id:6s} ({prio_lbl}, {qname}): {elapsed:6.2f}s | rows={rec['rows']:4d}",
                flush=True,
            )

    threads: List[threading.Thread] = []
    for idx, qname in enumerate(LOW_JOBS):
        threads.append(threading.Thread(target=worker_fn, args=(f"lp-{idx+1}", qname, 0, True, 0.0), daemon=True))
    for idx, qname in enumerate(HIGH_JOBS):
        delay = HIGH_DELAY_SEC + idx * HIGH_STAGGER_SEC
        threads.append(threading.Thread(target=worker_fn, args=(f"hp-{idx+1}", qname, 1, False, delay), daemon=True))

    for t in threads:
        t.start()
    for t in threads:
        t.join(timeout=TIMEOUT + 30)

    stress_wall_sec = round(time.monotonic() - t_stress_start, 3)

    time.sleep(1.0)
    full_logs = get_container_logs()
    (RESULTS_DIR / "container.log").write_text("\n".join(full_logs) + "\n", encoding="utf-8")
    stress_logs = full_logs[pre_stress_logs:]
    post_restarts = get_restart_count()

    qvm_stats = parse_qvm_logs(stress_logs)
    total_jobs = len(LOW_JOBS) + len(HIGH_JOBS)
    completed_ok = sum(1 for r in results if r["rc"] == 0)
    sql_mismatches = sum(1 for r in results if not r["sql_match"])
    db_restarts = max(0, post_restarts - pre_restarts) + qvm_stats["coord_restarts_during_window"]

    lp_latencies = [r["elapsed_sec"] for r in results if r["priority"] == 0 and r["rc"] == 0]
    hp_latencies = [r["elapsed_sec"] for r in results if r["priority"] > 0 and r["rc"] == 0]

    # Phase 4: Functional assertions
    assertions = [
        ("all_queries_completed", completed_ok == total_jobs, f"{completed_ok}/{total_jobs}"),
        ("zero_sql_mismatches", sql_mismatches == 0, f"mismatches={sql_mismatches}"),
        ("qvm_queries_registered", qvm_stats["registered_count"] > 0, f"registered={qvm_stats['registered_count']}"),
        ("qvm_pause_occurred", qvm_stats["total_pause_events"] > 0, f"pauses={qvm_stats['total_pause_events']}"),
        ("qvm_swap_out_nonzero", qvm_stats["swap_out_bytes"] > 0, f"swap_out_bytes={qvm_stats['swap_out_bytes']}"),
        (
            "qvm_swap_in_matches_out",
            qvm_stats["swap_in_bytes"] == qvm_stats["swap_out_bytes"] and qvm_stats["swap_in_bytes"] > 0,
            f"swap_in_bytes={qvm_stats['swap_in_bytes']} vs swap_out_bytes={qvm_stats['swap_out_bytes']}",
        ),
        (
            "zero_unmatched_pauses",
            qvm_stats["unmatched_registrations"] == 0,
            f"unmatched={qvm_stats['unmatched_registrations']}",
        ),
        (
            "zero_high_priority_victims",
            qvm_stats["high_priority_victims"] == 0,
            f"hp_victims={qvm_stats['high_priority_victims']}",
        ),
        (
            "zero_oom_or_errors",
            len(qvm_stats["error_or_oom_lines"]) == 0,
            f"errors={len(qvm_stats['error_or_oom_lines'])}",
        ),
        ("zero_db_restarts", db_restarts == 0, f"restarts={db_restarts}"),
    ]

    all_passed = all(ok for _, ok, _ in assertions)

    summary = {
        "scale_factor": 1,
        "low_concurrency": len(LOW_JOBS),
        "high_concurrency": len(HIGH_JOBS),
        "stress_wall_sec": stress_wall_sec,
        "total_queries": total_jobs,
        "completed_queries": completed_ok,
        "sql_mismatches": sql_mismatches,
        "low_priority_latency_sec": {
            "count": len(lp_latencies),
            "min": min(lp_latencies) if lp_latencies else None,
            "max": max(lp_latencies) if lp_latencies else None,
            "avg": round(sum(lp_latencies) / len(lp_latencies), 3) if lp_latencies else None,
        },
        "high_priority_latency_sec": {
            "count": len(hp_latencies),
            "min": min(hp_latencies) if hp_latencies else None,
            "max": max(hp_latencies) if hp_latencies else None,
            "avg": round(sum(hp_latencies) / len(hp_latencies), 3) if hp_latencies else None,
        },
        "qvm_stats": {k: v for k, v in qvm_stats.items() if k != "unregistered_details"},
        "db_restarts": db_restarts,
        "assertions": [{"name": n, "passed": ok, "detail": d} for n, ok, d in assertions],
        "overall_pass": all_passed,
        "query_results": sorted(results, key=lambda x: x["job_id"]),
    }
    (RESULTS_DIR / "functional_summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")

    print("\n=== Phase 4: Functional Evaluation Summary ===")
    print("  TPC-H scale factor:    1")
    print(f"  Concurrency:           {len(LOW_JOBS)} LP + {len(HIGH_JOBS)} HP")
    print(f"  Wall time:             {stress_wall_sec:.2f}s")
    print(f"  Completed queries:     {completed_ok}/{total_jobs}")
    print(f"  SQL result mismatches: {sql_mismatches}")
    print(f"  QVM pause events:      {qvm_stats['total_pause_events']} (across {qvm_stats['paused_low_priority_queries']} LP queries)")
    print(f"  QVM swap-out:          {qvm_stats['swap_out_bytes'] / (1024*1024):.2f} MiB ({qvm_stats['swap_out_chunks']} chunks, contexts={qvm_stats['swap_out_contexts']})")
    print(f"  QVM swap-in:           {qvm_stats['swap_in_bytes'] / (1024*1024):.2f} MiB ({qvm_stats['swap_in_ops']} ops)")
    print(f"  High-priority victims: {qvm_stats['high_priority_victims']}")
    if hp_latencies and lp_latencies:
        print(f"  HP avg latency:        {sum(hp_latencies)/len(hp_latencies):.2f}s  |  LP avg latency: {sum(lp_latencies)/len(lp_latencies):.2f}s")
    print(f"  DB errors/restarts:    {len(qvm_stats['error_or_oom_lines'])} errors, {db_restarts} restarts")
    print("")
    for name, ok, detail in assertions:
        tag = "PASS" if ok else "FAIL"
        print(f"  [{tag}] {name}: {detail}")

    if not all_passed:
        if qvm_stats["error_or_oom_lines"]:
            print("\n--- Detected Error/OOM Log Lines ---", file=sys.stderr)
            for l in qvm_stats["error_or_oom_lines"][:20]:
                print(" ", l, file=sys.stderr)
        print("\nFUNCTIONAL EVALUATION: FAIL")
        return 1

    print(f"\nSummary saved to: {RESULTS_DIR / 'functional_summary.json'}")
    print("FUNCTIONAL EVALUATION: PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
