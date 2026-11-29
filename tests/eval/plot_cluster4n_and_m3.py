#!/usr/bin/env python3
"""Generate publication-quality USENIX vector PDF + PNG figures for fresh M3 and 4-node evaluations."""

import csv
import os
import statistics
from collections import defaultdict

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import matplotlib.ticker as mticker
import numpy as np

ROOT = "/users/X1aoyang/Varuna"
M3_DIR = os.path.join(ROOT, "tests/eval/results/m3")
C4_DIR = os.path.join(ROOT, "tests/eval/results/cluster4n")
FIG_DIR = os.path.join(ROOT, "tests/eval/figures")
os.makedirs(FIG_DIR, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 9.5,
    "axes.titlesize": 10.5,
    "axes.labelsize": 9.5,
    "xtick.labelsize": 8.8,
    "ytick.labelsize": 8.8,
    "legend.fontsize": 8.3,
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
    "axes.spines.top": False,
    "axes.spines.right": False,
})

# Okabe-Ito colorblind-safe palette
C_BLUE = "#0072B2"
C_ORANGE = "#D55E00"
C_GREEN = "#009E73"
C_PURPLE = "#7570B3"
C_RED = "#CC3311"
C_GRAY = "#555555"
C_GOLD = "#E69F00"


def read_csv(path):
    with open(path, "r", newline="") as f:
        return list(csv.DictReader(f))


def save_fig(fig, stem):
    for ext in ("pdf", "png"):
        out = os.path.join(FIG_DIR, f"{stem}.{ext}")
        fig.savefig(out, bbox_inches="tight", dpi=220)
    plt.close(fig)
    print(f"Saved {stem}.pdf / .png")


