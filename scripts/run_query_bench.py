#!/usr/bin/env python3
"""Run the query benchmark matrix, keeping generated data and logs under /tmp."""

import argparse
import hashlib
import json
import os
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from datetime import datetime, timezone
from pathlib import Path


ROOT = Path(__file__).resolve().parent.parent
REPORTER = ROOT / "scripts" / "report_query_bench_predicates.py"
ENGINES = ("iaa_filter", "iaa_fuse", "cpu_filter", "cpu_fuse")
SELECTIVITIES = ("0.10", "0.30", "0.50", "0.70")
TS_OPS = ("lt", "gt", "range", "not-range")
FILES = ("t32.bin", "ver.bin", "t32.defl", "t32.defl.idx", "wide.bin")


def predicates_for_size(qtypes, operators, size_index):
    predicates = [(qtype, SELECTIVITIES[(TS_OPS.index(op) + size_index) % len(SELECTIVITIES)], op)
                  for qtype in qtypes if qtype != "ver" for op in operators]
    if "ver" in qtypes:
        predicates.append(("ver", SELECTIVITIES[0], "none"))
    return predicates


def active_query_runners():
    script = (ROOT / "scripts" / "run_query_bench.py").resolve()
    active = []
    for process in Path("/proc").iterdir():
        if not process.name.isdigit() or int(process.name) == os.getpid():
            continue
        try:
            args = (process / "cmdline").read_bytes().split(b"\0")
            for arg in args:
                path = Path(os.fsdecode(arg))
                if path.name != script.name:
                    continue
                if not path.is_absolute():
                    path = (process / "cwd").resolve() / path
                if path.resolve() == script:
                    active.append(int(process.name))
                    break
        except (OSError, ValueError):
            continue
    return sorted(active)


def cpu_list(text):
    result = set()
    for part in text.strip().split(","):
        bounds = part.split("-")
        first, last = int(bounds[0]), int(bounds[-1])
        result.update(range(first, last + 1))
    return result


def physical_cpus(node):
    allowed = set(os.sched_getaffinity(0))
    node_file = Path(f"/sys/devices/system/node/node{node}/cpulist")
    if not node_file.exists():
        raise RuntimeError(f"NUMA node {node} does not exist")
    allowed &= cpu_list(node_file.read_text())
    seen = set()
    selected = []
    for cpu in sorted(allowed):
        topology = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology")
        try:
            core = (int((topology / "physical_package_id").read_text()),
                    int((topology / "core_id").read_text()))
        except OSError:
            core = (0, cpu)
        if core not in seen:
            seen.add(core)
            selected.append(cpu)
    return selected


def iaa_devices():
    devices = []
    for path in sorted(Path("/sys/bus/dsa/devices").glob("iax[0-9]*")):
        info = {"device": path.name}
        for attribute in ("state", "numa_node"):
            try:
                info[attribute] = (path / attribute).read_text().strip()
            except OSError:
                info[attribute] = "unknown"
        queues = []
        for queue in sorted(path.glob("wq*")):
            item = {"name": queue.name}
            for attribute in ("state", "type", "mode", "size"):
                try:
                    item[attribute] = (queue / attribute).read_text().strip()
                except OSError:
                    item[attribute] = "unknown"
            queues.append(item)
        info["queues"] = queues
        devices.append(info)
    return devices


def run_command(command, env, cpus, node, no_numa, log):
    if not no_numa:
        command = ["numactl", f"--physcpubind={','.join(map(str, cpus))}",
                   f"--membind={node}", *command]
        affinity = None
    else:
        affinity = lambda: os.sched_setaffinity(0, cpus)
    started = time.monotonic()
    with log.open("a", encoding="utf-8") as output:
        output.write(f"\n$ {json.dumps(command, ensure_ascii=False)}\n")
        output.flush()
        result = subprocess.run(command, env=env, stdout=subprocess.PIPE,
                                stderr=output, text=True, preexec_fn=affinity)
        output.write(f"exit={result.returncode} wall_s={time.monotonic() - started:.3f}\n")
    if result.returncode:
        raise RuntimeError(f"command failed with exit {result.returncode}; see {log}")
    try:
        return json.loads(result.stdout)
    except json.JSONDecodeError as error:
        raise RuntimeError(f"invalid JSON from {command[-1]}: {result.stdout[:300]}") from error


