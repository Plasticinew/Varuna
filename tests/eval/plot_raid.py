#!/usr/bin/env python3
"""Submission-style figures for the multi-trial R-AID evaluation.

Every plotted point is the median of independent trials. The error bar is
the interquartile range of those trials. Dots are the trials themselves.
A per-trial P50 is computed inside that trial first, so one slow operation
does not move the point. Paired overhead uses trials that ran native and
R-AID back to back.

    python3 tests/eval/plot_raid.py
"""

from __future__ import annotations

import csv
from pathlib import Path

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

EVAL = Path(__file__).resolve().parent
ROOT = EVAL.parent
MULTI = EVAL / "results" / "multi"
HERD = ROOT / "herd_rpc" / "perf"
OUT = EVAL / "figures"
SUMMARY = MULTI / "summary.txt"

NATIVE = "#0072B2"
RAID = "#D55E00"
BLIND = "#009E73"
SLOW = "#56B4E9"
INK = "#222222"
GRID = "#E5E5E5"

NOTES = []
AGG = []


def read_csv(path: Path):
    with path.open(newline="") as handle:
        return list(csv.DictReader(handle))


def note(line: str):
    NOTES.append(line)
    print(line)


def dist(values):
    vals = [float(v) for v in values]
    if not vals:
        raise ValueError("empty sample")
    ordered = sorted(vals)
    n = len(ordered)

    def q(p):
        if n == 1:
            return ordered[0]
        x = p * (n - 1)
        i = int(x)
        j = min(i + 1, n - 1)
        w = x - i
        return ordered[i] * (1.0 - w) + ordered[j] * w

    med = q(0.5)
    return {
        "n": n,
        "median": med,
        "q1": q(0.25),
        "q3": q(0.75),
        "lo": med - q(0.25),
        "hi": q(0.75) - med,
        "trials": vals,
    }


def rows_of(rows, **match):
    found = []
    for row in rows:
        if all(str(row[key]) == str(value) for key, value in match.items()):
            found.append(row)
    return found


def trials(rows, field, **match):
    bucket = {}
    for row in rows_of(rows, **match):
        bucket[int(row["trial"])] = float(row[field])
    return [bucket[key] for key in sorted(bucket)]


def record(section, key, system, sample, extra=None):
    item = {
        "section": section,
        "key": key,
        "system": system,
        "n": sample["n"],
        "median": sample["median"],
        "q1": sample["q1"],
        "q3": sample["q3"],
    }
    if extra:
        item.update(extra)
    AGG.append(item)
    note(
        f"{section} {key} {system} n={sample['n']} median={sample['median']:.4f} "
        f"q1={sample['q1']:.4f} q3={sample['q3']:.4f}"
        + (
            " " + " ".join(f"{k}={v:.4f}" if isinstance(v, float) else f"{k}={v}" for k, v in (extra or {}).items())
            if extra
            else ""
        )
    )


def paired(rows, field, native, raid, **match):
    left = {}
    right = {}
    for row in rows_of(rows, **match):
        trial = int(row["trial"])
        if row["system"] == native:
            left[trial] = float(row[field])
        elif row["system"] == raid:
            right[trial] = float(row[field])
    keys = sorted(set(left) & set(right))
    base = [left[key] for key in keys]
    other = [right[key] for key in keys]
    pct = [(b - a) / a * 100.0 for a, b in zip(base, other)]
    delta = [b - a for a, b in zip(base, other)]
    return dist(base), dist(other), dist(pct), dist(delta)


def apply_style():
    plt.rcParams.update(
        {
            "font.family": "DejaVu Sans",
            "font.size": 8,
            "axes.labelsize": 8,
            "axes.titlesize": 8,
            "xtick.labelsize": 7,
            "ytick.labelsize": 7,
            "legend.fontsize": 7,
            "axes.linewidth": 0.6,
            "pdf.fonttype": 42,
            "ps.fonttype": 42,
            "hatch.linewidth": 0.4,
            "axes.unicode_minus": False,
            "savefig.facecolor": "white",
            "figure.facecolor": "white",
        }
    )


def style_ax(ax):
    ax.grid(True, axis="y", color=GRID, linewidth=0.5, zorder=0)
    ax.set_axisbelow(True)
    for side in ("top", "right"):
        ax.spines[side].set_visible(False)
    ax.spines["left"].set_color(INK)
    ax.spines["bottom"].set_color(INK)
    ax.tick_params(colors=INK, width=0.5, length=3)
    ax.xaxis.label.set_color(INK)
    ax.yaxis.label.set_color(INK)
    ax.title.set_color(INK)


