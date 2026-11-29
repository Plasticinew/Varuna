#!/usr/bin/env python3
"""Plot R-AID FAA vs Native RDMA FAA benchmark results (4-panel figure)."""

import collections
import csv
import os
import statistics
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

CSV_PATH = "tests/eval/results/faa_bench/faa_bench.csv"
OUT_PNG = "tests/eval/figures/fig-faa-perf.png"
OUT_PDF = "tests/eval/figures/fig-faa-perf.pdf"

STYLE = {
    "native_rdma_faa": {
        "label": "Native RDMA FAA (libibverbs RC)",
        "color": "#1f2937",
        "marker": "o",
        "ls": "-",
    },
    "raid_faa_blind_chain": {
        "label": "R-AID FAA Blind (PostSendChain)",
        "color": "#2563eb",
        "marker": "s",
        "ls": "--",
    },
    "raid_faa_blind_api": {
        "label": "R-AID FAA Blind (Sync API)",
        "color": "#0ea5e9",
        "marker": "^",
        "ls": "-.",
    },
    "raid_faa_cas": {
        "label": "R-AID FAA CAS Exactly-Once",
        "color": "#dc2626",
        "marker": "D",
        "ls": "-",
    },
    "raid_faa_tcp": {
        "label": "R-AID FAA Two-Sided TCP (Old)",
        "color": "#9ca3af",
        "marker": "v",
        "ls": ":",
    },
}


def load_stats(path):
    grouped = collections.defaultdict(list)
    with open(path, newline="") as f:
        for row in csv.DictReader(f):
            key = (row["bench"], row["variant"], int(row["threads"]), int(row["depth"]))
            grouped[key].append(row)

    stats = {}
    for k, vals in grouped.items():
        kops = [float(x["kops"]) for x in vals]
        p50 = [float(x["p50_us"]) for x in vals]
        p99 = [float(x["p99_us"]) for x in vals]
        stats[k] = {
            "kops_mean": statistics.mean(kops),
            "kops_std": statistics.stdev(kops) if len(kops) > 1 else 0.0,
            "p50_mean": statistics.mean(p50),
            "p99_mean": statistics.mean(p99),
        }
    return stats


