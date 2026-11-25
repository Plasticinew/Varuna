#!/usr/bin/env python3
"""Generate publication-quality Milestone 3 (M3) evaluation figures."""

import csv
import os
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

ROOT = "/users/X1aoyang/Varuna"
OUT_DIR = os.path.join(ROOT, "tests/eval/results/m3")


def read_csv(path):
    with open(path, "r", newline="") as f:
        return list(csv.DictReader(f))


def plot_scale_sweep():
    rows = read_csv(os.path.join(OUT_DIR, "scale_sweep.csv"))
    modes = {
        "disabled": ("Pure-Verbs Batched RC (kDisabled)", "#d95f02", "o", "-"),
        "always": ("DcBridgePlugin Always (kAlways)", "#1b9e77", "s", "-"),
        "auto": ("Calibrated Auto (kAutoByThreshold=16)", "#7570b3", "^", "--"),
    }

    fig, axes = plt.subplots(1, 2, figsize=(13.2, 5.2), dpi=160)

    # Panel A: Primary Route Switch Latency (p50 & p99) vs Concurrent Failing QPs
    ax = axes[0]
    for mode_key, (label, color, marker, ls) in modes.items():
        sub = sorted([r for r in rows if r["dc_mode"] == mode_key], key=lambda x: int(x["qps"]))
        if not sub:
            continue
        qps = [int(r["qps"]) for r in sub]
        sw_p50_ms = [max(0.2, float(r["sw_p50_us"]) / 1000.0) for r in sub]
        sw_p99_ms = [max(0.2, float(r["sw_p99_us"]) / 1000.0) for r in sub]
        ax.plot(qps, sw_p50_ms, marker=marker, linestyle=ls, linewidth=2.2,
                markersize=7, color=color, label=f"{label} (p50)")
        if mode_key in ("disabled", "always"):
            ax.fill_between(qps, sw_p50_ms, sw_p99_ms, color=color, alpha=0.14)

    ax.axvline(16, color="#444444", linestyle=":", linewidth=1.5)
    ax.text(17.5, 420, "Calibrated Threshold\n(qp_threshold = 16)", fontsize=9.2, color="#333333")
    ax.set_xscale("log", basex=2)
    ax.set_yscale("log")
    ax.set_xticks([1, 8, 32, 128, 512])
    ax.get_xaxis().set_major_formatter(matplotlib.ticker.ScalarFormatter())
    ax.set_xlabel("Concurrent Failing QPs per Node Pair", fontsize=11)
    ax.set_ylabel("Primary Failover Switch Latency (ms, log scale)", fontsize=11)
    ax.set_title("(a) Multi-QP Failover Switch Time (p50 + p99 band)", fontsize=11.5, fontweight="bold")
    ax.grid(True, which="both", linestyle="--", alpha=0.35)
    ax.legend(fontsize=8.6, loc="upper left")

    # Panel B: Worst-Case Application Op Latency During Failover Window
    ax2 = axes[1]
    for mode_key, (label, color, marker, ls) in modes.items():
        sub = sorted([r for r in rows if r["dc_mode"] == mode_key], key=lambda x: int(x["qps"]))
        if not sub:
            continue
        qps = [int(r["qps"]) for r in sub]
        op_max_ms = [float(r["op_max_us"]) / 1000.0 for r in sub]
        ax2.plot(qps, op_max_ms, marker=marker, linestyle=ls, linewidth=2.2,
                 markersize=7, color=color, label=label)

    ax2.axvline(16, color="#444444", linestyle=":", linewidth=1.5)
    ax2.annotate("118x faster p50 switch (374 ms -> 3.17 ms)\n110x lower max op stall (474 ms -> 4.31 ms)",
                 xy=(512, 4.31), xytext=(26, 210),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.2),
                 fontsize=9.0, bbox=dict(boxstyle="round,pad=0.3", fc="#f8f9fa", ec="#cccccc"))
    ax2.set_xscale("log", basex=2)
    ax2.set_yscale("log")
    ax2.set_xticks([1, 8, 32, 128, 512])
    ax2.get_xaxis().set_major_formatter(matplotlib.ticker.ScalarFormatter())
    ax2.set_xlabel("Concurrent Failing QPs per Node Pair", fontsize=11)
    ax2.set_ylabel("Max Application RMA Op Latency Across Fault (ms)", fontsize=11)
    ax2.set_title("(b) End-to-End Application Tail Stall Under Live CAS+Write", fontsize=11.5, fontweight="bold")
    ax2.grid(True, which="both", linestyle="--", alpha=0.35)
    ax2.legend(fontsize=8.6, loc="upper left")

    fig.suptitle("R-AID M3 Hardware Scale Sweep (Dual ConnectX-5 100GbE): Pure-Verbs RC vs Pluggable DCQP Bridge",
                 fontsize=12.5, fontweight="bold", y=1.02)
    fig.tight_layout()
    out_path = os.path.join(OUT_DIR, "m3_scale_sweep.png")
    fig.savefig(out_path, bbox_inches="tight")
    plt.close(fig)
    print(f"Saved {out_path}")


