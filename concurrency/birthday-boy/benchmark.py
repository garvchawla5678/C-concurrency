#!/usr/bin/env python3
"""
Performance benchmark for the threaded Bellman-Ford (birthday-boy.c).

Runs three studies, in order, on Linux (WSL) using `taskset` to control how
many CPU cores the program may use:

  1. CORES sweep  - runtime vs number of physical/logical cores allowed
                    (V, E, T fixed). From this we pick the BEST core count.
  2. V sweep      - runtime vs V (E = 5*V, T and cores fixed to the best
                    core count found in study 1), plus a fitted k*V*E curve.
  3. T sweep      - runtime vs number of threads T (V, E and cores fixed to
                    the best core count).

All timing is wall-clock of the algorithm only (I/O excluded) via
clock_gettime(CLOCK_MONOTONIC), injected into a patched copy of the source.

To make the parallelism measurable the benchmark build runs a FIXED number
of Bellman-Ford passes (BENCH_PASSES) instead of stopping early, so every
configuration does the same amount of work. This does not change the
submitted program; it only affects the throwaway benchmark binary.
"""

import csv
import os
import subprocess
import sys
from pathlib import Path

import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
import numpy as np

# ─── configuration ───────────────────────────────────────────────────────────
WATERMARK = "garv.chawla"          # IIIT email username, required on every plot
GCC       = "gcc"                  # Linux/WSL gcc (has pthreads + taskset)
SRC       = "birthday-boy.c"
BIN       = "birthday-boy-bench"
DIR       = Path(__file__).resolve().parent

NUM_TRIALS  = 5                    # graphs per data point, averaged
BENCH_PASSES = 40                  # fixed passes in the benchmark build

# Study 1: cores sweep (fixed big-ish workload, many threads).
# Machine: i7-13650HX = 14 physical / 20 logical cores.
CORES_V, CORES_E_RATIO, CORES_T = 40000, 5, 20
CORE_COUNTS = [1, 2, 4, 6, 8, 10, 12, 14, 16, 18, 20]

# Study 2: V sweep.
V_VALUES      = [500, 1000, 2000, 3000, 5000, 7000, 10000, 15000, 20000, 30000]
FIXED_E_RATIO = 5                  # E = 5 * V

# Study 3: T sweep.
T_FIXED_V     = 40000
T_FIXED_E     = FIXED_E_RATIO * T_FIXED_V
T_VALUES      = [1, 2, 4, 6, 8, 10, 12, 14, 16, 20, 24, 32]