def parse_args():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dataset", type=Path, help="reuse an existing prepared dataset, read-only")
    parser.add_argument("--work-dir", type=Path, help="new working directory below /tmp")
    parser.add_argument("--report", type=Path, help="new report path (must not already exist)")
    parser.add_argument("--rows", type=int, nargs="+", default=[100_000_000, 1_000_000_000, 3_000_000_000, 10_000_000_000])
    parser.add_argument("--engines", nargs="+", choices=ENGINES, default=list(ENGINES))
    parser.add_argument("--qtypes", nargs="+", choices=("ts", "tsver", "ver"), default=["ts", "tsver", "ver"])
    parser.add_argument("--ts-ops", nargs="+", choices=TS_OPS, default=list(TS_OPS))
    parser.add_argument("--wide-rows", type=int, default=33_554_432)
    io_options = parser.add_mutually_exclusive_group()
    io_options.add_argument("--max-io", type=int, default=8_000_000, help="maximum row reads per pass")
    io_options.add_argument("--full-io", action="store_true", help="read all matching rows")
    parser.add_argument("--node", type=int, default=0)
    parser.add_argument("--no-numa", action="store_true", help="pin CPUs without binding memory")
    parser.add_argument("--cpu-filter-threads", type=int, choices=(1,), default=1, help="single-core software baseline")
    parser.add_argument("--iaa-threads", type=int, choices=(1,), default=1, help="single CPU for each IAA run")
    parser.add_argument("--max-cores", type=int, default=0, help="maximum CPU cores for scaling (0 = all physical cores of the NUMA node)")
    parser.add_argument("--depth", type=int, default=16)
    parser.add_argument("--seconds", type=int, default=0, help="minimum duration of each measurement window")
    parser.add_argument("--repeats", type=int, default=3, help="measurement windows per case")
    parser.add_argument("--no-build", action="store_true", help="use existing build/query_bench")
    args = parser.parse_args()
    if any(n < 8 for n in args.rows) or len(set(args.rows)) != len(args.rows):
        parser.error("--rows must contain distinct values >= 8")
    if len(set(args.engines)) != len(args.engines) or len(set(args.qtypes)) != len(args.qtypes) or len(set(args.ts_ops)) != len(args.ts_ops):
        parser.error("--engines, --qtypes and --ts-ops must be distinct")
    if args.wide_rows < 1 or args.max_io < 0 or args.node < 0 or not 1 <= args.depth <= 64:
        parser.error("invalid wide rows, IO limit, NUMA node, or queue depth")
    if not 0 <= args.max_cores <= 64 or args.seconds < 0 or args.repeats < 1:
        parser.error("invalid CPU count or measurement parameters")
    return args