def finish(fig, name):
    fig.tight_layout(pad=0.35, w_pad=1.1, h_pad=0.9)
    OUT.mkdir(parents=True, exist_ok=True)
    fig.savefig(OUT / f"{name}.pdf", bbox_inches="tight", pad_inches=0.02)
    fig.savefig(OUT / f"{name}.png", dpi=180, bbox_inches="tight", pad_inches=0.02)
    plt.close(fig)
    print(OUT / f"{name}.pdf")


def log2_axis(ax, values, labels):
    ax.set_xscale("log", basex=2)
    ax.set_xticks(list(values))
    ax.set_xticklabels(list(labels))
    ax.minorticks_off()


def size_label(n):
    n = int(n)
    if n % (1 << 20) == 0 and n >= (1 << 20):
        return f"{n // (1 << 20)}M"
    if n % 1024 == 0 and n >= 1024:
        return f"{n // 1024}K"
    return str(n)


def draw_one_each(ax, labels, groups, colors, hatches):
    xs = np.arange(len(labels), dtype=float)
    width = 0.62
    for x, values, color, hatch in zip(xs, groups, colors, hatches):
        sample = dist(values)
        ax.bar(
            [x],
            [sample["median"]],
            width=width,
            color=color,
            hatch=hatch,
            edgecolor=INK,
            linewidth=0.4,
            zorder=2,
            yerr=[[sample["lo"]], [sample["hi"]]],
            capsize=2,
            error_kw={"ecolor": INK, "elinewidth": 0.55, "capthick": 0.55, "zorder": 3},
        )
        n = len(values)
        shift = (np.arange(n) - (n - 1) / 2.0) * (width * 0.07)
        ax.scatter(x + shift, values, s=11, color=INK, alpha=0.75, zorder=4, linewidths=0)
    ax.set_xticks(xs)
    ax.set_xticklabels(labels)
    style_ax(ax)


def y_from_zero(ax, groups, pad=1.32):
    peak = 0.0
    for values in groups:
        if values:
            peak = max(peak, max(values))
    ax.set_ylim(0, peak * pad if peak > 0 else 1)


def draw_bars(ax, labels, series):
    nser = len(series)
    width = min(0.36, 0.72 / nser)
    centers = np.arange(len(labels), dtype=float)
    for index, item in enumerate(series):
        sample = [dist(values) for values in item["data"]]
        offset = (index - (nser - 1) / 2.0) * width
        xs = centers + offset
        med = [s["median"] for s in sample]
        yerr = np.vstack([[s["lo"] for s in sample], [s["hi"] for s in sample]])
        ax.bar(
            xs,
            med,
            width=width * 0.92,
            color=item["color"],
            hatch=item.get("hatch", ""),
            edgecolor=INK,
            linewidth=0.4,
            zorder=2,
            label=item["label"],
            yerr=yerr,
            capsize=2,
            error_kw={"ecolor": INK, "elinewidth": 0.55, "capthick": 0.55, "zorder": 3},
        )
        for x, values in zip(xs, item["data"]):
            n = len(values)
            if n == 0:
                continue
            shift = (np.arange(n) - (n - 1) / 2.0) * (width * 0.055)
            ax.scatter(x + shift, values, s=8, color=INK, alpha=0.65, zorder=4, linewidths=0)
    ax.set_xticks(centers)
    ax.set_xticklabels(labels)
    style_ax(ax)


def draw_line(ax, xs, trial_lists, color, marker, label):
    sample = [dist(values) for values in trial_lists]
    med = [s["median"] for s in sample]
    yerr = np.vstack([[s["lo"] for s in sample], [s["hi"] for s in sample]])
    ax.errorbar(
        xs,
        med,
        yerr=yerr,
        color=color,
        marker=marker,
        markersize=4.2,
        markerfacecolor="white",
        markeredgewidth=0.8,
        linewidth=1.05,
        capsize=2,
        elinewidth=0.55,
        capthick=0.55,
        label=label,
        zorder=3,
    )
    for x, values in zip(xs, trial_lists):
        ax.scatter([x] * len(values), values, s=8, color=color, alpha=0.28, zorder=2, linewidths=0)
    style_ax(ax)


def legend(ax, loc="best", ncol=1):
    ax.legend(frameon=False, loc=loc, ncol=ncol, handlelength=1.4, borderaxespad=0.2)


def micro_rows():
    path = MULTI / "raid_micro.csv"
    if not path.is_file():
        note("missing raid_micro.csv")
        return None
    return read_csv(path)