def plot_setup_and_detect():
    setup_rows = read_csv(os.path.join(OUT_DIR, "setup_cmp.csv"))
    detect_rows = read_csv(os.path.join(OUT_DIR, "detect_cmp.csv"))

    fig, axes = plt.subplots(1, 2, figsize=(13.2, 5.1), dpi=160)

    # Panel A: Connection Setup Latency (Legacy rdma_cm vs Pure Verbs OOB)
    ax = axes[0]
    setup_styles = {
        "legacy_rdmacm": ("Legacy zQP (rdma_cm sequential)", "#e41a1c", "o", "-"),
        "setup_seq": ("Zero-rdma_cm Pure Verbs OOB (Sequential)", "#377eb8", "s", "--"),
        "setup_batch": ("Zero-rdma_cm Pure Verbs OOB (1-RTT Batched)", "#4daf4a", "^", "-"),
    }
    for key, (label, color, marker, ls) in setup_styles.items():
        sub = sorted([r for r in setup_rows if r["mode"] == key], key=lambda x: int(x["qps"]))
        qps = [int(r["qps"]) for r in sub]
        ms = [float(r["open_ms"]) for r in sub]
        ax.plot(qps, ms, marker=marker, linestyle=ls, linewidth=2.2, markersize=7,
                color=color, label=label)

    ax.annotate("4,594 ms -> 875 ms\n(5.25x faster @ 512 QPs,\n0 rdma_cm / ARP / MAD)",
                xy=(512, 875.3), xytext=(28, 1900),
                arrowprops=dict(arrowstyle="->", color="#222222", lw=1.2),
                fontsize=9.0, bbox=dict(boxstyle="round,pad=0.3", fc="#f8f9fa", ec="#cccccc"))
    ax.set_xscale("log", basex=2)
    ax.set_yscale("log")
    ax.set_xticks([1, 8, 32, 64, 128, 512])
    ax.get_xaxis().set_major_formatter(matplotlib.ticker.ScalarFormatter())
    ax.set_xlabel("Number of Opened RC QPs", fontsize=11)
    ax.set_ylabel("Total Connection Setup Time (ms, log scale)", fontsize=11)
    ax.set_title("(a) Multi-QP Connection Setup: Legacy rdma_cm vs Zero-rdma_cm OOB", fontsize=11.2, fontweight="bold")
    ax.grid(True, which="both", linestyle="--", alpha=0.35)
    ax.legend(fontsize=8.6, loc="upper left")

    # Panel B: Detection & End-to-End Recovery Stall Comparison
    ax2 = axes[1]
    labels = []
    vals = []
    colors = []
    for r in detect_rows:
        m = r["mode"]
        to = int(r["rc_ack_timeout"])
        stall = float(r["recovery_stall_ms"])
        if m == "unilateral_timeout" and to == 17:
            labels.append("Unilateral RC Timeout\n(rc_ack_timeout=17)")
            colors.append("#e41a1c")
        elif m == "unilateral_timeout" and to == 14:
            labels.append("Tuned Unilateral Timeout\n(rc_ack_timeout=14)")
            colors.append("#ff7f00")
        else:
            labels.append("Bilateral NicMonitor +\nTcpBond kNicEvent Push")
            colors.append("#2ca02c")
        vals.append(stall)

    x = np.arange(len(labels))
    bars = ax2.bar(x, vals, width=0.52, color=colors, edgecolor="#333333", linewidth=1.0)
    ax2.set_yscale("log")
    ax2.set_ylim(1.0, 2800.0)
    ax2.set_xticks(x)
    ax2.set_xticklabels(labels, fontsize=9.5)
    ax2.set_ylabel("End-to-End Failover Stall Latency (ms, log scale)", fontsize=11)
    ax2.set_title("(b) Remote NIC Down Recovery: Unilateral Timeout vs Bilateral Push", fontsize=11.2, fontweight="bold")
    ax2.grid(True, axis="y", which="both", linestyle="--", alpha=0.35)

    for bar, v in zip(bars, vals):
        ax2.text(bar.get_x() + bar.get_width() / 2.0, v * 1.18,
                 f"{v:.2f} ms", ha="center", va="bottom", fontsize=9.8, fontweight="bold")

    speedup = int(round(vals[0] / max(0.01, vals[2])))
    ax2.annotate(f"{speedup}x faster than\ndefault RC timeout!",
                 xy=(2, vals[2]), xytext=(1.02, 95),
                 arrowprops=dict(arrowstyle="->", color="#1b7837", lw=1.3),
                 fontsize=9.5, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.3", fc="#e8f5e9", ec="#2ca02c"))

    fig.suptitle("R-AID Architectural Gains: Control-Plane Setup & Bilateral Fast Fault Propagation",
                 fontsize=12.5, fontweight="bold", y=1.02)
    fig.tight_layout()
    out_path = os.path.join(OUT_DIR, "m3_setup_and_detect.png")
    fig.savefig(out_path, bbox_inches="tight")
    plt.close(fig)
    print(f"Saved {out_path}")


if __name__ == "__main__":
    plot_scale_sweep()
    plot_setup_and_detect()
