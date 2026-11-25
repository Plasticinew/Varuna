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
RC_BLK = "#6C757D"
OK_C = "#009E73"
DUP_C = "#D55E00"
LOST_C = "#999999"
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


def draw_stacked_bars(ax, labels, parts, dots=None, top_labels=None):
    xs = np.arange(len(labels), dtype=float)
    width = min(0.56, 2.1 / max(len(labels), 1))
    bottoms = np.zeros(len(labels), dtype=float)
    for item in parts:
        vals = np.array(item["values"], dtype=float)
        ax.bar(
            xs,
            vals,
            bottom=bottoms,
            width=width,
            color=item["color"],
            hatch=item.get("hatch", ""),
            edgecolor=INK,
            linewidth=0.45,
            zorder=2,
            label=item["label"],
        )
        bottoms += vals
    if dots:
        for x, trial_vals in zip(xs, dots):
            if not trial_vals:
                continue
            n = len(trial_vals)
            shift = (np.arange(n) - (n - 1) / 2.0) * (width * 0.09)
            ax.scatter(x + shift, trial_vals, s=11, color=INK, alpha=0.8, zorder=4, linewidths=0)
    if top_labels:
        for x, text in zip(xs, top_labels):
            ax.text(x, 102.5, text, ha="center", va="bottom", fontsize=7.2, color=INK, fontweight="bold")
    ax.set_xticks(xs)
    ax.set_xticklabels(labels)
    ax.set_xlim(-0.55, len(labels) - 0.45)
    ax.set_ylim(0, 120)
    ax.set_yticks([0, 20, 40, 60, 80, 100])
    style_ax(ax)


def annotate_bars(ax, xs, samples, fmt="{:.1f}", pad_frac=0.03):
    ymin, ymax = ax.get_ylim()
    span = ymax - ymin
    for x, s in zip(xs, samples):
        top = max(s["q3"], max(s["trials"])) if s["trials"] else s["median"]
        ax.text(
            x,
            top + span * pad_frac,
            fmt.format(s["median"]),
            ha="center",
            va="bottom",
            fontsize=7,
            color=INK,
        )


def fig_herd_perf():
    path = HERD / "herd_perf_trials.csv"
    if not path.is_file():
        note("missing herd_perf_trials.csv")
        return
    rows = read_csv(path)
    has_depth = "depth" in rows[0] and len({int(r["depth"]) for r in rows}) > 1
    if not has_depth:
        native = trials(rows, "kops", system="herd_native")
        raid = trials(rows, "kops", system="herd_varuna")
        native_lat = trials(rows, "p50_us", system="herd_native")
        raid_lat = trials(rows, "p50_us", system="herd_varuna")
        for system, data, lat in (("herd_native", native, native_lat), ("herd_varuna", raid, raid_lat)):
            record("herd_perf", "kops", system, dist(data))
            record("herd_perf", "p50_us", system, dist(lat))
        fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.4))
        draw_bars(axes[0], ["HERD"], [{"label": "Native RC", "color": NATIVE, "data": [native]}, {"label": "R-AID", "color": RAID, "hatch": "///", "data": [raid]}])
        draw_bars(axes[1], ["HERD"], [{"label": "Native RC", "color": NATIVE, "data": [native_lat]}, {"label": "R-AID", "color": RAID, "hatch": "///", "data": [raid_lat]}])
        axes[0].set_ylabel("Throughput (K req/s)")
        axes[1].set_ylabel("P50 latency (µs)")
        y_from_zero(axes[0], [native, raid])
        y_from_zero(axes[1], [native_lat, raid_lat])
        legend(axes[0], "upper right", 2)
        finish(fig, "fig-herd-perf")
        return

    depths = sorted({int(r["depth"]) for r in rows})
    labels = [str(d) for d in depths]
    nat_tp, raid_tp = [], []
    nat_p50, raid_p50 = [], []
    nat_p99, raid_p99 = [], []
    for d in depths:
        nt = trials(rows, "kops", system="herd_native", depth=d)
        rt = trials(rows, "kops", system="herd_varuna", depth=d)
        nl = trials(rows, "p50_us", system="herd_native", depth=d)
        rl = trials(rows, "p50_us", system="herd_varuna", depth=d)
        n9 = trials(rows, "p99_us", system="herd_native", depth=d)
        r9 = trials(rows, "p99_us", system="herd_varuna", depth=d)
        nat_tp.append([v / 1000.0 for v in nt])
        raid_tp.append([v / 1000.0 for v in rt])
        nat_p50.append(nl)
        raid_p50.append(rl)
        nat_p99.append(n9)
        raid_p99.append(r9)
        for system, tp_v, l_v, p9_v in (
            ("herd_native", nt, nl, n9),
            ("herd_varuna", rt, rl, r9),
        ):
            record("herd_perf", f"d{d}:kops", system, dist(tp_v))
            extra = {
                "p25": dist(trials(rows, "p25_us", system=system, depth=d))["median"],
                "p75": dist(trials(rows, "p75_us", system=system, depth=d))["median"],
                "p99": dist(p9_v)["median"],
            }
            record("herd_perf", f"d{d}:p50_us", system, dist(l_v), extra)
        _, _, pct_k, _ = paired(rows, "kops", "herd_native", "herd_varuna", depth=d)
        _, _, pct_l, delta_l = paired(rows, "p50_us", "herd_native", "herd_varuna", depth=d)
        record("herd_paired", f"d{d}:kops", "raid-native", pct_k)
        record("herd_paired", f"d{d}:p50_us", "raid-native", pct_l, {"delta_us": delta_l["median"]})

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.55))
    draw_line(axes[0], depths, nat_tp, NATIVE, "o", "Native RC")
    draw_line(axes[0], depths, raid_tp, RAID, "s", "R-AID")
    log2_axis(axes[0], depths, labels)
    axes[0].set_xlabel("In-flight RPCs per client")
    axes[0].set_ylabel("Throughput (M req/s)")
    axes[0].set_title("(a) Throughput", loc="left", pad=4)
    y_from_zero(axes[0], nat_tp + raid_tp, pad=1.22)
    legend(axes[0], "upper left")
    # Annotate peak paired difference cleanly
    _, _, peak_pct, _ = paired(rows, "kops", "herd_native", "herd_varuna", depth=depths[-1])
    peak_y = max(dist(nat_tp[-1])["median"], dist(raid_tp[-1])["median"])
    axes[0].annotate(
        f"{peak_y:.2f} M req/s\n({peak_pct['median']:+.2f}%)",
        xy=(depths[-1], peak_y),
        xytext=(-48, -6),
        textcoords="offset points",
        fontsize=6.8,
        color=INK,
        ha="right",
        va="center",
        arrowprops={"arrowstyle": "-", "color": "#888888", "lw": 0.6},
    )

    draw_line(axes[1], depths, nat_p50, NATIVE, "o", "Native RC (P50)")
    draw_line(axes[1], depths, raid_p50, RAID, "s", "R-AID (P50)")
    # Overlay P99 as thinner dashed lines
    nat_p99_med = [dist(v)["median"] for v in nat_p99]
    raid_p99_med = [dist(v)["median"] for v in raid_p99]
    axes[1].plot(depths, nat_p99_med, color=NATIVE, linestyle="--", marker="o", markersize=3.0, markerfacecolor="white", linewidth=0.85, alpha=0.8, label="Native RC (P99)")
    axes[1].plot(depths, raid_p99_med, color=RAID, linestyle="--", marker="s", markersize=3.0, markerfacecolor="white", linewidth=0.85, alpha=0.8, label="R-AID (P99)")
    log2_axis(axes[1], depths, labels)
    axes[1].set_xlabel("In-flight RPCs per client")
    axes[1].set_ylabel("Latency (µs)")
    axes[1].set_title("(b) P50 & P99 latency", loc="left", pad=4)
    y_from_zero(axes[1], nat_p99 + raid_p99, pad=1.30)
    handles, leg_labels = axes[1].get_legend_handles_labels()
    order_idx = [leg_labels.index(k) for k in ("Native RC (P50)", "R-AID (P50)", "Native RC (P99)", "R-AID (P99)")]
    axes[1].legend(
        [handles[i] for i in order_idx],
        [leg_labels[i] for i in order_idx],
        frameon=False,
        loc="upper left",
        ncol=2,
        handlelength=1.4,
        borderaxespad=0.2,
    )
    finish(fig, "fig-herd-perf")