def fig_pingpong(rows):
    ops = ["READ", "WRITE", "CAS", "FAA"]
    native, raid = [], []
    for op in ops:
        native.append(trials(rows, "p50_us", kind="pingpong", op=op, system="native"))
        raid.append(trials(rows, "p50_us", kind="pingpong", op=op, system="raid"))
        for system, data in (("native", native[-1]), ("raid", raid[-1])):
            sample = dist(data)
            within = {
                "within_p25": dist(trials(rows, "p25_us", kind="pingpong", op=op, system=system))["median"],
                "within_p75": dist(trials(rows, "p75_us", kind="pingpong", op=op, system=system))["median"],
                "within_p99": dist(trials(rows, "p99_us", kind="pingpong", op=op, system=system))["median"],
            }
            record("pingpong", op, system, sample, within)
        base, other, pct, delta = paired(rows, "p50_us", "native", "raid", kind="pingpong", op=op)
        record("pingpong_paired", op, "raid-native", pct, {"delta_us": delta["median"]})
    fig, ax = plt.subplots(figsize=(7.0, 2.35))
    draw_bars(
        ax,
        ops,
        [
            {"label": "Native RC", "color": NATIVE, "data": native},
            {"label": "R-AID", "color": RAID, "hatch": "///", "data": raid},
        ],
    )
    ax.set_ylabel("P50 latency (µs)")
    ax.set_xlabel("Opcode, 8 bytes, one outstanding request")
    y_from_zero(ax, native + raid)
    legend(ax, "upper left", 2)
    ax.set_title("8-byte ping-pong", loc="left", pad=2)
    finish(fig, "fig-pingpong")


def fig_latency(rows):
    sizes = sorted({int(r["bytes"]) for r in rows if r["kind"] == "latency"})
    labels = [size_label(s) for s in sizes]
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45))
    for ax, op, title in ((axes[0], "READ", "(a) Read"), (axes[1], "WRITE", "(b) Write")):
        native, raid = [], []
        for size in sizes:
            native.append(trials(rows, "p50_us", kind="latency", op=op, system="native", bytes=size))
            raid.append(trials(rows, "p50_us", kind="latency", op=op, system="raid", bytes=size))
            for system, data in (("native", native[-1]), ("raid", raid[-1])):
                record("latency", f"{op}:{size_label(size)}", system, dist(data))
            _, _, pct, delta = paired(rows, "p50_us", "native", "raid", kind="latency", op=op, bytes=size)
            record("latency_paired", f"{op}:{size_label(size)}", "raid-native", pct, {"delta_us": delta["median"]})
        draw_line(ax, sizes, native, NATIVE, "o", "Native RC")
        draw_line(ax, sizes, raid, RAID, "s", "R-AID")
        log2_axis(ax, sizes, labels)
        ax.set_xlabel("Payload")
        ax.set_ylabel("P50 latency (µs)")
        ax.set_title(title, loc="left", pad=2)
        ax.set_ylim(bottom=0)
    legend(axes[0], "upper left")
    finish(fig, "fig-latency-size")

    fig, ax = plt.subplots(figsize=(7.0, 2.35))
    for op, color, marker, label in (
        ("READ", NATIVE, "o", "Read"),
        ("WRITE", RAID, "s", "Write"),
    ):
        deltas = []
        for size in sizes:
            _, _, _, delta = paired(rows, "p50_us", "native", "raid", kind="latency", op=op, bytes=size)
            deltas.append(delta["trials"])
        draw_line(ax, sizes, deltas, color, marker, label)
    log2_axis(ax, sizes, labels)
    ax.axhline(0, color=INK, linewidth=0.5, zorder=1)
    ax.set_xlabel("Payload")
    ax.set_ylabel("R-AID − native (µs)")
    ax.set_title("Paired latency difference, one outstanding request", loc="left", pad=2)
    legend(ax, "best", 2)
    finish(fig, "fig-latency-delta")