def main():
    stats = load_stats(CSV_PATH)
    os.makedirs(os.path.dirname(OUT_PNG), exist_ok=True)

    plt.rcParams.update(
        {
            "font.size": 10,
            "axes.titlesize": 11,
            "axes.titleweight": "bold",
            "axes.labelsize": 10,
            "axes.grid": True,
            "grid.alpha": 0.28,
            "grid.linestyle": "--",
            "legend.fontsize": 8.5,
        }
    )

    fig, axes = plt.subplots(2, 2, figsize=(12.2, 8.6), dpi=180)
    fig.suptitle(
        "R-AID One-Sided FAA vs. Native RDMA FAA (2-Node ConnectX-5 100GbE RoCEv2)",
        fontsize=13,
        fontweight="bold",
        y=0.98,
    )

    # Panel A: Single-thread latency (P50 & P99)
    ax = axes[0, 0]
    variants_a = [
        "native_rdma_faa",
        "raid_faa_blind_chain",
        "raid_faa_blind_api",
        "raid_faa_cas",
        "raid_faa_tcp",
    ]
    short_names = [
        "Native\nRDMA",
        "R-AID Blind\n(Chain)",
        "R-AID Blind\n(API)",
        "R-AID CAS\n(Ex-Once)",
        "R-AID TCP\n(2-Sided)",
    ]
    x = np.arange(len(variants_a))
    w = 0.36
    p50_vals = [stats[("latency_1t", v, 1, 1)]["p50_mean"] for v in variants_a]
    p99_vals = [stats[("latency_1t", v, 1, 1)]["p99_mean"] for v in variants_a]
    colors_a = [STYLE[v]["color"] for v in variants_a]

    b1 = ax.bar(x - w / 2, p50_vals, width=w, color=colors_a, alpha=0.92, label="P50 Latency")
    b2 = ax.bar(
        x + w / 2,
        p99_vals,
        width=w,
        color=colors_a,
        alpha=0.45,
        edgecolor=colors_a,
        linewidth=1.1,
        hatch="//",
        label="P99 Latency",
    )
    ax.set_yscale("log")
    ax.set_ylim(2, 180)
    ax.set_xticks(x)
    ax.set_xticklabels(short_names, fontsize=8.8)
    ax.set_ylabel("Latency (µs, log scale)")
    ax.set_title("(a) Single-Thread Latency (Depth=1, Uncontended)")
    for rect, val in zip(b1, p50_vals):
        ax.text(
            rect.get_x() + rect.get_width() / 2,
            val * 1.12,
            f"{val:.2f}",
            ha="center",
            va="bottom",
            fontsize=7.8,
            fontweight="bold",
        )
    for rect, val in zip(b2, p99_vals):
        ax.text(
            rect.get_x() + rect.get_width() / 2,
            val * 1.12,
            f"{val:.1f}",
            ha="center",
            va="bottom",
            fontsize=7.5,
            color="#374151",
        )
    ax.legend(loc="upper left", frameon=True)

    # Panel B: Pipelined batch depth (1T)
    ax = axes[0, 1]
    depths = [1, 2, 4, 8, 16, 32]
    for v in ["native_rdma_faa", "raid_faa_blind_chain"]:
        ys = [stats[("pipeline_1t", v, 1, d)]["kops_mean"] for d in depths]
        es = [stats[("pipeline_1t", v, 1, d)]["kops_std"] for d in depths]
        st = STYLE[v]
        ax.errorbar(
            depths,
            ys,
            yerr=es,
            label=st["label"],
            color=st["color"],
            marker=st["marker"],
            linestyle=st["ls"],
            linewidth=2.0,
            markersize=6,
            capsize=3,
        )
    # Reference horizontal line for 1T CAS-FAA
    cas_1t = stats[("latency_1t", "raid_faa_cas", 1, 1)]["kops_mean"]
    ax.axhline(
        cas_1t,
        color=STYLE["raid_faa_cas"]["color"],
        linestyle=":",
        linewidth=1.5,
        label=f"R-AID CAS Exactly-Once (1T, D=1: {cas_1t:.0f} Kops/s)",
    )
    try:
        ax.set_xscale("log", base=2)
    except ValueError:
        ax.set_xscale("log", basex=2)
    ax.set_xticks(depths)
    ax.set_xticklabels([str(d) for d in depths])
    ax.set_xlabel("Doorbell Pipeline Batch Depth (WRs)")
    ax.set_ylabel("Throughput (Kops/s)")
    ax.set_ylim(0, 1450)
    ax.set_title("(b) Single-Thread Pipelined FAA Throughput")
    ax.annotate(
        "96.0% of Native\n(1.20 vs 1.25 Mops/s)",
        xy=(32, stats[("pipeline_1t", "raid_faa_blind_chain", 1, 32)]["kops_mean"]),
        xytext=(5.2, 1230),
        arrowprops=dict(arrowstyle="->", color="#2563eb", lw=1.2),
        fontsize=8.5,
        color="#1d4ed8",
        fontweight="bold",
    )
    ax.legend(loc="lower right", frameon=True)

    # Panel C: Multi-thread Disjoint Counters
    ax = axes[1, 0]
    threads = [1, 2, 4, 8]
    for v in variants_a:
        ys = [stats[("scale_disjoint", v, t, 1)]["kops_mean"] for t in threads]
        es = [stats[("scale_disjoint", v, t, 1)]["kops_std"] for t in threads]
        st = STYLE[v]
        ax.errorbar(
            threads,
            ys,
            yerr=es,
            label=st["label"],
            color=st["color"],
            marker=st["marker"],
            linestyle=st["ls"],
            linewidth=2.0,
            markersize=6,
            capsize=3,
        )
    ax.set_xticks(threads)
    ax.set_xlabel("Concurrent Worker Threads (1 Queue / Thread)")
    ax.set_ylabel("Aggregate Throughput (Kops/s)")
    ax.set_ylim(0, 2050)
    ax.set_title("(c) Multi-Thread Scaling — Disjoint Counters (Uncontended)")
    ax.annotate(
        "797 Kops/s (44.7× TCP)\n7.4× scaling (1T → 8T)",
        xy=(8, stats[("scale_disjoint", "raid_faa_cas", 8, 1)]["kops_mean"]),
        xytext=(4.3, 210),
        arrowprops=dict(arrowstyle="->", color="#dc2626", lw=1.2),
        fontsize=8.5,
        color="#b91c1c",
        fontweight="bold",
    )
    ax.legend(loc="upper left", frameon=True)

    # Panel D: Multi-thread Contended Single Counter
    ax = axes[1, 1]
    for v in variants_a:
        ys = [stats[("scale_contended", v, t, 1)]["kops_mean"] for t in threads]
        es = [stats[("scale_contended", v, t, 1)]["kops_std"] for t in threads]
        st = STYLE[v]
        ax.errorbar(
            threads,
            ys,
            yerr=es,
            label=st["label"],
            color=st["color"],
            marker=st["marker"],
            linestyle=st["ls"],
            linewidth=2.0,
            markersize=6,
            capsize=3,
        )
    ax.set_xticks(threads)
    ax.set_xlabel("Concurrent Worker Threads (Single Shared 8B Counter)")
    ax.set_ylabel("Aggregate Throughput (Kops/s)")
    ax.set_ylim(0, 1750)
    ax.set_title("(d) Multi-Thread Scaling — Single Hot-Spot Counter (Contended)")
    ax.annotate(
        "99.9% of Native\n(1.52 Mops/s)",
        xy=(8, stats[("scale_contended", "raid_faa_blind_chain", 8, 1)]["kops_mean"]),
        xytext=(4.7, 1540),
        arrowprops=dict(arrowstyle="->", color="#2563eb", lw=1.2),
        fontsize=8.5,
        color="#1d4ed8",
        fontweight="bold",
    )
    ax.annotate(
        "104 Kops/s (~1/(2 RTT))\n6.0× TCP, Zero Double-Apply",
        xy=(8, stats[("scale_contended", "raid_faa_cas", 8, 1)]["kops_mean"]),
        xytext=(3.2, 340),
        arrowprops=dict(arrowstyle="->", color="#dc2626", lw=1.2),
        fontsize=8.3,
        color="#b91c1c",
        fontweight="bold",
    )
    ax.legend(loc="upper left", frameon=True)

    plt.tight_layout(rect=[0, 0, 1, 0.95])
    plt.savefig(OUT_PNG, dpi=180)
    plt.savefig(OUT_PDF)
    print(f"Saved {OUT_PNG} and {OUT_PDF}")


if __name__ == "__main__":
    main()