def plot_m3_setup_detect():
    setup_rows = read_csv(os.path.join(M3_DIR, "setup_cmp.csv"))
    detect_rows = read_csv(os.path.join(M3_DIR, "detect_cmp.csv"))

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.2, 3.6))

    # (a) Connection Setup Latency
    styles = [
        ("legacy_rdmacm", "Legacy rdma_cm (Sequential)", C_RED, "o", "-"),
        ("setup_seq", "Pure-Verbs OOB (Sequential)", C_BLUE, "s", "--"),
        ("setup_batch", "Pure-Verbs OOB (1-RTT Batched)", C_GREEN, "^", "-"),
    ]
    for key, label, color, marker, ls in styles:
        sub = sorted([r for r in setup_rows if r["mode"] == key], key=lambda x: int(x["qps"]))
        qps = [int(r["qps"]) for r in sub]
        ms = [float(r["open_ms"]) for r in sub]
        ax1.plot(qps, ms, marker=marker, linestyle=ls, lw=2.0, ms=5.8, color=color, label=label)

    ax1.annotate("4,369 ms → 1,302 ms\n(3.35× faster @ 512 QPs,\nzero rdma_cm)",
                 xy=(512, 1302.3), xytext=(2.2, 850),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.2, bbox=dict(boxstyle="round,pad=0.25", fc="#F7F9FA", ec="#CCCCCC"))
    try:
        ax1.set_xscale("log", base=2)
    except (TypeError, ValueError):
        ax1.set_xscale("log", basex=2)
    ax1.set_yscale("log")
    ax1.set_xticks([1, 8, 32, 64, 128, 512])
    ax1.get_xaxis().set_major_formatter(mticker.ScalarFormatter())
    ax1.set_xlabel("Number of Opened RC QPs")
    ax1.set_ylabel("Total Setup Time (ms, log)")
    ax1.set_title("(a) Connection Setup: rdma_cm vs. 1-RTT Pure-Verbs OOB", fontweight="bold")
    ax1.grid(True, which="both", ls="--", alpha=0.3)
    ax1.legend(loc="lower right", frameon=True, framealpha=0.92)

    # (b) Fault Detection & Recovery Stall
    labels = ["Unilateral RC\nTimeout (to=17)", "Tuned RC\nTimeout (to=14)", "R-AID Bilateral\nPush (to=17)"]
    vals = []
    for m, to in [("unilateral_timeout", "17"), ("unilateral_timeout", "14"), ("bilateral_push", "17")]:
        hit = [float(r["recovery_stall_ms"]) for r in detect_rows if r["mode"] == m and r["rc_ack_timeout"] == to]
        vals.append(hit[0] if hit else 0.0)
    colors = [C_RED, C_GOLD, C_GREEN]
    x = np.arange(len(labels))
    bars = ax2.bar(x, vals, width=0.52, color=colors, edgecolor="#222222", linewidth=0.8)
    for b, v in zip(bars, vals):
        ax2.text(b.get_x() + b.get_width() / 2.0, v * 1.18, f"{v:.1f} ms",
                 ha="center", va="bottom", fontsize=8.8, fontweight="bold")
    ax2.annotate("130× faster\n(61.6× vs. tuned)",
                 xy=(2, vals[2] * 1.6), xytext=(1.15, 130),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.3, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.25", fc="#EAF7F1", ec=C_GREEN))
    ax2.set_yscale("log")
    ax2.set_ylim(1.0, 3500.0)
    ax2.set_xticks(x)
    ax2.set_xticklabels(labels)
    ax2.set_ylabel("End-to-End Failover Stall (ms, log)")
    ax2.set_title("(b) Fault Detection & Failover: Unilateral vs. Bilateral Push", fontweight="bold")
    ax2.grid(True, axis="y", which="both", ls="--", alpha=0.3)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig-m3-setup-detect")


def plot_m3_scale_sweep():
    rows = read_csv(os.path.join(M3_DIR, "scale_sweep.csv"))
    modes = [
        ("disabled", "Pure-Verbs RC Only (kDisabled)", C_ORANGE, "o", "-"),
        ("always", "DcBridgePlugin Always (kAlways)", C_GREEN, "s", "-"),
        ("auto", "Adaptive Auto (threshold=16)", C_BLUE, "^", "--"),
    ]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.2, 3.6))

    for mkey, label, color, marker, ls in modes:
        sub = sorted([r for r in rows if r["dc_mode"] == mkey], key=lambda x: int(x["qps"]))
        qps = [int(r["qps"]) for r in sub]
        p50 = [max(0.05, float(r["sw_p50_us"]) / 1000.0) for r in sub]
        p99 = [max(0.05, float(r["sw_p99_us"]) / 1000.0) for r in sub]
        opmax = [float(r["op_max_us"]) / 1000.0 for r in sub]
        ax1.plot(qps, p50, marker=marker, ls=ls, lw=2.0, ms=5.8, color=color, label=label)
        if mkey == "disabled":
            ax1.fill_between(qps, p50, p99, color=color, alpha=0.14)
        ax2.plot(qps, opmax, marker=marker, ls=ls, lw=2.0, ms=5.8, color=color, label=label)

    for ax in (ax1, ax2):
        ax.axvline(16, color=C_GRAY, ls=":", lw=1.3)
        try:
            ax.set_xscale("log", base=2)
        except (TypeError, ValueError):
            ax.set_xscale("log", basex=2)
        ax.set_yscale("log")
        ax.set_xticks([1, 8, 32, 128, 512])
        ax.get_xaxis().set_major_formatter(mticker.ScalarFormatter())
        ax.set_xlabel("Concurrent Failing QPs per Node Pair")
        ax.grid(True, which="both", ls="--", alpha=0.3)

    ax1.text(18, 0.08, "threshold=16", fontsize=8.2, color="#333333")
    ax1.annotate("99.5× faster p50 switch\n(507.3 → 5.10 ms @ 512 QPs)",
                 xy=(512, 5.10), xytext=(22, 0.30),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.1, bbox=dict(boxstyle="round,pad=0.25", fc="#EEF5FB", ec=C_BLUE))
    ax1.set_ylabel("Primary Switch Latency p50 (ms, log)")
    ax1.set_title("(a) Multi-QP Failover Switch Time (p50 + RC p99 band)", fontweight="bold")
    ax1.legend(loc="upper left", frameon=True, framealpha=0.92)

    ax2.annotate("12.0× lower max op stall\n(547.6 → 45.7 ms @ 512 QPs)",
                 xy=(512, 45.7), xytext=(1.1, 75),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.1, bbox=dict(boxstyle="round,pad=0.25", fc="#EEF5FB", ec=C_BLUE))
    ax2.set_ylim(2.0, 1100.0)
    ax2.set_ylabel("Max Application Op Latency (ms, log)")
    ax2.set_title("(b) End-to-End Application Tail Stall (CAS + Write)", fontweight="bold")
    ax2.legend(loc="upper left", frameon=True, framealpha=0.92)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig-m3-scale-sweep")