def fig_herd_imm_scale():
    path = HERD / "herd_imm_scale_trials.csv"
    if not path.is_file():
        note("missing herd_imm_scale_trials.csv")
        return
    rows = read_csv(path)
    qps_vals = sorted({int(r["qps"]) for r in rows})
    qps_labels = [f"{q}\n({q * 16})" for q in qps_vals]

    series_cfg = [
        ("herd_native", "Native RC", NATIVE, "o", "-"),
        ("raid_k4", "R-AID (K=4, default)", RAID, "s", "-"),
        ("raid_k2", "R-AID (K=2)", BLIND, "^", "-"),
        ("raid_k1", "R-AID (K=1 shared CQ)", RC_BLK, "D", "--"),
    ]

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.65), gridspec_kw={"width_ratios": [1.25, 1.0]})
    all_tp = []
    for sys_key, label, color, marker, ls in series_cfg:
        tp_groups = []
        for q in qps_vals:
            mops_v = trials(rows, "mops", system=sys_key, qps=q)
            p99_v = trials(rows, "p99_us", system=sys_key, qps=q)
            p50_v = trials(rows, "p50_us", system=sys_key, qps=q)
            if not mops_v:
                continue
            tp_groups.append(mops_v)
            record("herd_imm_scale", f"q{q}:mops", sys_key, dist(mops_v))
            record("herd_imm_scale", f"q{q}:p99_us", sys_key, dist(p99_v), {"p50_us": dist(p50_v)["median"]})
        if len(tp_groups) != len(qps_vals):
            continue
        all_tp.extend(tp_groups)
        meds = [dist(g)["median"] for g in tp_groups]
        los = [dist(g)["lo"] for g in tp_groups]
        his = [dist(g)["hi"] for g in tp_groups]
        axes[0].errorbar(
            qps_vals, meds, yerr=[los, his], color=color, marker=marker, linestyle=ls,
            markersize=3.8, linewidth=1.1, capsize=2.0, capthick=0.6, elinewidth=0.6,
            label=label, zorder=3,
        )

    log2_axis(axes[0], qps_vals, qps_labels)
    axes[0].set_xlabel("Concurrent client QPs (total in-flight RPCs, depth=16)")
    axes[0].set_ylabel("Throughput (M req/s)")
    axes[0].set_title("(a) Multi-QP scaling (node-0 → node-1, 25 GbE)", loc="left", pad=4)
    y_from_zero(axes[0], all_tp, pad=1.25)
    legend(axes[0], "upper left")

    # Panel (b): Peak concurrency shard ablation (16 QPs × depth=16 = 256 in-flight RPCs)
    q_peak = qps_vals[-1]
    bar_order = [
        ("raid_k1", "R-AID\n(K=1)", RC_BLK, ""),
        ("raid_k2", "R-AID\n(K=2)", BLIND, "///"),
        ("raid_k4", "R-AID\n(K=4)", RAID, "///"),
        ("herd_native", "Native\nRC", NATIVE, ""),
    ]
    bar_labels, bar_groups, bar_colors, bar_hatches = [], [], [], []
    for sk, slbl, col, hch in bar_order:
        vals = trials(rows, "mops", system=sk, qps=q_peak)
        if vals:
            bar_labels.append(slbl)
            bar_groups.append(vals)
            bar_colors.append(col)
            bar_hatches.append(hch)
    draw_one_each(axes[1], bar_labels, bar_groups, bar_colors, bar_hatches)
    axes[1].set_ylabel("Throughput (M req/s)")
    axes[1].set_title(f"(b) {q_peak} QPs ({q_peak * 16} in-flight) shard ablation", loc="left", pad=4)
    y_from_zero(axes[1], bar_groups, 1.30)
    samples = [dist(g) for g in bar_groups]
    annotate_bars(axes[1], np.arange(len(bar_labels), dtype=float), samples, fmt="{:.2f}", pad_frac=0.04)
    k1_v = trials(rows, "mops", system="raid_k1", qps=q_peak)
    k4_v = trials(rows, "mops", system="raid_k4", qps=q_peak)
    if k1_v and k4_v and dist(k1_v)["median"] > 0:
        sp = dist(k4_v)["median"] / dist(k1_v)["median"]
        axes[1].annotate(
            f"{sp:.0f}× vs K=1",
            xy=(2.0, dist(k4_v)["median"] + axes[1].get_ylim()[1] * 0.12),
            ha="center",
            fontsize=7.0,
            fontweight="bold",
            color=RAID,
        )
    finish(fig, "fig-herd-imm-scale")


