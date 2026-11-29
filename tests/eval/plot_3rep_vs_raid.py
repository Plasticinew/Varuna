#!/usr/bin/env python3
"""Generate publication-quality vector PDF comparing Motor 3-Replica App-Layer Recovery
vs. R-AID RDMA-Layer Recovery from real 4-node 25GbE cluster measurements."""
import pathlib
import numpy as np
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Patch

plt.rcParams.update({
    "font.family": "serif",
    "font.serif": ["DejaVu Serif", "Times New Roman"],
    "font.size": 8.5,
    "axes.titlesize": 9.0,
    "axes.labelsize": 8.5,
    "xtick.labelsize": 7.4,
    "ytick.labelsize": 7.8,
    "legend.fontsize": 7.3,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
})

fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(7.2, 2.95), gridspec_kw={"width_ratios": [1.45, 1.0]})
fig.subplots_adjust(wspace=0.28, bottom=0.22, top=0.72, left=0.09, right=0.98)

labels = [
    "R-AID\n(MN Cut)",
    "R-AID\n(CN Cut)",
    "Cust.\n2wh\n(43MB)",
    "Cust.\n24wh\n(87MB)",
    "Stock\n2wh\n(299MB)",
    "Stock\n24wh\n(369MB)",
]
exec_ms = np.array([1.04, 0.22, 23.20, 59.22, 135.40, 243.54])
det_to14 = np.array([2.61, 6.77, 496.56, 496.56, 496.56, 496.56])
det_to17 = np.array([2.61, 6.77, 1048.82, 1048.82, 1048.82, 1048.82])

x = np.arange(len(labels))
w = 0.25

# Plot R-AID (indices 0,1) with 2 clean bars: Pure Switch + Total End-to-End
ax1.bar(x[:2] - 0.14, exec_ms[:2], width=0.26, color="#2E86AB", edgecolor="#1A4D63", linewidth=0.6)
ax1.bar(x[:2] + 0.14, exec_ms[:2] + det_to14[:2], width=0.26, color="#28A745", edgecolor="#145A24", linewidth=0.6)

# Plot 3-Replica (indices 2..5) with 3 bars: Pure Migration, +Detect(to=14), +Detect(to=17)
ax1.bar(x[2:] - w, exec_ms[2:], width=w, color="#2E86AB", edgecolor="#1A4D63", linewidth=0.6)
ax1.bar(x[2:],     exec_ms[2:] + det_to14[2:], width=w, color="#F18F01", edgecolor="#8F5300", linewidth=0.6)
ax1.bar(x[2:] + w, exec_ms[2:] + det_to17[2:], width=w, color="#C73E1D", edgecolor="#75200D", linewidth=0.6)

ax1.axvline(1.5, color="#888888", linestyle=":", linewidth=0.9)
ax1.text(0.5, 17000, "RDMA Layer", ha="center", va="top", fontsize=7.2, color="#145A24", fontweight="bold")
ax1.text(3.35, 17000, "3-Replica App-Layer (Single Table)", ha="center", va="top", fontsize=7.0, color="#75200D", fontweight="bold")

ax1.set_yscale("log")
ax1.set_ylim(0.15, 28000)
ax1.set_xticks(x)
ax1.set_xticklabels(labels, fontsize=7.0)
ax1.set_ylabel("Recovery Time (ms, log)")
ax1.set_title("(a) Recovery Latency: R-AID vs. 3-Replica Failover", fontweight="bold", pad=8)
ax1.grid(axis="y", linestyle="--", alpha=0.35, which="major")

# Value annotations
ax1.text(x[0] + 0.14, 4.5, "3.65ms", ha="center", va="bottom", fontsize=6.7, fontweight="bold", color="#145A24")
ax1.text(x[1] + 0.14, 8.6, "6.99ms", ha="center", va="bottom", fontsize=6.7, fontweight="bold", color="#145A24")
for i in range(2, 6):
    ax1.text(x[i] - w, exec_ms[i] * 1.18, f"{exec_ms[i]:.0f}", ha="center", va="bottom", fontsize=6.2, color="#1A4D63")
ax1.text(x[5] + w, 1500, "1,292ms\n(354x)", ha="center", va="bottom", fontsize=6.5, fontweight="bold", color="#75200D")

handles = [
    Patch(facecolor="#2E86AB", edgecolor="#1A4D63", label="Pure Switch / Migration"),
    Patch(facecolor="#28A745", edgecolor="#145A24", label="R-AID Total (Detect+Switch)"),
    Patch(facecolor="#F18F01", edgecolor="#8F5300", label="3-Rep Total (to=14)"),
    Patch(facecolor="#C73E1D", edgecolor="#75200D", label="3-Rep Total (to=17)"),
]
leg = fig.legend(handles=handles, loc="upper center", ncol=4, bbox_to_anchor=(0.51, 0.98),
                 frameon=True, framealpha=0.95, edgecolor="#CCCCCC", handlelength=1.1, columnspacing=1.0)

# Panel (b): Migrated Data Volume & RDMA Write Amplification
mig_labels = ["R-AID\n(Any DB)", "Cust.\n2wh", "Cust.\n24wh", "Stock\n2wh", "Stock\n24wh"]
mig_mb = [0.0, 42.9, 87.1, 299.3, 368.8]
writes = [0, 1224, 5604, 2872, 22472]
colors2 = ["#28A745", "#5B8FB9", "#3B6998", "#E07A5F", "#C73E1D"]

x2 = np.arange(len(mig_labels))
ax2.bar(x2, mig_mb, width=0.56, color=colors2, edgecolor="#333333", linewidth=0.6)
ax2.set_ylim(0, 465)
ax2.set_xticks(x2)
ax2.set_xticklabels(mig_labels, fontsize=7.2)
ax2.set_ylabel("Migrated Data Volume (MiB)")
ax2.set_title("(b) Cross-MN Data Rebuild Volume", fontweight="bold", pad=8)
ax2.grid(axis="y", linestyle="--", alpha=0.35)

ax2.text(x2[0], 10, "0 MiB\n(O(1))", ha="center", va="bottom", fontsize=7.0, fontweight="bold", color="#145A24")
for i in range(1, len(mig_mb)):
    wtxt = f"{writes[i]/1000:.1f}K" if writes[i] >= 1000 else f"{writes[i]}"
    ax2.text(x2[i], mig_mb[i] + 8, f"{mig_mb[i]:.0f} MiB\n({wtxt} WRs)",
             ha="center", va="bottom", fontsize=6.4, color="#222222")

for outdir in [
    pathlib.Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_en/figures"),
    pathlib.Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_zh/figures"),
    pathlib.Path("/users/X1aoyang/Varuna/tests/eval/figures"),
]:
    outdir.mkdir(parents=True, exist_ok=True)
    fig.savefig(outdir / "fig-3rep-vs-raid.pdf")
    fig.savefig(outdir / "fig-3rep-vs-raid.png", dpi=200)
print("Regenerated clean fig-3rep-vs-raid.pdf")
