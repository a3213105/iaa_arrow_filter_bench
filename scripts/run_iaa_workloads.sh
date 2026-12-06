#!/usr/bin/env bash
# Four-stage IAA benchmark (all IAA paths run in the asynchronous in-flight
# pipeline; software baselines use synchronous QPL to model single-core CPU).
#
#   stage 1  $0 OUT iaa-ops  IAA performance of every QPL operation
#                            (scan / scan-eq/ne/lt/le/gt/ge/not-range, crc64,
#                            compress, decompress), sweeping queue depth and
#                            per-operation block size. Output:
#                              iaa_sweep.jsonl   (depth x block per op)
#                              iaa_steady.jsonl  (60s windows, scan + decompress)
#   stage 2  $0 OUT cpu-sw   Single-core QPL software (CPU) performance of the
#                            same operations (one core, sync execute).
#                            Output: cpu_sw_sweep.jsonl
#   stage 3  $0 OUT fused    IAA fused decompress+filter performance, sweeping
#                            queue depth and block size, plus steady state.
#                            Output: fused_sweep.jsonl, fused_run_metadata.json
#   stage 4  $0 OUT cores    CPU core count the pure-software decompress+filter
#                            pipeline (split-sw) needs to reach the IAA fused
#                            throughput recorded by stage 3.
#                            Output: cores_sweep.jsonl, cores_summary.json
#
#   $0 OUT all               runs stages 1-4 in order.
#
# Environment overrides:
#   NODE, CPUS_SINGLE_CORE (default: first core of CPUS), NO_NUMA
#   SCAN_MIB (raw ops dataset), DEFLATE_MIB (DEFLATE/fused dataset)
#   QD_LIST, BLOCK_SIZES (bytes, 32..4MiB), SHORT_SEC
#   USE_STEADY, STEADY_SEC, STEADY_REPEATS, STEADY_QD, FUSED_STEADY_QD
#   CORES_TO_TEST, CORES_BLOCK, CORES_TARGET_QD, CORES_SEC
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN="$ROOT/build/iaa_workloads"
OUT="${1:-$ROOT/results/iaa_workloads}"
SECTION="${2:-all}"
mkdir -p "$OUT"

NODE="${NODE:-0}"
CPUS="${CPUS:-12,13,14,15}"
IFS=, read -ra __first_core <<< "$CPUS"
CPUS_SINGLE_CORE="${CPUS_SINGLE_CORE:-${__first_core[0]}}"
NO_NUMA="${NO_NUMA:-0}"
[[ "$CPUS_SINGLE_CORE" =~ ^[0-9]+$ ]] || { echo "CPUS_SINGLE_CORE must be one CPU number" >&2; exit 1; }
memory_args=()
if [[ "$NO_NUMA" != 1 ]]; then memory_args=(--membind="$NODE"); fi
SCAN_MIB="${SCAN_MIB:-512}"
DEFLATE_MIB="${DEFLATE_MIB:-256}"
QD_LIST="${QD_LIST:-1 2 4 8 16 32 64}"
BLOCK_SIZES="${BLOCK_SIZES:-32 64 128 256 512 1024 2048 4096 8192}"
SHORT_SEC="${SHORT_SEC:-3}"
USE_STEADY="${USE_STEADY:-1}"
STEADY_SEC="${STEADY_SEC:-60}"
STEADY_REPEATS="${STEADY_REPEATS:-3}"
STEADY_QD="${STEADY_QD:-64}"
FUSED_STEADY_QD="${FUSED_STEADY_QD:-16}"
CORES_TO_TEST="${CORES_TO_TEST:-1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16}"
CORES_BLOCK="${CORES_BLOCK:-8192}"
CORES_TARGET_QD="${CORES_TARGET_QD:-64}"
CORES_SEC="${CORES_SEC:-5}"

case "$SECTION" in
  all|iaa-ops|cpu-sw|fused|cores) ;;
  *) echo "Expected all, iaa-ops, cpu-sw, fused, or cores" >&2; exit 1 ;;
esac

run() {
  local output="$1"; shift
  local result
  result=$(numactl --physcpubind="$CPUS_SINGLE_CORE" "${memory_args[@]}" "$BIN" "$@" \
    2>> "$OUT/${output%%_*}_diagnostics.log") || return 1
  python3 -c 'import json,sys; rows=[json.loads(line) for line in sys.stdin if line.strip()]; assert rows and all(row.get("workers") == 1 and row.get("affinity_cpus") == [int(sys.argv[1])] for row in rows), "expected one CPU and one worker"' "$CPUS_SINGLE_CORE" <<< "$result"
  printf '%s\n' "$result" >> "$OUT/$output.jsonl"
}

run_single_core() {
  run "$@"
}

write_fused_metadata() {
  python3 - "$OUT/fused_run_metadata.json" "$BIN" "$1" "$CPUS_SINGLE_CORE" "$NODE" "$NO_NUMA" "$DEFLATE_MIB" <<'EOF'
import hashlib, json, sys
path, binary, status, cpu, node, no_numa, size = sys.argv[1:]
with open(binary, "rb") as source:
    digest = hashlib.sha256(source.read()).hexdigest()
with open(path, "w", encoding="utf-8") as dest:
    json.dump({"status": status, "binary_sha256": digest, "cpu": int(cpu), "node": int(node),
               "no_numa": no_numa == "1", "dataset_mib": int(size)}, dest, indent=2)
    dest.write("\n")
EOF
}