def rates_from_counts(rows, system, field="correct"):
    found = []
    for row in rows_of(rows, system=system):
        total = float(row["requests"])
        found.append(100.0 * float(row[field]) / total if total else 0.0)
    return found


def fig_herd_correct():
    path = HERD / "herd_correct_trials.csv"
    if not path.is_file():
        note("missing herd_correct_trials.csv")
        return
    rows = read_csv(path)
    order = [("herd_native", "Native RC"), ("herd_blind", "Blind retransmit"), ("herd_varuna", "R-AID")]
    exact_med, dup_med, lost_med, exact_dots, top_labels = [], [], [], [], []
    for system, _ in order:
        ex = rates_from_counts(rows, system, "correct")
        du = rates_from_counts(rows, system, "duplicate")
        lo = rates_from_counts(rows, system, "lost")
        exact_dots.append(ex)
        s_ex = dist(ex)
        exact_med.append(s_ex["median"])
        dup_med.append(dist(du)["median"])
        lost_med.append(dist(lo)["median"])
        top_labels.append(f"{s_ex['median']:.1f}%")
        record("herd_correct", "exact_pct", system, s_ex)
        subset = rows_of(rows, system=system)
        note(
            f"herd_correct {system} runs={len(subset)} "
            f"requests={sum(int(r['requests']) for r in subset)} "
            f"correct={sum(int(r['correct']) for r in subset)} "
            f"duplicate={sum(int(r['duplicate']) for r in subset)} "
            f"lost={sum(int(r['lost']) for r in subset)} "
            f"mismatch={sum(int(r['mismatch']) for r in subset)}"
        )
    parts = [
        {"label": "Exactly-once", "color": OK_C, "hatch": "", "values": exact_med},
        {"label": "Executed twice", "color": DUP_C, "hatch": "xxx", "values": dup_med},
        {"label": "Lost", "color": LOST_C, "hatch": "...", "values": lost_med},
    ]
    parts = [p for p in parts if any(v > 0 for v in p["values"])]
    fig, ax = plt.subplots(figsize=(6.2, 2.55))
    draw_stacked_bars(ax, [lbl for _, lbl in order], parts, dots=exact_dots, top_labels=top_labels)
    ax.set_ylabel("In-flight RPCs (%)")
    n_cruns = len(rows_of(rows, system="herd_varuna"))
    ax.set_title(f"HERD RPC recovery ({n_cruns} runs × 640 mixed pre/post-failure requests)", loc="left", pad=18)
    ax.legend(frameon=False, loc="upper center", bbox_to_anchor=(0.5, 1.13), ncol=len(parts), handlelength=1.4)
    finish(fig, "fig-herd-correct")


