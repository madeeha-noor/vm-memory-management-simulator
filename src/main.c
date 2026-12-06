/*
 * main.c - benchmark driver.
 *
 *   1. Load scenarios (tests/test_workloads.txt, or a built-in table).
 *   2. For each scenario generate ONE access trace.
 *   3. Replay the identical trace under every SimMode.
 *   4. Print a comparison table and write rows to results.csv.
 */
#include "simulator.h"

#include <stdlib.h>
#include <string.h>

#define MAX_SCENARIOS 32
#define U(x) ((unsigned long long)(x))

/* Scenario: one benchmark workload definition (see README for each field). */
typedef struct {
    char     name[32];
    int      overcommit_pct;   /* total guest RAM as % of host RAM            */
    int      vms;              /* number of guest VMs                         */
    int      guest_frames;     /* guest RAM per VM, in frames                 */
    int      vpages;           /* guest virtual pages per VM                  */
    int      accesses;         /* steady-state accesses                       */
    int      hot_pages;        /* hot working-set size of an active VM        */
    int      active_vms;       /* VMs 0..active_vms-1 are busy, others idle   */
    int      write_pct;        /* % of accesses that are writes               */
    int      zero_pct;         /* % of writes producing zero pages            */
    int      shared_pct;       /* % of writes drawn from the shared pool      */
    int      warm_pct;         /* % of guest RAM written during warm-up       */
    int      free_pct;         /* % of warm pages idle VMs free afterwards    */
    int      spike_pct;        /* position (% of trace) of the spike, 0=none  */
    int      spike_pages;      /* pages the spiking VM sweeps                 */
    uint32_t seed;             /* PRNG seed (deterministic traces)            */
} Scenario;

/* Trace: growable array of Access records. */
typedef struct {
    Access *ops;
    size_t  len, cap;
} Trace;

/* Result: outcome of one (scenario, mode) run. */
typedef struct {
    SimMode  mode;
    Stats    st;
    int      host_frames;
    int      verify_errors;
    uint64_t disk_io;
} Result;

/* Built-in copy of tests/test_workloads.txt (used if the file is missing). */
static const Scenario BUILTIN[] = {
    {"overcommit_150", 150, 4, 128, 144, 40000, 64, 2, 30, 10, 10, 80, 75,  0,   0, 1},
    {"overcommit_200", 200, 4, 128, 144, 40000, 64, 2, 30, 10, 10, 80, 75,  0,   0, 2},
    {"zero_identical", 200, 4, 128, 144, 40000, 64, 4, 25, 60, 30, 60,  0,  0,   0, 3},
    {"memory_spike",   150, 4, 128, 160, 40000, 48, 2, 30, 10, 10, 80, 75, 50, 140, 4},
    {"all_active_200", 200, 4, 128, 144, 40000, 80, 4, 30, 10, 10, 70,  0,  0,   0, 5},
};

/* ------------------------------------------------------------------ */
/* PRNG (xorshift32: deterministic, portable)                          */
/* ------------------------------------------------------------------ */

/* rng_next - advance the xorshift32 state and return the new value. */
static uint32_t rng_next(uint32_t *s)
{
    uint32_t x = *s;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *s = x;
}

/* rng_range - uniform integer in [0, n). */
static int rng_range(uint32_t *s, int n)
{
    return (int)(rng_next(s) % (uint32_t)n);
}

/* ------------------------------------------------------------------ */
/* Trace generation                                                    */
/* ------------------------------------------------------------------ */

/* trace_push - append one access; returns 0 on success, -1 on OOM. */
static int trace_push(Trace *t, int vm, int vpage, OpType op, uint32_t tag)
{
    if (t->len == t->cap) {
        size_t nc = t->cap ? t->cap * 2 : 4096;
        Access *n = realloc(t->ops, nc * sizeof *n);
        if (!n) return -1;
        t->ops = n;
        t->cap = nc;
    }
    Access *a = &t->ops[t->len++];
    a->vm = (uint8_t)vm;
    a->op = (uint8_t)op;
    a->vpage = (uint16_t)vpage;
    a->tag = tag;
    return 0;
}

