/*
 * guest_vm.c - the GUEST operating system.
 *
 * A guest believes it owns `num_gpfn` frames of physical memory. It runs
 * demand paging with exact-LRU replacement and a private swap area, and
 * contains the BALLOON DRIVER that the VMM controls through
 * guest_balloon_set_target().
 *
 * All real data movement goes through vmm_access(): the guest never touches
 * host memory directly, exactly like a real VM whose "physical" memory is
 * virtualized by the hypervisor.
 */
#include "simulator.h"

#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Page content generation                                             */
/* ------------------------------------------------------------------ */

/*
 * fill_page - deterministically generate page bytes from a content tag.
 * tag 0 yields an all-zero page; any other tag seeds a xorshift generator,
 * so equal tags give identical pages (dedup candidates) and different tags
 * give different pages (with overwhelming probability).
 */
void fill_page(Page *p, uint32_t tag)
{
    if (tag == 0) {
        memset(p, 0, sizeof *p);
        return;
    }
    uint32_t s = tag * 2654435761u + 0x9E3779B9u;   /* bijective seed mixing */
    if (s == 0) s = 1;
    for (int i = 0; i < PAGE_BYTES; i++) {
        s ^= s << 13;
        s ^= s >> 17;
        s ^= s << 5;
        p->b[i] = (uint8_t)(s >> 24);
    }
}

/* ------------------------------------------------------------------ */
/* Creation / destruction                                              */
/* ------------------------------------------------------------------ */

/*
 * guest_create - allocate and initialise a guest. All frames start FREE.
 * The free stack is filled so frames are handed out in ascending gpfn order
 * (never-touched frames therefore sit at the bottom of the stack).
 */
GuestVM *guest_create(int id, int num_gpfn, int num_vpages, HostVMM *vmm, Stats *st)
{
    GuestVM *g = calloc(1, sizeof *g);
    if (!g) return NULL;
    g->id = id;
    g->num_gpfn = num_gpfn;
    g->num_vpages = num_vpages;
    g->vmm = vmm;
    g->st = st;
    for (int i = num_gpfn - 1; i >= 0; i--) {
        g->fr[i].state = GF_FREE;
        g->fr[i].vpage = NIL;
        g->free_stack[g->free_top++] = i;
    }
    for (int v = 0; v < num_vpages; v++) g->pt[v].gpfn = NIL;
    return g;
}

/* guest_destroy - release a guest created by guest_create(). */
void guest_destroy(GuestVM *g)
{
    free(g);
}

/* ------------------------------------------------------------------ */
/* Guest page replacement                                              */
/* ------------------------------------------------------------------ */

/*
 * guest_pick_victim - choose a USED frame to evict using exact LRU.
 * If prefer_clean is set (balloon driver), the least-recently-used CLEAN page
 * (already in guest swap) is chosen when one exists: dropping it needs no
 * read of the page, so it can never trigger a double-paging fault.
 * Returns NIL if no frame is USED.
 */
static int guest_pick_victim(const GuestVM *g, bool prefer_clean)
{
    int best = NIL, best_clean = NIL;
    uint64_t bt = 0, bct = 0;
    for (int f = 0; f < g->num_gpfn; f++) {
        if (g->fr[f].state != GF_USED) continue;
        const GuestPTE *p = &g->pt[g->fr[f].vpage];
        if (best == NIL || p->last_use < bt) { best = f; bt = p->last_use; }
        if (p->in_swap && (best_clean == NIL || p->last_use < bct)) {
            best_clean = f; bct = p->last_use;
        }
    }
    if (prefer_clean && best_clean != NIL) return best_clean;
    return best;
}

/*
 * guest_evict - page out the vpage living in `gpfn` and leave the frame FREE
 * (the caller decides what to do with it).
 * A dirty page (no valid swap copy) must be READ and written to guest swap.
 * That READ goes through the VMM with CAUSE_GUEST_PAGEOUT; if the VMM had
 * already swapped the frame out, this is a DOUBLE-PAGING fault.
 */
static void guest_evict(GuestVM *g, int gpfn)
{
    int v = g->fr[gpfn].vpage;
    GuestPTE *pte = &g->pt[v];
    if (!pte->in_swap) {
        Page buf;
        vmm_access(g->vmm, g->id, gpfn, VMM_READ, CAUSE_GUEST_PAGEOUT, NULL, &buf);
        g->swap[v] = buf;
        pte->in_swap = true;
        g->st->guest_pageouts++;
    }
    pte->present = false;
    pte->gpfn = NIL;
    g->fr[gpfn].state = GF_FREE;
    g->fr[gpfn].vpage = NIL;
}

/*
 * guest_get_frame - obtain a frame: free list first, otherwise evict a victim.
 * The returned frame is in state FREE and not on the free stack.
 * Returns NIL only if every frame is held by the balloon (guarded against
 * by BALLOON_MAX_PCT).
 */
static int guest_get_frame(GuestVM *g, bool prefer_clean)
{
    if (g->free_top > 0) return g->free_stack[--g->free_top];
    int f = guest_pick_victim(g, prefer_clean);
    if (f == NIL) return NIL;
    guest_evict(g, f);
    return f;
}

/*
 * guest_page_fault - handle a guest page fault for virtual page v.
 * Allocates a frame, then fills it either from guest swap (page-in) or with
 * zeros (demand-zero). Both fills are WRITES issued by the guest kernel
 * (CAUSE_GUEST_PAGEIN): if the VMM swapped that gpfn out, it has to read the
 * stale contents back first, which is the second double-paging variant.
 */
