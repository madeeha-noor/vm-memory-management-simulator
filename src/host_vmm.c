/*
 * host_vmm.c - the HYPERVISOR (VMM).
 *
 * Responsibilities:
 *   1. Own the limited host frames and the P2M tables (gpfn -> host frame).
 *   2. Handle host page faults and evict frames with a clock algorithm.
 *   3. Classify faults that are "double paging".
 *   4. Balloon policy (static and adaptive) and the hypercall that frees
 *      ballooned pages without I/O.
 *   5. Content-based page sharing with copy-on-write.
 */
#include "simulator.h"

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

static void vlog(HostVMM *v, LogCat cat, const char *fmt, ...)
    __attribute__((format(printf, 3, 4)));

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static const char *const MODE_NAMES[MODE_COUNT] = {
    "control", "baseline", "balloon", "dedup",
    "balloon+dedup", "adaptive", "adaptive+dedup"
};

/* mode_name - printable name of a mode. */
const char *mode_name(SimMode m)
{
    return ((unsigned)m < (unsigned)MODE_COUNT) ? MODE_NAMES[m] : "?";
}

/* mode_flags - which mechanisms are enabled in mode m. */
ModeFlags mode_flags(SimMode m)
{
    ModeFlags f = { false, false, false };
    switch (m) {
    case MODE_BALLOON:        f.balloon = true; break;
    case MODE_DEDUP:          f.dedup = true; break;
    case MODE_BALLOON_DEDUP:  f.balloon = true; f.dedup = true; break;
    case MODE_ADAPTIVE:       f.balloon = true; f.adaptive = true; break;
    case MODE_ADAPTIVE_DEDUP: f.balloon = true; f.adaptive = true; f.dedup = true; break;
    default: break;
    }
    return f;
}

