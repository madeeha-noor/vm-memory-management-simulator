/*
 * simulator.h - shared declarations for the Virtual-Machine Memory
 * Management simulator.
 *
 * Layers (see README for the full picture):
 *   guest vpage --(guest page table)--> guest frame (gpfn)
 *   gpfn        --(VMM P2M table)-----> host frame / host swap / nothing
 */
#ifndef SIMULATOR_H
#define SIMULATOR_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

/* ------------------------------------------------------------------ */
/* Compile-time limits                                                 */
/* ------------------------------------------------------------------ */
#define PAGE_BYTES       64                   /* simulated page size (bytes)        */
#define MAX_VMS          8                    /* max guest VMs                      */
#define MAX_GPFN         512                  /* max guest "physical" frames per VM */
#define MAX_VPAGES       768                  /* max guest virtual pages per VM     */
#define MAX_HOST_FRAMES  (MAX_VMS * MAX_GPFN) /* upper bound for host frames        */
#define DEDUP_TABLE_SIZE 8192                 /* power of 2, >= 2 * MAX_HOST_FRAMES */
#define NIL              (-1)                 /* "no index" marker                  */

/* ------------------------------------------------------------------ */
/* Tunables (policy knobs; students can experiment with these)         */
/* ------------------------------------------------------------------ */
#define TICK_LEN            250   /* accesses between VMM periodic activity        */
#define DEDUP_EVERY_TICKS   2     /* run page-sharing scan every N ticks           */
#define BALLOON_MAX_PCT     70    /* a balloon may hold at most this % of guest RAM */
#define LOW_WM_PCT          8     /* free host frames < this % => memory pressure  */
#define HIGH_WM_PCT         16    /* ballooning tries to restore this % free       */
#define DEFLATE_WM_PCT      35    /* free host frames > this % => memory abundant  */
#define STATIC_DEFLATE_STEP 4     /* static balloon: pages returned per tick       */
#define ADAPT_HIGH_RATE     25.0  /* faults per 1000 accesses: VM is "thrashing"   */
#define ADAPT_LOW_RATE      3.0   /* faults per 1000 accesses: VM is "quiet"       */

typedef struct HostVMM  HostVMM;
typedef struct GuestVM  GuestVM;

/* ------------------------------------------------------------------ */
/* Basic data types                                                    */
/* ------------------------------------------------------------------ */

/* Page: the actual bytes of one simulated page. Hashing, comparing, copying
 * and swapping all operate on these real bytes. */
typedef struct {
    uint8_t b[PAGE_BYTES];
} Page;

/* OpType: what a trace entry asks the guest to do. */
typedef enum { OP_READ = 0, OP_WRITE = 1, OP_FREE = 2 } OpType;

/* Access: one entry of a memory-access trace.
 *  vm    - which guest VM issues it
 *  op    - read, write, or free (process releases the page)
 *  vpage - guest virtual page number
 *  tag   - content id for writes (0 = zero page; same tag => identical bytes) */
typedef struct {
    uint8_t  vm;
    uint8_t  op;
    uint16_t vpage;
    uint32_t tag;
} Access;

/* SimMode: the memory-management configurations that are benchmarked. */
typedef enum {
    MODE_CONTROL = 0,      /* host RAM == sum of guest RAM (no overcommit)  */
    MODE_BASELINE,         /* overcommit, host-level paging only            */
    MODE_BALLOON,          /* + static ballooning                           */
    MODE_DEDUP,            /* + content-based page sharing                  */
    MODE_BALLOON_DEDUP,    /* ballooning and sharing                        */
    MODE_ADAPTIVE,         /* adaptive ballooning                           */
    MODE_ADAPTIVE_DEDUP,   /* adaptive ballooning and sharing               */
    MODE_COUNT
} SimMode;

/* ModeFlags: which mechanisms a SimMode switches on. */
typedef struct {
    bool balloon;   /* run the balloon policy each tick          */
    bool adaptive;  /* use fault-rate-driven (adaptive) policy   */
    bool dedup;     /* run the page-sharing scanner              */
} ModeFlags;

/* Stats: every counter reported by the benchmark. One Stats object is shared
 * by the VMM and all guests of a single simulation run. */