def fig_bandwidth(rows):
    sizes = sorted({int(r["bytes"]) for r in rows if r["kind"] == "bandwidth"})
    labels = [size_label(s) for s in sizes]
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45))
    for ax, op, title in ((axes[0], "READ", "(a) Read"), (axes[1], "WRITE", "(b) Write")):
        native, raid = [], []
        for size in sizes:
            native.append(trials(rows, "gbps", kind="bandwidth", op=op, system="native", bytes=size))
            raid.append(trials(rows, "gbps", kind="bandwidth", op=op, system="raid", bytes=size))
            for system, data in (("native", native[-1]), ("raid", raid[-1])):
                sample = dist(data)
                within = {
                    "p50_us": dist(trials(rows, "p50_us", kind="bandwidth", op=op, system=system, bytes=size))["median"],
                    "p25_us": dist(trials(rows, "p25_us", kind="bandwidth", op=op, system=system, bytes=size))["median"],
                    "p75_us": dist(trials(rows, "p75_us", kind="bandwidth", op=op, system=system, bytes=size))["median"],
                }
                record("bandwidth", f"{op}:{size_label(size)}", system, sample, within)
            _, _, pct, _ = paired(rows, "gbps", "native", "raid", kind="bandwidth", op=op, bytes=size)
            record("bandwidth_paired", f"{op}:{size_label(size)}", "raid-native", pct)
        draw_line(ax, sizes, native, NATIVE, "o", "Native RC")
        draw_line(ax, sizes, raid, RAID, "s", "R-AID")
        log2_axis(ax, sizes, labels)
        ax.axhline(25, color="#888888", linewidth=0.5, linestyle="--", zorder=1)
        ax.text(sizes[-1], 25.35, "line rate", ha="right", va="bottom", fontsize=6.5, color="#666666")
        peak = max(max(values) for values in native + raid)
        ax.set_ylim(0, max(27.5, peak * 1.08))
        ax.set_xlabel("Payload, batch = 16")
        ax.set_ylabel("Goodput (Gb/s)")
        ax.set_title(title, loc="left", pad=2)
    legend(axes[1], "upper left")
    finish(fig, "fig-bandwidth")


def fig_depth(rows):
    depths = sorted({int(r["batch"]) for r in rows if r["kind"] == "depth"})
    labels = [str(d) for d in depths]
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45))
    for ax, op, title in ((axes[0], "READ", "(a) Read, not logged"), (axes[1], "WRITE", "(b) Write, logged")):
        native, raid = [], []
        for depth in depths:
            native.append(trials(rows, "gbps", kind="depth", op=op, system="native", batch=depth))
            raid.append(trials(rows, "gbps", kind="depth", op=op, system="raid", batch=depth))
            for system, data in (("native", native[-1]), ("raid", raid[-1])):
                sample = dist(data)
                extra = {
                    "p50_us": dist(trials(rows, "p50_us", kind="depth", op=op, system=system, batch=depth))["median"]
                }
                record("depth", f"{op}:b{depth}", system, sample, extra)
            _, _, pct, _ = paired(rows, "gbps", "native", "raid", kind="depth", op=op, batch=depth)
            record("depth_paired", f"{op}:b{depth}", "raid-native", pct)
        draw_line(ax, depths, native, NATIVE, "o", "Native RC")
        draw_line(ax, depths, raid, RAID, "s", "R-AID")
        log2_axis(ax, depths, labels)
        ax.set_xlabel("Requests per post, 4 KB each")
        ax.set_ylabel("Goodput (Gb/s)")
        peak = max(max(values) for values in native + raid)
        ax.set_ylim(0, max(27.5, peak * 1.08))
        ax.axhline(25, color="#888888", linewidth=0.5, linestyle="--", zorder=1)
        ax.text(depths[-1], 25.35, "line rate", ha="right", va="bottom", fontsize=6.5, color="#666666")
        ax.set_title(title, loc="left", pad=2)
    legend(axes[0], "upper left")
    finish(fig, "fig-batch")


def fig_pattern(rows):
    ops = ["NCCL", "RPC", "transaction", "batch"]
    shown = ["NCCL\n8 B", "RPC\n64 B", "Txn\nCAS+3R", "Batch\n64×4 KB"]
    native, raid = [], []
    for op in ops:
        native.append(trials(rows, "p50_us", kind="pattern", op=op, system="native"))
        raid.append(trials(rows, "p50_us", kind="pattern", op=op, system="raid"))
        for system, data in (("native", native[-1]), ("raid", raid[-1])):
            sample = dist(data)
            extra = {
                "gbps": dist(trials(rows, "gbps", kind="pattern", op=op, system=system))["median"],
                "kops": dist(trials(rows, "kops", kind="pattern", op=op, system=system))["median"],
                "within_p99": dist(trials(rows, "p99_us", kind="pattern", op=op, system=system))["median"],
            }
            record("pattern", op, system, sample, extra)
        _, _, pct, delta = paired(rows, "p50_us", "native", "raid", kind="pattern", op=op)
        record("pattern_paired", op, "raid-native", pct, {"delta_us": delta["median"]})
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.55))
    small = slice(0, 3)
    draw_bars(
        axes[0],
        shown[:3],
        [
            {"label": "Native RC", "color": NATIVE, "data": native[small]},
            {"label": "R-AID", "color": RAID, "hatch": "///", "data": raid[small]},
        ],
    )
    draw_bars(
        axes[1],
        [shown[3]],
        [
            {"label": "Native RC", "color": NATIVE, "data": [native[3]]},
            {"label": "R-AID", "color": RAID, "hatch": "///", "data": [raid[3]]},
        ],
    )
    for ax, title in ((axes[0], "(a) Small messages"), (axes[1], "(b) 64 × 4 KB batch")):
        ax.set_ylabel("P50 latency (µs)")
        ax.set_title(title, loc="left", pad=2)
        y_from_zero(ax, [v for group in (native, raid) for v in group] if ax is axes[1] else native[small] + raid[small])
    legend(axes[0], "upper left", 2)
    finish(fig, "fig-pattern")