# ----------------------------------------------------------- stage 1: IAA ops
if [[ "$SECTION" == all || "$SECTION" == iaa-ops ]]; then
  : > "$OUT/iaa_sweep.jsonl";  : > "$OUT/iaa_steady.jsonl"
  : > "$OUT/iaa_sweep_diagnostics.log"; : > "$OUT/iaa_steady_diagnostics.log"
  # Raw-byte operations scan the SCAN_MIB dataset directly.
  for op in scan scan-eq scan-ne scan-lt scan-le scan-gt scan-ge scan-not-range crc64 compress; do
    for block in $BLOCK_SIZES; do
      for depth in $QD_LIST; do
        run iaa_sweep "$op" random "$SCAN_MIB" "$block" "$depth" 1 0 "$SHORT_SEC" 1
      done
    done
  done
  # Decompression reads DEFLATE-produced input (smaller dataset: generation cost).
  for block in $BLOCK_SIZES; do
    for depth in $QD_LIST; do
      run iaa_sweep decompress random "$DEFLATE_MIB" "$block" "$depth" 1 0 "$SHORT_SEC" 1
    done
  done
  if [[ "$USE_STEADY" != "0" ]]; then
    run iaa_steady scan random "$SCAN_MIB" 8192 "$STEADY_QD" 1 5 "$STEADY_SEC" "$STEADY_REPEATS"
    run iaa_steady decompress clustered "$DEFLATE_MIB" 8192 "$STEADY_QD" 1 5 "$STEADY_SEC" "$STEADY_REPEATS"
  fi
fi

# ------------------------------------------------- stage 2: CPU software ops
if [[ "$SECTION" == all || "$SECTION" == cpu-sw ]]; then
  : > "$OUT/cpu_sw_sweep.jsonl"; : > "$OUT/cpu_sw_diagnostics.log"
  for op in scan scan-eq scan-ne scan-lt scan-le scan-gt scan-ge scan-not-range crc64 compress; do
    for block in $BLOCK_SIZES; do
      # The software path is synchronous; queue depth beyond 1 adds nothing.
      run_single_core cpu_sw_sweep "${op}-sw" random "$SCAN_MIB" "$block" 1 1 0 "$SHORT_SEC" 1
    done
  done
  for block in $BLOCK_SIZES; do
    run_single_core cpu_sw_sweep decompress-sw random "$DEFLATE_MIB" "$block" 1 1 0 "$SHORT_SEC" 1
  done
fi

# ------------------------------------------- stage 3: fused decompress+filter
if [[ "$SECTION" == all || "$SECTION" == fused ]]; then
  : > "$OUT/fused_sweep.jsonl"; : > "$OUT/fused_sweep_diagnostics.log"
  write_fused_metadata running
  for profile in random clustered; do
    for block in $BLOCK_SIZES; do
      for depth in $QD_LIST; do
        run fused_sweep fused "$profile" "$DEFLATE_MIB" "$block" "$depth" 1 0 "$SHORT_SEC" 1
      done
    done
  done
  if [[ "$USE_STEADY" != "0" ]]; then
    run fused_sweep fused clustered "$DEFLATE_MIB" 8192 "$FUSED_STEADY_QD" 1 5 "$STEADY_SEC" "$STEADY_REPEATS"
  fi
  write_fused_metadata complete
fi

# --------------------------------- stage 4: CPU cores needed to match IAA fused
if [[ "$SECTION" == all || "$SECTION" == cores ]]; then
  [[ -s "$OUT/fused_sweep.jsonl" ]] || { echo "run fused stage first" >&2; exit 1; }
  python3 - "$OUT/fused_run_metadata.json" "$BIN" "$CPUS_SINGLE_CORE" "$NODE" "$NO_NUMA" "$DEFLATE_MIB" <<'EOF'
import hashlib, json, sys
path, binary, cpu, node, no_numa, size = sys.argv[1:]
with open(path, encoding="utf-8") as source:
    meta = json.load(source)
with open(binary, "rb") as source:
    digest = hashlib.sha256(source.read()).hexdigest()
expected = {"status": "complete", "binary_sha256": digest, "cpu": int(cpu), "node": int(node),
            "no_numa": no_numa == "1", "dataset_mib": int(size)}
if meta != expected:
    raise SystemExit("IAA fused metadata differs from scaling settings; rerun fused stage")
