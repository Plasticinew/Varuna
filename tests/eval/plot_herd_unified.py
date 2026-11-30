#!/usr/bin/env python3
"""Generate unified 3-panel OSDI figure for HERD RDMA RPC evaluation:
(a) Non-idempotent RPC exactly-once correctness (3,200 faulted RPCs)
(b) Multi-QP high-rate scaling & responder CQ-shard ablation (up to 19.3 Mops/s)
(c) Failover recovery latency (R-AID vs. RC rebuild, 5 trials) + steady-state callout
"""
import csv
import pathlib
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

plt.rcParams.update({
    "font.family": "serif",
    "font.serif": ["DejaVu Serif", "Times New Roman"],
    "font.size": 8.0,
    "axes.titlesize": 8.6,
    "axes.labelsize": 8.0,
    "xtick.labelsize": 7.3,
    "ytick.labelsize": 7.5,
    "legend.fontsize": 6.9,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
})

fig, (ax1, ax2, ax3) = plt.subplots(1, 3, figsize=(7.4, 2.45), gridspec_kw={"width_ratios": [1.05, 1.25, 0.90]})
fig.subplots_adjust(wspace=0.35, bottom=0.22, top=0.82, left=0.07, right=0.98)

# --- Panel (a): Non-idempotent RPC recovery outcomes (herd_correct.csv) ---
cats = ["Native\nRC", "Blind\nReplay", "R-AID\nSelective"]
ok_pct  = np.array([1475/3200*100, 1725/3200*100, 100.0])
dup_pct = np.array([0.0,           1475/3200*100, 0.0])
lst_pct = np.array([1725/3200*100, 0.0,           0.0])

x1 = np.arange(3)
ax1.bar(x1, ok_pct, width=0.55, color="#1B9E77", edgecolor="#0F5C45", lw=0.6, label="Exactly-Once")
ax1.bar(x1, dup_pct, bottom=ok_pct, width=0.55, color="#D95F02", edgecolor="#7F3600", lw=0.6, hatch="///", label="Executed Twice")
ax1.bar(x1, lst_pct, bottom=ok_pct + dup_pct, width=0.55, color="#999999", edgecolor="#444444", lw=0.6, hatch="...", label="Lost")

ax1.set_ylim(0, 128)
ax1.set_xticks(x1)
ax1.set_xticklabels(cats)
ax1.set_ylabel("In-Flight RPCs (%)")
ax1.set_title("(a) RPC Correctness (3,200 Faults)", fontweight="bold", pad=6)
ax1.grid(axis="y", linestyle="--", alpha=0.35)
ax1.text(0, 102, "46.1% ok\n53.9% lost", ha="center", va="bottom", fontsize=6.4, color="#333333")
ax1.text(1, 102, "53.9% ok\n46.1% dup", ha="center", va="bottom", fontsize=6.4, color="#7F3600", fontweight="bold")
ax1.text(2, 102, "100.0%\n0 dup / 0 lost", ha="center", va="bottom", fontsize=6.5, color="#0F5C45", fontweight="bold")
ax1.legend(loc="lower right", frameon=True, framealpha=0.92, edgecolor="#CCCCCC", borderpad=0.25, handlelength=1.0)

# --- Panel (b): Multi-QP High-Rate Scaling & CQ-Shard Ablation ---
qps = np.array([1, 2, 4, 8, 16])
xpos = np.arange(len(qps))
native_m = [2.179, 4.412, 10.655, 19.270, 19.286]
k2_m     = [1.882, 3.806,  8.517, 14.540, 16.164]
k4_m     = [1.861, 3.805,  8.561, 14.365, 15.832]
k1_m     = [1.872, 3.812,  8.548, 15.019,  0.042]

ax2.plot(xpos, native_m, "-o", color="#1F77B4", ms=4.5, lw=1.4, label="Native RC")
ax2.plot(xpos, k2_m,     "-^", color="#1B9E77", ms=4.5, lw=1.4, label="R-AID (K=2 shards)")
ax2.plot(xpos, k4_m,     "-s", color="#D95F02", ms=4.0, lw=1.3, label="R-AID (K=4, default)")
ax2.plot(xpos, k1_m,     "--d", color="#666666", ms=4.0, lw=1.2, label="R-AID (K=1 shared)")