/* hash_page - 64-bit FNV-1a over the page bytes (content fingerprint). */
uint64_t hash_page(const Page *p)
{
    uint64_t h = 1469598103934665603ULL;
    for (int i = 0; i < PAGE_BYTES; i++) {
        h ^= p->b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

/* vlog - print a narrated event if verbose and this category has budget left. */
static void vlog(HostVMM *v, LogCat cat, const char *fmt, ...)
{
    if (!v->verbose || v->log_budget[cat] <= 0) return;
    v->log_budget[cat]--;
    va_list ap;
    va_start(ap, fmt);
    printf("    [event] ");
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

/* rmap ids encode a mapping (vm, gpfn) as one int. */
static int rmap_id(int vm, int gpfn) { return vm * MAX_GPFN + gpfn; }

/* p2m_of - P2M entry for an encoded mapping id. */
static P2MEntry *p2m_of(HostVMM *v, int id)
{
    return &v->p2m[id / MAX_GPFN][id % MAX_GPFN];
}

/* rmap_add - push mapping `id` onto the reverse-map list of host frame f. */
static void rmap_add(HostVMM *v, int f, int id)
{
    p2m_of(v, id)->rmap_next = v->frames[f].rmap_head;
    v->frames[f].rmap_head = id;
}

/* rmap_remove - unlink mapping `id` from the reverse-map list of frame f. */
static void rmap_remove(HostVMM *v, int f, int id)
{
    int *link = &v->frames[f].rmap_head;
    while (*link != NIL) {
        if (*link == id) {
            *link = p2m_of(v, id)->rmap_next;
            p2m_of(v, id)->rmap_next = NIL;
            return;
        }
        link = &p2m_of(v, *link)->rmap_next;
    }
}

/* release_frame - return a host frame to the free stack. */
static void release_frame(HostVMM *v, int f)
{
    HostFrame *hf = &v->frames[f];
    hf->in_use = false;
    hf->refcount = 0;
    hf->rmap_head = NIL;
    hf->ref = false;
    v->free_stack[v->free_top++] = f;
}

/* vmm_free_frames - number of unallocated host frames. */
int vmm_free_frames(const HostVMM *v) { return v->free_top; }

/* ------------------------------------------------------------------ */
/* Creation / destruction                                              */
/* ------------------------------------------------------------------ */

/*
 * vmm_create - build a hypervisor with `host_frames` frames for `num_vms`
 * guests in the given mode. Watermarks are derived from the frame count.
 */
HostVMM *vmm_create(int host_frames, int num_vms, SimMode mode, Stats *st)
{
    HostVMM *v = calloc(1, sizeof *v);
    if (!v) return NULL;
    if (host_frames < 4) host_frames = 4;
    if (host_frames > MAX_HOST_FRAMES) host_frames = MAX_HOST_FRAMES;
    v->num_frames = host_frames;
    v->num_vms = num_vms;
    v->flags = mode_flags(mode);
    v->st = st;
    v->pinned = NIL;
    for (int i = host_frames - 1; i >= 0; i--) {
        v->frames[i].rmap_head = NIL;
        v->free_stack[v->free_top++] = i;
    }
    for (int vm = 0; vm < MAX_VMS; vm++)
        for (int g = 0; g < MAX_GPFN; g++) {
            v->p2m[vm][g].state = P2M_UNMAPPED;
            v->p2m[vm][g].hframe = NIL;
            v->p2m[vm][g].rmap_next = NIL;
        }
    v->low_wm     = host_frames * LOW_WM_PCT / 100;
    v->high_wm    = host_frames * HIGH_WM_PCT / 100;
    v->deflate_wm = host_frames * DEFLATE_WM_PCT / 100;
    if (v->low_wm < 1) v->low_wm = 1;
    if (v->high_wm <= v->low_wm) v->high_wm = v->low_wm + 1;
    for (int c = 0; c < LOG_CATS; c++) v->log_budget[c] = 4;
    return v;
}

/* vmm_destroy - free the hypervisor. */
void vmm_destroy(HostVMM *v) { free(v); }

/* vmm_attach_guest - register a guest so the balloon policy can control it. */
void vmm_attach_guest(HostVMM *v, GuestVM *g) { v->guests[g->id] = g; }

/* ------------------------------------------------------------------ */
/* Frame allocation and host-level eviction                            */
/* ------------------------------------------------------------------ */

/*
 * evict_one - clock (second-chance) replacement over all host frames.
 * The victim's contents are copied to the host swap slot of EVERY mapper
 * (a shared frame has several), those mappings become SWAPPED, and the frame
 * is returned (not placed on the free stack) for immediate reuse.
 * The VMM does not know which pages are free or hot inside the guests; that
 * ignorance is the root cause of double paging.
 */
static int evict_one(HostVMM *v)
{
    int n = v->num_frames;
    for (int scanned = 0; scanned < 3 * n; scanned++) {
        int f = v->clock_hand;
        v->clock_hand = (v->clock_hand + 1) % n;
        HostFrame *hf = &v->frames[f];
        if (!hf->in_use || f == v->pinned) continue;
        if (hf->ref) { hf->ref = false; continue; }      /* second chance */

        int id = hf->rmap_head;
        while (id != NIL) {
            P2MEntry *e = p2m_of(v, id);
            int next = e->rmap_next;
            e->swap = hf->data;
            e->state = P2M_SWAPPED;
            e->hframe = NIL;
            e->rmap_next = NIL;
            id = next;
        }
        hf->rmap_head = NIL;
        hf->in_use = false;
        hf->refcount = 0;
        v->st->evictions++;
        return f;
    }
    fprintf(stderr, "fatal: host could not find an eviction victim\n");
    abort();
}

/* alloc_frame - take a free frame, evicting one if memory is exhausted. */
static int alloc_frame(HostVMM *v)
{
    if (v->free_top > 0) return v->free_stack[--v->free_top];
    return evict_one(v);
}

/* ------------------------------------------------------------------ */
/* Host page-fault handling and copy-on-write                          */
/* ------------------------------------------------------------------ */

/*
 * cow_break - the writing mapping (vm,gpfn) currently shares a read-only
 * frame. Allocate a private frame, copy the contents, remap only this
 * mapping, and drop one reference on the shared frame. When the refcount falls
 * to 1 the remaining mapper owns the frame privately again.
 * The shared frame is pinned during allocation so eviction cannot take it.
 */
static void cow_break(HostVMM *v, int vm, int gpfn)
{
    P2MEntry *e = &v->p2m[vm][gpfn];
    int id = rmap_id(vm, gpfn);
    int old = e->hframe;

    v->pinned = old;
    int nf = alloc_frame(v);
    v->pinned = NIL;

    HostFrame *nfr = &v->frames[nf];
    HostFrame *ofr = &v->frames[old];
    nfr->in_use = true;
    nfr->refcount = 1;
    nfr->rmap_head = NIL;
    nfr->ref = true;
    nfr->data = ofr->data;

    rmap_remove(v, old, id);
    ofr->refcount--;
    e->hframe = nf;
    rmap_add(v, nf, id);

    v->st->cow_breaks++;
    vlog(v, LOG_COW, "CoW: VM%d gpfn %d wrote to shared frame %d (still %d sharers) -> private frame %d",
         vm, gpfn, old, ofr->refcount, nf);
}

/*
 * vmm_access - the VMM's page-fault handler and data path. The guest calls
 * this for EVERY touch of a guest-physical page.
 *
 *   - If the gpfn has no host frame, this is a HOST PAGE FAULT: allocate a
 *     frame (maybe evicting another), fill it from host swap or with zeros.
 *   - If the fault hits a SWAPPED page while the guest OS itself is paging
 *     (cause != CAUSE_GUEST_APP), it is a DOUBLE-PAGING fault.
 *   - Writes to a shared frame trigger copy-on-write.
 *   - Reads copy the page to `out`; writes copy `in` into the frame.
 */
void vmm_access(HostVMM *v, int vm, int gpfn, VmmOp op, FaultCause cause,
                const Page *in, Page *out)
{
    P2MEntry *e = &v->p2m[vm][gpfn];

    if (e->state != P2M_RESIDENT) {
        bool was_swapped = (e->state == P2M_SWAPPED);
        v->st->host_faults++;
        if (was_swapped) {
            v->st->host_swapins++;
            if (cause != CAUSE_GUEST_APP) {
                v->st->double_faults++;
                vlog(v, LOG_DOUBLE,
                     "DOUBLE PAGING: VM%d gpfn %d was already swapped out by the VMM; %s",
                     vm, gpfn,
                     cause == CAUSE_GUEST_PAGEOUT
                         ? "guest pages it out too -> VMM must read it back first"
                         : "guest overwrites the frame, yet VMM first reads the stale copy");
            }
        }
        int f = alloc_frame(v);
        HostFrame *nf = &v->frames[f];
        nf->in_use = true;
        nf->refcount = 1;
        nf->rmap_head = NIL;
        nf->ref = true;
        if (was_swapped) nf->data = e->swap;
        else memset(&nf->data, 0, sizeof nf->data);
        e->state = P2M_RESIDENT;
        e->hframe = f;
        e->rmap_next = NIL;
        rmap_add(v, f, rmap_id(vm, gpfn));
    }

    HostFrame *hf = &v->frames[e->hframe];
    hf->ref = true;

    if (op == VMM_WRITE) {
        if (hf->refcount > 1) {                 /* read-only shared frame */
            cow_break(v, vm, gpfn);
            hf = &v->frames[e->hframe];
        }
        if (in) hf->data = *in;
    } else if (out) {
        *out = hf->data;
    }
}

/* ------------------------------------------------------------------ */
/* Ballooning                                                          */
/* ------------------------------------------------------------------ */

/*
 * vmm_balloon_pin - hypercall from a guest's balloon driver: "gpfn is dead".
 * A resident mapping is dropped (the frame is freed if nobody else maps it),
 * and a swapped copy is discarded. No data is written anywhere: that is why
 * ballooning avoids double paging and swap I/O.
 */
void vmm_balloon_pin(HostVMM *v, int vm, int gpfn)
{
    P2MEntry *e = &v->p2m[vm][gpfn];
    if (e->state == P2M_RESIDENT) {
        int f = e->hframe;
        HostFrame *hf = &v->frames[f];
        rmap_remove(v, f, rmap_id(vm, gpfn));
        hf->refcount--;
        if (hf->refcount == 0) release_frame(v, f);
        v->st->reclaimed++;
    }
    e->state = P2M_UNMAPPED;
    e->hframe = NIL;
    e->rmap_next = NIL;
}

/*
 * apply_target - set a guest's balloon target and narrate any change.
 */
static void apply_target(HostVMM *v, GuestVM *g, int target, const char *why)
{
    int before = g->balloon_pages;
    guest_balloon_set_target(g, target);
    if (g->balloon_pages != before)
        vlog(v, LOG_BALLOON, "tick %llu: VM%d balloon %d -> %d pages (%s, fault rate %.1f/1000, host free %d)",
             (unsigned long long)v->tick_count, g->id, before, g->balloon_pages,
             why, g->fault_rate_ema, v->free_top);
}

/*
 * balloon_policy - decide how much each guest's balloon should grow or shrink.
 *
 * STATIC  : under pressure, split the needed pages equally among all VMs;
 *           deflate slowly only when memory is very abundant.
 * ADAPTIVE: under pressure, split proportionally to 1/(1+fault_rate), so idle
 *           VMs pay most; a VM above ADAPT_HIGH_RATE has its balloon halved at
 *           once (it is thrashing or spiking); when memory is abundant,
 *           faulting VMs are given memory back.
 */
static void balloon_policy(HostVMM *v)
{
    int n = v->num_vms;
    int freef = v->free_top;
    bool ad = v->flags.adaptive;

    if (freef < v->low_wm) {                              /* memory pressure */
        int need = v->high_wm - freef;
        double w[MAX_VMS] = { 0.0 };
        double sum = 0.0;
        for (int i = 0; i < n; i++) {
            double r = v->guests[i]->fault_rate_ema;
            if (!ad) w[i] = 1.0;
            else w[i] = (r >= ADAPT_HIGH_RATE) ? 0.0 : 1.0 / (1.0 + r);
            sum += w[i];
        }
        for (int i = 0; i < n; i++) {
            GuestVM *g = v->guests[i];
            if (ad && g->fault_rate_ema >= ADAPT_HIGH_RATE) {
                apply_target(v, g, g->balloon_pages / 2, "adaptive: VM thrashing, deflate");
            } else if (sum > 0.0) {
                double x = (double)need * w[i] / sum;
                int share = (int)x;
                if ((double)share < x) share++;
                apply_target(v, g, g->balloon_pages + share, "pressure: inflate");
            }
        }
    } else if (freef > v->deflate_wm) {                   /* plenty of memory */
        for (int i = 0; i < n; i++) {
            GuestVM *g = v->guests[i];
            if (g->balloon_pages == 0) continue;
            if (!ad)
                apply_target(v, g, g->balloon_pages - STATIC_DEFLATE_STEP, "abundant: deflate");
            else if (g->fault_rate_ema >= ADAPT_LOW_RATE)
                apply_target(v, g, g->balloon_pages / 2, "adaptive: abundant+faulting, deflate");
        }
    } else if (ad) {                                      /* comfortable zone */
        for (int i = 0; i < n; i++) {
            GuestVM *g = v->guests[i];
            if (g->balloon_pages > 0 && g->fault_rate_ema >= ADAPT_HIGH_RATE)
                apply_target(v, g, g->balloon_pages / 2, "adaptive: relieve thrashing VM");
        }
    }

    uint64_t total = 0;
    for (int i = 0; i < n; i++) total += (uint64_t)v->guests[i]->balloon_pages;
    if (total > v->st->balloon_peak) v->st->balloon_peak = total;
}

/* ------------------------------------------------------------------ */
/* Content-based page sharing                                          */
/* ------------------------------------------------------------------ */

/*
 * merge_frames - remap every mapper of frame `from` onto frame `into` (whose
 * content is byte-identical), raise the refcount accordingly, and free `from`.
 * Frames with refcount > 1 are read-only: a later write triggers CoW.
 */
static void merge_frames(HostVMM *v, int from, int into)
{
    HostFrame *src = &v->frames[from];
    HostFrame *dst = &v->frames[into];
    int id = src->rmap_head;
    int moved = 0;
    while (id != NIL) {
        P2MEntry *e = p2m_of(v, id);
        int next = e->rmap_next;
        e->hframe = into;
        e->rmap_next = dst->rmap_head;
        dst->rmap_head = id;
        dst->refcount++;
        moved++;
        id = next;
    }
    src->rmap_head = NIL;
    release_frame(v, from);
    v->st->frames_merged++;
    vlog(v, LOG_DEDUP, "DEDUP: frame %d identical to frame %d -> merged %d mapping(s), frame freed (now %d sharers)",
         from, into, moved, dst->refcount);
}

/*
 * vmm_dedup_scan - one pass of content-based page sharing:
 *   1. hash every in-use frame (FNV-1a);
 *   2. look the hash up in an open-addressing table;
 *   3. on a hash hit, confirm with memcmp (hashes may collide!);
 *   4. if identical, merge the later frame into the earlier one.
 * Afterwards record how many guest pages are sharing (peak statistic).
 */
void vmm_dedup_scan(HostVMM *v)
{
    memset(v->dedup_tab, 0xFF, sizeof v->dedup_tab);      /* all slots = NIL */
    v->st->dedup_scans++;

    for (int f = 0; f < v->num_frames; f++) {
        HostFrame *hf = &v->frames[f];
        if (!hf->in_use) continue;
        hf->hash = hash_page(&hf->data);
        size_t idx = (size_t)(hf->hash & (DEDUP_TABLE_SIZE - 1));
        for (;;) {
            int g = v->dedup_tab[idx];
            if (g == NIL) { v->dedup_tab[idx] = f; break; }
            HostFrame *gf = &v->frames[g];
            if (gf->hash == hf->hash &&
                memcmp(&gf->data, &hf->data, sizeof(Page)) == 0) {
                merge_frames(v, f, g);
                break;
            }
            idx = (idx + 1) & (DEDUP_TABLE_SIZE - 1);
        }
    }

    uint64_t saved = 0;
    for (int f = 0; f < v->num_frames; f++)
        if (v->frames[f].in_use && v->frames[f].refcount > 1)
            saved += (uint64_t)(v->frames[f].refcount - 1);
    if (saved > v->st->shared_peak) v->st->shared_peak = saved;
}

/* ------------------------------------------------------------------ */
/* Periodic VMM activity                                               */
/* ------------------------------------------------------------------ */

/*
 * vmm_periodic - once per TICK_LEN accesses:
 *   1. update every guest's fault-rate estimate;
 *   2. run the page-sharing scan if enabled (cheap and non-intrusive, so first);
 *   3. run the balloon policy if enabled (more invasive, so after sharing).
 */
static void vmm_periodic(HostVMM *v)
{
    v->tick_count++;
    for (int i = 0; i < v->num_vms; i++) guest_end_interval(v->guests[i], TICK_LEN);
    if (v->flags.dedup && (v->tick_count % DEDUP_EVERY_TICKS) == 0) vmm_dedup_scan(v);
    if (v->flags.balloon) balloon_policy(v);
}

/* vmm_on_access - called after each trace entry; fires a tick when due. */
void vmm_on_access(HostVMM *v)
{
    if (++v->since_tick >= TICK_LEN) {
        v->since_tick = 0;
        vmm_periodic(v);
    }
}

/* ------------------------------------------------------------------ */
/* Self-check                                                          */
/* ------------------------------------------------------------------ */

/*
 * vmm_verify - consistency check of VMM bookkeeping (used by the test run):
 *   - every in-use frame's refcount equals the length of its rmap list;
 *   - every mapper is RESIDENT and points back to that frame;
 *   - used + free frames == total frames;
 *   - number of RESIDENT P2M entries == sum of refcounts.
 * Returns the number of violations found (0 means healthy).
 */
int vmm_verify(HostVMM *v)
{
    int errors = 0, used = 0;
    long ref_sum = 0, resident = 0;

    for (int f = 0; f < v->num_frames; f++) {
        HostFrame *hf = &v->frames[f];
        if (!hf->in_use) continue;
        used++;
        int cnt = 0;
        for (int id = hf->rmap_head; id != NIL; id = p2m_of(v, id)->rmap_next) {
            P2MEntry *e = p2m_of(v, id);
            if (e->state != P2M_RESIDENT || e->hframe != f) errors++;
            if (++cnt > MAX_VMS * MAX_GPFN) { errors++; break; }
        }
        if (cnt != hf->refcount) errors++;
        ref_sum += cnt;
    }
    if (used + v->free_top != v->num_frames) errors++;

    for (int vm = 0; vm < v->num_vms; vm++)
        for (int g = 0; g < MAX_GPFN; g++)
            if (v->p2m[vm][g].state == P2M_RESIDENT) resident++;
    if (resident != ref_sum) errors++;

    if (errors) fprintf(stderr, "vmm_verify: %d invariant violation(s)\n", errors);
    return errors;
}