def fig_herd_recovery():
    meta_path = HERD / "herd_timeline_meta.csv"
    row_path = HERD / "herd_timeline_trials.csv"
    if not meta_path.is_file() or not row_path.is_file():
        note("missing herd timeline trials")
        return
    meta_rows = read_csv(meta_path)
    tl_rows = read_csv(row_path)
    has_mode = "mode" in meta_rows[0]
    varuna_meta = [r for r in meta_rows if (r["mode"] == "varuna" if has_mode else True)]
    rc_meta = [r for r in meta_rows if (r["mode"] == "rc_rebuild" if has_mode else False)]

    rec_v = [float(r["recovery_us"]) / 1000.0 for r in varuna_meta]
    record("herd_recovery", "recovery_ms", "raid", dist(rec_v))
    rec_rc = [float(r["recovery_us"]) / 1000.0 for r in rc_meta]
    if rec_rc:
        record("herd_recovery", "recovery_ms", "rc_rebuild", dist(rec_rc))

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.55), gridspec_kw={"width_ratios": [1.0, 1.85]})
    if rec_rc:
        labels = ["RC rebuild", "R-AID\n(DCQP)"]
        groups = [rec_rc, rec_v]
        colors = [NATIVE, RAID]
        hatches = ["", "///"]
    else:
        labels = ["R-AID\n(DCQP)"]
        groups = [rec_v]
        colors = [RAID]
        hatches = ["///"]
    draw_one_each(axes[0], labels, groups, colors, hatches)
    axes[0].set_ylabel("Recovery time (ms)")
    axes[0].set_title(f"(a) Recovery latency ({len(varuna_meta)} runs)", loc="left", pad=4)
    y_from_zero(axes[0], groups, 1.35)
    samples = [dist(g) for g in groups]
    annotate_bars(axes[0], np.arange(len(labels), dtype=float), samples, fmt="{:.2f} ms", pad_frac=0.04)
    if rec_rc:
        speedup = dist(rec_rc)["median"] / dist(rec_v)["median"]
        axes[0].annotate(
            f"{speedup:.1f}× faster",
            xy=(1.0, dist(rec_v)["median"] + axes[0].get_ylim()[1] * 0.14),
            ha="center",
            fontsize=7.2,
            fontweight="bold",
            color=RAID,
        )

    def trace_for(mode_name):
        by_t = {}
        for row in tl_rows:
            if has_mode and row["mode"] != mode_name:
                continue
            by_t.setdefault(int(row["t_us"]), []).append(float(row["kops"]))
        xs = sorted(by_t)
        # Drop any trailing empty sentinel bin beyond nominal record length
        if xs and xs[-1] >= 20000:
            xs = [x for x in xs if x < 20000]
        med, lo, hi = [], [], []
        for t in xs:
            s = dist(by_t[t])
            med.append(s["median"])
            lo.append(s["q1"])
            hi.append(s["q3"])
        return xs, med, lo, hi

    fail_ms = float(varuna_meta[0]["fail_us"]) / 1000.0
    if rec_rc:
        xs_rc, med_rc, lo_rc, hi_rc = trace_for("rc_rebuild")
        x_rc = [t / 1000.0 - fail_ms for t in xs_rc]
        axes[1].fill_between(x_rc, lo_rc, hi_rc, color=NATIVE, alpha=0.18, linewidth=0, zorder=1)
        axes[1].plot(x_rc, med_rc, color=NATIVE, linewidth=1.1, linestyle="--", zorder=2, label="RC rebuild")
    xs_v, med_v, lo_v, hi_v = trace_for("varuna")
    x_v = [t / 1000.0 - fail_ms for t in xs_v]
    axes[1].fill_between(x_v, lo_v, hi_v, color=RAID, alpha=0.22, linewidth=0, zorder=2)
    axes[1].plot(x_v, med_v, color=RAID, linewidth=1.2, zorder=3, label="R-AID (DCQP)")
    axes[1].axvline(0.0, color=INK, linewidth=0.6, linestyle=":", zorder=4)
    axes[1].axvspan(0.0, dist(rec_v)["median"], color=RAID, alpha=0.14, zorder=0)
    axes[1].set_xlim(-2.0, 9.0)
    ymax_hr = max(med_v) * 1.24 if med_v else 300
    axes[1].set_ylim(0, ymax_hr)
    axes[1].text(dist(rec_v)["median"] + 0.15, ymax_hr * 0.48, f"R-AID: {dist(rec_v)['median']:.2f} ms", ha="left", va="center", fontsize=6.6, color=RAID, fontweight="bold")
    if rec_rc:
        axes[1].annotate(
            "",
            xy=(0.05, ymax_hr * 0.16),
            xytext=(dist(rec_rc)["median"] - 0.05, ymax_hr * 0.16),
            arrowprops={"arrowstyle": "<->", "color": NATIVE, "lw": 0.75},
        )
        axes[1].text(dist(rec_rc)["median"] / 2.0, ymax_hr * 0.21, f"RC rebuild: {dist(rec_rc)['median']:.2f} ms", ha="center", va="bottom", fontsize=6.5, color=NATIVE)
    axes[1].set_xlabel("Time relative to QP failure (ms)")
    axes[1].set_ylabel("Throughput (K req/s)")
    axes[1].set_title("(b) Throughput trace (median ± IQR)", loc="left", pad=4)
    style_ax(axes[1])
    legend(axes[1], "lower right")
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
    if not threads:
        return
    slow_tp = [_by_threads(slow, "committed_ktps")[t] for t in threads]
    fast_tp = [_by_threads(fast, "committed_ktps")[t] for t in threads]
    slow_lat = [_by_threads(slow, "p50_us")[t] for t in threads]
    fast_lat = [_by_threads(fast, "p50_us")[t] for t in threads]
    for i, t in enumerate(threads):
        record("motor_slow", f"t{t}:ktps", "motor_varuna_slow", dist(slow_tp[i]))
        record("motor_slow", f"t{t}:p50_us", "motor_varuna_slow", dist(slow_lat[i]))
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.55))
    draw_line(axes[0], threads, fast_tp, RAID, "s", "R-AID (fast path)")
    draw_line(axes[0], threads, slow_tp, SLOW, "^", "R-AID (2-phase CAS)")
    draw_line(axes[1], threads, fast_lat, RAID, "s", "R-AID (fast path)")
    draw_line(axes[1], threads, slow_lat, SLOW, "^", "R-AID (2-phase CAS)")
    for ax, groups, ylabel, title in (
        (axes[0], fast_tp + slow_tp, "Committed (K txn/s)", "(a) Throughput"),
        (axes[1], fast_lat + slow_lat, "P50 latency (µs)", "(b) Latency"),
    ):
        log2_axis(ax, threads, [str(t) for t in threads])
        ax.set_xlabel("Threads")
        ax.set_ylabel(ylabel)
        ax.set_title(title, loc="left", pad=4)
        y_from_zero(ax, groups, pad=1.22)
    # Annotate delta at highest thread count
    tp_diff = (dist(slow_tp[-1])["median"] - dist(fast_tp[-1])["median"]) / dist(fast_tp[-1])["median"] * 100.0
    lat_diff = dist(slow_lat[-1])["median"] - dist(fast_lat[-1])["median"]
    axes[0].annotate(
        f"{tp_diff:+.1f}%",
        xy=(threads[-1], dist(slow_tp[-1])["median"]),
        xytext=(-32, 8),
        textcoords="offset points",
        fontsize=6.8,
        color=INK,
        ha="right",
        arrowprops={"arrowstyle": "-", "color": "#888888", "lw": 0.55},
    )
    axes[1].annotate(
        f"+{lat_diff:.0f} µs",
        xy=(threads[-1], dist(slow_lat[-1])["median"]),
        xytext=(-14, 7),
        textcoords="offset points",
        fontsize=6.8,
        color=INK,
        ha="right",
    )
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
    if not threads:
        return
    slow_path = MULTI / "motor_tpcc_slow.csv"
    slow_rows = read_csv(slow_path) if slow_path.is_file() else []
    slow_threads = sorted({int(r["threads"]) for r in slow_rows}) if slow_rows else []
    has_slow = slow_threads == threads

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.55))
    native_tp, raid_tp, slow_tp = [], [], []
    native_lat, raid_lat, slow_lat = [], [], []
    for count in threads:
        native_tp.append(trials(rows, "committed_ktps", system="motor_native", threads=count))
        raid_tp.append(trials(rows, "committed_ktps", system="motor_varuna", threads=count))
        native_lat.append(trials(rows, "p50_us", system="motor_native", threads=count))
        raid_lat.append(trials(rows, "p50_us", system="motor_varuna", threads=count))
        if has_slow:
            slow_tp.append(_by_threads(slow_rows, "committed_ktps")[count])
            slow_lat.append(_by_threads(slow_rows, "p50_us")[count])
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
    draw_line(axes[0], threads, raid_tp, RAID, "s", "R-AID (fast)")
    draw_line(axes[1], threads, native_lat, NATIVE, "o", "Native RC")
    draw_line(axes[1], threads, raid_lat, RAID, "s", "R-AID (fast)")
    all_tp = native_tp + raid_tp
    all_lat = native_lat + raid_lat
    if has_slow:
        draw_line(axes[0], threads, slow_tp, SLOW, "^", "R-AID (2-phase CAS)")
        draw_line(axes[1], threads, slow_lat, SLOW, "^", "R-AID (2-phase CAS)")
        all_tp = all_tp + slow_tp
        all_lat = all_lat + slow_lat
    for ax, groups, ylabel, title in (
        (axes[0], all_tp, "Committed (K txn/s)", "(a) Throughput"),
        (axes[1], all_lat, "P50 latency (µs)", "(b) P50 latency"),
    ):
        log2_axis(ax, threads, [str(t) for t in threads])
        ax.set_xlabel("Threads")
        ax.set_ylabel(ylabel)
        ax.set_title(title, loc="left", pad=4)
        y_from_zero(ax, groups, pad=1.24)
    _, _, last_tp_pct, _ = paired(rows, "committed_ktps", "motor_native", "motor_varuna", threads=threads[-1])
    _, _, last_lat_pct, last_lat_d = paired(rows, "p50_us", "motor_native", "motor_varuna", threads=threads[-1])
    axes[0].annotate(
        f"fast: {last_tp_pct['median']:+.1f}%",
        xy=(threads[-1], dist(raid_tp[-1])["median"]),
        xytext=(-14, 7),
        textcoords="offset points",
        fontsize=6.6,
        color=RAID,
        ha="right",
    )
    axes[1].annotate(
        f"fast: +{last_lat_d['median']:.0f} µs ({last_lat_pct['median']:+.1f}%)",
        xy=(threads[-1], dist(raid_lat[-1])["median"]),
        xytext=(-12, -14),
        textcoords="offset points",
        fontsize=6.6,
        color=RAID,
        ha="right",
    )
    legend(axes[0], "upper left")
    legend(axes[1], "lower right")
    finish(fig, "fig-motor-perf")