def fig_herd_perf():
    path = HERD / "herd_perf_trials.csv"
    if not path.is_file():
        note("missing herd_perf_trials.csv")
        return
    rows = read_csv(path)
    native = trials(rows, "kops", system="herd_native")
    raid = trials(rows, "kops", system="herd_varuna")
    native_lat = trials(rows, "p50_us", system="herd_native")
    raid_lat = trials(rows, "p50_us", system="herd_varuna")
    for system, data, lat in (
        ("herd_native", native, native_lat),
        ("herd_varuna", raid, raid_lat),
    ):
        record("herd_perf", "kops", system, dist(data))
        sample = dist(lat)
        extra = {
            "p25": dist(trials(rows, "p25_us", system=system))["median"],
            "p75": dist(trials(rows, "p75_us", system=system))["median"],
            "p99": dist(trials(rows, "p99_us", system=system))["median"],
        }
        record("herd_perf", "p50_us", system, sample, extra)
    _, _, pct_k, _ = paired(rows, "kops", "herd_native", "herd_varuna")
    _, _, pct_l, delta_l = paired(rows, "p50_us", "herd_native", "herd_varuna")
    record("herd_paired", "kops", "raid-native", pct_k)
    record("herd_paired", "p50_us", "raid-native", pct_l, {"delta_us": delta_l["median"]})
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.4))
    draw_bars(
        axes[0],
        ["HERD"],
        [
            {"label": "Native RC", "color": NATIVE, "data": [native]},
            {"label": "R-AID", "color": RAID, "hatch": "///", "data": [raid]},
        ],
    )
    draw_bars(
        axes[1],
        ["HERD"],
        [
            {"label": "Native RC", "color": NATIVE, "data": [native_lat]},
            {"label": "R-AID", "color": RAID, "hatch": "///", "data": [raid_lat]},
        ],
    )
    axes[0].set_ylabel("Throughput (K req/s)")
    axes[1].set_ylabel("P50 latency (µs)")
    axes[0].set_title("(a) Throughput", loc="left", pad=2)
    axes[1].set_title("(b) Latency", loc="left", pad=2)
    y_from_zero(axes[0], [native, raid])
    y_from_zero(axes[1], [native_lat, raid_lat])
    legend(axes[0], "upper right", 2)
    finish(fig, "fig-herd-perf")


def rates_from_counts(rows, system):
    found = []
    for row in rows_of(rows, system=system):
        total = float(row["requests"])
        found.append(100.0 * float(row["correct"]) / total if total else 0.0)
    return found


def fig_herd_correct():
    path = HERD / "herd_correct_trials.csv"
    if not path.is_file():
        note("missing herd_correct_trials.csv")
        return
    rows = read_csv(path)
    order = [("herd_native", "Native", NATIVE, ""), ("herd_blind", "Blind", BLIND, "xxx"), ("herd_varuna", "R-AID", RAID, "///")]
    data = []
    for system, label, color, hatch in order:
        values = rates_from_counts(rows, system)
        data.append({"label": label, "color": color, "hatch": hatch, "data": [values]})
        record("herd_correct", "exact_pct", system, dist(values))
        subset = rows_of(rows, system=system)
        note(
            f"herd_correct {system} runs={len(subset)} "
            f"requests={sum(int(r['requests']) for r in subset)} "
            f"correct={sum(int(r['correct']) for r in subset)} "
            f"duplicate={sum(int(r['duplicate']) for r in subset)} "
            f"lost={sum(int(r['lost']) for r in subset)} "
            f"mismatch={sum(int(r['mismatch']) for r in subset)}"
        )
    fig, ax = plt.subplots(figsize=(7.0, 2.4))
    draw_one_each(
        ax,
        ["Native RC", "Blind", "R-AID"],
        [item["data"][0] for item in data],
        [NATIVE, BLIND, RAID],
        ["", "xxx", "///"],
    )
    ax.set_ylabel("Exactly-once requests (%)")
    ax.set_ylim(0, 118)
    ax.set_title("HERD, 5 runs × 640 requests", loc="left", pad=2)
    finish(fig, "fig-herd-correct")