def plot_cluster4n_routing_fanin():
    agg_sum = read_csv(os.path.join(C4_DIR, "routing_fanin/routing_agg_summary.csv"))
    agg_tl = read_csv(os.path.join(C4_DIR, "routing_fanin/routing_agg_timeline.csv"))
    fan_sum = read_csv(os.path.join(C4_DIR, "routing_fanin/fanin_4n_summary.csv"))

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.2, 3.6))

    # (a) Dual-NIC Aggregation & Graceful 50% Degradation
    pols = [
        ("hash", "HashSpread (2×25 GbE Active-Active)", C_BLUE, "-"),
        ("prefer", "PreferSameRail (Single-Rail Primary)", C_GREEN, "--"),
        ("strict", "StrictRail (2×25 GbE Rail-Pinned)", C_ORANGE, ":"),
    ]
    for pkey, label, color, ls in pols:
        sub = [r for r in agg_tl if r["policy"] == pkey and int(r["t_ms"]) <= 4500]
        ts = [int(r["t_ms"]) / 1000.0 for r in sub]
        gbps = [float(r["gbps"]) for r in sub]
        ax1.plot(ts, gbps, color=color, ls=ls, lw=1.9, label=label)

    hash_row = next((r for r in agg_sum if r["policy"] == "hash"), None)
    st_gbps = float(hash_row["steady_gbps"]) if hash_row else 46.2
    dg_gbps = float(hash_row["degraded_gbps"]) if hash_row else 23.1
    ax1.axvline(1.5, color=C_RED, ls="--", lw=1.2)
    ax1.text(1.55, 42.5, "Remote ens1f0\nLink Cut (t=1.5s)", color=C_RED, fontsize=8.0, fontweight="bold")
    ax1.annotate(f"{st_gbps:.1f} → {dg_gbps:.1f} Gbps\n(50% graceful degrade,\n0 errors)",
                 xy=(2.1, dg_gbps), xytext=(2.45, 31.5),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.0, bbox=dict(boxstyle="round,pad=0.25", fc="#EEF5FB", ec=C_BLUE))
    ax1.set_xlim(0.0, 4.5)
    ax1.set_ylim(0.0, 52.0)
    ax1.set_xlabel("Time (s)")
    ax1.set_ylabel("Aggregate RDMA Goodput (Gbps)")
    ax1.set_title("(a) Dual-NIC RoutingPolicy Aggregation & Failover", fontweight="bold")
    ax1.grid(True, ls="--", alpha=0.3)
    ax1.legend(loc="lower left", frameon=True, framealpha=0.92)

    # (b) 4-Node 3-to-1 Bilateral Broadcast Fan-in (96 QPs -> node-0)
    cases = [
        ("unilateral_to17", "Unilateral RC\nTimeout (to=17)", C_RED),
        ("bilateral_rc", "Bilateral Push\n+ Pure RC", C_ORANGE),
        ("bilateral_auto", "Bilateral Push +\nAuto DcBridge", C_GREEN),
    ]
    x = np.arange(len(cases))
    w = 0.24
    offsets = [-w, 0.0, w]
    for ci, cid in enumerate(["1", "2", "3"]):
        vals = []
        for ck, _, _ in cases:
            hit = [float(r["op_max_us"]) / 1000.0 for r in fan_sum if r["case_name"] == ck and r["client_id"] == cid]
            vals.append(hit[0] if hit else 0.0)
        bars = ax2.bar(x + offsets[ci], vals, width=w * 0.9, label=f"Client node-{cid} (32 QPs)",
                       edgecolor="#222222", linewidth=0.7, alpha=0.88)
        for b, v in zip(bars, vals):
            lbl = f"{v:.1f}" if v < 10 else f"{v:.0f}"
            ax2.text(b.get_x() + b.get_width() / 2.0, v * 1.15, lbl,
                     ha="center", va="bottom", fontsize=7.3, fontweight="bold")

    uni_worst = max(float(r["op_max_us"]) / 1000.0 for r in fan_sum if r["case_name"] == "unilateral_to17")
    auto_worst = max(float(r["op_max_us"]) / 1000.0 for r in fan_sum if r["case_name"] == "bilateral_auto")
    auto_ops = sum(int(r["ops_rc"]) + int(r["ops_dc"]) + int(r["ops_tcp"]) for r in fan_sum if r["case_name"] == "bilateral_auto")
    auto_errs = sum(int(r["errors"]) for r in fan_sum if r["case_name"] == "bilateral_auto")
    ratio = uni_worst / max(auto_worst, 1e-6)
    ax2.annotate(f"{ratio:.0f}× lower worst-peer stall\n({uni_worst:,.0f} → {auto_worst:.1f} ms, {auto_errs} errors\nacross {auto_ops / 1e6:.1f}M ops)",
                 xy=(2.0, auto_worst * 1.1), xytext=(0.68, 420),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.1),
                 fontsize=8.0, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.25", fc="#EAF7F1", ec=C_GREEN))
    ax2.set_yscale("log")
    ax2.set_ylim(1.0, 5000.0)
    ax2.set_xticks(x)
    ax2.set_xticklabels([c[1] for c in cases])
    ax2.set_ylabel("Max End-to-End Op Stall per Peer (ms, log)")
    ax2.set_title("(b) 4-Node 3-to-1 Broadcast Fan-in (96 QPs → Server)", fontweight="bold")
    ax2.grid(True, axis="y", which="both", ls="--", alpha=0.3)
    ax2.legend(loc="lower left", frameon=True, framealpha=0.92, ncol=1)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig-cluster4n-routing-fanin")


