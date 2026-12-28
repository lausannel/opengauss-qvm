# openGauss-QVM

Artifact for **QVM: Query Memory Virtualization for Analytics Databases** (ASPLOS ’27).

QVM is implemented on top of OpenGauss 5.0.2 at tag `v5.0.2-base`. View the engine diff with:

```bash
git diff --stat v5.0.2-base..HEAD -- src/
```

In the codebase, `VIRTUALMEMORY_CONTEXT` from the paper is named `HETEROGENOUS_CONTEXT`.

## Requirements

- **Platform:** Linux `x86_64`, 16–32 GB RAM, ~10 GB free disk on `ext4` or `xfs`
- **Software:** Docker, Bash, Python 3

## Quick Start

### 1. Get the Image

```bash
git clone https://github.com/lausannel/opengauss-qvm.git
cd opengauss-qvm
docker pull ghcr.io/lausannel/opengauss-qvm:ae
```

To build from source instead:

```bash
DOCKER_BUILDKIT=1 docker build --build-arg BUILD_JOBS=4 -t ghcr.io/lausannel/opengauss-qvm:ae .
```

### 2. Basic Check (~1–2 min)

Checks Docker and Direct I/O support, starts `openGauss-QVM`, loads TPC-H SF0.1, and runs sample queries to verify QVM context registration:

```bash
./artifact/check.sh
```

Expected final line: `BASIC CHECK: PASS`.

### 3. Functional Evaluation (~2–5 min)

Loads TPC-H SF1, records serial result hashes, runs 8 low-priority (`q18`, `q21`, `q09`) and 4 high-priority (`q03`, `q10`, `q12`, `q14`) concurrent queries under `max_process_memory=3GB`, and checks query results and QVM swap logs:

```bash
./artifact/run_functional.sh
```

Expected summary (saved to `artifact/results/functional_summary.json` along with `container.log`):

```text
  Completed queries:     12/12
  SQL result mismatches: 0
  QVM pause events:      6 (across 6 LP queries)
  QVM swap-out:          514.86 MiB (40 chunks, contexts=['AggContext', 'HashBatchContext', 'TupleHashTable'])
  QVM swap-in:           514.86 MiB (18 ops)
  High-priority victims: 0
  DB errors/restarts:    0 errors, 0 restarts
FUNCTIONAL EVALUATION: PASS
```

Pass criteria: all 12 queries finish without errors, OOM failures, or restarts; every query matches its serial result hash; QVM pauses low-priority queries and swaps their memory out and back in; and no high-priority query is selected as a swap victim.

Sample QVM log lines in `artifact/results/container.log`:

```text
LOG:  MemCoordinatorMain started, qvm_swap_slice 15 s, qvm_swap_chunk_size 16384 KB
LOG:  357: Swap out mmapFd[join] 142, time: 9 ms, ..., size 16777216, progress 16777216
LOG:  357: Swap in mmapFd[join] 142, time: 5 ms, ..., size 16818176
LOG:  unregister query 387, runtime 2057 ms, totalPauseTime 0 ms, totalPauseCount 0, priority 1
```

> [!NOTE]
> In `container.log`, the `mmapFd[...]` tags `join`, `agg`, `hashtable`, and `sort` correspond to `HashBatchContext`, `AggContext`, `TupleHashTable`, and `CallerTuples` in the paper.

### 4. Cleanup

```bash
./artifact/cleanup.sh
```

## License

OpenGauss 5.0.2 and QVM changes are licensed under **Mulan PSL v2** ([`License`](./License)); scripts in `artifact/` are under the **MIT License** ([`artifact/LICENSE`](./artifact/LICENSE)). Upstream OpenGauss docs remain in [`README.en.md`](./README.en.md).
