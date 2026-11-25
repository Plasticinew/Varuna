#!/usr/bin/env python3
"""Generate publication-grade figures and summary table for Mooncake + R-AID."""

import csv
import pathlib
import statistics
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

ROOT = pathlib.Path("/users/X1aoyang/Varuna")
RES = ROOT / "tests" / "mooncake" / "results"
FIG_DIR = ROOT / "tests" / "eval" / "figures"
FIG_DIR.mkdir(parents=True, exist_ok=True)

plt.rcParams.update({
    "font.family": "DejaVu Sans",
    "font.size": 9.5,
    "axes.titlesize": 10.5,
    "axes.labelsize": 9.5,
    "legend.fontsize": 8.5,
    "xtick.labelsize": 8.5,
    "ytick.labelsize": 8.5,
    "axes.spines.top": False,
    "axes.spines.right": False,
    "figure.dpi": 220,
})

C_STOCK = "#6e7781"
C_BLIND = "#d97706"
C_RAID = "#1f6feb"
C_GOOD = "#1a7f37"
C_BAD = "#cf222e"


def read_csv(path: pathlib.Path):
    with open(path, encoding="utf-8") as f:
        return list(csv.DictReader(f))


def med_iqr(vals):
    s = sorted(vals)
    n = len(s)
    if n == 0:
        return 0.0, 0.0, 0.0
    med = statistics.median(s)
    q1 = s[n // 4]
    q3 = s[(3 * n) // 4]
    return med, med - q1, q3 - med


def plot_steady():
    rows = read_csv(RES / "mooncake_steady_trials.csv")
    blocks = [4096, 16384, 65536]
    block_labels = ["4 KiB", "16 KiB", "64 KiB"]

    fig, axes = plt.subplots(1, 2, figsize=(9.2, 3.4), sharey=True)
    for ax_idx, (op, title) in enumerate([("write", "(a) KV-Block Batch WRITE"),
                                          ("read", "(b) KV-Block Batch READ")]):
        ax = axes[ax_idx]
        x = np.arange(len(blocks))
        w = 0.34
        for p_idx, (proto, label, color) in enumerate([
            ("rdma", "Stock Mooncake (rdma)", C_STOCK),
            ("raid", "Mooncake + R-AID (raid)", C_RAID),
        ]):
            meds, err_lo, err_hi = [], [], []
            for blk in blocks:
                vals = [
                    float(r["gbps"])
                    for r in rows
                    if r["protocol"] == proto
                    and r["op"] == op
                    and int(r["block_bytes"]) == blk
                ]
                m, lo, hi = med_iqr(vals)
                meds.append(m)
                err_lo.append(lo)
                err_hi.append(hi)
            offset = -w / 2 if p_idx == 0 else w / 2
            bars = ax.bar(
                x + offset,
                meds,
                width=w,
                color=color,
                edgecolor="#1f2328",
                linewidth=0.6,
                yerr=[err_lo, err_hi],
                capsize=3,
                label=label,
            )
            for bar, m in zip(bars, meds):
                ax.text(
                    bar.get_x() + bar.get_width() / 2,
                    m + 0.45,
                    f"{m:.2f}",
                    ha="center",
                    va="bottom",
                    fontsize=7.6,
                )
        ax.axhline(25.0, color="#8c959f", linestyle=":", linewidth=1.0, label="25 Gbps RoCEv2 line rate" if ax_idx == 1 else None)
        ax.set_title(title, fontweight="bold")
        ax.set_xticks(x)
        ax.set_xticklabels(block_labels)
        ax.set_xlabel("KV Block Size (batch = 64 blocks)")
        if ax_idx == 0:
            ax.set_ylabel("Goodput (Gbps, median ± IQR)")
        ax.grid(axis="y", linestyle="--", alpha=0.35)
        ax.set_ylim(0, 30.5)
        if ax_idx == 0:
            ax.legend(frameon=False, loc="upper left", fontsize=7.8)
        else:
            ax.legend(frameon=False, loc="upper right", fontsize=7.8)

    fig.tight_layout()
    for ext in ("pdf", "png"):
        fig.savefig(FIG_DIR / f"fig-mooncake-steady.{ext}", bbox_inches="tight")
    plt.close(fig)


def plot_failover_and_notify():
    tl_rows = read_csv(RES / "mooncake_failover_timelines.csv")
    fo_rows = read_csv(RES / "mooncake_failover_trials.csv")
    nt_rows = read_csv(RES / "mooncake_notify_trials.csv")

    fig, axes = plt.subplots(1, 3, figsize=(12.6, 3.5))

    # Panel (a): Live ens1f0 link-cut goodput timeline (median across 5 trials)
    ax = axes[0]
    for mode, label, color, ls in [
        ("stock", "Stock Mooncake (rdma)", C_STOCK, "--"),
        ("selective", "Mooncake + R-AID (selective)", C_RAID, "-"),
    ]:
        by_t = {}
        for r in tl_rows:
            if r["mode"] == mode:
                t_s = int(r["t_ms"]) / 1000.0
                if t_s <= 4.5:
                    by_t.setdefault(t_s, []).append(float(r["gbps"]))
        xs = sorted(by_t.keys())
        ys = [statistics.median(by_t[t]) for t in xs]
        q1 = [sorted(by_t[t])[len(by_t[t]) // 4] for t in xs]
        q3 = [sorted(by_t[t])[(3 * len(by_t[t])) // 4] for t in xs]
        ax.plot(xs, ys, label=label, color=color, linestyle=ls, linewidth=1.6)
        ax.fill_between(xs, q1, q3, color=color, alpha=0.16)

    ax.axvline(0.8, color=C_BAD, linestyle=":", linewidth=1.2, label="ens1f0 cut (0.8s)")
    ax.set_title("(a) KV Stream Under NIC Cut", fontweight="bold")
    ax.set_xlabel("Time (s)")
    ax.set_ylabel("Goodput (Gbps)")
    ax.grid(True, linestyle="--", alpha=0.35)
    ax.legend(frameon=False, loc="lower right", fontsize=7.6)

    # Panel (b): Max batch stall latency (log scale, ms)
    ax = axes[1]
    modes = [
        ("stock", "Stock\nMooncake", C_STOCK),
        ("blind", "Mooncake +\nR-AID (Blind)", C_BLIND),
        ("selective", "Mooncake +\nR-AID (Selective)", C_RAID),
    ]
    x = np.arange(len(modes))
    meds, lo, hi = [], [], []
    for mkey, _, _ in modes:
        vals = [float(r["max_stall_ms"]) for r in fo_rows if r["mode"] == mkey]
        m, l, h = med_iqr(vals)
        meds.append(m)
        lo.append(l)
        hi.append(h)
    bars = ax.bar(
        x,
        meds,
        width=0.52,
        color=[c for _, _, c in modes],
        edgecolor="#1f2328",
        linewidth=0.6,
        yerr=[lo, hi],
        capsize=3,
    )
    ax.set_yscale("log")
    for bar, m in zip(bars, meds):
        ax.text(
            bar.get_x() + bar.get_width() / 2,
            m * 1.28,
            f"{m:.1f} ms",
            ha="center",
            va="bottom",
            fontsize=8.0,
            fontweight="bold",
        )
    ax.set_xticks(x)
    ax.set_xticklabels([lbl for _, lbl, _ in modes])
    ax.set_ylabel("Max Batch Latency Across Cut (ms, log)")
    ax.set_title("(b) Failover Stall Reduction", fontweight="bold")
    ax.set_ylim(1.0, max(meds) * 4.5)
    ax.grid(axis="y", linestyle="--", alpha=0.35)

    # Panel (c): submitTransferWithNotify delivery under NIC fault (%)
    ax = axes[2]
    protos = [("rdma", "Stock Mooncake\n(Native Notify)"), ("raid", "Mooncake + R-AID\n(Witnessed Notify)")]
    x = np.arange(len(protos))
    deliv_pct, lost_pct = [], []
    for pkey, _ in protos:
        sub = [r for r in nt_rows if r["protocol"] == pkey]
        tot = sum(int(r["total"]) for r in sub)
        ok = sum(int(r["target_unique_delivered"]) for r in sub)
        lost = sum(int(r["target_lost"]) for r in sub)
        deliv_pct.append(100.0 * ok / tot if tot else 0.0)
        lost_pct.append(100.0 * lost / tot if tot else 0.0)

    ax.bar(x, deliv_pct, width=0.48, color=C_GOOD, edgecolor="#1f2328", linewidth=0.6, label="Delivered & KV-Verified")
    ax.bar(x, lost_pct, width=0.48, bottom=deliv_pct, color=C_BAD, edgecolor="#1f2328", linewidth=0.6, label="Silently Lost Notify")
    for xi, dp, lp in zip(x, deliv_pct, lost_pct):
        ax.text(xi, dp / 2, f"{dp:.1f}%", ha="center", va="center", color="white", fontweight="bold", fontsize=9.0)
        if lp > 3.0:
            ax.text(xi, dp + lp / 2, f"{lp:.1f}% lost", ha="center", va="center", color="white", fontweight="bold", fontsize=8.5)
    ax.set_xticks(x)
    ax.set_xticklabels([lbl for _, lbl in protos])
    ax.set_ylim(0, 126)
    ax.set_ylabel("KV Notification Outcome (%)")
    ax.set_title("(c) Notify Delivery Under Cut", fontweight="bold")
    ax.legend(frameon=False, loc="upper center", ncol=1, fontsize=7.5)
    ax.grid(axis="y", linestyle="--", alpha=0.35)

    fig.tight_layout()
    for ext in ("pdf", "png"):
        fig.savefig(FIG_DIR / f"fig-mooncake-failover.{ext}", bbox_inches="tight")
    plt.close(fig)


def write_summary():
    steady = read_csv(RES / "mooncake_steady_trials.csv")
    fo = read_csv(RES / "mooncake_failover_trials.csv")
    nt = read_csv(RES / "mooncake_notify_trials.csv")

    lines = ["=== MOONCAKE + R-AID 5-TRIAL SUMMARY ==="]
    for op in ("write", "read"):
        for blk in (4096, 16384, 65536):
            for proto in ("rdma", "raid"):
                sub = [r for r in steady if r["op"] == op and int(r["block_bytes"]) == blk and r["protocol"] == proto]
                gbps_m, gbps_l, gbps_h = med_iqr([float(r["gbps"]) for r in sub])
                p50_m, _, _ = med_iqr([float(r["p50_batch_us"]) for r in sub])
                p99_m, _, _ = med_iqr([float(r["p99_batch_us"]) for r in sub])
                lines.append(
                    f"steady op={op} block={blk} proto={proto}: "
                    f"gbps={gbps_m:.3f} (-{gbps_l:.3f}/+{gbps_h:.3f}) "
                    f"p50_us={p50_m:.2f} p99_us={p99_m:.2f}"
                )
    for mode in ("stock", "blind", "selective"):
        sub = [r for r in fo if r["mode"] == mode]
        st_m, st_l, st_h = med_iqr([float(r["max_stall_ms"]) for r in sub])
        ok_m = statistics.median([int(r["ok_batches"]) for r in sub])
        fail_tot = sum(int(r["failed_batches"]) for r in sub)
        corrupt_tot = sum(int(r["kv_corrupt"]) for r in sub)
        retrans_tot = sum(int(r["retransmits"]) for r in sub)
        skip_tot = sum(int(r["skipped"]) for r in sub)
        dc_tot = sum(int(r["ops_dc"]) for r in sub)
        lines.append(
            f"failover mode={mode}: max_stall_ms={st_m:.3f} (-{st_l:.3f}/+{st_h:.3f}) "
            f"median_ok_batches={ok_m} total_failed_batches={fail_tot} "
            f"kv_corrupt={corrupt_tot} dc_ops={dc_tot} retransmits={retrans_tot} skipped={skip_tot}"
        )
    for proto in ("rdma", "raid"):
        sub = [r for r in nt if r["protocol"] == proto]
        tot = sum(int(r["total"]) for r in sub)
        comp = sum(int(r["client_completed"]) for r in sub)
        deliv = sum(int(r["target_unique_delivered"]) for r in sub)
        lost = sum(int(r["target_lost"]) for r in sub)
        dups = sum(int(r["target_duplicated"]) for r in sub)
        corrupt = sum(int(r["kv_corrupt"]) for r in sub)
        lines.append(
            f"notify proto={proto}: total={tot} client_completed={comp} "
            f"delivered={deliv} lost={lost} dups={dups} kv_corrupt={corrupt}"
        )

    out_text = "\n".join(lines) + "\n"
    (RES / "summary.txt").write_text(out_text, encoding="utf-8")
    print(out_text)


if __name__ == "__main__":
    plot_steady()
    plot_failover_and_notify()
    write_summary()