# ─── build ───────────────────────────────────────────────────────────────────
def compile_with_timing():
    """Patch a copy of the source with wall-clock timing + fixed-pass mode,
    then compile it with gcc -O2 -pthread."""
    src = (DIR / SRC).read_text()
    src = src.replace("\r\n", "\n")          # normalise CRLF -> LF

    if "#include <time.h>" not in src:
        src = src.replace("#include <stdio.h>",
                          "#include <stdio.h>\n#include <time.h>", 1)

    # 1) Inject the timer around release-of-workers .. join (success path).
    old_start = (
        "    shared.start = 1;\n"
        "    pthread_cond_broadcast(&shared.start_cv);\n"
        "    pthread_mutex_unlock(&shared.start_lock);\n"
        "\n"
        "    for (int id = 0; id < thread_count; id++)\n"
        "        pthread_join(threads[id], NULL);"
    )
    new_start = (
        "    struct timespec _ts0, _ts1;\n"
        "    clock_gettime(CLOCK_MONOTONIC, &_ts0);\n"
        "    shared.start = 1;\n"
        "    pthread_cond_broadcast(&shared.start_cv);\n"
        "    pthread_mutex_unlock(&shared.start_lock);\n"
        "\n"
        "    for (int id = 0; id < thread_count; id++)\n"
        "        pthread_join(threads[id], NULL);\n"
        "    clock_gettime(CLOCK_MONOTONIC, &_ts1);\n"
        "    fprintf(stderr, \"%ld\\n\", (_ts1.tv_sec - _ts0.tv_sec) * 1000000L"
        " + (_ts1.tv_nsec - _ts0.tv_nsec) / 1000);"
    )
    if old_start not in src:
        sys.exit("ERROR: timing injection point not found in source.")
    src = src.replace(old_start, new_start, 1)

    # 2) Fixed-pass mode: run exactly BENCH_PASSES passes (ignore early stop),
    #    so every (cores, T, V) configuration does identical work. The passes
    #    still produce valid relaxations; we just do not break out early.
    old_loop = "    for (int pass = 0; pass < shared->vertex_count - 1; pass++) {"
    new_loop = (
        "    int _bench_passes = shared->vertex_count - 1;\n"
        "    if (_bench_passes > " + str(BENCH_PASSES) + ")\n"
        "        _bench_passes = " + str(BENCH_PASSES) + ";\n"
        "    for (int pass = 0; pass < _bench_passes; pass++) {"
    )
    if old_loop not in src:
        sys.exit("ERROR: pass-loop injection point not found in source.")
    src = src.replace(old_loop, new_loop, 1)

    # Neutralise the early-stop break so all BENCH_PASSES actually run.
    src = src.replace("        if (shared->stop)\n            break;",
                      "        /* early stop disabled for benchmarking */", 1)

    patched = DIR / "birthday-boy-bench.c"
    patched.write_text(src)

    r = subprocess.run([GCC, "-std=gnu11", "-O2", "-pthread",
                        str(patched), "-o", str(DIR / BIN)],
                       capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("Compile failed:\n" + r.stderr)
    print(f"Compiled {BIN} (BENCH_PASSES={BENCH_PASSES})")


# ─── graph generation ────────────────────────────────────────────────────────
def generate_graph(V, E, seed):
    """Random *connected* undirected graph: spanning tree + extra random edges.
    Returns (actual_E, edge_text)."""
    rng = np.random.default_rng(seed)
    verts = rng.permutation(V)
    edges = set()
    for i in range(1, V):
        u = int(verts[i]); v = int(verts[rng.integers(0, i)])
        edges.add((min(u, v), max(u, v)))
    target = min(E, V * (V - 1) // 2)
    tries = 0
    while len(edges) < target and tries < target * 10:
        u = int(rng.integers(0, V)); v = int(rng.integers(0, V))
        if u != v:
            edges.add((min(u, v), max(u, v)))
        tries += 1
    edges = list(edges)[:target]
    return len(edges), "\n".join(f"{u} {v}" for u, v in edges)


# ─── running ─────────────────────────────────────────────────────────────────
def run_once(V, E, T, cores, seed):
    """Run the benchmark binary pinned to `cores` CPUs with taskset.
    Returns wall-clock seconds of the algorithm, or None on failure."""
    actual_E, edge_text = generate_graph(V, E, seed)
    stdin = f"{V} {actual_E} 0 {T}\n{edge_text}\n"
    cmd = ["taskset", "-c", f"0-{cores - 1}", str(DIR / BIN)]
    try:
        r = subprocess.run(cmd, input=stdin, capture_output=True,
                           text=True, timeout=300, cwd=str(DIR))
    except subprocess.TimeoutExpired:
        print(f"  TIMEOUT V={V} E={actual_E} T={T} cores={cores}")
        return None
    if r.returncode != 0:
        print(f"  ERROR rc={r.returncode} V={V} T={T} cores={cores}: {r.stderr[:120]}")
        return None
    try:
        return int(r.stderr.strip().split("\n")[-1]) / 1_000_000.0
    except (ValueError, IndexError):
        print(f"  parse-fail stderr={r.stderr!r}")
        return None


def averaged(V, E, T, cores):
    ts = [t for s in range(NUM_TRIALS)
          if (t := run_once(V, E, T, cores, seed=1000 * cores + 7 * T + s)) is not None]
    return sum(ts) / len(ts) if ts else None


# ─── sweeps ──────────────────────────────────────────────────────────────────
def sweep_cores():
    E = CORES_E_RATIO * CORES_V
    rows = []
    print(f"\n=== Study 1: cores sweep (V={CORES_V} E={E} T={CORES_T}) ===")
    for c in CORE_COUNTS:
        avg = averaged(CORES_V, E, CORES_T, c)
        if avg is not None:
            rows.append((c, avg))
            print(f"  cores={c:2d}  avg={avg:.6f}s")
    return rows


def sweep_V(best_cores):
    rows = []
    print(f"\n=== Study 2: V sweep (T={best_cores}, cores={best_cores}) ===")
    for V in V_VALUES:
        E = FIXED_E_RATIO * V
        avg = averaged(V, E, best_cores, best_cores)
        if avg is not None:
            rows.append((V, E, avg))
            print(f"  V={V:6d} E={E:7d}  avg={avg:.6f}s")
    return rows


def sweep_T(best_cores):
    rows = []
    print(f"\n=== Study 3: T sweep (V={T_FIXED_V} E={T_FIXED_E}, cores={best_cores}) ===")
    for T in T_VALUES:
        avg = averaged(T_FIXED_V, T_FIXED_E, T, best_cores)
        if avg is not None:
            rows.append((T, avg))
            print(f"  T={T:2d}  avg={avg:.6f}s")
    return rows


# ─── csv ─────────────────────────────────────────────────────────────────────
def save_csv(path, header, rows):
    with open(path, "w", newline="") as f:
        w = csv.writer(f); w.writerow(header); w.writerows(rows)
    print(f"  saved {path.name}")


def load_csv(path):
    with open(path) as f:
        r = csv.reader(f); next(r)
        return [[float(x) for x in row] for row in r]


# ─── plots ───────────────────────────────────────────────────────────────────
def watermark(ax):
    ax.text(0.98, 0.97, WATERMARK, transform=ax.transAxes, fontsize=12,
            color="gray", alpha=0.5, ha="right", va="top", fontweight="bold")


def plot_cores(rows, best, path):
    c = [r[0] for r in rows]; t = [r[1] for r in rows]
    t1 = t[0]
    speedup = [t1 / x for x in t]
    fig, (ax1, ax2) = plt.subplots(1, 2, figsize=(14, 6))
    ax1.plot(c, t, "o-", color="#3F51B5", lw=2, ms=8, label="Measured runtime")
    ax1.axvline(best, color="#E91E63", ls="--", lw=1.5, label=f"Best = {best} cores")
    ax1.set_xlabel("Cores allowed (taskset)"); ax1.set_ylabel("Runtime (s)")
    ax1.set_title("Runtime vs cores"); ax1.set_xticks(c); ax1.grid(alpha=0.3); ax1.legend()
    watermark(ax1)
    ax2.plot(c, speedup, "o-", color="#009688", lw=2, ms=8, label="Measured speedup")
    ax2.plot(c, c, "--", color="gray", lw=1.2, label="Ideal (linear)")
    ax2.axvline(best, color="#E91E63", ls="--", lw=1.5)
    ax2.set_xlabel("Cores allowed (taskset)"); ax2.set_ylabel("Speedup vs 1 core")
    ax2.set_title("Speedup vs cores"); ax2.set_xticks(c); ax2.grid(alpha=0.3); ax2.legend()
    watermark(ax2)
    fig.suptitle(f"Study 1 — core scaling  (V={CORES_V}, E={CORES_E_RATIO*CORES_V}, T={CORES_T})",
                 fontsize=14, fontweight="bold")
    fig.tight_layout(); fig.savefig(path, dpi=150); plt.close(fig)
    print(f"  saved {path.name}")


def plot_V(rows, best_cores, path):
    V = np.array([r[0] for r in rows]); E = np.array([r[1] for r in rows])
    t = np.array([r[2] for r in rows]); ve = V * E
    k = float(np.sum(t * ve) / np.sum(ve * ve))     # proportional least-squares
    fig, ax = plt.subplots(figsize=(10, 6))
    ax.plot(V, t, "o-", color="#2196F3", lw=2, ms=8, label="Measured runtime (averaged)")
    ax.plot(V, k * ve, "s--", color="#FF5722", lw=2, ms=6,
            label=f"Theoretical  k·V·E  (k = {k:.3e})")
    ax.set_xlabel("Vertices (V)"); ax.set_ylabel("Runtime (s)")
    ax.set_title(f"Study 2 — Runtime vs V  (E=5·V, T={best_cores}, {best_cores} cores)",
                 fontsize=14, fontweight="bold")
    ax.grid(alpha=0.3); ax.legend(); watermark(ax)
    fig.tight_layout(); fig.savefig(path, dpi=150); plt.close(fig)
    print(f"  saved {path.name}  (k={k:.3e})")
    return k


def plot_T(rows, best_cores, path):
    T = [int(r[0]) for r in rows]; t = [r[1] for r in rows]
    fig, ax = plt.subplots(figsize=(10, 6))
    ax.plot(T, t, "o-", color="#4CAF50", lw=2, ms=8, label="Measured runtime (averaged)")
    ax.axvline(best_cores, color="#E91E63", ls="--", lw=1.5,
               label=f"T = cores = {best_cores}")
    ax.set_xlabel("Threads (T)"); ax.set_ylabel("Runtime (s)")
    ax.set_title(f"Study 3 — Runtime vs T  (V={T_FIXED_V}, E={T_FIXED_E}, {best_cores} cores)",
                 fontsize=14, fontweight="bold")
    ax.set_xticks(T); ax.grid(alpha=0.3); ax.legend(); watermark(ax)
    fig.tight_layout(); fig.savefig(path, dpi=150); plt.close(fig)
    print(f"  saved {path.name}")


# ─── main ────────────────────────────────────────────────────────────────────
def main():
    plot_only = "--plot-only" in sys.argv
    f_cores = DIR / "bench_cores_sweep.csv"
    f_v     = DIR / "bench_v_sweep.csv"
    f_t     = DIR / "bench_t_sweep.csv"
    p_cores = DIR / "plot_runtime_vs_cores.png"
    p_v     = DIR / "plot_runtime_vs_V.png"
    p_t     = DIR / "plot_runtime_vs_T.png"

    if not plot_only:
        compile_with_timing()
        cores_rows = sweep_cores()
        # Best core count = the one with the lowest runtime (knee of the curve).
        best = min(cores_rows, key=lambda r: r[1])[0]
        print(f"\n>>> BEST core count = {best}")
        save_csv(f_cores, ["cores", "avg_time_s"], cores_rows)
        v_rows = sweep_V(best)
        save_csv(f_v, ["V", "E", "avg_time_s"], v_rows)
        t_rows = sweep_T(best)
        save_csv(f_t, ["T", "avg_time_s"], t_rows)
        (DIR / "bench_best_cores.txt").write_text(str(best))
    else:
        cores_rows = load_csv(f_cores)
        v_rows = load_csv(f_v)
        t_rows = load_csv(f_t)
        best = int((DIR / "bench_best_cores.txt").read_text().strip())

    print("\n=== Plots ===")
    plot_cores(cores_rows, best, p_cores)
    k = plot_V(v_rows, best, p_v)
    plot_T(t_rows, best, p_t)
    print(f"\nDone. best_cores={best}, k={k:.3e}")


if __name__ == "__main__":
    main()
