import os
import pandas as pd
import matplotlib.pyplot as plt

df = pd.read_csv("results.csv", sep=None, engine="python")  # auto-detects comma or tab
os.makedirs("docs/figures", exist_ok=True)

MODE_ORDER = ["control", "baseline", "balloon", "dedup",
              "balloon+dedup", "adaptive", "adaptive+dedup"]
SCEN_ORDER = list(dict.fromkeys(df["scenario"]))  # keeps the CSV's order


def pivot(data, values):
    p = data.pivot_table(index="scenario", columns="mode",
                         values=values, aggfunc="sum")
    p = p.reindex([s for s in SCEN_ORDER if s in p.index])
    return p[[m for m in MODE_ORDER if m in p.columns]]


def bar(p, title, ylabel, filename, ax=None, save=True):
    ax = p.plot(kind="bar", width=0.85, ax=ax, figsize=(12, 6) if save else None)
    ax.set_title(title)
    ax.set_ylabel(ylabel)
    ax.set_xlabel("Scenario")
    ax.tick_params(axis="x", rotation=15)
    ax.legend(title="Mode", fontsize=8)
    if save:
        plt.tight_layout()
        plt.savefig(f"docs/figures/{filename}", dpi=300)
        plt.close()


# Chart 1: Disk I/O, all scenarios, all 7 modes
bar(pivot(df, "disk_io"), "Disk I/O by Scenario and Mode",
    "Disk I/O (page transfers)", "disk_io_comparison.png")

# Chart 2: Double-paging faults, baseline vs balloon vs adaptive
sub = df[df["mode"].isin(["baseline", "balloon", "adaptive"])]
bar(pivot(sub, "double_faults"),
    "Double-Paging Faults: Baseline vs Balloon vs Adaptive",
    "Double-paging faults", "double_faults_comparison.png")

# Chart 3: Dedup savings (two panels: shared peak frames and CoW breaks)
d = df[df["scenario"].isin(["zero_identical", "overcommit_200"])
       & df["mode"].str.contains("dedup")]
fig, axes = plt.subplots(1, 2, figsize=(13, 6))
bar(pivot(d, "shared_peak"), "Peak Shared Frames", "Frames", "",
    ax=axes[0], save=False)
bar(pivot(d, "cow_breaks"), "Copy-on-Write Breaks", "CoW breaks", "",
    ax=axes[1], save=False)
fig.suptitle("Page Deduplication: zero_identical and overcommit_200")
plt.tight_layout()
plt.savefig("docs/figures/dedup_savings.png", dpi=300)
plt.close()

print("Done. Charts saved in docs/figures/")