static void guest_page_fault(GuestVM *g, int v)
{
    GuestPTE *pte = &g->pt[v];
    g->st->guest_faults++;
    g->faults_total++;
    g->interval_faults++;

    int f = guest_get_frame(g, false);
    if (f == NIL) {
        fprintf(stderr, "fatal: guest %d has no frame available\n", g->id);
        abort();
    }
    if (pte->in_swap) {
        vmm_access(g->vmm, g->id, f, VMM_WRITE, CAUSE_GUEST_PAGEIN, &g->swap[v], NULL);
        g->st->guest_swapins++;
    } else {
        Page zero;
        memset(&zero, 0, sizeof zero);
        vmm_access(g->vmm, g->id, f, VMM_WRITE, CAUSE_GUEST_PAGEIN, &zero, NULL);
        pte->tag = 0;
    }
    pte->present = true;
    pte->gpfn = f;
    g->fr[f].state = GF_USED;
    g->fr[f].vpage = v;
}

/*
 * guest_free_page - a guest process releases virtual page v.
 * The guest frame goes back to the guest free list, but the VMM is NOT told:
 * the host frame keeps holding stale data. Ballooning later reclaims it.
 */
static void guest_free_page(GuestVM *g, int v)
{
    GuestPTE *pte = &g->pt[v];
    if (pte->present) {
        int f = pte->gpfn;
        g->fr[f].state = GF_FREE;
        g->fr[f].vpage = NIL;
        g->free_stack[g->free_top++] = f;
        pte->present = false;
        pte->gpfn = NIL;
    }
    pte->in_swap = false;
    pte->tag = 0;
}

/*
 * guest_access - execute one trace entry for this guest.
 *   READ : fault in if needed, then read and verify content.
 *   WRITE: fault in if needed, then overwrite the page (CoW may happen in VMM).
 *   FREE : release the page.
 */
void guest_access(GuestVM *g, const Access *a)
{
    g->st->accesses++;
    int v = a->vpage;
    if (v >= g->num_vpages) return;           /* defensive: ignore bad trace */
    GuestPTE *pte = &g->pt[v];

    if (a->op == OP_FREE) {
        guest_free_page(g, v);
        return;
    }

    g->clock++;
    if (!pte->present) guest_page_fault(g, v);
    pte->last_use = g->clock;

    if (a->op == OP_WRITE) {
        Page p;
        fill_page(&p, a->tag);
        vmm_access(g->vmm, g->id, pte->gpfn, VMM_WRITE, CAUSE_GUEST_APP, &p, NULL);
        pte->tag = a->tag;
        pte->in_swap = false;                 /* swap copy (if any) is now stale */
    } else {
        Page got, want;
        vmm_access(g->vmm, g->id, pte->gpfn, VMM_READ, CAUSE_GUEST_APP, NULL, &got);
        fill_page(&want, pte->tag);
        if (memcmp(&got, &want, sizeof got) != 0) g->st->data_errors++;
    }
}

/* ------------------------------------------------------------------ */
/* Balloon driver                                                      */
/* ------------------------------------------------------------------ */

/*
 * guest_balloon_inflate - the driver "allocates" up to n pages from the guest
 * OS (free pages first, then clean LRU pages, then dirty LRU pages), pins
 * them, and issues a hypercall telling the VMM each gpfn is dead so the VMM
 * can free its host frame WITHOUT writing it to host swap.
 * Returns the number of pages actually ballooned (limited by BALLOON_MAX_PCT).
 */
int guest_balloon_inflate(GuestVM *g, int n)
{
    int max_balloon = g->num_gpfn * BALLOON_MAX_PCT / 100;
    int done = 0;
    while (done < n && g->balloon_pages < max_balloon) {
        int f = guest_get_frame(g, true);
        if (f == NIL) break;
        g->fr[f].state = GF_BALLOON;
        g->fr[f].vpage = NIL;
        g->balloon_pages++;
        vmm_balloon_pin(g->vmm, g->id, f);    /* the hypercall */
        done++;
    }
    return done;
}

/*
 * guest_balloon_deflate - release up to n ballooned frames back to the guest
 * free list. The VMM needs no notification: the next touch of such a gpfn
 * faults and receives a fresh zero-filled host frame.
 */
int guest_balloon_deflate(GuestVM *g, int n)
{
    int done = 0;
    for (int f = 0; f < g->num_gpfn && done < n; f++) {
        if (g->fr[f].state != GF_BALLOON) continue;
        g->fr[f].state = GF_FREE;
        g->free_stack[g->free_top++] = f;
        g->balloon_pages--;
        done++;
    }
    return done;
}

/*
 * guest_balloon_set_target - VMM-to-guest control interface. Moves the balloon
 * size toward `target` (clamped to [0, BALLOON_MAX_PCT% of guest RAM]).
 */
void guest_balloon_set_target(GuestVM *g, int target)
{
    int max_balloon = g->num_gpfn * BALLOON_MAX_PCT / 100;
    if (target < 0) target = 0;
    if (target > max_balloon) target = max_balloon;
    g->balloon_target = target;
    if (target > g->balloon_pages)
        guest_balloon_inflate(g, target - g->balloon_pages);
    else if (target < g->balloon_pages)
        guest_balloon_deflate(g, g->balloon_pages - target);
}

/*
 * guest_end_interval - called by the VMM every tick. Converts the faults seen
 * during the interval into "faults per 1000 accesses" and folds them into an
 * exponential moving average, which is the signal adaptive ballooning uses.
 */
void guest_end_interval(GuestVM *g, int interval_len)
{
    double rate = (double)g->interval_faults * 1000.0 / (double)interval_len;
    g->fault_rate_ema = 0.5 * g->fault_rate_ema + 0.5 * rate;
    g->interval_faults = 0;
}