"""批量基准：对 samples/ 里每个片子用脚本模式跑 Flux.exe 若干次，汇总成 Markdown 表格。

    python tools/gen_samples.py        # 先生成测试片
    python tools/bench.py              # 默认每片 3 次，结果写到 bench-out/report.md 并打印
    python tools/bench.py -n 5 h264    # 只跑文件名包含 h264 的片子，每片 5 次

每次运行的脚本：播 1.5 秒 → 快速从 10% 拖到 90%（2 秒）→ 停住 300ms → 松手 → 播 1 秒
→ 慢速拖动（0.6 媒体秒 / 秒，2 秒）→ 停住 200ms → 松手 → 播 1.5 秒 → 退出。
各项取多次运行的中位数；延迟类指标本身是一次运行内的 p50 / p95。
"""

import argparse
import os
import re
import statistics
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE = os.path.join(ROOT, "build", "release", "Flux.exe")
SAMPLES = os.path.join(ROOT, "samples")
OUT = os.path.join(ROOT, "bench-out")

SCRIPT = ("wait:1500;scrub:0.1-0.9,2000;hold:300;release;wait:1000;"
          "scrub:0.50-0.49,2000;hold:200;release;wait:1500;quit")

STAT = re.compile(r"METRIC (\S+)\s+n=(\d+)(?:\s+p50=\s*([\d.]+)\s+p95=\s*([\d.]+)\s+max=\s*([\d.]+))?")
SCALAR = re.compile(r"METRIC (\S+)\s+([\d.]+)\s*$")
TEXT = re.compile(r"METRIC (video|gpu_mem_mb)\s+(.*)$")


def run_once(path):
    r = subprocess.run([EXE, path, "--script", SCRIPT], capture_output=True, text=True, encoding="utf-8",
                       errors="replace", timeout=120)
    m = {}
    for line in r.stdout.splitlines():
        if (s := STAT.match(line)) and s.group(3):
            m[s.group(1)] = (float(s.group(3)), float(s.group(4)), int(s.group(2)))
        elif s:
            m[s.group(1)] = None
        elif t := TEXT.match(line):
            m[t.group(1)] = t.group(2).strip()
        elif c := SCALAR.match(line):
            m[c.group(1)] = float(c.group(2))
    return m


def med(runs, key, idx=None):
    vals = []
    for m in runs:
        v = m.get(key)
        if v is None:
            continue
        vals.append(v[idx] if idx is not None else v)
    return statistics.median(vals) if vals else None


def fmt(v, digits=0):
    return "–" if v is None else f"{v:.{digits}f}"


def main():
    sys.stdout.reconfigure(encoding="utf-8")
    ap = argparse.ArgumentParser()
    ap.add_argument("-n", type=int, default=3)
    ap.add_argument("filter", nargs="?", default="")
    a = ap.parse_args()
    if not os.path.exists(EXE):
        sys.exit("build/release/Flux.exe not found; run ./build.sh first")
    files = sorted(f for f in os.listdir(SAMPLES) if a.filter in f) if os.path.isdir(SAMPLES) else []
    if not files:
        sys.exit("no samples; run python tools/gen_samples.py first")

    rows = []
    for f in files:
        runs = []
        for i in range(a.n):
            print(f"{f} run {i + 1}/{a.n}", flush=True)
            runs.append(run_once(os.path.join(SAMPLES, f)))
        rows.append((f, runs))

    lines = [
        "| 片子 | 解码 | 窗口 ms | 首帧 ms | UI 延迟 p50/p95 | 关键帧预览 p50/p95 | 缓存命中 p50 | 精确帧 p50/p95 | 松手→首帧 p50 | 丢帧 | 过期帧 | 换帧间隔 p95 | 私有内存 MB |",
        "|---|---|---|---|---|---|---|---|---|---|---|---|---|",
    ]
    for f, runs in rows:
        video = next((m["video"] for m in runs if "video" in m), "")
        dec = "hw" if "decode=hw" in video else ("sw" if "decode=sw" in video else "?")
        lines.append("| " + " | ".join([
            f, dec,
            fmt(med(runs, "window_shown_ms")),
            fmt(med(runs, "first_frame_ms")),
            f"{fmt(med(runs, 'ui_latency_ms', 0), 1)} / {fmt(med(runs, 'ui_latency_ms', 1), 1)}",
            f"{fmt(med(runs, 'scrub_key_ms', 0), 1)} / {fmt(med(runs, 'scrub_key_ms', 1), 1)}",
            fmt(med(runs, "scrub_cached_ms", 0), 1),
            f"{fmt(med(runs, 'scrub_precise_ms', 0), 1)} / {fmt(med(runs, 'scrub_precise_ms', 1), 1)}",
            fmt(med(runs, "release_seek_ms", 0), 1),
            fmt(med(runs, "dropped_frames")),
            fmt(med(runs, "stale_frames")),
            fmt(med(runs, "present_gap_ms", 1), 1),
            fmt(med(runs, "private_bytes_mb")),
        ]) + " |")
    report = "\n".join(lines)
    os.makedirs(OUT, exist_ok=True)
    with open(os.path.join(OUT, "report.md"), "w", encoding="utf-8") as fp:
        fp.write(report + "\n")
    print()
    print(report)


if __name__ == "__main__":
    main()