def fig_herd_recovery():
    meta_path = HERD / "herd_timeline_meta.csv"
    row_path = HERD / "herd_timeline_trials.csv"
    if not meta_path.is_file() or not row_path.is_file():
        note("missing herd timeline trials")
        return
    meta = read_csv(meta_path)
    recovery = [float(row["recovery_us"]) for row in meta]
    record("herd_recovery", "recovery_us", "raid", dist(recovery))
    by_t = {}
    for row in read_csv(row_path):
        by_t.setdefault(int(row["t_us"]), []).append(float(row["kops"]))
    xs = sorted(by_t)
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45), gridspec_kw={"width_ratios": [1, 1.7]})
    draw_bars(
        axes[0],
        ["R-AID"],
        [{"label": "R-AID", "color": RAID, "hatch": "///", "data": [recovery]}],
    )
    axes[0].set_ylabel("Recovery (µs)")
    axes[0].set_title("(a) Five link failures", loc="left", pad=2)
    y_from_zero(axes[0], [recovery], 1.45)
    med, lo, hi = [], [], []
    for t in xs:
        sample = dist(by_t[t])
        med.append(sample["median"])
        lo.append(sample["q1"])
        hi.append(sample["q3"])
    x_ms = [t / 1000.0 for t in xs]
    axes[1].fill_between(x_ms, lo, hi, color=RAID, alpha=0.22, linewidth=0, zorder=1)
    axes[1].plot(x_ms, med, color=RAID, linewidth=1.05, zorder=2)
    fail_ms = float(meta[0]["fail_us"]) / 1000.0
    axes[1].axvline(fail_ms, color=INK, linewidth=0.5, linestyle="--")
    axes[1].set_xlabel("Time (ms)")
    axes[1].set_ylabel("Throughput (K req/s)")
    axes[1].set_title("(b) Median trace, band is the IQR", loc="left", pad=2)
    axes[1].set_ylim(bottom=0)
    style_ax(axes[1])
    finish(fig, "fig-herd-recovery")


def _by_threads(rows, field):
    grouped = {}
    for row in rows:
        grouped.setdefault(int(row["threads"]), []).append(float(row[field]))
    return grouped


def fig_slow_path():
    slow_path = MULTI / "motor_tpcc_slow.csv"
    fast_path = MULTI / "motor_tpcc_fast_paired.csv"
    if not slow_path.is_file() or not fast_path.is_file():
        note("missing slow-path motor csv")
        return
    slow = read_csv(slow_path)
    fast = read_csv(fast_path)
    threads = sorted(set(_by_threads(slow, "committed_ktps")) & set(_by_threads(fast, "committed_ktps")))
    slow_tp = [_by_threads(slow, "committed_ktps")[t] for t in threads]
    fast_tp = [_by_threads(fast, "committed_ktps")[t] for t in threads]
    slow_lat = [_by_threads(slow, "p50_us")[t] for t in threads]
    fast_lat = [_by_threads(fast, "p50_us")[t] for t in threads]
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.5))
    draw_line(axes[0], threads, fast_tp, RAID, "s", "Fast path")
    draw_line(axes[0], threads, slow_tp, SLOW, "^", "Slow path")
    draw_line(axes[1], threads, fast_lat, RAID, "s", "Fast path")
    draw_line(axes[1], threads, slow_lat, SLOW, "^", "Slow path")
    for ax, ylabel, title in (
        (axes[0], "Committed (K txn/s)", "(a) Throughput"),
        (axes[1], "P50 latency (µs)", "(b) Latency"),
    ):
        log2_axis(ax, threads, [str(t) for t in threads])
        ax.set_xlabel("Threads")
        ax.set_ylabel(ylabel)
        ax.set_title(title, loc="left", pad=2)
        ax.set_ylim(bottom=0)
    legend(axes[0], "upper left")
    legend(axes[1], "lower right")
    finish(fig, "fig-motor-slow")


