# IAA Streaming and DEFLATE Workloads

Benchmark for Intel IAA (through the QPL hardware path) against the QPL
software path on streaming scan, DEFLATE compress/decompress, and fused
decompress+filter workloads. The single entry point is
`scripts/run_iaa_workloads.sh`, which drives the `iaa_workloads` binary through
four stages:

- **stage 1 `iaa-ops`**: IAA performance of every QPL operation
  (scan / scan-eq/ne/lt/le/gt/ge/not-range, crc64, compress, decompress),
  sweeping queue depth and block size, plus 60-second steady windows.
- **stage 2 `cpu-sw`**: single-core QPL software baselines of the same
  operations (synchronous execute on one physical core).
- **stage 3 `fused`**: IAA fused decompress+filter performance across queue
  depth and block size, plus steady state.
- **stage 4 `cores`**: how many physical cores the pure-software
  decompress+filter pipeline (`split-sw`) needs to reach the single-CPU IAA
  `fused` throughput recorded by stage 3.

`$0 OUT all` runs stages 1-4 in order.

## Repository layout

```text
iaa_arrow_filter_bench/
├── CMakeLists.txt
├── README.md
├── cmake/
│   └── FindQPL.cmake
├── src/
│   └── iaa_workloads.cc
└── scripts/
    ├── build.sh
    ├── provision_iaa_device.sh
    ├── run_iaa_workloads.sh
    └── run_query_bench.py   (NUMA helper: physical_cpus, imported by stage 4)
```

## Requirements

- A Linux server with Intel IAA enabled for hardware runs
- Intel QPL development headers and library
- `libaccel-config.so.1` for hardware runs when QPL is built to load it dynamically
- zlib development package
- `numactl` for CPU/memory pinning
- CMake >= 3.20
- C++20 compiler
- Python 3 (stage orchestration, affinity verification, summaries)

### IAA provisioning

Hardware stages require a QPL-compatible IAA **userspace** work queue and
permission to open its device node (normally `/dev/iax/wq*`). An enabled
`iax*` device with only `type=kernel` queues, such as those bound to the
`crypto` driver, is not sufficient. Have the host administrator provision a
user queue for analytics on an available device; do not reconfigure a queue
already in use for crypto.

The benchmark does not configure devices. It opens the explicit QPL hardware
path, fails with a nonzero exit code if QPL cannot initialize or execute it,
and does not fall back to software. Keep CPU, memory, and the IAA work queue
on the same NUMA node for primary results.

The host-specific `scripts/provision_iaa_device.sh` disables the selected
device and reassigns its engines and work queue. It can disrupt existing
workloads; only an administrator with approval for that device should use it.
Verify permissions by running a workload as the intended user, not root.

## Build

Set `QPL_ROOT` if QPL is installed outside the default include/library paths.

```bash
export QPL_ROOT=/opt/intel/qpl
./scripts/build.sh
```

Equivalent manual build:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DQPL_ROOT="$QPL_ROOT"
cmake --build build -j
```

## Run

All IAA paths run in the asynchronous in-flight pipeline; software baselines
use synchronous QPL to model single-core CPU. IAA and software baseline
processes are pinned to one CPU selected by `CPUS_SINGLE_CORE` (default 12);
the runner verifies the reported affinity and worker count before accepting
any result. Override `CPUS_SINGLE_CORE` and `NODE` for another host.

```bash
# Everything (stages 1-4), short sweeps plus three 60-second steady windows
bash scripts/run_iaa_workloads.sh results/iaa_workloads all

# Or run one stage
bash scripts/run_iaa_workloads.sh results/iaa_workloads iaa-ops
bash scripts/run_iaa_workloads.sh results/iaa_workloads cpu-sw
bash scripts/run_iaa_workloads.sh results/iaa_workloads fused
bash scripts/run_iaa_workloads.sh results/iaa_workloads cores
```

Environment overrides:

- `NODE`, `CPUS_SINGLE_CORE` (default: first core of `CPUS`), `NO_NUMA`
- `SCAN_MIB` (raw-ops dataset), `DEFLATE_MIB` (DEFLATE/fused dataset)
- `QD_LIST`, `BLOCK_SIZES` (bytes, 32..4 MiB), `SHORT_SEC`
- `USE_STEADY`, `STEADY_SEC`, `STEADY_REPEATS`, `STEADY_QD`, `FUSED_STEADY_QD`
- `CORES_TO_TEST`, `CORES_BLOCK`, `CORES_TARGET_QD`, `CORES_SEC`

Outputs per stage live in `$OUT`: `iaa_sweep.jsonl` / `iaa_steady.jsonl`,
`cpu_sw_sweep.jsonl`, `fused_sweep.jsonl` / `fused_run_metadata.json`,
`cores_sweep.jsonl` / `cores_summary.json`, plus `*_diagnostics.log`.

The `cores` stage scans physical cores consecutively from one, stopping at the
first software `split-sw` throughput that reaches the single-core IAA `fused`
throughput. It requires a completed `fused` stage from the same binary, CPU,
NUMA policy, dataset, profile and block size. `CORES_BLOCK` (default 8192
bytes) and `CORES_TARGET_QD` (default 64) select the target point; ensure that
`BLOCK_SIZES` and `QD_LIST` include it. Results and the minimum tested core
count are saved in `cores_sweep.jsonl` and `cores_summary.json`; if the limit
is reached without matching, the minimum is `null`. `NO_NUMA=1` disables
memory binding for environments where it is unavailable; results are then not
equivalent to NUMA-local measurements.

## Metrics

`scan` reads preallocated raw blocks without combining their bitmaps. The
compressed workloads compare `split-sw` (QPL software decode then scan),
`split-hw` (two IAA operations with an intermediate buffer), and `fused`
(one IAA operation, with no host-visible decoded column). `input_gbps` is the
rate of bytes passed to the workload before any decompression; `logical_gbps`
is based on the original column size. Neither is a DRAM bandwidth counter.
The runner validates blocks before measuring and again after each measured
window. The split and fused paths also check a deliberately truncated block.
Timings cover only complete passes and may slightly exceed the requested
window. CRC64 currently checks repeatability only and reports
`verification=repeatability` and `verified=false`; it has no independent CRC
reference check.

## Benchmark discipline

For reportable results:

- use steady windows (`STEADY_SEC >= 60`, several repeats)
- pin cores and memory to the IAA-local NUMA node
- record CPU model, QPL version, kernel, IAA WQ configuration, frequency
  policy, and memory configuration
- compare both throughput and CPU consumption; IAA offload value may be larger
  than raw latency speedup
