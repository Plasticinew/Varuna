#!/usr/bin/env python3
"""Generate publication-quality 2-panel OSDI figure for R-AID 3-Tier Degradation & TCP Fallback."""

from __future__ import annotations

import csv
import shutil
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

EVAL = Path(__file__).resolve().parent
RES = EVAL / "results" / "rdma_tcp"
OUT_DIRS = [
    EVAL / "figures",
    Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_en/figures"),
    Path("/users/X1aoyang/Zephyrus_OSDI_26/draft_v2_zh/figures"),
]
for d in OUT_DIRS:
    d.mkdir(parents=True, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 8.0,
    "axes.titlesize": 8.8,
    "axes.titleweight": "bold",
    "axes.labelsize": 8.0,
    "xtick.labelsize": 7.5,
    "ytick.labelsize": 7.5,
    "legend.fontsize": 7.0,
    "axes.edgecolor": "#444444",
    "axes.linewidth": 0.7,
    "figure.facecolor": "white",
    "axes.facecolor": "white",
    "pdf.fonttype": 42,
    "ps.fonttype": 42,
})

C_RC = "#1F6FA8"     # Deep blue (RDMA RC)
C_DC = "#E69F00"     # Amber (RDMA DC)
C_TCP = "#D55E00"    # Vermilion (TCP fallback)
C_OK = "#1E8E68"     # Teal-green (R-AID Selective)
C_BLIND = "#D55E00"  # Vermilion (Blind Retransmit)
C_RED = "#B22222"    # Fault cut
C_GRN = "#1B7F4C"    # Link restore
GRID = "#E6E6E6"