def fig_motor_perf():
    path = MULTI / "motor_tpcc.csv"
    if not path.is_file():
        note("missing motor_tpcc.csv")
        return
    rows = read_csv(path)
    threads = sorted({int(r["threads"]) for r in rows})
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.5))
    native_tp, raid_tp, native_lat, raid_lat = [], [], [], []
    for count in threads:
        native_tp.append(trials(rows, "committed_ktps", system="motor_native", threads=count))
        raid_tp.append(trials(rows, "committed_ktps", system="motor_varuna", threads=count))
        native_lat.append(trials(rows, "p50_us", system="motor_native", threads=count))
        raid_lat.append(trials(rows, "p50_us", system="motor_varuna", threads=count))
        for system, tp, lat in (
            ("motor_native", native_tp[-1], native_lat[-1]),
            ("motor_varuna", raid_tp[-1], raid_lat[-1]),
        ):
            record("motor_perf", f"t{count}:ktps", system, dist(tp))
            extra = {
                "p25": dist(trials(rows, "p25_us", system=system, threads=count))["median"],
                "p75": dist(trials(rows, "p75_us", system=system, threads=count))["median"],
                "p99": dist(trials(rows, "p99_us", system=system, threads=count))["median"],
            }
            record("motor_perf", f"t{count}:p50_us", system, dist(lat), extra)
        _, _, pct_tp, _ = paired(rows, "committed_ktps", "motor_native", "motor_varuna", threads=count)
        _, _, pct_lat, delta = paired(rows, "p50_us", "motor_native", "motor_varuna", threads=count)
        record("motor_paired", f"t{count}:ktps", "raid-native", pct_tp)
        record("motor_paired", f"t{count}:p50", "raid-native", pct_lat, {"delta_us": delta["median"]})
    draw_line(axes[0], threads, native_tp, NATIVE, "o", "Native RC")
    draw_line(axes[0], threads, raid_tp, RAID, "s", "R-AID")
    draw_line(axes[1], threads, native_lat, NATIVE, "o", "Native RC")
    draw_line(axes[1], threads, raid_lat, RAID, "s", "R-AID")
    for ax, ylabel, title in (
        (axes[0], "Committed (K txn/s)", "(a) Throughput"),
        (axes[1], "P50 latency (µs)", "(b) Latency"),
    ):
        log2_axis(ax, threads, [str(t) for t in threads])
        ax.set_xlabel("Threads")
        ax.set_ylabel(ylabel)
        ax.set_title(title, loc="left", pad=2)
        ax.set_ylim(bottom=0)
    legend(axes[0], "upper left")
    finish(fig, "fig-motor-perf")


def fig_motor_failover():
    path = MULTI / "motor_failover_trials.csv"
    if not path.is_file():
        note("missing motor_failover_trials.csv")
        return
    rows = read_csv(path)
    finished = {"motor_blind": [], "motor_varuna": []}
    recovery = {"motor_blind": [], "motor_varuna": []}
    detect = {"motor_blind": [], "motor_varuna": []}
    native_abort = 0
    native_n = 0
    for row in rows:
        system = row["system"]
        if system == "motor_native":
            native_n += 1
            native_abort += int(row["aborted"])
            note(
                f"motor_failover native trial={row['trial']} aborted={row['aborted']} "
                f"check={row['consistency_pass']}"
            )
            continue
        decided = int(row["correct"]) + int(row["incorrect"])
        note(
            f"motor_failover {system} trial={row['trial']} correct={row['correct']} "
            f"incorrect={row['incorrect']} aborted={row['aborted']} check={row['consistency_pass']} "
            f"recovery_us={row['recovery_us']} detect_us={row['detect_us']}"
        )
        if row["aborted"] == "0" and decided > 0:
            finished[system].append(100.0 * int(row["correct"]) / decided)
        if row["recovery_us"]:
            recovery[system].append(float(row["recovery_us"]))
        if row["detect_us"]:
            detect[system].append(float(row["detect_us"]))
    note(f"motor_failover native aborted {native_abort}/{native_n}")
    for system, values in finished.items():
        if values:
            record("motor_correct", "exact_pct", system, dist(values))
    fig, ax = plt.subplots(figsize=(7.0, 2.4))
    draw_one_each(
        ax,
        ["Blind retransmit", "R-AID"],
        [finished["motor_blind"], finished["motor_varuna"]],
        [BLIND, RAID],
        ["xxx", "///"],
    )
    ax.set_ylabel("Exactly-once operations (%)")
    ax.set_ylim(0, 118)
    ax.set_title("Motor TPC-C, one link failure per run", loc="left", pad=2)
    finish(fig, "fig-motor-correct")

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45))
    panels = (
        (axes[0], recovery, 1000.0, "Classification (ms)", "(a) After the NIC switches"),
        (axes[1], detect, 1e6, "Detection (s)", "(b) RC timeout before the switch"),
    )
    for ax, source, scale, ylabel, title in panels:
        blind = [v / scale for v in source["motor_blind"]]
        raid = [v / scale for v in source["motor_varuna"]]
        if blind:
            record("motor_recovery", ylabel, "motor_blind", dist(blind))
        if raid:
            record("motor_recovery", ylabel, "motor_varuna", dist(raid))
        labels, groups, colors, hatches = [], [], [], []
        if blind:
            labels.append("Blind retransmit")
            groups.append(blind)
            colors.append(BLIND)
            hatches.append("xxx")
        if raid:
            labels.append("R-AID")
            groups.append(raid)
            colors.append(RAID)
            hatches.append("///")
        if not labels:
            continue
        draw_one_each(ax, labels, groups, colors, hatches)
        ax.set_ylabel(ylabel)
        ax.set_title(title, loc="left", pad=2)
        y_from_zero(ax, [blind, raid], 1.45)
    finish(fig, "fig-motor-recovery")
    fig_motor_timeline()


