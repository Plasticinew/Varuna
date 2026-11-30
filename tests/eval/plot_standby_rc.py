#!/usr/bin/env python3
"""Plot R-AID Adaptive DCQP (1x) vs. Pre-Created Hot-Standby RC QPs (2x / 4x / 8x)."""

import csv
import os
import shutil
import statistics

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker
import numpy as np

ROOT = "/users/X1aoyang/Varuna"
CSV_PATH = os.path.join(ROOT, "tests/eval/results/standby_rc/standby_rc_scale.csv")
FIG_DIR = os.path.join(ROOT, "tests/eval/figures")
EN_FIG_DIR = "/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_en/figures"
ZH_FIG_DIR = "/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_zh/figures"
os.makedirs(FIG_DIR, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 8.8,
    "axes.titlesize": 9.5,
    "axes.labelsize": 8.8,
    "xtick.labelsize": 8.2,
    "ytick.labelsize": 8.2,
    "legend.fontsize": 7.6,
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
    "axes.spines.top": False,
    "axes.spines.right": False,
})

C_GREEN = "#009E73"
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_RED = "#CC3311"


def main():
    with open(CSV_PATH, "r", newline="") as f:
        rows = list(csv.DictReader(f))

    qps_list = [64, 256, 512, 1024]
    series = [
        ("raid_dc_1x", "R-AID DCQP (1× RC + O(1) DC)", C_GREEN, "^", "-"),
        ("standby_rc_2x", "Standby RC 2× (K=2 Diag.)", C_BLUE, "o", "--"),
        ("standby_rc_4x", "Standby RC 4× (K² / K=4)", C_ORANGE, "s", "-."),
        ("standby_rc_8x", "Standby RC 8× (Multi-Rail)", C_RED, "D", ":"),
    ]

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.2, 2.55))

    for key, label, color, marker, ls in series:
        s_med, p_med = [], []
        for n in qps_list:
            sub = [r for r in rows if r["mode"] == key and int(r["logical_qps"]) == n]
            s_med.append(statistics.median([float(r["setup_ms"]) / 1000.0 for r in sub]))
            p_med.append(statistics.median([float(r["pair_vmpin_mib"]) for r in sub]))
        ax1.plot(qps_list, s_med, marker=marker, ls=ls, lw=1.8, ms=5.0, color=color, label=label)
        ax2.plot(qps_list, p_med, marker=marker, ls=ls, lw=1.8, ms=5.0, color=color, label=label)

    for ax in (ax1, ax2):
        try:
            ax.set_xscale("log", base=2)
        except (TypeError, ValueError):
            ax.set_xscale("log", basex=2)
        ax.set_xticks(qps_list)
        ax.get_xaxis().set_major_formatter(mticker.ScalarFormatter())
        ax.set_xlabel("Logical Queues N per Peer Pair")
        ax.grid(True, which="both", ls="--", alpha=0.3)

    ax1.annotate("5.7× slower setup\n(10.23s vs. 1.79s)",
                 xy=(1024, 10.23), xytext=(110, 7.6),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.0),
                 fontsize=7.5, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.22", fc="#FDECEC", ec=C_RED))
    ax1.set_ylabel("Cold-Start Setup (s)")
    ax1.set_title("(a) Cold-Start Bring-Up Latency", fontweight="bold")
    ax1.legend(loc="upper left", frameon=True, framealpha=0.92, fontsize=7.0)

    ax2.annotate("7.4× pinned DRAM\n(2,129 vs. 287 MiB)",
                 xy=(1024, 2129.0), xytext=(105, 1580),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.0),
                 fontsize=7.5, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.22", fc="#FDECEC", ec=C_RED))
    ax2.set_ylabel("Pairwise Pinned VmPin (MiB)")
    ax2.set_title("(b) Pinned RDMA Memory Footprint", fontweight="bold")

    fig.tight_layout(w_pad=1.4)
    for ext in ("pdf", "png"):
        out = os.path.join(FIG_DIR, f"fig-standby-rc-cmp.{ext}")
        fig.savefig(out, bbox_inches="tight", dpi=220)
        for dst_dir in (EN_FIG_DIR, ZH_FIG_DIR):
            if os.path.isdir(dst_dir):
                shutil.copy2(out, os.path.join(dst_dir, f"fig-standby-rc-cmp.{ext}"))
    plt.close(fig)
    print("Generated fig-standby-rc-cmp.pdf / .png")


if __name__ == "__main__":
    main()
