# Virtual-Machine Memory Management Simulator

A deterministic C simulator for studying how guest operating systems and a
hypervisor interact under memory overcommit. It models guest demand paging,
host-level paging, ballooning, content-based page sharing, and copy-on-write
(CoW), then replays the same workload under several configurations.

This is an educational simulation. Page contents and page-I/O operations are
modeled in memory; the program does not manage real VM memory or perform
physical disk I/O.

## Requirements

- GCC or another C11 compiler
- Make

## Build and run

From the repository root:

```sh
make
./vm_sim
