# Virtual-Machine Memory Management Simulator

This C11 program is a small, repeatable model of how guest operating systems
and a host virtual-machine monitor (VMM) handle memory when several virtual
machines share limited host RAM. It demonstrates guest and host paging,
overcommitment, ballooning, double paging, content-based page sharing, and
copy-on-write (CoW).

**This is an educational simulation.** It does not manage real virtual machines
or measure physical disk performance.

## What the simulator models

- Four guests, each with 128 guest frames: 512 guest frames in total.
- Simulated pages are 64 bytes.
- Overcommitted runs provide 341 host frames at 150% or 256 at 200%.
- Control mode provides 512 host frames, but guests can still page.
- Guest replacement uses LRU; host replacement uses a second-chance clock.

Each trace is replayed through seven modes: `control`, `baseline`, `balloon`,
`dedup`, `balloon+dedup`, `adaptive`, and `adaptive+dedup`.

The five workloads are `overcommit_150`, `overcommit_200`, `zero_identical`,
`memory_spike`, and `all_active_200`. Their definitions and deterministic
random seeds are in `tests/test_workloads.txt`.

## Build and run

Requirements for the simulator: GCC (or another C11 compiler) and Make. The C
program has no external library dependencies.

From the project directory:

```sh
make
make run
```

`make run` runs all workloads and saves the results to `results.csv`.

To run one workload or print a few example events:

```sh
./vm_sim -s zero_identical
./vm_sim -s all_active_200 -v
```

Options:

- `-w FILE`: read workload definitions from a file.
- `-o FILE`: choose where to write the CSV results.
- `-s NAME`: run only the named workload.
- `-v`: show a limited number of example events.
- `-h`: display help.

## Understanding the results

Every row in `results.csv` describes one workload run in one mode.

- `guest_faults`: pages the guest had to bring into guest RAM.
- `host_faults`: guest-frame requests the VMM had to satisfy; includes first
  touches and host swap-ins.
- `host_swapins`: pages read from simulated host swap.
- `guest_swapins` and `guest_pageouts`: simulated guest swap reads and writes.
- `double_faults`: host swap-ins that happened while the guest was paging.
- `evictions`: host frames written to simulated host swap.
- `balloon_reclaimed`: host frames released through balloon-driver requests.
- `shared_peak`: peak number of guest-page mappings sharing frames.
- `frames_merged` and `cow_breaks`: page-sharing merges and later private
  copies created after writes.
- `data_errors`: readback mismatches plus host VMM invariant violations found
  by the implemented checks.

The program calculates Disk I/O as:

```text
host_swapins + evictions + guest_swapins + guest_pageouts
```

This is a count of **simulated swap reads and writes**, not physical disk
operations or hardware latency. It does not include zero-filling, page-sharing
scan work, or CoW copying.

`data_errors = 0` means the checks implemented by this project found no
readback mismatch and no host VMM invariant violation. It is not a proof of
complete correctness.

## Adaptive ballooning note

The adaptive policy calculates each guest's fault rate using that guest's own
trace operations in the current interval. It does not divide by all guests'
operations together. If a guest has no operations in an interval, its previous
smoothed rate is kept. This rate is a policy signal in the simulation, not a
real-world performance measurement.

## Checked-in benchmark highlights

These figures come from the checked-in `results.csv`. Re-run the simulator
after changing code, and regenerate charts before reporting updated results.

- In `zero_identical`, dedup reduces Disk I/O from 13,125 to 789 (about 94%)
  and host evictions from 6,412 to 116; peak shared guest pages are 449.
- In `overcommit_150`, static ballooning reduces double-paging faults from 360
  to 13, while Disk I/O rises from 2,982 to 4,506.
- In `memory_spike`, baseline Disk I/O is 4,345; adaptive is 4,126; and
  adaptive plus dedup is 2,707.
- In `all_active_200`, baseline reports 19,593 Disk I/O and 369 double faults.
  Static ballooning reports 195 double faults. Adaptive ballooning reports
  20,773 Disk I/O and 1,048 double faults.

Results depend on the workload and policy. Ballooning may reduce double
paging without reducing total simulated I/O.

## Optional charts

The simulator itself needs no Python packages. To regenerate the PNG charts,
install Python 3 and Matplotlib, then run:

```sh
python3 scripts/plot_results.py
```

The script reads `results.csv` and creates `charts/disk_io_comparison.png`,
`charts/double_faults_comparison.png`, and `charts/dedup_savings.png`.