def _motor_traces():
    folder = MULTI / "timelines"
    traces = []
    if not folder.is_dir():
        return traces
    for meta_path in sorted(folder.glob("varuna_*_meta.csv")):
        stem = meta_path.name[: -len("_meta.csv")]
        data_path = folder / f"{stem}.csv"
        if not data_path.is_file():
            continue
        meta = read_csv(meta_path)[0]
        fail_ns = int(float(meta["fail_ns"]))
        points = []
        for row in read_csv(data_path):
            interval = float(row["interval_us"])
            if interval > 100000:
                continue
            t_ms = (int(float(row["t_ns"])) - fail_ns) / 1e6
            points.append((t_ms, float(row["committed_ktps"])))
        traces.append(points)
    return traces


def _binned(traces, start, end, width):
    xs, med, lo, hi = [], [], [], []
    edge = start
    while edge < end:
        nxt = edge + width
        chosen = []
        for trace in traces:
            values = [y for t, y in trace if edge <= t < nxt]
            if values:
                chosen.append(dist(values)["median"])
        if chosen:
            sample = dist(chosen)
            xs.append(edge + width / 2.0)
            med.append(sample["median"])
            lo.append(sample["q1"])
            hi.append(sample["q3"])
        edge = nxt
    return xs, med, lo, hi


def _break_gaps(xs, med, lo, hi, gap):
    out_x, out_m, out_lo, out_hi = [], [], [], []
    prev = None
    for x, m, a, b in zip(xs, med, lo, hi):
        if prev is not None and x - prev > gap:
            out_x.append(prev)
            out_m.append(np.nan)
            out_lo.append(np.nan)
            out_hi.append(np.nan)
        out_x.append(x)
        out_m.append(m)
        out_lo.append(a)
        out_hi.append(b)
        prev = x
    return out_x, out_m, out_lo, out_hi


def fig_motor_timeline():
    traces = _motor_traces()
    if not traces:
        note("missing motor timelines")
        return
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.45))
    windows = (
        (axes[0], -2500, 800, 40, "(a) The stall is the detection gap"),
        (axes[1], -10, 40, 5, "(b) 40 ms after the switch"),
    )
    for ax, start, end, width, title in windows:
        xs, med, lo, hi = _binned(traces, start, end, width)
        if xs:
            xs, med, lo, hi = _break_gaps(xs, med, lo, hi, width * 1.5)
            ax.fill_between(xs, lo, hi, color=RAID, alpha=0.22, linewidth=0, zorder=1)
            ax.plot(xs, med, color=RAID, linewidth=1.05, zorder=2)
        ax.axvline(0, color=INK, linewidth=0.5, linestyle="--")
        ax.set_xlim(start, end)
        ax.set_ylim(bottom=0)
        ax.set_xlabel("Time from NIC switch (ms)")
        ax.set_ylabel("Committed (K txn/s)")
        ax.set_title(title, loc="left", pad=2)
        style_ax(ax)
    finish(fig, "fig-motor-timeline")


def write_summary():
    MULTI.mkdir(parents=True, exist_ok=True)
    SUMMARY.write_text("\n".join(NOTES) + "\n")
    if not AGG:
        return
    fields = sorted({key for row in AGG for key in row})
    # Stable leading columns.
    lead = ["section", "key", "system", "n", "median", "q1", "q3"]
    rest = [key for key in fields if key not in lead]
    with (MULTI / "aggregate.csv").open("w", newline="") as handle:
        writer = csv.DictWriter(handle, fieldnames=lead + rest)
        writer.writeheader()
        for row in AGG:
            writer.writerow(row)


def main():
    apply_style()
    rows = micro_rows()
    if rows:
        fig_pingpong(rows)
        fig_latency(rows)
        fig_bandwidth(rows)
        fig_depth(rows)
        fig_pattern(rows)
    fig_herd_perf()
    fig_herd_correct()
    fig_herd_recovery()
    fig_motor_perf()
    fig_slow_path()
    fig_motor_failover()
    write_summary()


if __name__ == "__main__":
    main()