def _load_failover_group(path: Path, system_filter=None):
    if not path.is_file():
        return []
    out = []
    for row in read_csv(path):
        if system_filter is None or row["system"] == system_filter:
            out.append(row)
    return out


def fig_motor_failover():
    path = MULTI / "motor_failover_trials.csv"
    if not path.is_file():
        note("missing motor_failover_trials.csv")
        return
    rows = read_csv(path)
    slow_rows = _load_failover_group(MULTI / "motor_failover_slow.csv")
    rc_rows = _load_failover_group(MULTI / "motor_failover_rc_blocking.csv")

    finished = {"motor_blind": [], "motor_varuna": [], "motor_varuna_slow": []}
    incorrect_pct = {"motor_blind": [], "motor_varuna": [], "motor_varuna_slow": []}
    recovery = {"motor_blind": [], "motor_varuna": [], "motor_varuna_slow": [], "motor_rc_blocking": []}
    detect = {"motor_blind": [], "motor_varuna": [], "motor_varuna_slow": [], "motor_rc_blocking": []}
    native_abort = 0
    native_n = 0

    for row in rows + slow_rows + rc_rows:
        system = row["system"]
        if system == "motor_native":
            native_n += 1
            native_abort += int(row["aborted"])
            note(f"motor_failover native trial={row['trial']} aborted={row['aborted']} check={row['consistency_pass']}")
            continue
        decided = int(row["correct"]) + int(row["incorrect"])
        note(
            f"motor_failover {system} trial={row['trial']} correct={row['correct']} "
            f"incorrect={row['incorrect']} aborted={row['aborted']} check={row['consistency_pass']} "
            f"recovery_us={row['recovery_us']} detect_us={row.get('detect_us', '')}"
        )
        if system in finished and row["aborted"] == "0" and decided > 0:
            finished[system].append(100.0 * int(row["correct"]) / decided)
            incorrect_pct[system].append(100.0 * int(row["incorrect"]) / decided)
        if system in recovery and row.get("recovery_us"):
            recovery[system].append(float(row["recovery_us"]))
        if system in detect and row.get("detect_us"):
            detect[system].append(float(row["detect_us"]))
    note(f"motor_failover native aborted {native_abort}/{native_n}")

    for system in ("motor_blind", "motor_varuna", "motor_varuna_slow"):
        if finished[system]:
            record("motor_correct", "exact_pct", system, dist(finished[system]))

    # Figure: Correctness (Native RC vs Blind vs R-AID Fast vs R-AID 2-phase CAS)
    bar_labels = ["Native RC", "Blind\nretransmit", "R-AID\n(fast)"]
    exact_v = [0.0, dist(finished["motor_blind"])["median"], dist(finished["motor_varuna"])["median"]]
    inc_v = [0.0, dist(incorrect_pct["motor_blind"])["median"], dist(incorrect_pct["motor_varuna"])["median"]]
    abort_v = [100.0, 0.0, 0.0]
    dots = [[0.0] * max(native_n, 1), finished["motor_blind"], finished["motor_varuna"]]
    top_labels = ["0%\n(aborted)", f"{exact_v[1]:.1f}%", f"{exact_v[2]:.1f}%"]
    if finished["motor_varuna_slow"]:
        s_slow = dist(finished["motor_varuna_slow"])["median"]
        bar_labels.append("R-AID\n(2-phase CAS)")
        exact_v.append(s_slow)
        inc_v.append(dist(incorrect_pct["motor_varuna_slow"])["median"])
        abort_v.append(0.0)
        dots.append(finished["motor_varuna_slow"])
        top_labels.append(f"{s_slow:.1f}%")

    parts = [
        {"label": "Exactly-once", "color": OK_C, "hatch": "", "values": exact_v},
        {"label": "Replayed / incorrect", "color": DUP_C, "hatch": "xxx", "values": inc_v},
        {"label": "Aborted (no failover)", "color": LOST_C, "hatch": "...", "values": abort_v},
    ]
    fig, ax = plt.subplots(figsize=(6.8, 2.7))
    draw_stacked_bars(ax, bar_labels, parts, dots=dots, top_labels=top_labels)
    ax.set_ylim(0, 124)
    ax.set_ylabel("In-flight operations (%)")
    ax.set_title("Motor TPC-C recovery after ens1f0 link failure (5 trials each)", loc="left", pad=18)
    ax.legend(frameon=False, loc="upper center", bbox_to_anchor=(0.5, 1.13), ncol=3, handlelength=1.4)
    finish(fig, "fig-motor-correct")

    # Figure: Recovery breakdown (Post-switch recovery latency vs Pre-switch detection)
    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.65), gridspec_kw={"width_ratios": [1.35, 1.0]})

    rec_specs = []
    if recovery["motor_rc_blocking"]:
        rec_specs.append(("Wait for\nRC rebuild", [v / 1000.0 for v in recovery["motor_rc_blocking"]], NATIVE, ""))
    if recovery["motor_blind"]:
        rec_specs.append(("Blind\n(DCQP)", [v / 1000.0 for v in recovery["motor_blind"]], BLIND, "xxx"))
    if recovery["motor_varuna"]:
        rec_specs.append(("R-AID\n(fast)", [v / 1000.0 for v in recovery["motor_varuna"]], RAID, "///"))
    if recovery["motor_varuna_slow"]:
        rec_specs.append(("R-AID\n(2-ph CAS)", [v / 1000.0 for v in recovery["motor_varuna_slow"]], SLOW, "\\\\\\"))

    for lbl, vals, _, _ in rec_specs:
        record("motor_recovery", "post_switch_ms", lbl.replace("\n", " "), dist(vals))
    draw_one_each(
        axes[0],
        [s[0] for s in rec_specs],
        [s[1] for s in rec_specs],
        [s[2] for s in rec_specs],
        [s[3] for s in rec_specs],
    )
    if recovery["motor_rc_blocking"]:
        axes[0].set_yscale("log")
        ymin = min(0.05, max(1e-3, min(min(s[1]) for s in rec_specs if s[1]) * 0.4))
        axes[0].set_ylim(ymin, max(max(s[1]) for s in rec_specs) * 5.5)
        for x, (_, vals, _, _) in enumerate(rec_specs):
            med = dist(vals)["median"]
            top = max(vals)
            if med >= 500:
                txt = f"{med / 1000.0:.2f} s"
            elif med >= 1.0:
                txt = f"{med:.1f} ms"
            else:
                txt = f"{med:.2f} ms"
            axes[0].text(x, max(top, ymin * 2.0) * 1.35, txt, ha="center", va="bottom", fontsize=6.8, color=INK)
        speedup = dist(rec_specs[0][1])["median"] / dist([v / 1000.0 for v in recovery["motor_varuna"]])["median"]
        axes[0].text(
            len(rec_specs) - 1.5,
            max(max(s[1]) for s in rec_specs) * 0.35,
            f"~{speedup:.0f}× faster\nvia DCQP",
            ha="center",
            va="center",
            fontsize=7.2,
            fontweight="bold",
            color=RAID,
        )
    else:
        y_from_zero(axes[0], [s[1] for s in rec_specs], 1.38)
        annotate_bars(axes[0], np.arange(len(rec_specs), dtype=float), [dist(s[1]) for s in rec_specs], fmt="{:.1f} ms")
    axes[0].set_ylabel("Recovery after switch (ms)")
    axes[0].set_title("(a) Recovery after NIC switch", loc="left", pad=4)

    det_specs = []
    if detect["motor_rc_blocking"]:
        det_specs.append(("RC\nrebuild", [v / 1e6 for v in detect["motor_rc_blocking"]], NATIVE, ""))
    if detect["motor_blind"]:
        det_specs.append(("Blind", [v / 1e6 for v in detect["motor_blind"]], BLIND, "xxx"))
    if detect["motor_varuna"]:
        det_specs.append(("R-AID\n(fast)", [v / 1e6 for v in detect["motor_varuna"]], RAID, "///"))
    if detect["motor_varuna_slow"]:
        det_specs.append(("R-AID\n(2-ph)", [v / 1e6 for v in detect["motor_varuna_slow"]], SLOW, "\\\\\\"))
    for lbl, vals, _, _ in det_specs:
        record("motor_recovery", "detect_s", lbl.replace("\n", " "), dist(vals))
    draw_one_each(
        axes[1],
        [s[0] for s in det_specs],
        [s[1] for s in det_specs],
        [s[2] for s in det_specs],
        [s[3] for s in det_specs],
    )
    y_from_zero(axes[1], [s[1] for s in det_specs], 1.35)
    for x, (_, vals, _, _) in enumerate(det_specs):
        med = dist(vals)["median"]
        top = max(vals)
        txt = f"{med:.2f} s" if med >= 0.05 else f"{med * 1000.0:.1f} ms"
        axes[1].text(x, top + axes[1].get_ylim()[1] * 0.025, txt, ha="center", va="bottom", fontsize=6.8, color=INK)
    axes[1].set_ylabel("Detection (s)")
    axes[1].set_title("(b) Fault detection latency", loc="left", pad=4)
    finish(fig, "fig-motor-recovery")
    fig_motor_timeline()