typedef struct {
    uint64_t accesses;        /* trace entries processed                        */
    uint64_t host_faults;     /* host-level misses (first touch + swap-in)      */
    uint64_t host_swapins;    /* subset of host_faults needing host disk read   */
    uint64_t guest_faults;    /* guest-level page faults                        */
    uint64_t guest_swapins;   /* guest faults satisfied from guest swap         */
    uint64_t guest_pageouts;  /* pages the guest wrote to its swap              */
    uint64_t double_faults;   /* double-paging host swap-ins (see README)       */
    uint64_t evictions;       /* host frames evicted to host swap               */
    uint64_t reclaimed;       /* host frames freed by balloon hypercalls        */
    uint64_t balloon_peak;    /* max total balloon pages across all guests      */
    uint64_t shared_peak;     /* max guest pages sharing instead of owning frame*/
    uint64_t frames_merged;   /* cumulative duplicate frames freed by dedup     */
    uint64_t cow_breaks;      /* copy-on-write faults                           */
    uint64_t dedup_scans;     /* scans executed                                 */
    uint64_t data_errors;     /* integrity violations (must stay 0)             */
} Stats;

/* ------------------------------------------------------------------ */
/* Host / VMM structures                                               */
/* ------------------------------------------------------------------ */

/* VmmOp: kind of access the guest performs on a guest-physical page. */
typedef enum { VMM_READ = 0, VMM_WRITE = 1 } VmmOp;

/* FaultCause: WHY the guest is touching a guest-physical page. This is how the
 * VMM classifies a host fault as an ordinary fault (application access) or a
 * double-paging fault (the guest OS itself paging). */
typedef enum {
    CAUSE_GUEST_APP = 0,      /* a guest process read/wrote its own data       */
    CAUSE_GUEST_PAGEOUT,      /* guest OS reads page to write it to guest swap */
    CAUSE_GUEST_PAGEIN        /* guest OS fills frame (swap-in / zero-fill)    */
} FaultCause;

/* P2MState: what the VMM currently holds for one guest-physical page. */
typedef enum {
    P2M_UNMAPPED = 0,   /* no frame, no swap copy (never touched or ballooned) */
    P2M_RESIDENT,       /* backed by a host frame                              */
    P2M_SWAPPED         /* contents live in host swap                          */
} P2MState;

/* P2MEntry: one row of the physical-to-machine table, indexed [vm][gpfn].
 *  state     - see P2MState
 *  hframe    - backing host frame when RESIDENT
 *  rmap_next - next mapper in the reverse-map list of the same host frame
 *  swap      - host swap slot contents when SWAPPED */
typedef struct {
    P2MState state;
    int      hframe;
    int      rmap_next;
    Page     swap;
} P2MEntry;

/* HostFrame: one machine page frame.
 *  in_use   - allocated?
 *  refcount - number of (vm,gpfn) mappings; >1 means shared copy-on-write
 *  rmap_head- head of linked list of mappers (encoded vm*MAX_GPFN+gpfn)
 *  ref      - clock reference bit
 *  hash     - FNV-1a hash computed during a dedup scan
 *  data     - the page contents */
typedef struct {
    bool     in_use;
    int      refcount;
    int      rmap_head;
    bool     ref;
    uint64_t hash;
    Page     data;
} HostFrame;

/* LogCat: categories of narrated events (verbose mode). */
typedef enum { LOG_DOUBLE = 0, LOG_COW, LOG_BALLOON, LOG_DEDUP, LOG_CATS } LogCat;

/* HostVMM: the hypervisor's whole state. */
struct HostVMM {
    int        num_frames;                   /* host physical frames           */
    int        num_vms;                      /* guests attached                */
    ModeFlags  flags;                        /* mechanisms enabled             */
    Stats     *st;                           /* shared statistics              */
    HostFrame  frames[MAX_HOST_FRAMES];      /* the machine memory             */
    int        free_stack[MAX_HOST_FRAMES];  /* free-frame stack               */
    int        free_top;                     /* #entries in free_stack         */
    int        clock_hand;                   /* eviction clock hand            */
    int        pinned;                       /* frame temporarily un-evictable */
    P2MEntry   p2m[MAX_VMS][MAX_GPFN];       /* physical-to-machine tables     */
    int        dedup_tab[DEDUP_TABLE_SIZE];  /* scratch hash table for scans   */
    GuestVM   *guests[MAX_VMS];              /* for balloon policy             */
    int        low_wm, high_wm, deflate_wm;  /* watermarks in frames           */
    int        since_tick;                   /* accesses since last tick       */
    uint64_t   tick_count;                   /* ticks executed                 */
    bool       verbose;                      /* narrate events?                */
    int        log_budget[LOG_CATS];         /* max lines per category         */
};