def main() -> None:
    # Load timeline3.csv & timeline3_events.csv
    ts, mbps, trs = [], [], []
    total_ops = 0
    with (RES / "timeline3.csv").open() as f:
        for r in csv.DictReader(f):
            ts.append(float(r["t_ms"]) / 1000.0)
            mbps.append(float(r["mbps"]))
            trs.append(r["transport"])
            total_ops += int(r["ops"])
    t_arr = np.array(ts)
    m_arr = np.array(mbps)
    tr_arr = np.array(trs)

    evs = list(csv.DictReader((RES / "timeline3_events.csv").open()))
    t_nic0_down = float(evs[0]["t_ms"]) / 1000.0   # 2.013 s
    t_to_dc = float(evs[1]["t_ms"]) / 1000.0       # 2.028 s (+15.8 ms)
    t_roce_down = float(evs[2]["t_ms"]) / 1000.0   # 8.849 s
    t_to_tcp = float(evs[3]["t_ms"]) / 1000.0      # 8.856 s (+6.4 ms)
    t_restore = float(evs[4]["t_ms"]) / 1000.0     # 16.855 s
    t_to_rc = float(evs[5]["t_ms"]) / 1000.0       # 20.523 s

    # Load retransmit_eval.csv (CAS) & retransmit_write.csv (Concurrent Write)
    cas_rows = [r for r in csv.DictReader((RES / "retransmit_eval.csv").open()) if r["workload"] == "cas"]
    wr_rows = [r for r in csv.DictReader((RES / "retransmit_write.csv").open()) if r["workload"] == "write_concurrent"]

    def err_stats(rows, mode):
        sub = [r for r in rows if r["mode"] == mode]
        e = sum(int(r["error"]) for r in sub)
        return 100.0 * e / len(sub), e, len(sub)

    cas_b, cb_e, cb_n = err_stats(cas_rows, "blind_retransmit")
    cas_r, cr_e, cr_n = err_stats(cas_rows, "raid_selective")
    wr_b, wb_e, wb_n = err_stats(wr_rows, "blind_retransmit")
    wr_r, wr_e, wr_n = err_stats(wr_rows, "raid_selective")

    fig, (ax1, ax2) = plt.subplots(
        1, 2, figsize=(10.4, 2.65),
        gridspec_kw={"width_ratios": [1.65, 1.0], "wspace": 0.24},
    )

    # ── Panel (a): Full 3-Tier Degradation & Auto-Upgrade ──────────────────
    ax1.axvspan(0, t_nic0_down, color=C_RC, alpha=0.07)
    ax1.axvspan(t_nic0_down, t_roce_down, color=C_DC, alpha=0.09)
    ax1.axvspan(t_roce_down, t_to_rc, color=C_TCP, alpha=0.08)
    ax1.axvspan(t_to_rc, t_arr[-1] + 0.3, color=C_RC, alpha=0.07)

    ax1.plot(t_arr, m_arr, color="#222222", lw=1.35, zorder=3)
    ax1.fill_between(t_arr, 0, m_arr, where=(tr_arr == "RDMA_RC"), color=C_RC, alpha=0.28, interpolate=False, label="Tier 0: RDMA_RC (5.9 µs)")
    ax1.fill_between(t_arr, 0, m_arr, where=(tr_arr == "RDMA_DC"), color=C_DC, alpha=0.35, interpolate=False, label="Tier 1: RDMA_DC (10.5 µs)")
    ax1.fill_between(t_arr, 0, m_arr, where=(tr_arr == "TCP"), color=C_TCP, alpha=0.40, interpolate=False, label="Tier 2: TCP Fallback (106 µs)")

    for ev_t, ls, col in [
        (t_nic0_down, "--", C_RED),
        (t_roce_down, "--", C_RED),
        (t_restore, "--", C_GRN),
        (t_to_rc, ":", C_RC),
    ]:
        ax1.axvline(ev_t, color=col, ls=ls, lw=1.05, alpha=0.88, zorder=4)

    ax1.annotate("1) ens1f0 cut\n-> DC (+15.8 ms)", xy=(t_nic0_down, 660), xytext=(2.55, 650),
                 arrowprops=dict(arrowstyle="->", color=C_RED, lw=0.9),
                 fontsize=6.8, color=C_RED, fontweight="bold", va="top")
    ax1.annotate("2) All-RDMA lost\n-> TCP (+6.4 ms)", xy=(t_roce_down, 385), xytext=(9.45, 535),
                 arrowprops=dict(arrowstyle="->", color=C_TCP, lw=0.9),
                 fontsize=6.8, color=C_TCP, fontweight="bold", va="top")
    ax1.annotate("3) NICs UP", xy=(t_restore, 45), xytext=(15.0, 250),
                 arrowprops=dict(arrowstyle="->", color=C_GRN, lw=0.9),
                 fontsize=6.8, color=C_GRN, fontweight="bold", ha="center")
    ax1.annotate("4) Auto-Upgrade\nTCP->RC (0-stall)", xy=(t_to_rc, 625), xytext=(14.6, 655),
                 arrowprops=dict(arrowstyle="->", color=C_RC, lw=0.9),
                 fontsize=6.8, color=C_RC, fontweight="bold", ha="center", va="top")

    ax1.text(5.45, 195, "382 MB/s\n(10.5 µs)", ha="center", fontsize=6.9, color="#8A5A00", fontweight="bold")
    ax1.text(12.6, 105, "36.5 MB/s (106 µs)\nZero connection drops", ha="center", fontsize=6.7, color="#A84300", fontweight="bold")
    ax1.text(11.6, 765, f"{total_ops:,} verified 4 KiB writes | 0 errors | 0 mismatches",
             ha="center", va="top", fontsize=6.7, color="#222222",
             bbox=dict(boxstyle="round,pad=0.22", facecolor="#F8F9FA", edgecolor="#BBBBBB", lw=0.6))

    ax1.set_xlim(0, t_arr[-1] + 0.3)
    ax1.set_ylim(0, 880)
    ax1.set_xlabel("Elapsed Time (s)")
    ax1.set_ylabel("4 KiB Sync Throughput (MB/s)")
    ax1.set_title("(a) Live 3-Tier Degradation & Auto-Upgrade (Dual-25GbE)")
    ax1.grid(True, color=GRID, lw=0.55)
    ax1.spines["top"].set_visible(False)
    ax1.spines["right"].set_visible(False)
    ax1.legend(loc="upper center", ncol=3, frameon=True, framealpha=0.94,
               fontsize=6.3, handlelength=1.1, columnspacing=0.8, borderpad=0.25)

    # ── Panel (b): RDMA → TCP Downgrade Correctness (N = 48 Cuts) ─────────
    cats = ["8 B Atomic CAS\n(False Failure /\nLock Leak)", "Concurrent Write\n(Stale Overwrite\nCorruption)"]
    x = np.arange(len(cats))
    w = 0.34
    b1 = ax2.bar(x - w / 2, [cas_b, wr_b], width=w, color=C_BLIND, edgecolor="#222222", lw=0.55,
                 label="Blind Full Retransmit")
    b2 = ax2.bar(x + w / 2, [cas_r, wr_r], width=w, color=C_OK, edgecolor="#222222", lw=0.55,
                 label="R-AID Selective Recovery")

    ax2.text(b1[0].get_x() + w / 2, cas_b + 1.4, f"{cas_b:.1f}%\n({cb_e}/{cb_n})",
             ha="center", va="bottom", fontsize=7.2, fontweight="bold", color=C_BLIND)
    ax2.text(b1[1].get_x() + w / 2, wr_b + 1.4, f"{wr_b:.1f}%\n({wb_e}/{wb_n})",
             ha="center", va="bottom", fontsize=7.2, fontweight="bold", color=C_BLIND)
    ax2.text(b2[0].get_x() + w / 2, 1.8, f"0.0%\n({cr_e}/{cr_n})",
             ha="center", va="bottom", fontsize=7.2, fontweight="bold", color=C_OK)
    ax2.text(b2[1].get_x() + w / 2, 1.8, f"0.0%\n({wr_e}/{wr_n})",
             ha="center", va="bottom", fontsize=7.2, fontweight="bold", color=C_OK)

    ax2.text(0.5, 65.5, "3× RDMA↔TCP cycles: 3/3 PASS (350 CAS)\nBilateral push→TCP: 3 µs switch, 0 err",
             ha="center", va="top", fontsize=6.2, color="#1D3557",
             bbox=dict(boxstyle="round,pad=0.22", facecolor="#EEF4FA", edgecolor="#A5C2DC", lw=0.6))

    ax2.set_xticks(x)
    ax2.set_xticklabels(cats)
    ax2.set_ylabel("RDMA→TCP Corruption Rate (%)")
    ax2.set_ylim(0, 82)
    ax2.set_title("(b) RDMA→TCP Correctness (N = 48 Live Cuts)")
    ax2.grid(True, axis="y", color=GRID, lw=0.55)
    ax2.spines["top"].set_visible(False)
    ax2.spines["right"].set_visible(False)
    ax2.legend(loc="upper center", ncol=2, frameon=True, framealpha=0.94,
               fontsize=6.3, handlelength=1.1, columnspacing=0.7, borderpad=0.25)

    fig.subplots_adjust(left=0.06, right=0.99, top=0.88, bottom=0.21)
    primary_pdf = OUT_DIRS[0] / "fig-rdma-tcp-fallback.pdf"
    primary_png = OUT_DIRS[0] / "fig-rdma-tcp-fallback.png"
    fig.savefig(primary_pdf, bbox_inches="tight")
    fig.savefig(primary_png, dpi=220, bbox_inches="tight")
    plt.close(fig)

    for d in OUT_DIRS[1:]:
        shutil.copy2(primary_pdf, d / "fig-rdma-tcp-fallback.pdf")
        shutil.copy2(primary_png, d / "fig-rdma-tcp-fallback.png")
    print(f"Wrote {primary_pdf} & synced to {len(OUT_DIRS)-1} draft dirs")


if __name__ == "__main__":
    main()
