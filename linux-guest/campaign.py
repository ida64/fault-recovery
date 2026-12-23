#!/usr/bin/env python3
"""Runs many seeded crash trials, each in a fresh VM, and logs what became of them.

Writes to the output directory:
  results.csv   one row per trial: outcome, dirty pages, times, and the command to replay it
  effects.csv   what each crashed window did that rollback cannot undo
  pages.csv     who wrote each page in the crashed window (0, 1: vCPU; D: a device)
  logs/         console output of every trial
"""
import argparse
import collections
import concurrent.futures
import csv
import json
import os
import random
import re
import shlex
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.abspath(__file__))
CONFIGS = {
    "base": [],
    "irqs": ["--irqs"],
    "smp": ["--smp"],
    "disk": ["--disk"],
    "net": ["--net"],
    "smp+irqs": ["--smp", "--irqs"],
    "smp+disk": ["--smp", "--disk"],
    "smp+net": ["--smp", "--net"],
    "all": ["--irqs", "--smp", "--disk", "--net"],
}
# invalid: the trial ended before its crash, so it says nothing about recovery.
OUTCOMES = ["recovered", "silently corrupted", "crashed", "hung", "invalid"]
FIXES = {
    "both": [],
    "rewind": ["--no-hold"],
    "hold": ["--no-rewind"],
    "none": ["--no-rewind", "--no-hold"],
}
OPS = ["null deref", "mutex held", "half list", "unpublished", "corruption"]
COLUMNS = [
    "config", "seed", "outcome", "detail", "op", "crash_step", "handler_steps", "crash_pc",
    "lost_updates", "dirty_pages", "shared_pages", "snapshot_us", "window_us", "commit_us",
    "commit_pages", "rollback_us", "snapshot_pause_us", "rollback_pause_us", "irqs_cpu0",
    "irqs_cpu1", "disk_writes", "packets_out", "mmio", "console_bytes", "command",
]


def run_trial(args, config, seed):
    name = f"{config}-{seed}"
    record = os.path.join(args.out, "logs", name + ".json")
    command = [
        "build/vmm", "--ram", "128", "--timeout", str(args.timeout), "--seed", str(seed),
        *CONFIGS[config], *FIXES[args.fixes], *(["--track"] if args.track else []),
        *(["--builtin-bug"] if args.builtin_bug else []),
        *(["--no-crash"] if args.no_crash else []),
    ]
    tail = ["build/release/Image", "build/release/initrd.cpio", "console=ttyAMA0 quiet panic=-1"]
    log_path = os.path.join(args.out, "logs", name + ".log")
    with open(log_path, "wb") as log:
        subprocess.run(command + ["--record", record] + tail, cwd=ROOT, stdout=log,
                       stderr=subprocess.STDOUT)
    try:
        with open(record) as f:
            result = json.loads(f.read())
        os.remove(record)
    except (OSError, ValueError) as e:
        sys.exit(f"{name}: the VMM left no usable result ({e}); see its log in {args.out}")

    if result["detail"] == "guest rebooted":
        with open(log_path, errors="replace") as log:
            panic = re.search(r"Kernel panic - not syncing: (.*)", log.read())
        if panic:
            result["detail"] = "panic: " + panic[1].strip()
    # The step is spelled out because the handler's length can differ in a replay.
    if result["crash_step"] and not args.builtin_bug:
        command += ["--crash-step", str(result["crash_step"])]
    result.update(config=config, seed=seed, op=OPS[result["op"]],
                  command=shlex.join(command + tail))
    kinds = collections.Counter(e["kind"] for e in result.setdefault("effects", []))
    result.update(disk_writes=kinds["disk_write"], packets_out=kinds["packet_out"],
                  mmio=kinds["mmio_read"] + kinds["mmio_write"])
    return result


def write_csv(path, columns, rows):
    with open(path, "w", newline="") as f:
        writer = csv.DictWriter(f, columns, extrasaction="ignore")
        writer.writeheader()
        writer.writerows(rows)


def median(results, key):
    values = [r[key] for r in results if r.get(key) is not None]
    return f"{statistics.median(values):.0f}" if values else "-"


def summarize(args, results):
    print(f"\n{'config':10}" + "".join(f"{o:>20}" for o in OUTCOMES)
          + f"{'dirty':>8}{'shared':>8}{'snap us':>9}{'commit us':>11}{'rollbk us':>11}")
    for config in args.configs:
        mine = [r for r in results if r["config"] == config]
        counts = collections.Counter(r["outcome"] for r in mine)
        print(f"{config:10}" + "".join(f"{counts[o]:>20}" for o in OUTCOMES)
              + f"{median(mine, 'dirty_pages'):>8}{median(mine, 'shared_pages'):>8}"
              + f"{median(mine, 'snapshot_us'):>9}{median(mine, 'commit_us'):>11}"
              + f"{median(mine, 'rollback_us'):>11}")
    print("(page counts and times are medians)")

    print("\nwhat went wrong:")
    reasons = collections.Counter(
        (r["config"], r["outcome"], r["detail"]) for r in results if r["outcome"] != "recovered")
    for (config, outcome, detail), n in sorted(reasons.items(), key=lambda x: (x[0][0], -x[1])):
        print(f"  {config:10}{n:4} x {outcome}: {detail}")
    if not reasons:
        print("  nothing")


def main():
    p = argparse.ArgumentParser(description=__doc__,
                                formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--trials", type=int, default=20, help="per configuration (default 20)")
    p.add_argument("--configs", nargs="+", default=list(CONFIGS), choices=CONFIGS)
    p.add_argument("--seed", type=int, help="first seed; trials use seed, seed+1, ...")
    p.add_argument("--jobs", type=int, default=4, help="VMs at once (default 4)")
    p.add_argument("--timeout", type=int, default=10, help="seconds before a trial is hung")
    p.add_argument("--fixes", default="both", choices=FIXES,
                   help="rewind: roll back every vCPU; hold: keep I/O until commit (default both)")
    p.add_argument("--track", action="store_true", help="find pages written by both vCPUs")
    p.add_argument("--builtin-bug", action="store_true",
                   help="crash at each operation's own bug, not at a random instruction")
    p.add_argument("--no-crash", action="store_true",
                   help="control: same load and window, but nothing crashes")
    p.add_argument("--out", default=os.path.join(ROOT, "build", "campaign"))
    args = p.parse_args()
    if args.seed is None:
        args.seed = random.randrange(1 << 31)
    os.makedirs(os.path.join(args.out, "logs"), exist_ok=True)
    print(f"seed {args.seed}, {args.trials} trials x {len(args.configs)} configurations, "
          f"results in {args.out}")

    work = [(c, args.seed + i) for c in args.configs for i in range(args.trials)]
    with concurrent.futures.ThreadPoolExecutor(args.jobs) as pool:
        results = list(pool.map(lambda w: run_trial(args, *w), work))

    write_csv(os.path.join(args.out, "results.csv"), COLUMNS, results)
    write_csv(os.path.join(args.out, "effects.csv"),
              ["config", "seed", "us", "cpu", "kind", "detail"],
              [dict(e, config=r["config"], seed=r["seed"]) for r in results for e in r["effects"]])
    write_csv(os.path.join(args.out, "pages.csv"), ["config", "seed", "ipa", "writers"],
              [dict(e, config=r["config"], seed=r["seed"]) for r in results
               for e in r.get("pages", [])])
    summarize(args, results)


if __name__ == "__main__":
    main()