def _motor_traces(prefix="varuna"):
    folder = MULTI / "timelines"
    traces = []
    metas = []
    if not folder.is_dir():
        return traces, metas
    for meta_path in sorted(folder.glob(f"{prefix}_*_meta.csv")):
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
        metas.append(meta)
    return traces, metas


def _binned_zero_filled(traces, start, end, width):
    """Bin traces in [start, end) with zero-fill inside observed trace span.

    A missing probe inside a trace's active window [first_t, last_t] means the
    worker was stalled (0 K txn/s) rather than unmeasured.
    """
    spans = [(min(t for t, _ in tr), max(t for t, _ in tr)) for tr in traces if tr]
    xs, med, lo, hi = [], [], [], []
    edge = start
    while edge < end:
        nxt = edge + width
        mid = edge + width / 2.0
        chosen = []
        for tr, (t_min, t_max) in zip(traces, spans):
            if mid < t_min or mid > t_max:
                continue
            values = [y for t, y in tr if edge <= t < nxt]
            if values:
                chosen.append(sum(values) / len(values))
            else:
                chosen.append(0.0)
        if chosen:
            sample = dist(chosen)
            xs.append(mid)
            med.append(sample["median"])
            lo.append(sample["q1"])
            hi.append(sample["q3"])
        edge = nxt
    return xs, med, lo, hi


