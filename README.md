# C-Concurrency

Two multithreaded C programs built with POSIX threads (`pthreads`), using only
`pthread_mutex_t` and `pthread_cond_t` for synchronisation — no barriers, no
spinlocks.

1. **`airport-troubles`** — a concurrent baggage-handling simulation: scanner and
   handler threads share a bounded belt, coordinated by a scheduler that advances
   a virtual clock, with deadlock detection and deterministic, order-stable
   output.
2. **`birthday-boy`** — a **threaded Bellman–Ford** shortest-path solver on an
   unweighted graph, with a full performance analysis (speedup vs cores, runtime
   vs graph size, runtime vs thread count).

Linux (or WSL) with a pthreads-capable GCC.

---

## Quick start (cloning and running)

```bash
git clone https://github.com/garvchawla5678/C-concurrency.git
cd C-concurrency/concurrency
make all          # builds airport-troubles and birthday-boy
```

Requirements: a Linux environment (native or **WSL**), `gcc`, and `make`.

```bash
sudo apt update && sudo apt install build-essential
```

`make clean` removes the binaries. Each program also has its own `Makefile` in
its subdirectory.

---

## Project structure

```text
C-concurrency/
├── README.md
├── plot_runtime_vs_cores.png     birthday-boy: speedup vs cores
├── plot_runtime_vs_V.png         birthday-boy: runtime vs graph size
├── plot_runtime_vs_T.png         birthday-boy: runtime vs thread count
└── concurrency/
    ├── Makefile                  builds both subdirectories
    ├── airport-troubles/
    │   ├── airport-troubles.c
    │   └── Makefile
    └── birthday-boy/
        ├── birthday-boy.c
        ├── benchmark.py          generates the sweeps + plots
        ├── bench_cores_sweep.csv
        ├── bench_t_sweep.csv
        ├── bench_v_sweep.csv
        └── Makefile
```

---

## 1. Airport Troubles

A simulation of an airport baggage area. **Scanner** threads (`NUM_SCANNERS = 3`)
and **handler** threads (`NUM_HANDLERS = 2`) operate on a shared belt of bounded
capacity (`BELT_CAPACITY = 2`). A scheduler thread advances a virtual clock and
releases workers tick by tick through condition variables, so the simulation is
deterministic and its output is **order-stable** (events at the same timestamp
appear in input order, enforced by a ticket mechanism).

### Build and run

```bash
cd concurrency/airport-troubles
make
./airport-troubles < input.txt
```

### Synchronisation

Workers and the scheduler rendezvous through two condition variables (`go_cv`:
scheduler → workers, `park_cv`: workers → scheduler) guarded by a single mutex,
plus a `state_version` counter so threads only re-evaluate shared state when it
actually changes. A **deadlock detector** fires when a student can never receive
a stamp: the program prints a diagnostic to `stderr` and exits with
`EXIT_FAILURE` (intentional for impossible inputs).

### Assumptions

- Student IDs are in `[1, 99999]`, each unique (one appearance per student).
  IDs must be below `MAXS` (100 000); larger IDs are rejected.
- Events with the same timestamp are processed in original input order.

---

## 2. Birthday Boy — Threaded Bellman–Ford

A multithreaded single-source shortest-path solver on an **unweighted** graph
(every edge has weight 1, so distance = number of edges on the shortest path).
`T` worker threads split the edge-relaxation work each pass; unreachable vertices
print `-1`.

### Build and run

```bash
cd concurrency/birthday-boy
make
./birthday-boy < input.txt
```

### Synchronisation

Only `pthread_mutex_t` and `pthread_cond_t` are used — no `pthread_barrier_t`.
Each Bellman–Ford pass has two rendezvous points:

1. **After edge relaxation** — all threads must finish writing their private
   candidate arrays before thread 0 merges them.
2. **After the merge** — thread 0 must finish updating the shared distance array
   and the `stop` flag before any thread starts the next pass.

---

## Part B — Birthday Boy performance analysis

### Experimental setup

- **Machine:** Intel Core **i7-13650HX** — 14 physical / 20 logical cores.
- **OS / compiler:** Linux under **WSL2**, GCC with `-std=gnu11 -O2 -pthread`.
- **Timing:** wall-clock of the algorithm only (input/output excluded) via
  `clock_gettime(CLOCK_MONOTONIC)` around the release-of-workers → `pthread_join`
  region.
- **Averaging:** each data point is the mean over **5 random connected graphs**
  with the same `V` and `E` but different edge sets (a random spanning tree is
  built first for connectivity, then extra edges are added up to the target `E`).
- **Fixed-pass build:** so every `(cores, V, T)` configuration does identical
  work, the benchmark runs a fixed **40** Bellman–Ford passes instead of stopping
  early.

The sweeps and plots are reproduced by `birthday-boy/benchmark.py` (the CSVs in
that directory are its raw output).

### Plot 1 — Runtime & speedup vs cores (V = 40 000, E = 200 000, T = 20)

![Runtime vs cores](plot_runtime_vs_cores.png)

A fixed, large workload is run while only the number of cores `taskset` allows is
varied.

| Cores | Avg runtime (s) | Speedup vs 1 core |
|---:|----------------:|------------------:|
| 1  | 0.048654 | 1.00× |
| 2  | 0.041164 | 1.18× |
| 4  | 0.039671 | 1.23× |
| **8**  | **0.039513** | **1.23×** |
| 12 | 0.040585 | 1.20× |
| 16 | 0.041773 | 1.16× |
| 20 | 0.040700 | 1.20× |

- Each pass is **memory-bandwidth bound** — it streams large edge/candidate
  arrays, so beyond a few cores the memory bus, not the CPU, is the bottleneck.
- Every pass ends in a **rendezvous** plus a **sequential O(T·V) merge** on
  thread 0; that serial fraction caps the speedup and does not shrink with cores.
- Past 14 cores the scheduler uses the slower **E-cores**, so runtime stops
  improving and gets noisier.

**Chosen fixed core count = 8** for the remaining sweeps.

### Plot 2 — Runtime vs V (E = 5·V, T = 8, 8 cores)

![Runtime vs V](plot_runtime_vs_V.png)

`V` is swept with `E = 5·V` at 8 cores. The measured curve lies above the
theoretical `k·V·E` (`k = 2.168 × 10⁻¹¹`) at small `V` because of a roughly
constant per-run overhead (thread creation, candidate-array init, the fixed
rendezvous); as `V` grows the O(V·E) relaxation work dominates and the two curves
converge — confirming **O(V·E)** scaling.

### Plot 3 — Runtime vs T (V = 40 000, E = 200 000, 8 cores)

![Runtime vs T](plot_runtime_vs_T.png)

With `V` and `E` fixed, only the thread count `T` is varied (8 cores). The curve
is **U-shaped**:

- **Down (T = 1 → 4):** splitting the `E` relaxations across cores drops runtime
  to its minimum near **T = 4**.
- **Up (T > 4):** barrier/rendezvous lock traffic grows with `T`, the sequential
  **O(T·V)** merge gets larger, per-thread work shrinks (so synchronisation
  dwarfs compute), and beyond 8 cores oversubscription causes context switching
  and cache thrashing (candidate storage `T·V·4` bytes spills out of cache).

---

## Notes

- Both programs are POSIX / Linux only (they use pthreads).
- Build everything from `concurrency/` with `make all`, or each program
  individually from its own subdirectory.
- Compiled with `-Wall -Wextra -Wpedantic -std=c11 -O2 -pthread`.