/* PUSH - append to trace `t` (a local in generate_trace) or return -1 on OOM. */
#define PUSH(vm, vp, op, tag) \
    do { if (trace_push(t, (vm), (vp), (op), (tag)) != 0) return -1; } while (0)

/*
 * pick_write_tag - choose the content of a write: zero page, one of 32 shared
 * "pool" contents (identical across VMs => dedup candidates), or unique data.
 */
static uint32_t pick_write_tag(const Scenario *sc, uint32_t *rng, uint32_t *unique)
{
    int r = rng_range(rng, 100);
    if (r < sc->zero_pct) return 0;
    if (r < sc->zero_pct + sc->shared_pct) return 100u + (uint32_t)rng_range(rng, 32);
    return (*unique)++;
}

/*
 * generate_trace - build the memory-access trace for a scenario:
 *   Phase 1  warm-up: every VM writes warm_pct% of its RAM; the first
 *            guest_frames/8 pages hold an identical "OS image" in all VMs.
 *   Phase 1b idle VMs free free_pct% of their warm pages (frames remain
 *            host-backed but are idle: perfect balloon targets).
 *   Phase 2  steady state: skewed hot-set accesses by active VMs, rare touches
 *            by idle VMs, plus an optional sudden memory spike by the last VM.
 */
static int generate_trace(const Scenario *sc, Trace *t)
{
    uint32_t rng = sc->seed ? sc->seed : 1u;
    uint32_t unique = 0x100000u;

    int warm_n = sc->guest_frames * sc->warm_pct / 100;
    if (warm_n > sc->vpages) warm_n = sc->vpages;
    int boot_n = sc->guest_frames / 8;
    if (boot_n > warm_n) boot_n = warm_n;

    for (int p = 0; p < warm_n; p++)
        for (int vm = 0; vm < sc->vms; vm++) {
            uint32_t tag = (p < boot_n) ? (uint32_t)(1 + p) : pick_write_tag(sc, &rng, &unique);
            PUSH(vm, p, OP_WRITE, tag);
        }

    int free_n = warm_n * sc->free_pct / 100;
    for (int vm = sc->active_vms; vm < sc->vms; vm++)
        for (int p = warm_n - free_n; p < warm_n; p++)
            PUSH(vm, p, OP_FREE, 0);

    int spike_vm = sc->vms - 1;
    int spike_at = (sc->spike_pct > 0 && sc->spike_pages > 0)
                       ? (int)((long long)sc->accesses * sc->spike_pct / 100) : -1;

    for (int i = 0; i < sc->accesses; i++) {
        if (i == spike_at) {
            for (int pass = 0; pass < 3; pass++)
                for (int p = 0; p < sc->spike_pages; p++)
                    PUSH(spike_vm, p, OP_WRITE, unique++);
            for (int p = boot_n; p < sc->spike_pages; p++)
                PUSH(spike_vm, p, OP_FREE, 0);          /* spike process exits */
        }

        int vm;
        if (sc->active_vms < sc->vms && rng_range(&rng, 100) < 3)
            vm = sc->active_vms + rng_range(&rng, sc->vms - sc->active_vms);
        else
            vm = rng_range(&rng, sc->active_vms);

        int page;
        if (vm < sc->active_vms) {
            if (rng_range(&rng, 100) < 90) {            /* hot set, skewed to low pages */
                int r = rng_range(&rng, 1000);
                page = (int)((long long)sc->hot_pages * r * r / 1000000);
            } else {
                page = rng_range(&rng, sc->vpages);     /* occasional cold access */
            }
        } else {
            page = rng_range(&rng, warm_n > 0 ? warm_n : sc->vpages);
        }

        if (rng_range(&rng, 100) < sc->write_pct)
            PUSH(vm, page, OP_WRITE, pick_write_tag(sc, &rng, &unique));
        else
            PUSH(vm, page, OP_READ, 0);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Scenario loading                                                    */
/* ------------------------------------------------------------------ */

/* validate - returns NULL if the scenario is sane, else an error message. */
static const char *validate(const Scenario *s)
{
    if (s->overcommit_pct < 100 || s->overcommit_pct > 400) return "overcommit_pct must be 100..400";
    if (s->vms < 1 || s->vms > MAX_VMS) return "vms out of range";
    if (s->guest_frames < 16 || s->guest_frames > MAX_GPFN) return "guest_frames must be 16..MAX_GPFN";
    if (s->vpages < 1 || s->vpages > MAX_VPAGES) return "vpages out of range";
    if (s->accesses < 1 || s->accesses > 2000000) return "accesses out of range";
    if (s->hot_pages < 1 || s->hot_pages > s->vpages) return "hot_pages must be 1..vpages";
    if (s->active_vms < 1 || s->active_vms > s->vms) return "active_vms must be 1..vms";
    if (s->write_pct < 0 || s->write_pct > 100) return "write_pct must be 0..100";
    if (s->zero_pct < 0 || s->shared_pct < 0 || s->zero_pct + s->shared_pct > 100)
        return "zero_pct + shared_pct must be 0..100";
    if (s->warm_pct < 0 || s->warm_pct > 100) return "warm_pct must be 0..100";
    if (s->free_pct < 0 || s->free_pct > 100) return "free_pct must be 0..100";
    if (s->spike_pct < 0 || s->spike_pct > 99) return "spike_pct must be 0..99";
    if (s->spike_pages < 0 || s->spike_pages > s->vpages) return "spike_pages must be 0..vpages";
    return NULL;
}

/*
 * load_scenarios - parse a workload file (one scenario per line, '#' comments).
 * Returns the number of scenarios loaded, or -1 if the file cannot be opened.
 */
static int load_scenarios(const char *path, Scenario *out, int max)
{
    FILE *fp = fopen(path, "r");
    if (!fp) return -1;
    char line[512];
    int n = 0, lineno = 0;
    while (fgets(line, sizeof line, fp)) {
        lineno++;
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') continue;
        if (n >= max) { fprintf(stderr, "warning: too many scenarios, ignoring rest\n"); break; }

        Scenario s;
        memset(&s, 0, sizeof s);
        unsigned seed = 0;
        int got = sscanf(p, "%31s %d %d %d %d %d %d %d %d %d %d %d %d %d %d %u",
                         s.name, &s.overcommit_pct, &s.vms, &s.guest_frames, &s.vpages,
                         &s.accesses, &s.hot_pages, &s.active_vms, &s.write_pct,
                         &s.zero_pct, &s.shared_pct, &s.warm_pct, &s.free_pct,
                         &s.spike_pct, &s.spike_pages, &seed);
        if (got != 16) {
            fprintf(stderr, "warning: %s:%d: expected 16 fields, got %d; skipped\n", path, lineno, got);
            continue;
        }
        s.seed = seed;
        const char *err = validate(&s);
        if (err) {
            fprintf(stderr, "warning: %s:%d: %s; skipped\n", path, lineno, err);
            continue;
        }
        out[n++] = s;
    }
    fclose(fp);
    return n;
}

/* ------------------------------------------------------------------ */
/* Running one mode                                                    */
/* ------------------------------------------------------------------ */

/*
 * run_mode - replay the trace under `mode` on a fresh VMM + guests and fill
 * `res`. Control mode gets enough host frames to hold ALL guest RAM.
 * Returns 0 on success.
 */
static int run_mode(const Scenario *sc, const Trace *t, SimMode mode, bool verbose, Result *res)
{
    int total_gpfn = sc->vms * sc->guest_frames;
    int host_frames = (mode == MODE_CONTROL) ? total_gpfn
                                             : total_gpfn * 100 / sc->overcommit_pct;
    if (host_frames < 8) host_frames = 8;

    memset(res, 0, sizeof *res);
    res->mode = mode;

    HostVMM *v = vmm_create(host_frames, sc->vms, mode, &res->st);
    if (!v) return -1;
    res->host_frames = v->num_frames;
    v->verbose = verbose;

    GuestVM *g[MAX_VMS] = { NULL };
    for (int i = 0; i < sc->vms; i++) {
        g[i] = guest_create(i, sc->guest_frames, sc->vpages, v, &res->st);
        if (!g[i]) return -1;
        vmm_attach_guest(v, g[i]);
    }

    for (size_t k = 0; k < t->len; k++) {
        guest_access(g[t->ops[k].vm], &t->ops[k]);
        vmm_on_access(v);
    }

    res->verify_errors = vmm_verify(v);
    const Stats *s = &res->st;
    res->disk_io = s->host_swapins + s->evictions + s->guest_swapins + s->guest_pageouts;

    for (int i = 0; i < sc->vms; i++) guest_destroy(g[i]);
    vmm_destroy(v);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Output                                                              */
/* ------------------------------------------------------------------ */

/* print_table - the comparison table for one scenario. */
static void print_table(const Scenario *sc, const Result *r, size_t trace_len)
{
    int total = sc->vms * sc->guest_frames;
    printf("\n=== Scenario: %s ===\n", sc->name);
    printf("    %d VMs x %d guest frames = %d total, host = %d frames (%d%% overcommit), "
           "%zu trace ops\n", sc->vms, sc->guest_frames, total, r[MODE_BASELINE].host_frames,
           sc->overcommit_pct, trace_len);
    printf("%-15s %9s %9s %9s %9s %8s %9s %7s %8s %9s %4s\n", "Mode", "HostFlt",
           "HostSwIn", "GuestFlt", "DblFault", "Reclaim", "SharedPk", "CoW",
           "Evict", "DiskIO", "Err");
    printf("--------------- --------- --------- --------- --------- -------- --------- "
           "------- -------- --------- ----\n");
    for (int m = 0; m < MODE_COUNT; m++) {
        const Stats *s = &r[m].st;
        printf("%-15s %9llu %9llu %9llu %9llu %8llu %9llu %7llu %8llu %9llu %4llu\n",
               mode_name(r[m].mode), U(s->host_faults), U(s->host_swapins),
               U(s->guest_faults), U(s->double_faults), U(s->reclaimed),
               U(s->shared_peak), U(s->cow_breaks), U(s->evictions), U(r[m].disk_io),
               U(s->data_errors + (uint64_t)r[m].verify_errors));
    }

    int best = MODE_BASELINE;
    for (int m = MODE_BASELINE; m < MODE_COUNT; m++)
        if (r[m].disk_io < r[best].disk_io) best = m;
    printf("  -> double paging faults: baseline=%llu  balloon=%llu  adaptive=%llu\n",
           U(r[MODE_BASELINE].st.double_faults), U(r[MODE_BALLOON].st.double_faults),
           U(r[MODE_ADAPTIVE].st.double_faults));
    printf("  -> lowest disk I/O among overcommitted modes: %s (%llu vs baseline %llu)\n",
           mode_name(r[best].mode), U(r[best].disk_io), U(r[MODE_BASELINE].disk_io));
}

/* csv_header - column names of results.csv. */
static void csv_header(FILE *fp)
{
    fprintf(fp, "scenario,mode,host_frames,total_guest_frames,overcommit_pct,trace_ops,"
                "host_faults,host_swapins,guest_faults,guest_swapins,guest_pageouts,"
                "double_faults,balloon_reclaimed,balloon_peak,shared_peak,frames_merged,"
                "cow_breaks,dedup_scans,evictions,disk_io,data_errors\n");
}

/* csv_row - one result row. */
static void csv_row(FILE *fp, const Scenario *sc, const Result *r, size_t trace_len)
{
    const Stats *s = &r->st;
    fprintf(fp, "%s,%s,%d,%d,%d,%zu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%llu\n",
            sc->name, mode_name(r->mode), r->host_frames, sc->vms * sc->guest_frames,
            sc->overcommit_pct, trace_len, U(s->host_faults), U(s->host_swapins),
            U(s->guest_faults), U(s->guest_swapins), U(s->guest_pageouts),
            U(s->double_faults), U(s->reclaimed), U(s->balloon_peak), U(s->shared_peak),
            U(s->frames_merged), U(s->cow_breaks), U(s->dedup_scans), U(s->evictions),
            U(r->disk_io), U(s->data_errors + (uint64_t)r->verify_errors));
}

/* usage - command-line help. */
static void usage(const char *prog)
{
    printf("Usage: %s [-w workload_file] [-o results.csv] [-s scenario_name] [-v] [-h]\n"
           "  -w FILE  scenario definitions (default tests/test_workloads.txt)\n"
           "  -o FILE  CSV output (default results.csv)\n"
           "  -s NAME  run only the named scenario\n"
           "  -v       narrate the first few double-paging/CoW/balloon/dedup events\n"
           "  -h       this help\n", prog);
}

/* ------------------------------------------------------------------ */
/* main                                                                */
/* ------------------------------------------------------------------ */

int main(int argc, char **argv)
{
    const char *wl_path = "tests/test_workloads.txt";
    const char *csv_path = "results.csv";
    const char *only = NULL;
    bool verbose = false;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "-w") && i + 1 < argc) wl_path = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) csv_path = argv[++i];
        else if (!strcmp(argv[i], "-s") && i + 1 < argc) only = argv[++i];
        else if (!strcmp(argv[i], "-v")) verbose = true;
        else { usage(argv[0]); return !strcmp(argv[i], "-h") ? 0 : 1; }
    }

    Scenario scen[MAX_SCENARIOS];
    int ns = load_scenarios(wl_path, scen, MAX_SCENARIOS);
    if (ns < 0) {
        printf("note: cannot open '%s'; using built-in scenarios\n", wl_path);
        ns = (int)(sizeof BUILTIN / sizeof BUILTIN[0]);
        memcpy(scen, BUILTIN, sizeof BUILTIN);
    }
    if (ns == 0) { fprintf(stderr, "error: no valid scenarios\n"); return 1; }

    FILE *csv = fopen(csv_path, "w");
    if (!csv) { fprintf(stderr, "error: cannot write %s\n", csv_path); return 1; }
    csv_header(csv);

    printf("Virtual-Machine Memory Management Simulator\n");
    printf("Columns: HostFlt=host page faults, HostSwIn=host swap-ins, GuestFlt=guest page faults,\n"
           "         DblFault=double-paging faults, Reclaim=frames freed by balloon,\n"
           "         SharedPk=peak pages sharing a frame (dedup), CoW=copy-on-write breaks,\n"
           "         Evict=host evictions, DiskIO=all simulated disk ops, Err=data errors (must be 0)\n");

    int failures = 0, ran = 0;
    for (int s = 0; s < ns; s++) {
        if (only && strcmp(only, scen[s].name) != 0) continue;
        ran++;

        Trace t = { NULL, 0, 0 };
        if (generate_trace(&scen[s], &t) != 0) { fprintf(stderr, "out of memory\n"); return 1; }

        Result res[MODE_COUNT];
        for (int m = 0; m < MODE_COUNT; m++) {
            if (verbose) printf("\n--- scenario %s, mode %s ---\n", scen[s].name, mode_name((SimMode)m));
            if (run_mode(&scen[s], &t, (SimMode)m, verbose, &res[m]) != 0) {
                fprintf(stderr, "run failed\n");
                return 1;
            }
            if (res[m].st.data_errors || res[m].verify_errors) failures++;
            csv_row(csv, &scen[s], &res[m], t.len);
        }
        print_table(&scen[s], res, t.len);
        free(t.ops);
    }
    fclose(csv);

    if (ran == 0) { fprintf(stderr, "error: scenario '%s' not found\n", only); return 1; }
    printf("\nResults written to %s\n", csv_path);
    if (failures) {
        printf("INTEGRITY FAILURES in %d run(s)!\n", failures);
        return 2;
    }
    printf("All runs passed data-integrity and VMM-invariant checks.\n");
    return 0;
}