/* ------------------------------------------------------------------ */
/* Guest structures                                                    */
/* ------------------------------------------------------------------ */

/* GuestPTE: guest page-table entry for one guest virtual page.
 *  present  - resident in guest RAM?
 *  in_swap  - a valid copy exists in guest swap (present&&in_swap => clean)
 *  gpfn     - guest frame when present
 *  last_use - per-VM logical timestamp for LRU
 *  tag      - content id last written (used to verify data integrity) */
typedef struct {
    bool     present;
    bool     in_swap;
    int      gpfn;
    uint64_t last_use;
    uint32_t tag;
} GuestPTE;

/* GuestFrameState: what the guest OS is using one of its frames for. */
typedef enum { GF_FREE = 0, GF_USED, GF_BALLOON } GuestFrameState;

/* GuestFrame: guest frame table entry. vpage is the owner when USED. */
typedef struct {
    GuestFrameState state;
    int             vpage;
} GuestFrame;

/* GuestVM: one guest operating system instance. */
struct GuestVM {
    int        id;                       /* VM number                         */
    int        num_gpfn;                 /* guest RAM size in frames          */
    int        num_vpages;               /* guest virtual address space pages */
    GuestPTE   pt[MAX_VPAGES];           /* guest page table                  */
    GuestFrame fr[MAX_GPFN];             /* guest frame table                 */
    Page       swap[MAX_VPAGES];         /* guest swap area (by vpage)        */
    int        free_stack[MAX_GPFN];     /* guest free list                   */
    int        free_top;
    int        balloon_pages;            /* frames currently held by balloon  */
    int        balloon_target;           /* last target set by VMM            */
    uint64_t   clock;                    /* logical time for LRU              */
    uint64_t   faults_total;             /* lifetime guest faults             */
    uint64_t   interval_faults;          /* faults in current tick interval   */
    double     fault_rate_ema;           /* smoothed faults / 1000 accesses   */
    HostVMM   *vmm;                      /* hypervisor we run on              */
    Stats     *st;                       /* shared statistics                 */
};

/* ------------------------------------------------------------------ */
/* guest_vm.c API                                                      */
/* ------------------------------------------------------------------ */
void     fill_page(Page *p, uint32_t tag);
GuestVM *guest_create(int id, int num_gpfn, int num_vpages, HostVMM *vmm, Stats *st);
void     guest_destroy(GuestVM *g);
void     guest_access(GuestVM *g, const Access *a);
int      guest_balloon_inflate(GuestVM *g, int n);
int      guest_balloon_deflate(GuestVM *g, int n);
void     guest_balloon_set_target(GuestVM *g, int target);
void     guest_end_interval(GuestVM *g, int interval_len);

/* ------------------------------------------------------------------ */
/* host_vmm.c API                                                      */
/* ------------------------------------------------------------------ */
const char *mode_name(SimMode m);
ModeFlags   mode_flags(SimMode m);
uint64_t    hash_page(const Page *p);
HostVMM    *vmm_create(int host_frames, int num_vms, SimMode mode, Stats *st);
void        vmm_destroy(HostVMM *v);
void        vmm_attach_guest(HostVMM *v, GuestVM *g);
void        vmm_access(HostVMM *v, int vm, int gpfn, VmmOp op, FaultCause cause,
                       const Page *in, Page *out);
void        vmm_balloon_pin(HostVMM *v, int vm, int gpfn);
void        vmm_on_access(HostVMM *v);
void        vmm_dedup_scan(HostVMM *v);
int         vmm_verify(HostVMM *v);
int         vmm_free_frames(const HostVMM *v);

#endif /* SIMULATOR_H */