EOF
  target=$(python3 - "$OUT/fused_sweep.jsonl" "$DEFLATE_MIB" "$CORES_BLOCK" "$CORES_TARGET_QD" "$CPUS_SINGLE_CORE" <<'EOF'
import json, statistics, sys
path, size, block, depth, cpu = sys.argv[1:]
rows = [json.loads(line) for line in open(path, encoding="utf-8") if line.strip()]
matched = [row["logical_gbps"] for row in rows if row.get("mode") == "fused"
           and row.get("profile") == "clustered" and row.get("verified") is True
           and row.get("dataset_bytes") == int(size) * 1024 * 1024 + 4
           and row.get("block_bytes") == int(block) and row.get("depth") == int(depth)
           and row.get("workers") == 1 and row.get("affinity_cpus") == [int(cpu)]]
if not matched:
    raise SystemExit("no verified single-CPU IAA target for the same dataset, block size and depth")
print(statistics.median(matched))
EOF
  )
  cpu_list=$(python3 - "$ROOT/scripts" "$NODE" "$CPUS_SINGLE_CORE" <<'EOF'
import sys
sys.path.insert(0, sys.argv[1])
from run_query_bench import physical_cpus
cores = physical_cpus(int(sys.argv[2]))
first = int(sys.argv[3])
if first not in cores:
    raise SystemExit("CPUS_SINGLE_CORE is not an available physical core on the selected node")
print(",".join(map(str, [first] + [core for core in cores if core != first])))
EOF
  )
  IFS=, read -ra physical_cores <<< "$cpu_list"
  previous=0
  for cores in $CORES_TO_TEST; do
    [[ "$cores" =~ ^[0-9]+$ && "$cores" -eq "$((previous + 1))" && "$cores" -le 64 ]] || {
      echo "CORES_TO_TEST must contain consecutive core counts starting at 1" >&2; exit 1;
    }
    previous="$cores"
  done
  [[ "$previous" -gt 0 ]] || { echo "CORES_TO_TEST must not be empty" >&2; exit 1; }
  echo "stage 4: target logical_gbps=$target, block=$CORES_BLOCK, IAA CPU=$CPUS_SINGLE_CORE" >&2
  : > "$OUT/cores_sweep.jsonl"; : > "$OUT/cores_diagnostics.log"
  for cores in $CORES_TO_TEST; do
    if (( cores > ${#physical_cores[@]} )); then
      echo "stage 4: only ${#physical_cores[@]} physical cores available on node $NODE" >&2
      break
    fi
    cpus=""; for ((i=0; i<cores; ++i)); do cpus="$cpus${physical_cores[i]},"; done
    cpus="${cpus%,}"
    numactl --physcpubind="$cpus" "${memory_args[@]}" "$BIN" \
      split-sw clustered "$DEFLATE_MIB" "$CORES_BLOCK" 1 "$cores" 2 "$CORES_SEC" 1 \
      >> "$OUT/cores_sweep.jsonl" 2>> "$OUT/cores_diagnostics.log"
    echo "stage 4: cores=$cores pinned to $cpus" >&2
    if python3 - "$OUT/cores_sweep.jsonl" "$target" "$cores" <<'EOF'
import json, sys
with open(sys.argv[1], encoding="utf-8") as source:
    rows = [json.loads(line) for line in source if line.strip()]
row = rows[-1]
if row.get("verified") is not True or row.get("workers") != int(sys.argv[3]) or len(row.get("affinity_cpus", [])) != int(sys.argv[3]):
    raise SystemExit("invalid software scaling result")
raise SystemExit(0 if row["logical_gbps"] >= float(sys.argv[2]) else 1)
EOF
    then break; fi
  done
  python3 - "$OUT/cores_sweep.jsonl" "$OUT/cores_summary.json" "$target" "$DEFLATE_MIB" "$CORES_BLOCK" "$CORES_TARGET_QD" "$CPUS_SINGLE_CORE" <<'EOF'
import json, sys
source, output, target, size, block, depth, cpu = sys.argv[1:]
with open(source, encoding="utf-8") as stream:
    rows = [json.loads(line) for line in stream if line.strip()]
if not rows:
    raise SystemExit("no software scaling results")
counts = [row["workers"] for row in rows]
if counts != list(range(1, len(counts) + 1)):
    raise SystemExit("software core counts are not consecutive")
for row in rows:
    if row.get("verified") is not True or row.get("mode") != "split-sw" or row.get("profile") != "clustered" \
            or row.get("block_bytes") != int(block) or row.get("dataset_bytes") != int(size) * 1024 * 1024 + 4 \
            or len(row.get("affinity_cpus", [])) != row["workers"]:
        raise SystemExit("software workload or CPU affinity does not match")
reached = [row["workers"] for row in rows if row["logical_gbps"] >= float(target)]
summary = {"metric": "logical_gbps", "iaa_cpu": int(cpu), "iaa_depth": int(depth),
           "dataset_bytes": int(size) * 1024 * 1024 + 4, "block_bytes": int(block),
           "iaa_target_gbps": float(target), "tested_core_counts": counts,
           "minimum_matching_cores": min(reached) if reached else None,
           "results": [{"cores": row["workers"], "logical_gbps": row["logical_gbps"],
                        "affinity_cpus": row["affinity_cpus"]} for row in rows]}
with open(output, "w", encoding="utf-8") as dest:
    json.dump(summary, dest, indent=2)
    dest.write("\n")
print(json.dumps(summary))
EOF
fi

echo "stage(s) '$SECTION' complete -> $OUT" >&2