def main():
    args = parse_args()
    running = active_query_runners()
    if running:
        print(f"error: query benchmark already running (PID {', '.join(map(str, running))}); wait for it to finish", file=sys.stderr)
        return 1
    binary = ROOT / "build" / "query_bench"
    if args.work_dir:
        work = args.work_dir.resolve()
        tmp = Path("/tmp").resolve()
        if not work.is_relative_to(tmp) or work == tmp:
            print("error: --work-dir must be a new directory below /tmp", file=sys.stderr)
            return 1
        try:
            work.mkdir()
        except OSError as error:
            print(f"error: cannot create work directory: {error}", file=sys.stderr)
            return 1
    else:
        work = Path(tempfile.mkdtemp(prefix="iaa-query-bench-", dir="/tmp"))
    dataset = args.dataset.resolve() if args.dataset else work / "dataset"
    results = work / "results.jsonl"
    scaling = work / "core_scaling.jsonl"
    log = work / "run.log"
    meta_path = work / "metadata.json"
    report_path = args.report.resolve() if args.report else ROOT / f"query_bench_report_{work.name}.md"
    print(f"临时目录: {work}\n报告: {report_path}", flush=True)
    config = vars(args).copy()
    config["dataset"] = str(args.dataset) if args.dataset else None
    config["work_dir"] = str(work)
    config["report"] = str(report_path)
    config["effective_max_io"] = max(args.rows) if args.full_io else args.max_io
    metadata = {"hostname": platform.node(), "platform": platform.platform(), "dataset": str(dataset),
                "config": config, "started_utc": datetime.now(timezone.utc).isoformat(), "status": "starting",
                "measurement_contract": "query_bench_current"}

    def save_metadata():
        meta_path.write_text(json.dumps(metadata, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")

    def generate_report():
        command = [sys.executable, str(REPORTER), str(results), "--metadata", str(meta_path),
                   "--output", str(report_path)]
        if scaling.exists() and scaling.stat().st_size:
            command.extend(["--scaling", str(scaling)])
        subprocess.run(command, check=True)

    try:
        if report_path.exists() or not report_path.parent.is_dir():
            raise RuntimeError(f"report already exists or its directory does not exist: {report_path}")
        if not args.no_numa and not shutil.which("numactl"):
            raise RuntimeError("numactl is required; use --no-numa to run without memory binding")
        cores = physical_cpus(args.node)
        if not cores:
            raise RuntimeError(f"node {args.node} has no available physical cores")
        if not args.no_build:
            subprocess.run(["cmake", "--build", str(ROOT / "build"), "--target", "query_bench", "-j"], check=True)
        if not binary.is_file() or not os.access(binary, os.X_OK):
            raise RuntimeError(f"query_bench is not executable: {binary}")
        metadata["binary_sha256"] = hashlib.sha256(binary.read_bytes()).hexdigest()
        metadata["source_sha256"] = hashlib.sha256((ROOT / "src" / "query_bench.cc").read_bytes()).hexdigest()
        metadata["iaa_devices"] = iaa_devices()
        metadata["available_physical_cpus"] = cores
        metadata["cpu_masks"] = {"iaa": cores[:1], "cpu_filter": cores[:1], "cpu_fuse": cores[:1]}
        metadata["scaling_max_cores"] = len(cores) if args.max_cores == 0 else min(args.max_cores, len(cores))
        metadata["scaling_metric"] = "e2e_ms"
        metadata["memory_policy"] = "inherited" if args.no_numa else f"membind:{args.node}"
        try:
            metadata["cpu_model"] = next(line.split(":", 1)[1].strip() for line in Path("/proc/cpuinfo").read_text().splitlines() if line.startswith("model name"))
        except (OSError, StopIteration):
            metadata["cpu_model"] = "unknown"
        env = os.environ.copy()
        env.pop("QB_NOVERIFY", None)
        env.pop("QB_WIDE", None)
        env["QB_IAAT"] = "1"
        env["QB_MAXIO"] = str(config["effective_max_io"])
        if args.dataset:
            missing = [name for name in FILES if not (dataset / name).is_file()]
            if missing:
                raise RuntimeError(f"dataset is missing: {', '.join(missing)}")
            if (dataset / "t32.bin").stat().st_size < max(args.rows) * 4:
                raise RuntimeError("dataset is too small for the requested row counts")
            metadata["dataset_origin"] = "existing; not modified"
        else:
            estimate = int(max(args.rows) * 12.1 + args.wide_rows * 1024 + 8 * 1024 * 1024)
            free = shutil.disk_usage(work).free
            metadata["estimated_dataset_bytes"] = estimate
            metadata["tmp_free_bytes_before_prep"] = free
            if free < estimate:
                raise RuntimeError(f"insufficient /tmp space: need approximately {estimate} bytes, available {free}; use --dataset or smaller --rows")
            metadata["dataset_origin"] = "generated in /tmp"
            save_metadata()
            print(f"准备数据集: {max(args.rows):,} 行，约 {estimate / 1e9:.1f} GB", flush=True)
            prep = run_command([str(binary), "prep", str(dataset), str(max(args.rows)), str(args.wide_rows)],
                               env, cores[:1], args.node, args.no_numa, log)
            if prep.get("roundtrip_ok") is not True:
                raise RuntimeError("dataset preparation failed its round-trip check")
            metadata["prep"] = prep
        predicates_by_rows = {n: predicates_for_size(args.qtypes, args.ts_ops, index)
                              for index, n in enumerate(args.rows)}
        cases = [(n, engine, qtype, sel, op) for n in args.rows for qtype, sel, op in predicates_by_rows[n]
                 for engine in args.engines]
        metadata["expected_cases"] = len(cases)
        metadata["status"] = "running"
        save_metadata()
        results.touch(exist_ok=False)
        scaling.touch(exist_ok=False)
        matches = {}
        baselines = {}
        for index, (n, engine, qtype, sel, op) in enumerate(cases, 1):
            cpus, threads = cores[:1], 1
            print(f"[{index}/{len(cases)}] n={n} {engine} {qtype} op={op} sel={sel}", flush=True)
            record = run_command([str(binary), "run", str(dataset), str(n), engine, qtype, sel,
                                  "1048576", str(args.depth), str(threads), str(args.seconds), str(args.repeats),
                                  op if op != "none" else "lt"],
                                 env, cpus, args.node, args.no_numa, log)
            if (record.get("n"), record.get("engine"), record.get("qtype"), record.get("sel_req"), record.get("ts_op")) != (n, engine, qtype, float(sel), op):
                raise RuntimeError(f"benchmark returned a mismatched case: {record}")
            if record.get("verified") is not True:
                raise RuntimeError(f"benchmark did not verify {n} {engine} {qtype} {sel}")
            if record.get("affinity_cpus") != cpus or record.get("cpu") != threads:
                raise RuntimeError(f"unexpected CPU affinity or thread count: {record}")
            with results.open("a", encoding="utf-8") as output:
                output.write(json.dumps(record, ensure_ascii=False) + "\n")
            key = (n, qtype, sel, op)
            workload = tuple(record.get(field) for field in ("ts_low", "ts_high", "total_out", "io_reads", "io_end", "io_capped"))
            if None in workload:
                raise RuntimeError(f"benchmark omitted workload identity fields: {record}")
            if key in matches and matches[key] != workload:
                raise RuntimeError(f"cross-engine workload differs for {key}")
            matches[key] = workload
            baselines[(n, engine, qtype, sel, op)] = record
        scaling_cases = 0
        for n in args.rows:
            for qtype, sel, op in predicates_by_rows[n]:
                for cpu_engine, iaa_engine in (("cpu_filter", "iaa_filter"), ("cpu_fuse", "iaa_fuse")):
                    target = baselines.get((n, iaa_engine, qtype, sel, op))
                    baseline = baselines.get((n, cpu_engine, qtype, sel, op))
                    if not target or not baseline:
                        continue
                    for count in range(1, metadata["scaling_max_cores"] + 1):
                        if count == 1:
                            record = baseline.copy()
                        else:
                            cpus = cores[:count]
                            print(f"[scaling] n={n} {cpu_engine} {qtype} op={op} sel={sel} cores={count}", flush=True)
                            record = run_command([str(binary), "run", str(dataset), str(n), cpu_engine, qtype, sel,
                                                  "1048576", str(args.depth), str(count), str(args.seconds), str(args.repeats),
                                                  op if op != "none" else "lt"],
                                                 env, cpus, args.node, args.no_numa, log)
                            if (record.get("n"), record.get("engine"), record.get("qtype"), record.get("sel_req"), record.get("ts_op")) != (n, cpu_engine, qtype, float(sel), op):
                                raise RuntimeError(f"scaling returned a mismatched case: {record}")
                            if record.get("verified") is not True or record.get("affinity_cpus") != cpus or record.get("cpu") != count:
                                raise RuntimeError(f"scaling verification or CPU affinity failed: {record}")
                            if tuple(record.get(field) for field in ("ts_low", "ts_high", "total_out", "io_reads", "io_end", "io_capped")) != matches[(n, qtype, sel, op)]:
                                raise RuntimeError(f"scaling workload differs for {(n, qtype, sel, op)}")
                        record["target_engine"] = iaa_engine
                        record["target_e2e_ms"] = target["e2e_ms"]
                        with scaling.open("a", encoding="utf-8") as output:
                            output.write(json.dumps(record, ensure_ascii=False) + "\n")
                        scaling_cases += 1
                        if record["e2e_ms"] <= target["e2e_ms"]:
                            break
        metadata["scaling_cases"] = scaling_cases
        metadata["status"] = "complete"
        metadata["completed_cases"] = len(cases)
        metadata["finished_utc"] = datetime.now(timezone.utc).isoformat()
        save_metadata()
        generate_report()
        print(f"完成。报告: {report_path}\n原始数据和日志: {work}", flush=True)
        return 0
    except (OSError, RuntimeError, subprocess.CalledProcessError) as error:
        metadata["status"] = "failed"
        metadata["error"] = str(error)
        save_metadata()
        if results.exists() and results.stat().st_size and not report_path.exists():
            try:
                generate_report()
                print(f"已生成不完整报告: {report_path}", file=sys.stderr)
            except (OSError, subprocess.CalledProcessError) as report_error:
                print(f"生成不完整报告失败: {report_error}", file=sys.stderr)
        print(f"错误: {error}\n中间数据保留在 {work}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    sys.exit(main())