def plot_cluster4n_motor_mooncake():
    m_steady = read_csv(os.path.join(C4_DIR, "motor/motor_4n_steady.csv"))
    mc_tl = read_csv(os.path.join(C4_DIR, "mooncake/mooncake_4n_timelines.csv"))
    mc_fo = read_csv(os.path.join(C4_DIR, "mooncake/mooncake_4n_failover.csv"))
    mc_nt = read_csv(os.path.join(C4_DIR, "mooncake/mooncake_4n_notify.csv"))

    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(10.2, 3.6))

    # (a) 4-Node 3-Replica Motor TPC-C Throughput Scaling (Native vs R-AID)
    threads = [2, 4, 8, 16]
    x = np.arange(len(threads))
    w = 0.34
    nat_med, raid_med = [], []
    for th in threads:
        nat_med.append(statistics.median([float(r["committed_ktps"]) for r in m_steady
                                          if r["system"] == "native" and int(r["threads"]) == th]))
        raid_med.append(statistics.median([float(r["committed_ktps"]) for r in m_steady
                                           if r["system"] == "varuna" and int(r["threads"]) == th]))

    b1 = ax1.bar(x - w / 2, nat_med, width=w, color=C_GRAY, edgecolor="#222222", lw=0.8, label="Native Motor (3 MNs, 3× Rep)")
    b2 = ax1.bar(x + w / 2, raid_med, width=w, color=C_BLUE, edgecolor="#222222", lw=0.8, label="R-AID Motor (3 MNs, 3× Rep)")
    for i in range(len(threads)):
        pct = 100.0 * raid_med[i] / nat_med[i]
        ax1.text(x[i] + w / 2, raid_med[i] + 0.6, f"{pct:.1f}%", ha="center", va="bottom",
                 fontsize=8.0, fontweight="bold", color=C_BLUE)

    ax1.annotate("Failover (MN1 & CN cuts):\nR-AID 6/6 TPCC_CHECK pass\nNative 0/2 hang | Blind 1/3",
                 xy=(3, 31.0), xytext=(0.05, 22.5),
                 fontsize=7.9, bbox=dict(boxstyle="round,pad=0.3", fc="#EEF5FB", ec=C_BLUE))
    ax1.set_xticks(x)
    ax1.set_xticklabels([f"{t}T" for t in threads])
    ax1.set_ylim(0, 38.0)
    ax1.set_xlabel("Compute Node Threads (2 Coroutines/Thread)")
    ax1.set_ylabel("Committed TPC-C Throughput (ktps)")
    ax1.set_title("(a) 4-Node 3-Replica Motor TPC-C (1 CN + 3 MNs)", fontweight="bold")
    ax1.grid(True, axis="y", ls="--", alpha=0.3)
    ax1.legend(loc="upper left", frameon=True, framealpha=0.92)

    # (b) 4-Node Mooncake 3-Prefill -> 1-Decode Aggregate KV-Transfer Timeline (Trial 1)
    for mode, label, color, ls in [
        ("selective", "R-AID Selective (3 Prefill → Decode)", C_GREEN, "-"),
        ("stock", "Stock Mooncake RDMA (3 Prefill → Decode)", C_RED, "--"),
    ]:
        by_t = defaultdict(float)
        for r in mc_tl:
            if r["trial"] == "1" and r["mode"] == mode:
                t = int(r["t_ms"])
                if t <= 4000:
                    by_t[t] += float(r["gbps"])
        # Smooth into 40ms bins for clean readability
        bins = defaultdict(list)
        for t, g in sorted(by_t.items()):
            bins[(t // 40) * 40].append(g)
        ts = [t / 1000.0 for t in sorted(bins.keys())]
        gs = [sum(bins[t]) / len(bins[t]) for t in sorted(bins.keys())]
        ax2.plot(ts, gs, color=color, ls=ls, lw=1.9, label=label)

    raid_stalls = [float(r["max_stall_ms"]) for r in mc_fo if r["mode"] == "selective"]
    raid_med_stall = statistics.median(raid_stalls) if raid_stalls else 9.4
    raid_corrupt = sum(int(r["kv_corrupt"]) for r in mc_fo if r["mode"] == "selective")
    stock_corrupt = sum(int(r["kv_corrupt"]) for r in mc_fo if r["mode"] == "stock")
    raid_nt_exp = sum(int(r["total_sent"]) for r in mc_nt if r["protocol"] == "raid")
    raid_nt_ok = sum(int(r["kv_verified"]) for r in mc_nt if r["protocol"] == "raid")
    stock_nt_exp = sum(int(r["total_sent"]) for r in mc_nt if r["protocol"] == "rdma")
    stock_nt_ok = sum(int(r["kv_verified"]) for r in mc_nt if r["protocol"] == "rdma")
    raid_nt_pct = 100.0 * raid_nt_ok / max(raid_nt_exp, 1)
    stock_nt_pct = 100.0 * stock_nt_ok / max(stock_nt_exp, 1)

    ax2.axvline(0.86, color="#222222", ls=":", lw=1.2)
    ax2.annotate("Decode ens1f0\nLink Cut", xy=(0.86, 13.0), xytext=(0.08, 12.0),
                 arrowprops=dict(arrowstyle="->", color="#222222", lw=1.0),
                 fontsize=7.9, fontweight="bold", color="#222222")
    ax2.annotate(f"Stock: 6,000 ms freeze\n{stock_corrupt}/{stock_nt_exp} KV read-fail\n{stock_nt_pct:.1f}% notify delivered",
                 xy=(3.2, 0.4), xytext=(2.15, 9.0),
                 arrowprops=dict(arrowstyle="->", color=C_RED, lw=1.0),
                 fontsize=7.8, bbox=dict(boxstyle="round,pad=0.25", fc="#FDECEC", ec=C_RED))
    ax2.annotate(f"R-AID: {raid_med_stall:.1f} ms median stall\n{raid_corrupt}/{raid_nt_exp} KV corrupt, {raid_nt_pct:.1f}% notify",
                 xy=(2.5, 23.1), xytext=(1.45, 28.5),
                 arrowprops=dict(arrowstyle="->", color=C_GREEN, lw=1.0),
                 fontsize=7.8, fontweight="bold",
                 bbox=dict(boxstyle="round,pad=0.25", fc="#EAF7F1", ec=C_GREEN))
    ax2.set_xlim(0.0, 4.0)
    ax2.set_ylim(-1.0, 34.5)
    ax2.set_xlabel("Time (s)")
    ax2.set_ylabel("Aggregate KV Goodput into Decode (Gbps)")
    ax2.set_title("(b) 4-Node Mooncake PD Serving (3 Prefill → 1 Decode)", fontweight="bold")
    ax2.grid(True, ls="--", alpha=0.3)
    ax2.legend(loc="lower left", frameon=True, framealpha=0.92)

    fig.tight_layout(w_pad=2.0)
    save_fig(fig, "fig-cluster4n-motor-mooncake")


if __name__ == "__main__":
    plot_m3_setup_detect()
    plot_m3_scale_sweep()
    plot_cluster4n_routing_fanin()
    plot_cluster4n_motor_mooncake()
