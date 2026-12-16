# Virtual-Machine Memory Management Simulator

A deterministic C simulator for studying how guest operating systems and a
hypervisor interact when several virtual machines share limited host memory.
It models memory overcommitment, guest and host paging, ballooning,
double-paging faults, content-based page sharing, and copy-on-write (CoW).

This is an educational simulation. Page contents and swap operations are
modeled in memory; the program does not manage real virtual machines or measure
physical-disk performance or latency.

## Requirements

- GCC or another C11 compiler
- Make

The simulator is written in C11 and has no external runtime dependencies. The
optional chart generator requires Python 3, pandas, and Matplotlib.

## Build and run

From the repository root:

```sh
make
make run
```

`make run` reads `tests/test_workloads.txt`, runs all listed workloads, and
writes results to `results.csv`. The default C compiler flags are
`-std=c11 -Wall -Wextra -O2`.

Run one workload or show a limited number of example events:

```sh
./vm_sim -s zero_identical
./vm_sim -s overcommit_150 -v
```

Options:

- `-w FILE`: workload definitions; default is `tests/test_workloads.txt`.
- `-o FILE`: CSV output path; default is `results.csv`.
- `-s NAME`: run only the named workload.
- `-v`: show a limited number of example events.
- `-h`: display help.

## What the simulator models

Each guest has its own guest-physical frames and page table. The host
virtual-machine monitor (VMM) maps guest frames to host frames or host swap:

```text
guest virtual page -> guest frame (gpfn) -> host frame or host swap
```

Guests use demand paging and LRU replacement. The host uses a second-chance
clock algorithm to choose host frames for eviction. If a guest needs a page
that the host has already swapped out while the guest is paging, the simulator
counts a double-paging fault.

Ballooning models cooperation between the host and a guest: the guest balloon
driver pins frames and tells the host they can be reclaimed. Page sharing
merges identical resident pages into one host frame. If a guest writes to a
shared page, copy-on-write gives it a private copy.

## Workloads and modes

The workload file contains five deterministic scenarios:

- `overcommit_150`: two active guests and two guests with idle or released
  pages, at 150% overcommitment.
- `overcommit_200`: a similar active/idle mix at 200% overcommitment.
- `zero_identical`: many zero-filled and repeated-content pages.
- `memory_spike`: a sudden increase in one guest's memory demand.
- `all_active_200`: all guests active at 200% overcommitment, with little idle
  memory to reclaim.

Every scenario uses four guests with 128 guest frames each: 512 guest frames
total. Pages are 64 bytes in this simulation. Overcommitted runs use 341 host
frames at 150% or 256 at 200%. Control mode uses 512 host frames; guest paging
can still occur in control mode if guest virtual-page demand exceeds guest
RAM.

The same generated trace is replayed under seven modes:

- `control`: host has enough frames for all guest frames.
- `baseline`: overcommitment with host paging only.
- `balloon`: static ballooning.
- `dedup`: content-based page sharing.
- `balloon+dedup`: static ballooning and page sharing.
- `adaptive`: fault-rate-driven ballooning.
- `adaptive+dedup`: adaptive ballooning and page sharing.

## Reading results.csv

Each row describes one workload run in one mode. Important columns include:

| Column | Meaning |
|---|---|
| `scenario`, `mode` | Workload and simulator configuration |
| `host_frames`, `total_guest_frames` | Host frames and total guest frames |
| `overcommit_pct` | Workload's nominal overcommitment percentage |
| `trace_ops` | Number of trace operations processed |
| `host_faults` | Host misses, including first touches and swap-ins |
| `host_swapins` | Reads of pages from simulated host swap |
| `guest_faults` | Guest-level page faults |
| `guest_swapins`, `guest_pageouts` | Guest swap reads and writes |
| `double_faults` | Host swap-ins during guest page-in or page-out handling |
| `balloon_reclaimed`, `balloon_peak` | Balloon reclamation count and peak balloon size |
| `shared_peak` | Peak guest-page mappings sharing frames |
| `frames_merged`, `cow_breaks` | Deduplication merges and copy-on-write breaks |
| `dedup_scans` | Number of page-sharing scans |
| `evictions` | Host frames written to simulated host swap |
| `disk_io` | Total simulated swap reads and writes |
| `data_errors` | Readback mismatches plus host VMM invariant violations detected |

The simulator calculates Disk I/O as:

```text
host_swapins + evictions + guest_swapins + guest_pageouts
```

This is a count of simulated swap operations, not real disk activity or
latency. It does not include zero-filling, page-sharing scan work, or
copy-on-write copying.

The `overcommit_pct` value describes the workload's nominal ratio. Control
mode still uses 512 host frames, even when this column shows 150% or 200%.

`data_errors = 0` means the implemented checks found no readback mismatch or
host VMM invariant violation. It is not proof of total correctness.

## Adaptive ballooning limitation

The current adaptive policy normalizes each guest's interval faults by 250
global trace operations. It does not use that guest's own access count. This
can affect adaptive ballooning decisions and should be considered when
interpreting the results.

## Checked-in benchmark highlights

These figures come from the checked-in `results.csv`:

- In `zero_identical`, dedup reduces Disk I/O from 13,125 to 789 (about 94%)
  and host evictions from 6,412 to 116; peak shared guest pages are 449.
- In `overcommit_150`, static ballooning reduces double-paging faults from 360
  to 13, while Disk I/O rises from 2,982 to 4,506.
- In `memory_spike`, baseline Disk I/O is 4,345; adaptive is 3,665; and
  adaptive plus dedup is 2,733.
- In `all_active_200`, baseline reports 19,593 Disk I/O and 369 double faults.
  Static ballooning reports 195 double faults. Adaptive ballooning reports
  21,441 Disk I/O and 1,907 double faults.

Results depend on the workload and policy. Ballooning may reduce double
paging without reducing total simulated I/O.

## Charts

The chart script reads `results.csv`. The chart images are saved under
`docs/figures/`:

- `docs/figures/disk_io_comparison.png`
- `docs/figures/double_faults_comparison.png`
- `docs/figures/dedup_savings.png`

To regenerate the charts, install Python 3, pandas, and Matplotlib, then run:

```sh
python3 scripts/plot_results.py
```

## Project files

```text
src/
  main.c          Workload generation, mode replay, and CSV output
  guest_vm.c      Guest paging, LRU replacement, and balloon driver
  host_vmm.c      Host paging, ballooning, deduplication, and CoW
  simulator.h     Shared structures and settings
tests/
  test_workloads.txt
scripts/
  plot_results.py
docs/figures/
  Benchmark charts
Makefile
README.md
results.csv
```