def fig_motor_timeline():
    varuna_traces, varuna_metas = _motor_traces("varuna")
    if not varuna_traces:
        note("missing motor timelines")
        return
    rc_traces, rc_metas = _motor_traces("rc_blocking")

    detect_ms = dist([float(m["detect_us"]) / 1000.0 for m in varuna_metas if float(m.get("detect_us", 0)) > 0])["median"]
    rc_ready_ms = dist([float(m["rc_ready_us"]) / 1000.0 for m in varuna_metas if float(m.get("rc_ready_us", 0)) > 0])["median"] if any(float(m.get("rc_ready_us", 0)) > 0 for m in varuna_metas) else None
    rec_v_ms = dist([float(m["recovery_us"]) / 1000.0 for m in varuna_metas if float(m.get("recovery_us", 0)) > 0])["median"]
    rec_rc_ms = dist([float(m["recovery_us"]) / 1000.0 for m in rc_metas if float(m.get("recovery_us", 0)) > 0])["median"] if rc_metas else None

    fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.65), gridspec_kw={"width_ratios": [1.25, 1.0]})

    # Panel (a): Full failover lifecycle including detection, DCQP phase, and background RC ready
    ax = axes[0]
    ax.axvspan(-detect_ms, 0, color="#ECECEC", alpha=0.85, zorder=0)
    if rc_traces:
        xs_r, med_r, lo_r, hi_r = _binned_zero_filled(rc_traces, -2200, 4100, 100)
        ax.fill_between([x / 1000.0 for x in xs_r], lo_r, hi_r, color=NATIVE, alpha=0.14, linewidth=0, zorder=1)
        ax.plot([x / 1000.0 for x in xs_r], med_r, color=NATIVE, linewidth=1.05, linestyle="--", zorder=2, label="Wait for RC rebuild")
    xs_v, med_v, lo_v, hi_v = _binned_zero_filled(varuna_traces, -2200, 4100, 100)
    ax.fill_between([x / 1000.0 for x in xs_v], lo_v, hi_v, color=RAID, alpha=0.22, linewidth=0, zorder=2)
    ax.plot([x / 1000.0 for x in xs_v], med_v, color=RAID, linewidth=1.15, zorder=3, label="R-AID (DCQP + bg RC)")
    ax.axvline(0.0, color=INK, linewidth=0.65, linestyle=":", zorder=4)
    if rc_ready_ms:
        ax.axvline(rc_ready_ms / 1000.0, color=RAID, linewidth=0.6, linestyle="-.", alpha=0.75, zorder=3)
    ymax_a = max(max(hi_v, default=6.0), max(hi_r, default=6.0) if rc_traces else 6.0) * 1.24
    ax.set_xlim(-2.2, 4.1)
    ax.set_ylim(0, ymax_a)
    ax.text(-detect_ms / 2000.0, ymax_a * 0.88, "RC timeout\ndetection", ha="center", va="top", fontsize=6.4, color="#555555")
    if rc_ready_ms:
        ax.text(rc_ready_ms / 1000.0 + 0.08, ymax_a * 0.67, "BG RC\nready", ha="left", va="top", fontsize=6.4, color=RAID)
    ax.set_xlabel("Time from NIC switch (s)")
    ax.set_ylabel("Committed (K txn/s)")
    ax.set_title("(a) Full failover lifecycle (100 ms bins)", loc="left", pad=4)
    style_ax(ax)
    legend(ax, "upper right")

    # Panel (b): Post-switch window highlighting immediate DCQP takeover vs RC blocking stall
    ax = axes[1]
    zoom_end = 2200 if rc_traces else 1200
    if rc_traces:
        xs_r, med_r, lo_r, hi_r = _binned_zero_filled(rc_traces, -100, zoom_end, 50)
        ax.fill_between(xs_r, lo_r, hi_r, color=NATIVE, alpha=0.15, linewidth=0, zorder=1)
        ax.plot(xs_r, med_r, color=NATIVE, linewidth=1.05, linestyle="--", zorder=2, label="Wait for RC")
    xs_v, med_v, lo_v, hi_v = _binned_zero_filled(varuna_traces, -100, zoom_end, 50)
    ax.fill_between(xs_v, lo_v, hi_v, color=RAID, alpha=0.22, linewidth=0, zorder=2)
    ax.plot(xs_v, med_v, color=RAID, linewidth=1.15, zorder=3, label="R-AID (DCQP)")
    ax.axvline(0.0, color=INK, linewidth=0.65, linestyle=":", zorder=4)
    if rec_rc_ms:
        ax.axvline(rec_rc_ms, color=NATIVE, linewidth=0.6, linestyle=":", alpha=0.8, zorder=3)
    ymax_b = max(max(hi_v, default=5.0), max(hi_r, default=5.0) if rc_traces else 5.0) * 1.28
    ax.set_xlim(-100, zoom_end)
    ax.set_ylim(0, ymax_b)
    ax.text(60, ymax_b * 0.90, f"DCQP resumes in {rec_v_ms:.1f} ms", ha="left", va="top", fontsize=6.6, color=RAID, fontweight="bold")
    if rec_rc_ms:
        ax.annotate(
            "",
            xy=(30, ymax_b * 0.14),
            xytext=(rec_rc_ms - 60, ymax_b * 0.14),
            arrowprops={"arrowstyle": "<->", "color": NATIVE, "lw": 0.75},
        )
        ax.text(rec_rc_ms * 0.48, ymax_b * 0.18, f"RC stalled ({rec_rc_ms / 1000.0:.2f} s)", ha="center", va="bottom", fontsize=6.5, color=NATIVE)
    ax.set_xlabel("Time after NIC switch (ms)")
    ax.set_ylabel("Committed (K txn/s)")
    ax.set_title("(b) Immediate post-switch window", loc="left", pad=4)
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
    fig_herd_imm_scale()
    fig_herd_correct()
    fig_herd_recovery()
    fig_motor_perf()
    fig_slow_path()
    fig_motor_failover()
    write_summary()


if __name__ == "__main__":
    main()