ax2.annotate("380x vs K=1\n(16.16 Mops/s)", xy=(4, 15.8), xytext=(2.45, 7.6),
             arrowprops=dict(arrowstyle="->", color="#0F5C45", lw=0.9),
             fontsize=6.3, fontweight="bold", color="#0F5C45",
             bbox=dict(boxstyle="round,pad=0.2", fc="#EAF7F0", ec="#1B9E77", lw=0.6))
ax2.annotate("RNR collapse\n(0.04 Mops/s)", xy=(4, 0.35), xytext=(1.95, 1.5),
             arrowprops=dict(arrowstyle="->", color="#555555", lw=0.8),
             fontsize=6.2, color="#444444")

ax2.set_ylim(-0.6, 22.8)
ax2.set_xticks(xpos)
ax2.set_xticklabels(["1\n(16)", "2\n(32)", "4\n(64)", "8\n(128)", "16\n(256)"])
ax2.set_xlabel("Client QPs (Total In-Flight)")
ax2.set_ylabel("Throughput (M req/s)")
ax2.set_title("(b) Multi-QP Scaling & CQ Shards", fontweight="bold", pad=6)
ax2.grid(axis="y", linestyle="--", alpha=0.35)
ax2.legend(loc="upper left", frameon=True, framealpha=0.92, edgecolor="#CCCCCC", borderpad=0.25, handlelength=1.2)

# --- Panel (c): HERD Failover Recovery Time (5 trials) + Steady-State Callout ---
rc_trials = [6.039, 4.463, 4.775, 5.123, 5.136]
ra_trials = [2.730, 2.733, 2.746, 2.584, 2.933]
meds = [np.median(rc_trials), np.median(ra_trials)]

x3 = np.arange(2)
ax3.bar(x3, meds, width=0.52, color=["#2E86AB", "#1B9E77"], edgecolor=["#1A4D63", "#0F5C45"], lw=0.6)
ax3.scatter(np.full(5, 0) + np.linspace(-0.10, 0.10, 5), rc_trials, color="#111111", s=12, zorder=5)
ax3.scatter(np.full(5, 1) + np.linspace(-0.10, 0.10, 5), ra_trials, color="#111111", s=12, zorder=5)

ax3.set_ylim(0, 7.6)
ax3.set_xticks(x3)
ax3.set_xticklabels(["Pure RC\nRebuild", "R-AID\n(DC Bridge)"])
ax3.set_ylabel("Failover Time (ms)")
ax3.set_title("(c) RPC Failover (5 Runs)", fontweight="bold", pad=6)
ax3.grid(axis="y", linestyle="--", alpha=0.35)
ax3.text(0, 6.25, "5.12 ms", ha="center", va="bottom", fontsize=6.8, fontweight="bold", color="#1A4D63")
ax3.text(1, 3.15, "2.73 ms\n(1.88x)", ha="center", va="bottom", fontsize=6.8, fontweight="bold", color="#0F5C45")
ax3.text(0.5, 0.55, "Depth-1 Steady:\n98.7% (4.05 vs 3.99 us)", ha="center", va="bottom",
         fontsize=6.1, bbox=dict(boxstyle="round,pad=0.22", fc="#FFF9E6", ec="#CCAA55", lw=0.6))

for outdir in [
    pathlib.Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_en/figures"),
    pathlib.Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_zh/figures"),
    pathlib.Path("/users/X1aoyang/Varuna/tests/eval/figures"),
]:
    outdir.mkdir(parents=True, exist_ok=True)
    fig.savefig(outdir / "fig-herd-rpc-unified.pdf")
    fig.savefig(outdir / "fig-herd-rpc-unified.png", dpi=200)
print("Saved fig-herd-rpc-unified.pdf")
