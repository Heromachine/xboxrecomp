/**
 * Xbox Memory Layout Implementation
 *
 * Maps the XBE data sections to their expected virtual addresses on Windows.
 * This is critical for the recompiled code which references globals by
 * absolute address (e.g., mov eax, [0x004D532C]).
 *
 * Implementation:
 * 1. VirtualAlloc a contiguous region at XBOX_BASE_ADDRESS
 * 2. Copy .rdata and initialized .data from the XBE
 * 3. Zero-fill the BSS region
 * 4. Set memory protection (read-only for .rdata)
 */

#include "xbox_memory_layout.h"
#include "kernel.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>   /* getenv, for XBOXRECOMP_MEDIA_PATCH */

/* XBE header field offsets (per xboxdevwiki.net/Xbe) */
#define XBE_MAGIC_OFFSET        0x0000
#define XBE_BASE_ADDR_OFFSET    0x0104
#define XBE_HEADER_SIZE_OFFSET  0x0108
#define XBE_SECTION_COUNT_OFFSET 0x011C
#define XBE_SECTION_HEADERS_OFFSET 0x0120

/* XBE section header layout (56 bytes each) */
#define SECTHDR_FLAGS       0x00
#define SECTHDR_VA          0x04
#define SECTHDR_VSIZE       0x08
#define SECTHDR_RAW_OFFSET  0x0C
#define SECTHDR_RAW_SIZE    0x10
#define SECTHDR_NAME_ADDR   0x14
#define SECTHDR_SIZE        56

static void *g_memory_base = NULL;
static size_t g_memory_size = 0;
static ptrdiff_t g_memory_offset = 0;  /* actual_base - XBOX_BASE_ADDRESS */

/* Definition for the RECOMP_TLS backing store FS8/16/32 read and write
 * (recomp_types.h). Genuinely per-thread: each OS thread gets its own,
 * zero-initialized copy, so it must be (re)populated on every thread's
 * startup, not just once at process init -- see xbox_init_fake_tib(). */
RECOMP_TLS uint8_t g_fake_tib[RECOMP_FAKE_TIB_SIZE];

/* Actual mapped RAM for this run; see the header. Default retail 64 MB. */
size_t g_xbox_total_ram = XBOX_TOTAL_RAM;

void xbox_SetTotalRam(size_t bytes)
{
    g_xbox_total_ram = bytes;
}

/* File mapping handle for the Xbox memory region.
 * Using CreateFileMapping + MapViewOfFileEx allows mirror views to alias
 * the same physical pages as the base region, so writes to mirror addresses
 * (which wrap modulo 64 MB on real Xbox hardware) correctly modify the
 * underlying data. */
static HANDLE g_mapping_handle = NULL;

/* Mirror view pointers for cleanup */
static void *g_mirror_views[XBOX_NUM_MIRRORS] = {0};
/* Contiguous / physical memory window (see MemoryLayoutInit).
 * XBOX_CONTIG_BASE / XBOX_CONTIG_SIZE come from kernel.h - the bridges need
 * the same numbers for MmClaimGpuInstanceMemory. A file mapping, so the same
 * pages can also be viewed at the write-combined alias XBOX_CONTIG_WC_BASE. */
static HANDLE g_contig_mapping = NULL;
static void *g_contig_memory = NULL;
static void *g_contig_wc_view = NULL;

/* NV2A GPU register aperture (see MemoryLayoutInit). Backed as plain RAM so
 * that D3D8 code linked into the title can poke it without faulting. */
#define XBOX_NV2A_BASE 0xFD000000u
#define XBOX_NV2A_SIZE (16u * 1024u * 1024u)
static void *g_nv2a_memory = NULL;

/* MCPX southbridge register span: APU 0xFE800000 through NIC 0xFEF00000. */
#define XBOX_MCPX_BASE 0xFE800000u
#define XBOX_MCPX_SIZE (8u * 1024u * 1024u)
/* The trapping APU window: the general + FE registers (0x00000-0x1FFFF) and
 * the VP region (0x20000-0x2FFFF), which are the only parts src/apu actually
 * models. GP (0x30000) and EP (0x50000) are unmodelled scratch MEMORY that the
 * title memcpys through, so they stay plain RAM along with the rest of the
 * MCPX aperture (AC97 +0x400000, USB +0x500000, NIC +0x700000).
 * Must equal APU_MMIO_SIZE in apu_mmio_hook.h, which is the range the VEH
 * dispatches on; see the fuller note there. */
#define XBOX_APU_SIZE  0x00030000u
static void *g_mcpx_memory = NULL;
static HANDLE g_nv2a_ack_thread = NULL;

/* True when nothing in the process holds any of [native, native + size). */
static int range_free(uintptr_t native, size_t size)
{
    MEMORY_BASIC_INFORMATION mbi;
    uintptr_t at = native, end = native + size;
    while (at < end) {
        if (!VirtualQuery((LPCVOID)at, &mbi, sizeof(mbi)) || mbi.State != MEM_FREE)
            return 0;
        at = (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
    }
    return 1;
}

/* The windows MemoryLayoutInit maps at fixed guest addresses once the base view
 * is placed: they move with the base, and the guest faults the first time it
 * touches one that could not be mapped. The write-combined alias is the one
 * that bit: Breakdown's movie decoder writes every frame through it. */
static int fixed_windows_free(ptrdiff_t offset)
{
    return range_free(XBOX_CONTIG_BASE + offset, XBOX_CONTIG_SIZE) &&
           range_free(XBOX_CONTIG_WC_BASE + offset, XBOX_CONTIG_SIZE) &&
           range_free(XBOX_NV2A_BASE + offset, XBOX_NV2A_SIZE) &&
           range_free(XBOX_MCPX_BASE + offset, XBOX_MCPX_SIZE);
}
static volatile LONG g_nv2a_ack_stop = 0;
static HANDLE g_tick_thread = NULL;
static volatile LONG g_tick_stop = 0;

/*
 * NV2A busy-bit acknowledgement.
 *
 * D3D8 talks to the GPU through set-a-bit / wait-for-hardware-to-clear-it
 * handshakes. Against plain RAM the bit is set and nothing ever clears it, so
 * the title spins forever. Halo hangs in the push-buffer kick at 0x001EF930:
 *
 *     mov  [eax+0x100410], edx     ; set 0x10000
 *   L: test [eax+0x100410], 0x10000
 *     jne  L                       ; wait for the GPU
 *
 * Clearing those bits from a thread is not a hack around the handshake, it is
 * the handshake: on hardware the GPU clears them asynchronously, which is
 * exactly what this does. Work that would have been submitted is being done by
 * the D3D11 layer instead, so acknowledging immediately is honest.
 *
 * Only registers listed here are touched. Blanket-zeroing the aperture would
 * also wipe registers holding real state.
 *
 * ponytail: table-driven, extend as more handshakes turn up. A spin on a bit
 * that is not listed still hangs -- run the title and the watchdog sample will
 * name the register.
 */
static const struct { uint32_t offset; uint32_t busy_mask; } NV2A_ACK[] = {
    { 0x100410, 0x00010000u },  /* PFB flush kick, Halo 0x001EF930 */

    /* Interrupt status registers. These are write-1-to-clear on hardware, so
     * an ISR "clearing" one writes the pending bit back -- against plain RAM
     * that sets it instead, the interrupt stays pending forever, and the
     * service routine re-enters until the stack is gone. Halo dies exactly
     * that way: CMiniport::ServiceGrInterrupt writes 0x1000 to PGRAPH_INTR to
     * acknowledge, reads it back still pending, and recurses into a native
     * stack overflow.
     *
     * Holding them at zero is correct rather than convenient: nothing here
     * ever raises a GPU interrupt, so "none pending" is the truth. */
    { 0x000100, 0xFFFFFFFFu },  /* PMC_INTR_0    */
    { 0x001100, 0xFFFFFFFFu },  /* PBUS_INTR_0   */
    { 0x002100, 0xFFFFFFFFu },  /* PFIFO_INTR_0  */
    { 0x400100, 0xFFFFFFFFu },  /* PGRAPH_INTR   */
    { 0x600100, 0xFFFFFFFFu },  /* PCRTC_INTR_0  */
};

/*
 * Bits that must always read as SET. The mirror image of the table above:
 * where an interrupt-pending bit is false because nothing raises interrupts,
 * a queue-empty bit is true because nothing is queued.
 *
 * Halo's CMiniport::TilingUpdateIdle spins until the PFIFO caches report
 * empty (0x001F5CD1). Zeroed RAM says "not empty" forever, so tile setup
 * during CDevice::InitializeFrameBuffers never completes.
 *
 * Note 0x003220 is deliberately absent -- that one exits on the bit being
 * CLEAR, which zeroed memory already gives.
 */
static const struct { uint32_t offset; uint32_t idle_mask; } NV2A_IDLE[] = {
    { 0x002400, 0x00000010u },  /* PFIFO_RUNOUT_STATUS  LOW_MARK (empty) */
    { 0x003214, 0x00000010u },  /* PFIFO_CACHE1_STATUS  LOW_MARK (empty) */
};

/*
 * PFIFO channel DMA pointers. Software writes DMA_PUT and spins until the GPU
 * advances DMA_GET to match -- "you have consumed everything I submitted".
 * Halo's wait is at 0x001F3948:
 *
 *   L: call BusyLoop
 *      ecx = [[dev+0x2304] + 0x44]   ; DMA_GET
 *      edx = [dev]                   ; DMA_PUT
 *      test (edx ^ ecx), 0xfffffff
 *      jne L
 *
 * [dev+0x2304] is 0xFD800000, so the channel's USER area sits at aperture
 * offset 0x800000 and the two pointers are at +0x40 / +0x44. Copying PUT to
 * GET is the acknowledgement; the commands are not executed from the push
 * buffer here -- the D3D11 layer draws -- so reporting them consumed is the
 * truthful answer.
 *
 * This was written once, removed, and restored. It was removed because
 * [dev+0x2304] read as 0x0080F7FF, i.e. no register to acknowledge -- but that
 * garbage was a downstream symptom of ordinal 47 having no stdcall arg size,
 * which walked esp 8 bytes off and made D3D initialise the DMA channel with
 * `this` = 1. With that fixed the pointer is correct and so is this.
 */
#define NV2A_USER_DMA_PUT 0x800040u
#define NV2A_USER_DMA_GET 0x800044u

/*
 * Free-running counters in the MCPX aperture.
 *
 * Some hardware registers are clocks, not flags: software reads them and waits
 * until the value passes a target. Against zeroed RAM the value never moves and
 * the wait is forever. DirectSound's CMcpxCore::SetupVoiceProcessor spins on
 * the APU sample counter at 0xFE820010 exactly this way, which is where Halo
 * stopped once input initialisation started working.
 *
 * Ticking it is the honest model: on hardware this counter advances on its own
 * whether or not anything is listening.
 *
 * ponytail: the rate is "as fast as this thread loops", not 48 kHz. Nothing
 * paces audio off it yet. Derive it from a real clock if timing starts to
 * matter.
 */
static const uint32_t MCPX_COUNTERS[] = {
    0x020010,   /* APU GP sample counter, DirectSound SetupVoiceProcessor */
};

/*
 * APU voice/buffer control-and-acknowledge handshake. Software writes a
 * control bit to 0xFEC0012C, then polls 0xFEC00130 for bit 0x100 to come
 * back set, stalling ~20us between attempts (KeStallExecutionProcessor) for
 * up to a bounded retry count before giving up. Breakdown's NuSoundStream
 * does this at 0x001DA51D (HeroLab, Xbox Recompiler project, task tracked
 * 2026-09-04). KeStallExecutionProcessor is unbridged (a no-op -- no real
 * stall happens), and nothing else in this runtime ever touches 0xFEC00130,
 * so the poll always exhausts its retries and fails instantly; the caller
 * then retries the whole operation, a genuine busy spin that blocked
 * NuSoundStream's worker thread from ever reaching steady state.
 *
 * Same honest-answer shape as NV2A_IDLE above, applied to the MCPX aperture
 * instead: nothing is actually queued for the APU to work through in this
 * runtime, so continuously reporting "acknowledged" is truthful, not a
 * guess at real hardware timing -- exactly the same reasoning NV2A_IDLE's
 * own comment gives for the GPU side.
 */
static const struct { uint32_t offset; uint32_t ack_mask; } MCPX_IDLE[] = {
    { 0x400130, 0x00000100u },  /* APU voice/buffer ack, Breakdown 0x001DA51D */
};

static void *g_mcpx_regs = NULL;

static DWORD WINAPI nv2a_ack_thread(LPVOID param)
{
    volatile uint32_t *regs = (volatile uint32_t *)param;
    while (!InterlockedCompareExchange(&g_nv2a_ack_stop, 0, 0)) {
        for (size_t i = 0; i < sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_ACK[i].offset);
            if (*r & NV2A_ACK[i].busy_mask) {
                *r &= ~NV2A_ACK[i].busy_mask;
            }
        }
        for (size_t i = 0; i < sizeof(NV2A_IDLE) / sizeof(NV2A_IDLE[0]); i++) {
            volatile uint32_t *r =
                (volatile uint32_t *)((char *)regs + NV2A_IDLE[i].offset);
            if ((*r & NV2A_IDLE[i].idle_mask) != NV2A_IDLE[i].idle_mask) {
                *r |= NV2A_IDLE[i].idle_mask;
            }
        }
        {
            volatile uint32_t *put =
                (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_PUT);
            volatile uint32_t *get =
                (volatile uint32_t *)((char *)regs + NV2A_USER_DMA_GET);
            if (*get != *put) {
                *get = *put;
            }
        }
        if (g_mcpx_regs) {
            for (size_t i = 0; i < sizeof(MCPX_COUNTERS) / sizeof(MCPX_COUNTERS[0]); i++) {
                volatile uint32_t *c =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_COUNTERS[i]);
                *c += 1;
            }
            for (size_t i = 0; i < sizeof(MCPX_IDLE) / sizeof(MCPX_IDLE[0]); i++) {
                volatile uint32_t *r =
                    (volatile uint32_t *)((char *)g_mcpx_regs + MCPX_IDLE[i].offset);
                if ((*r & MCPX_IDLE[i].ack_mask) != MCPX_IDLE[i].ack_mask) {
                    *r |= MCPX_IDLE[i].ack_mask;
                }
            }
        }

        Sleep(0);  /* yield; the waiter is spinning on another core */
    }
    return 0;
}

/*
 * Advance KeTickCount for the whole run. It was written once at init and left
 * frozen, which silently breaks every timeout that polls it: Halo's DHCP setup
 * waits on a tick deadline that never arrives and spins forever bringing up
 * XNet. A live clock is also just the truth -- KeTickCount ticks on hardware
 * whether or not anyone is asleep. GetTickCount() shares the millisecond unit,
 * so the rate matches.
 *
 * This used to be done by the NV2A ack thread, which stops as soon as the NV2A
 * or APU aperture traps -- early in boot -- so the clock froze again for the
 * rest of the run. Burnout fades its music in with KeTickCount / 1000.0f; with
 * the clock frozen at the fade's start time the volume stayed at 0 and the
 * music was silent (HeroLab Burnout task 78a6032f). It only writes guest RAM,
 * never an aperture, so it has no reason to stop when the apertures trap.
 */
static DWORD WINAPI tick_thread(LPVOID param)
{
    (void)param;
    while (!InterlockedCompareExchange(&g_tick_stop, 0, 0)) {
        *(volatile uint32_t *)((uintptr_t)(XBOX_KERNEL_DATA_BASE + KDATA_TICK_COUNT)
                               + g_memory_offset) = GetTickCount();
        Sleep(1);
    }
    return 0;
}

static void xbox_Nv2aAckStart(void)
{
    g_nv2a_ack_stop = 0;
    g_nv2a_ack_thread = CreateThread(NULL, 0, nv2a_ack_thread,
                                     g_nv2a_memory, 0, NULL);
    if (g_nv2a_ack_thread) {
        fprintf(stderr, "  NV2A busy-bit ack: %zu register(s) acknowledged\n",
                sizeof(NV2A_ACK) / sizeof(NV2A_ACK[0]));
    }
}

/*
 * Stop the ack thread, and wait for it to actually be gone.
 *
 * The thread writes NV2A_ACK / NV2A_IDLE registers through the NV2A aperture
 * and MCPX_COUNTERS / MCPX_IDLE through the MCPX one, all as plain stores. The
 * moment either aperture traps, those stores become faults -- and servicing
 * them would push a background thread's guesses through the very MMIO path the
 * register model now owns. Whatever those registers need has to come from the
 * handlers instead.
 *
 * Both xbox_Nv2aEnableTrapping() and xbox_ApuEnableTrapping() call this, so
 * neither depends on the other running first. That matters for the APU in
 * particular: MCPX_COUNTERS[0] is offset 0x020010, which is inside the 512 KB
 * the APU traps, so an ack thread left alive would fault against the APU model
 * on every loop iteration.
 *
 * Safe to call when no thread is running, and safe to call twice.
 */
static void xbox_Nv2aAckStop(void)
{
    if (!g_nv2a_ack_thread) return;

    InterlockedExchange(&g_nv2a_ack_stop, 1);
    WaitForSingleObject(g_nv2a_ack_thread, 1000);
    CloseHandle(g_nv2a_ack_thread);
    g_nv2a_ack_thread = NULL;
    fprintf(stderr, "  NV2A busy-bit ack thread stopped "
            "(register semantics now come from device emulation)\n");
}

/* Separate allocation for Xbox kernel address space (0x80010000+).
 * Some RenderWare code reads the kernel PE header to detect features. */
static void *g_kernel_memory = NULL;

/* Global offset accessible by recompiled code (via recomp_types.h) */
ptrdiff_t g_xbox_mem_offset = 0;

/* Global registers for recompiled code (via recomp_types.h) */
RECOMP_TLS uint32_t g_eax = 0, g_ecx = 0, g_edx = 0, g_esp = 0;
RECOMP_TLS uint32_t g_ebx = 0, g_esi = 0, g_edi = 0;

/* SEH frame pointer bridge (see recomp_types.h for explanation) */
RECOMP_TLS uint32_t g_seh_ebp = 0;
RECOMP_TLS double g_fp_stack[8];
RECOMP_TLS int g_fp_top = 0;
/* x87 control and status. The reset default masks every exception and
 * rounds to nearest, which is what the CRT expects before _control87. */
RECOMP_TLS uint16_t g_fp_control_word = 0x037Fu;
RECOMP_TLS int g_fp_cmp = 0;
/* Direction flag (std/cld); see recomp_types.h. */
RECOMP_TLS int g_df = 0;

/* SSE. 128 bits of architectural state, per-thread like the rest. */
RECOMP_TLS RecompXmm g_xmm0, g_xmm1, g_xmm2, g_xmm3;
RECOMP_TLS RecompXmm g_xmm4, g_xmm5, g_xmm6, g_xmm7;
/* MMX. Modelled as eight independent 64-bit integers, not aliased onto
 * g_fp_stack -- see the long comment in recomp_types.h for why. */
RECOMP_TLS uint64_t g_mm0, g_mm1, g_mm2, g_mm3;
RECOMP_TLS uint64_t g_mm4, g_mm5, g_mm6, g_mm7;
/* Last frame established by `mov ebp, esp`. Read by frameless functions
 * that address their caller's frame through ebp. */
RECOMP_TLS uint32_t g_ebp = 0;

/* ICALL trace ring buffer */
volatile uint32_t g_icall_trace[16] = {0};
volatile uint32_t g_icall_trace_idx = 0;
volatile uint64_t g_icall_count = 0;

/* TEMP DIAGNOSTIC (2026-09-04, HeroLab task 1c4b9a06): per-VA ICALL watch,
 * mirroring g_kernel_watch_va's role for kernel bridge calls. The 16-entry
 * ring buffer above is overwritten too fast to prove a specific vtable
 * method is (or isn't) still being dispatched minutes into a run; this is a
 * durable counter for exactly one VA. Zero (default) costs one compare per
 * ICALL. Set g_icall_watch_va to arm. */
volatile uint32_t g_icall_watch_va = 0;
volatile uint64_t g_icall_watch_count = 0;

/**
 * Populate this thread's fake TIB for fs:[offset] access (FS8/16/32 in
 * recomp_types.h). g_fake_tib is RECOMP_TLS, so it starts zeroed on every
 * new OS thread -- call this once at the start of each one, not just at
 * process init. xbox_MemoryLayoutInit() calls it for the main thread;
 * bridge_thread_main() (kernel_bridge.c) calls it for every SPAWN-mode
 * worker.
 *
 * Moved out of guest linear memory (was Xbox VA 0x0-0x2C) 2026-09-04: real
 * hardware's fs:[N] and linear guest address N are unrelated memory, but the
 * lifter used to fold an fs:-prefixed operand into an ordinary MEM32(N), so
 * whatever a title stored at low linear addresses for its own reasons could
 * silently clobber these fields. Breakdown does exactly that (a plain
 * `mov [4], eax` with nothing to do with threading), corrupting fs:[4] mid-
 * run and crashing a later, unrelated function that legitimately reads it
 * for a TLS-array lookup (sub_001AAC76; see HeroLab, Xbox Recompiler
 * project, task tracked 2026-09-04). The two are independent now.
 */
void xbox_init_fake_tib(void)
{
    #define FAKE_TIB_INIT32(off, val) \
        (*(uint32_t *)(g_fake_tib + (off)) = (uint32_t)(val))

    memset(g_fake_tib, 0, sizeof(g_fake_tib));

    FAKE_TIB_INIT32(0x00, 0xFFFFFFFF);       /* SEH: end of chain */
    FAKE_TIB_INIT32(0x08, XBOX_STACK_BASE);  /* Stack limit (low address) */
    FAKE_TIB_INIT32(0x18, 0x00000000);       /* Self pointer -- a sentinel,
                                               * same as before; nothing
                                               * observed dereferences it as
                                               * a guest VA. */

    /*
     * fs:[0x04] - was XBOX_STACK_TOP (a scalar), on the mistaken assumption
     * this mirrors NT_TIB.StackBase. It doesn't: the CRT's _getptd-
     * equivalent (sub_001B22E4 in Breakdown) walks it as
     *   ecx = MEM32(4); edi = MEM32(ecx + tls_index*4) + 0xC;
     * i.e. fs:[4] must be a TLS ARRAY BASE POINTER, not a stack-top address.
     * Confirmed against real hardware via xemu+gdb (2026-09-03): fs_base+4
     * held 0xd003ddf0, a genuine pointer, never a stack-top-shaped value.
     *
     * The VALUE stays a real guest VA (later code dereferences it with an
     * ordinary, unprefixed MEM32(ptr + idx*4)) -- only the SLOT that holds
     * it moved out of colliding guest linear memory into g_fake_tib.
     *
     * KNOWN LIMITATION, unchanged by this fix: every thread's tls_index
     * still resolves into the SAME zeroed guest page (0x00761000) rather
     * than a genuinely distinct array per thread -- moving the slot out of
     * guest memory stops it from being clobbered by unrelated game writes,
     * but does not by itself give each thread its own TLS array contents.
     * Not correct for a title that depends on distinct per-thread CRT
     * state; needs a real per-thread-indexed array before that matters
     * (see HeroLab task 7292f7c9 follow-up notes).
     */
    #define FAKE_TLS_ARRAY_VA  0x00761000  /* dedicated, zeroed - see above */
    FAKE_TIB_INIT32(0x04, FAKE_TLS_ARRAY_VA);
    #undef FAKE_TLS_ARRAY_VA

    /*
     * fs:[0x20] - On Xbox KPCR, this is the Prcb pointer. Game code reads
     * [fs:[0x20] + 0x250] which on the real Xbox accesses a D3D cache
     * structure. We set it to 0 so the read at offset 0x250 returns 0,
     * causing the cache init to be skipped.
     */
    FAKE_TIB_INIT32(0x20, 0x00000000);

    /*
     * fs:[0x28] - Thread local storage / RW engine context. Unlike the slot
     * itself, the structure it points to is genuine guest memory that
     * translated code dereferences with an ordinary (unprefixed) MEM32, so
     * it still lives in the guest's linear address space, in the reserved
     * BSS area below -- only the pointer TO it moved into g_fake_tib.
     */
    {
        #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))
        #define MEM32_INIT(va, val) (*(uint32_t *)XBOX_VA(va) = (uint32_t)(val))
        #define FAKE_TLS_VA     0x00760000  /* Fake TLS structure (in BSS) */
        #define FAKE_RWDATA_VA  0x00700000  /* RW engine data area (in BSS) */

        FAKE_TIB_INIT32(0x28, FAKE_TLS_VA);
        /* TLS[0x28] = pointer to RW data area */
        MEM32_INIT(FAKE_TLS_VA + 0x28, FAKE_RWDATA_VA);

        #undef FAKE_TLS_VA
        #undef FAKE_RWDATA_VA
        #undef MEM32_INIT
        #undef XBOX_VA
    }

    #undef FAKE_TIB_INIT32
}

BOOL xbox_MemoryLayoutInit(const void *xbe_data, size_t xbe_size)
{
    DWORD old_protect;
    const uint8_t *xbe = (const uint8_t *)xbe_data;

    if (g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: already initialized\n");
        return FALSE;
    }

    /*
     * Calculate the full range we need to map.
     * From XBOX_MAP_START (0x0) to the end of the furthest section.
     * This includes low memory (KPCR at 0x0-0xFF) which game code reads
     * from, the XBE sections, and the simulated stack.
     */
    /* Map the full Xbox address space (covers all sections + stack + heap).
     * Size is runtime-configurable: retail 64 MB, devkit debug builds 128 MB. */
    g_memory_size = g_xbox_total_ram;

    /*
     * Create a file mapping backed by the page file.
     *
     * Using file mapping instead of VirtualAlloc allows us to map the same
     * physical pages at multiple virtual addresses via MapViewOfFileEx.
     * This is critical for the Xbox RAM mirror: the Xbox memory controller
     * uses a 26-bit address bus, so ALL addresses wrap modulo 64 MB.
     * Code that writes to address 0x20000448 is really writing to 0x00000448.
     * With file mapping views, we create aliased mappings at 64 MB intervals
     * that all point to the same physical memory.
     */
    g_mapping_handle = CreateFileMappingA(
        INVALID_HANDLE_VALUE,   /* page file backed */
        NULL,                   /* default security */
        PAGE_READWRITE,         /* read-write access */
        0,                      /* high DWORD of size */
        (DWORD)g_memory_size,   /* low DWORD of size (64 MB) */
        NULL                    /* unnamed mapping */
    );
    if (!g_mapping_handle) {
        fprintf(stderr, "xbox_MemoryLayoutInit: CreateFileMapping failed (error %lu)\n",
                GetLastError());
        return FALSE;
    }

    /*
     * Map the base view at the desired virtual address.
     * Try the original Xbox base address first. If that fails (common on
     * Windows 11 where low addresses are often reserved), try page-aligned
     * addresses upward until we find a free region.
     *
     * A base only counts if the fixed windows mapped further down are free
     * at its offset too (fixed_windows_free). Under Wine 11.20 the Windows
     * launcher's process holds the low candidates, 0x10000000 maps, and the
     * write-combined alias then lands on 0x100000000, which is taken: the
     * game ran until its first movie frame and faulted there. The later
     * candidates are only reached where every earlier one is unusable, so a
     * machine that worked before picks the same base. If none passes, the
     * first base that mapped is used anyway, as it always was.
     */
    {
        static const uintptr_t try_bases[] = {
            XBOX_BASE_ADDRESS,      /* 0x00010000 - original Xbox address */
            0x00800000,             /* 8 MB - above typical PEB/TEB region */
            0x01000000,             /* 16 MB */
            0x02000000,             /* 32 MB */
            0x10000000,             /* 256 MB */
            0x20000000,             /* 512 MB */
            0x40000000,             /* 1 GB */
            0,                      /* end of the list (the OS is never left to choose) */
        };
        uintptr_t first_mapped = 0;

        for (int pass = 0; pass < 2 && !g_memory_base; pass++) {
            for (int i = 0; try_bases[i] != 0; i++) {
                if (pass == 1 && try_bases[i] != first_mapped)
                    continue;
                g_memory_base = MapViewOfFileEx(
                    g_mapping_handle,
                    FILE_MAP_ALL_ACCESS,
                    0, 0,           /* offset into mapping */
                    g_memory_size,  /* size */
                    (LPVOID)try_bases[i]
                );
                if (!g_memory_base)
                    continue;
                if ((uintptr_t)g_memory_base != try_bases[i]) {
                    /* OS gave us a different address, retry */
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                if (pass == 0 && !fixed_windows_free((ptrdiff_t)(try_bases[i] - XBOX_MAP_START))) {
                    fprintf(stderr, "xbox_MemoryLayoutInit: 0x%08llX maps, but a fixed window "
                            "at that offset is taken; trying the next base\n",
                            (unsigned long long)try_bases[i]);
                    if (!first_mapped)
                        first_mapped = try_bases[i];
                    UnmapViewOfFile(g_memory_base);
                    g_memory_base = NULL;
                    continue;
                }
                break;
            }
        }
    }

    if (!g_memory_base) {
        fprintf(stderr, "xbox_MemoryLayoutInit: failed to map base view (%zu KB)\n",
                g_memory_size / 1024);
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
        return FALSE;
    }

    g_memory_offset = (uintptr_t)g_memory_base - XBOX_MAP_START;

    if (g_memory_offset == 0) {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%08X (original Xbox address)\n",
                g_memory_size / 1024, XBOX_MAP_START);
    } else {
        fprintf(stderr, "xbox_MemoryLayoutInit: mapped %zu KB at 0x%p (offset %+td from Xbox base)\n",
                g_memory_size / 1024, g_memory_base, g_memory_offset);
    }

    /*
     * Helper macro: convert Xbox VA to actual mapped address.
     * When g_memory_offset == 0 (ideal case), this is identity.
     */
    #define XBOX_VA(va) ((void *)((uintptr_t)(va) + g_memory_offset))

    /*
     * Copy XBE header to base address.
     * The Xbox kernel maps the XBE image header at 0x00010000.
     * Game code reads kernel thunk table, certificate data, and
     * section info from this region.
     */
    {
        /* XBE header size is at file offset 0x0108 (SizeOfImageHeader) */
        DWORD header_size = 0;
        if (xbe_size >= 0x10C) {
            header_size = *(const DWORD *)(xbe + 0x0108);
        }
        if (header_size == 0 || header_size > 0x10000)
            header_size = 0x1000;  /* fallback: 4KB */
        if (header_size > xbe_size)
            header_size = (DWORD)xbe_size;
        memcpy(XBOX_VA(XBOX_BASE_ADDRESS), xbe, header_size);
        fprintf(stderr, "  XBE header: %u bytes at %p (Xbox VA 0x%08X)\n",
                header_size, XBOX_VA(XBOX_BASE_ADDRESS), XBOX_BASE_ADDRESS);

        /* The kernel data exports, thread objects and guest stacks are placed
         * at fixed VAs that must lie above the whole image, BSS included. If
         * they do not, the title and the runtime share memory and neither
         * notices: see XBOX_KERNEL_DATA_BASE in xbox_memory_layout.h. */
        if (header_size >= 0x110) {
            uint32_t base = *(const uint32_t *)(xbe + 0x0104);
            uint32_t size = *(const uint32_t *)(xbe + 0x010C);
            uint32_t end = base + size;
            if (end > XBOX_KERNEL_DATA_BASE) {
                fprintf(stderr,
                        "[LAYOUT] ERROR: the XBE image ends at 0x%08X, above "
                        "XBOX_KERNEL_DATA_BASE 0x%08X: kernel data, thread objects "
                        "and stacks overlap the title's own data. Define "
                        "XBOX_KERNEL_DATA_BASE and XBOX_STACK_BASE above the image "
                        "before add_subdirectory(xboxrecomp).\n",
                        end, XBOX_KERNEL_DATA_BASE);
            } else {
                fprintf(stderr, "  XBE image ends at 0x%08X; kernel data 0x%08X, "
                        "stacks 0x%08X\n", end, XBOX_KERNEL_DATA_BASE, XBOX_STACK_BASE);
            }
        }

        /*
         * Relax the certificate's AllowedMediaTypes, the way a modchip BIOS
         * does when it loads a title.
         *
         * A retail XBE says it may only run from a retail DVD (DVD_X2, 0x2),
         * and titles check it: Burnout compares
         * [[0x10118]+0x9C] & 0xFFFFFF against 2 in sub_00018D7D and, when it
         * matches, opens \Device\CdRom0 and interrogates the drive over SCSI
         * before it will start. We are not a retail DVD -- there is no drive
         * here at all, only a directory of extracted files -- so satisfying
         * that check means fabricating drive responses, and every further
         * check the title makes would need another one.
         *
         * 0x00FFFFFF is not invented. It is the value the Complex 4627 BIOS
         * writes, measured in xemu's RAM with the same title loaded while the
         * on-disc field still read 0x00000002 (see the Burnout project,
         * HeroLab task df74a7c7). Every modded console and emulator the title
         * is likely to meet does this, so it is the well-trodden path rather
         * than a novel one.
         *
         * Set XBOXRECOMP_MEDIA_PATCH=0 to leave the field alone and run the
         * title's real media check instead -- kernel_file.c answers the
         * resulting MODE SENSE, so that path still works. It is kept because
         * it is the faithful-to-retail behaviour and is worth being able to
         * exercise deliberately; this switch chooses between two working
         * designs, it does not hide a broken one.
         */
        {
            const char *env = getenv("XBOXRECOMP_MEDIA_PATCH");
            int patch = !(env && env[0] == '0');
            uint32_t cert_va = 0, cert_off = 0;

            if (header_size >= 0x11C)
                cert_va = *(const uint32_t *)((const uint8_t *)XBOX_VA(XBOX_BASE_ADDRESS) + 0x118);
            if (cert_va >= XBOX_BASE_ADDRESS)
                cert_off = cert_va - XBOX_BASE_ADDRESS;

            if (!patch) {
                fprintf(stderr, "  Media types: left as authored "
                        "(XBOXRECOMP_MEDIA_PATCH=0); the title's own disc "
                        "check will run\n");
            } else if (cert_off != 0 && cert_off + 0xA0 <= header_size) {
                uint32_t *amt = (uint32_t *)((uint8_t *)XBOX_VA(XBOX_BASE_ADDRESS)
                                             + cert_off + 0x9C);
                uint32_t was = *amt;
                *amt = 0x00FFFFFFu;
                fprintf(stderr, "  Media types: 0x%08X -> 0x%08X at Xbox VA "
                        "0x%08X (disc checks bypassed)\n",
                        was, *amt, cert_va + 0x9C);
            } else {
                fprintf(stderr, "  WARNING: certificate not reachable in the "
                        "copied header (cert VA 0x%08X, header %u bytes); "
                        "media types left as authored\n", cert_va, header_size);
            }
        }
    }

    /*
     * Dynamically load ALL XBE sections by parsing the section headers.
     *
     * This replaces the old approach of hardcoding section addresses for
     * a specific game (Burnout 3). By reading the section table from the
     * XBE header, any game's sections are loaded automatically.
     *
     * Every section is copied to its original Xbox VA:
     * - .text: needed because memory walkers may scan code pages
     * - .rdata: constants, vtables, kernel thunk table
     * - .data: global variables (initialized portion from XBE, BSS zeroed)
     * - XDK library sections (D3D, DSOUND, WMADEC, XPP, etc.)
     * - DOLBY, BINK, XTIMAGE, etc.
     */
    {
        DWORD base_addr = *(const DWORD *)(xbe + XBE_BASE_ADDR_OFFSET);
        DWORD num_sections = *(const DWORD *)(xbe + XBE_SECTION_COUNT_OFFSET);
        DWORD sect_headers_va = *(const DWORD *)(xbe + XBE_SECTION_HEADERS_OFFSET);
        DWORD sect_headers_off = sect_headers_va - base_addr;
        int sections_loaded = 0;
        size_t total_bytes = 0;

        if (num_sections > 64) num_sections = 64;  /* sanity cap */

        fprintf(stderr, "  XBE sections: %u (headers at file offset 0x%08X)\n",
                num_sections, sect_headers_off);

        for (DWORD si = 0; si < num_sections; si++) {
            if (sect_headers_off + (si + 1) * SECTHDR_SIZE > xbe_size) break;

            const uint8_t *sh = xbe + sect_headers_off + si * SECTHDR_SIZE;
            DWORD sec_va       = *(const DWORD *)(sh + SECTHDR_VA);
            DWORD sec_vsize    = *(const DWORD *)(sh + SECTHDR_VSIZE);
            DWORD sec_raw_off  = *(const DWORD *)(sh + SECTHDR_RAW_OFFSET);
            DWORD sec_raw_size = *(const DWORD *)(sh + SECTHDR_RAW_SIZE);
            DWORD sec_name_va  = *(const DWORD *)(sh + SECTHDR_NAME_ADDR);

            /* Read section name from XBE header */
            const char *sec_name = "?";
            DWORD name_off = sec_name_va - base_addr;
            if (name_off < xbe_size && name_off + 8 <= xbe_size)
                sec_name = (const char *)(xbe + name_off);

            /* Validate: section must fit within our 64MB mapped region */
            if (sec_va < XBOX_BASE_ADDRESS || sec_va + sec_vsize > XBOX_TOTAL_RAM)
                continue;

            /* Determine copy size (raw_size may exceed vsize due to alignment) */
            DWORD copy_size = (sec_raw_size < sec_vsize) ? sec_raw_size : sec_vsize;

            /* Zero the full virtual size first (handles BSS) */
            memset(XBOX_VA(sec_va), 0, sec_vsize);

            /* Copy initialized data from XBE */
            if (copy_size > 0 && sec_raw_off + copy_size <= xbe_size) {
                memcpy(XBOX_VA(sec_va), xbe + sec_raw_off, copy_size);
            }

            sections_loaded++;
            total_bytes += copy_size;

            fprintf(stderr, "  [%2u] %-12s VA=0x%08X vsize=%-8u raw=0x%08X rsize=%-8u%s\n",
                    si, sec_name, sec_va, sec_vsize, sec_raw_off, sec_raw_size,
                    (sec_raw_size < sec_vsize) ? " (BSS)" : "");
        }

        fprintf(stderr, "  Loaded %d/%u sections (%zu bytes total)\n",
                sections_loaded, num_sections, total_bytes);
    }

    /*
     * Parse the kernel thunk table address from the XBE header.
     * The XBE stores KernelImageThunkAddress at offset 0x0158, XOR-encrypted.
     * The key differs between retail and debug XBEs, and there is no flag
     * saying which was used -- decode with both and keep whichever lands in
     * the mapped address range (this is what tools/xbe_parser does).
     *
     * Debug XBEs are not an edge case here: they are the builds most worth
     * recompiling, since they still carry assert strings and symbols. Halo's
     * cachebeta.xbe is one, and assuming the retail key decoded its thunk
     * table to 0xB4F98174 instead of 0x00253090, which silently fell back to
     * the compile-time default and resolved 0 of 378 kernel imports.
     */
    if (xbe_size >= 0x015C) {
        uint32_t thunk_raw = *(const uint32_t *)(xbe + 0x0158);
        uint32_t thunk_retail = thunk_raw ^ 0x5B6D40B6;  /* retail XOR key */
        uint32_t thunk_debug  = thunk_raw ^ 0xEFB1F152;  /* debug XOR key  */
        uint32_t thunk_va;

        if (thunk_retail >= XBOX_BASE_ADDRESS && thunk_retail < XBOX_TOTAL_RAM) {
            thunk_va = thunk_retail;
        } else {
            thunk_va = thunk_debug;
        }

        /* Validate: thunk VA should be within our mapped region */
        if (thunk_va >= XBOX_BASE_ADDRESS && thunk_va < XBOX_TOTAL_RAM) {
            /* Count thunk entries by scanning until we hit 0 */
            uint32_t thunk_count = 0;
            /* XBOX_KERNEL_THUNK_TABLE_SIZE, not 366: the kernel exports 378
             * slots, and kernel.h notes 366 is short by 12. A title importing
             * a high ordinal would have had its table truncated here. */
            for (uint32_t t = 0; t < XBOX_KERNEL_THUNK_TABLE_SIZE; t++) {
                uint32_t entry = *(volatile uint32_t *)((uintptr_t)(thunk_va + t * 4) + g_memory_offset);
                if (entry == 0) break;
                thunk_count++;
            }
            xbox_kernel_set_thunk_address(thunk_va, thunk_count);
            fprintf(stderr, "  Kernel thunks: %u entries at Xbox VA 0x%08X\n",
                    thunk_count, thunk_va);
        } else {
            fprintf(stderr, "  WARNING: kernel thunk VA 0x%08X out of range (raw=0x%08X)\n",
                    thunk_va, thunk_raw);
        }
    }

    /*
     * NOTE: .rdata is NOT set read-only.
     * VirtualProtect rounds to page boundaries, and the .rdata end (0x003B2454)
     * and .data start (0x003B2360) share the same 4KB page (0x003B2000-0x003B2FFF).
     * Making .rdata read-only also makes the first ~0xCA0 bytes of .data read-only,
     * which causes game initialization code to fault when writing to .data globals
     * in that overlap range.
     */
    (void)old_protect;

    #undef XBOX_VA

    /* Set the global offset for recompiled code MEM macros */
    g_xbox_mem_offset = g_memory_offset;

    /*
     * Initialize the Xbox stack for recompiled code.
     * The stack area lives at XBOX_STACK_BASE in Xbox address space.
     * g_esp is the global stack pointer shared by all translated functions.
     */
    g_esp = XBOX_STACK_TOP;
    fprintf(stderr, "  Stack: %u KB at Xbox VA 0x%08X (ESP = 0x%08X)\n",
            XBOX_STACK_SIZE / 1024, XBOX_STACK_BASE, g_esp);

    /* Populate the main thread's fake TIB. Every SPAWN-mode worker thread
     * calls this again for itself from bridge_thread_main() -- see
     * xbox_init_fake_tib() below for why this can no longer live at Xbox VA
     * 0x0 the way it used to. */
    xbox_init_fake_tib();

    /*
     * Contiguous / physical memory window at 0x80000000.
     *
     * MmAllocateContiguousMemory hands back addresses in this window: physical
     * page P is visible at 0x80000000 + P. Titles that pin buffers at fixed
     * physical addresses then use the whole range, so it has to be backed for
     * its full length - Halo pins 3.4 MB at 0x61000 and 22 MB at 0x3A6000, and
     * with only the fake kernel page mapped here a write walked off the end of
     * it a few pages in.
     *
     * Deliberately NOT a view of the 64 MB RAM mapping. On hardware this window
     * aliases physical RAM, but we load the XBE image into the low addresses of
     * that same region, so aliasing would put a title's pinned pools on top of
     * its own code. Separate storage costs an extra mapping and behaves
     * correctly.
     *
     * It IS aliased at 0xF0000000, though. The NV2A sees physical RAM there
     * too, and Xbox D3D locks a tiled surface by handing the CPU
     * 0xF0000000 | physical (sub_001C6280 in Breakdown). Those surfaces are
     * contiguous allocations, so the alias has to reach this storage. It used
     * to be RAM mirror 60 -- low RAM -- so Breakdown's movie frames went to low
     * 0x02232800 instead of their texture at 0x82232800, straight on top of
     * base.pak's heap data, whose entry table then fed a runaway copy that
     * wiped .data. Hence a file mapping, viewed twice.
     *
     * Reserved before the kernel page below, which lives inside it.
     */
    {
        uintptr_t contig_native = XBOX_CONTIG_BASE + g_memory_offset;
        uintptr_t wc_native = XBOX_CONTIG_WC_BASE + g_memory_offset;
        g_contig_mapping = CreateFileMappingA(INVALID_HANDLE_VALUE, NULL,
                                              PAGE_READWRITE, 0,
                                              XBOX_CONTIG_SIZE, NULL);
        if (g_contig_mapping) {
            g_contig_memory = MapViewOfFileEx(g_contig_mapping, FILE_MAP_ALL_ACCESS,
                                              0, 0, XBOX_CONTIG_SIZE,
                                              (LPVOID)contig_native);
            g_contig_wc_view = MapViewOfFileEx(g_contig_mapping, FILE_MAP_ALL_ACCESS,
                                               0, 0, XBOX_CONTIG_SIZE,
                                               (LPVOID)wc_native);
        }
        if (g_contig_memory) {
            int aliased = 0;
            if (g_contig_wc_view) {
                /* Prove the two views share pages before anything relies on it:
                 * a store through the alias must read back through the window.
                 * Page 1 is below every allocation and outside the kernel page. */
                uint32_t *probe = (uint32_t *)((uint8_t *)g_contig_memory + 0x1000);
                uint32_t saved = *probe;
                *(uint32_t *)((uint8_t *)g_contig_wc_view + 0x1000) = 0x5A17C0DEu;
                aliased = (*probe == 0x5A17C0DEu);
                *probe = saved;
            }
            fprintf(stderr, "  Contiguous window: %u MB at Xbox VA 0x%08X, "
                    "write-combined alias at 0x%08X %s\n",
                    XBOX_CONTIG_SIZE / (1024 * 1024), XBOX_CONTIG_BASE,
                    XBOX_CONTIG_WC_BASE,
                    aliased ? "(verified)" :
                    g_contig_wc_view ? "(NOT aliased -- tiled writes will be lost)"
                                     : "(failed to map)");
        } else {
            fprintf(stderr, "  WARNING: contiguous window at 0x%08X failed "
                    "(error %lu); pinned physical allocations will fault\n",
                    XBOX_CONTIG_BASE, GetLastError());
        }
    }

    /*
     * NV2A hardware register aperture at 0xFD000000 (16 MB).
     *
     * The GPU's registers are memory-mapped here on real hardware. A title
     * that only calls D3D never notices, but the D3D8 library is linked into
     * the XBE rather than provided by the kernel, so once execution is inside
     * it the register pokes are just loads and stores in recompiled code.
     * Halo faults reading 0xFD001804 during rasterizer_preinitialize, a few
     * instructions after Direct3DCreate8 returns.
     *
     * Backed as ordinary zeroed RAM. That is enough to get through
     * initialisation, and reads returning zero are the benign answer for the
     * status and capability registers touched here.
     *
     * ponytail: plain memory, no register semantics. A spin loop waiting for
     * a bit to *set* would hang rather than fault -- if that shows up, the fix
     * is to bridge the D3D8 entry point that owns the loop, not to start
     * emulating NV2A. Nothing has needed that yet.
     */
    {
        uintptr_t nv2a_native = XBOX_NV2A_BASE + g_memory_offset;
        g_nv2a_memory = VirtualAlloc(
            (LPVOID)nv2a_native,
            XBOX_NV2A_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        if (g_nv2a_memory) {
            fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA "
                    "0x%08X (zeroed, no register semantics)\n",
                    XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
        } else {
            fprintf(stderr, "  WARNING: NV2A aperture at 0x%08X failed "
                    "(error %lu); D3D register access will fault\n",
                    XBOX_NV2A_BASE, GetLastError());
        }
    }

    /*
     * MCPX device apertures.
     *
     * The NV2A block above is not the only hardware the title touches
     * directly. The southbridge devices live higher up:
     *
     *   0xFE800000  APU (audio processing unit)
     *   0xFEC00000  AC97
     *   0xFED00000  USB0 / USB1
     *   0xFEF00000  NIC
     *
     * Halo faults reading 0xFED00000 during input initialisation -- the XDK's
     * USB code talks to the host controller's registers rather than going
     * through a driver. Back the whole span as plain RAM for the same reason
     * the NV2A aperture is backed: a read of zero is survivable, a fault is
     * not.
     *
     * ponytail: no register semantics anywhere in here. If something spins
     * waiting for a bit to set, extend the NV2A ack thread's table rather than
     * emulating the device.
     */
    {
        uintptr_t mcpx_native = XBOX_MCPX_BASE + g_memory_offset;
        g_mcpx_memory = VirtualAlloc(
            (LPVOID)mcpx_native,
            XBOX_MCPX_SIZE,
            MEM_RESERVE | MEM_COMMIT,
            PAGE_READWRITE
        );
        g_mcpx_regs = g_mcpx_memory;
        if (g_mcpx_memory) {
            fprintf(stderr, "  MCPX device aperture: %u MB at Xbox VA "
                    "0x%08X (APU/AC97/USB/NIC, zeroed)\n",
                    XBOX_MCPX_SIZE / (1024 * 1024), XBOX_MCPX_BASE);
        } else {
            fprintf(stderr, "  WARNING: MCPX aperture at 0x%08X failed "
                    "(error %lu); USB/audio register access will fault\n",
                    XBOX_MCPX_BASE, GetLastError());
        }
    }

    if (g_nv2a_memory) {
        xbox_Nv2aAckStart();
    }

    g_tick_stop = 0;
    g_tick_thread = CreateThread(NULL, 0, tick_thread, NULL, 0, NULL);
    if (!g_tick_thread)
        fprintf(stderr, "  WARNING: KeTickCount thread failed (error %lu); "
                "the tick count will not advance\n", GetLastError());

    /*
     * Allocate a page at Xbox kernel address space (0x80010000).
     *
     * RenderWare's Xbox driver code (xbcache.c) reads MEM32(0x8001003C)
     * to parse the Xbox kernel's PE header and find the INIT section for
     * CPU cache line sizing. On PC, we provide a minimal fake PE header
     * with 0 sections so the function gracefully skips the cache init.
     *
     * The actual native address is 0x80010000 + g_memory_offset.
     */
    {
        #define XBOX_KERNEL_BASE 0x80010000u
        #define KERNEL_PAGE_SIZE 4096
        uintptr_t kernel_native = XBOX_KERNEL_BASE + g_memory_offset;
        /* Already committed if the contiguous window above succeeded -
         * 0x80010000 sits inside it - so just use that storage. */
        g_kernel_memory = g_contig_memory
            ? (void *)kernel_native
            : VirtualAlloc((LPVOID)kernel_native, KERNEL_PAGE_SIZE,
                           MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (g_kernel_memory) {
            /* Zero-fill then set e_lfanew = 0x80 (offset to PE header).
             * With the rest zeroed, NumberOfSections = 0 and the INIT
             * section search finds nothing, which is the safe path. */
            memset(g_kernel_memory, 0, KERNEL_PAGE_SIZE);
            *(uint32_t *)((uint8_t *)g_kernel_memory + 0x3C) = 0x80;  /* e_lfanew */
            fprintf(stderr, "  Kernel: fake PE header at Xbox VA 0x%08X (native %p)\n",
                    XBOX_KERNEL_BASE, g_kernel_memory);
        } else {
            fprintf(stderr, "  WARNING: could not map Xbox kernel VA 0x%08X\n",
                    XBOX_KERNEL_BASE);
        }
        #undef XBOX_KERNEL_BASE
        #undef KERNEL_PAGE_SIZE
    }

    /* Initialize the dynamic heap. */
    fprintf(stderr, "  Heap: %u MB at Xbox VA 0x%08X-0x%08X\n",
            (unsigned)((XBOX_HEAP_TOP - XBOX_HEAP_BASE) / (1024 * 1024)),
            XBOX_HEAP_BASE, XBOX_HEAP_TOP);

    /*
     * Map mirror views of the 64 MB region.
     *
     * On retail Xbox, physical RAM wraps at 64 MB due to the 26-bit
     * address bus. Address 0x04070000 reads the same data as 0x00070000.
     * The RenderWare engine's memory walker crosses 64 MB and accesses
     * mirrored data for an extended walk covering 256+ MB of virtual
     * addresses. Game init code also writes large data structures past
     * 64 MB that on real hardware wrap into physical RAM.
     *
     * We map additional views of the SAME file mapping section at 64 MB
     * intervals. All views alias the same physical pages, so reads and
     * writes at any mirror address correctly access the base data.
     */
    {
        int mirrors_ok = 0, mirrors_skipped = 0;
        for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
            uintptr_t mirror_base = (uintptr_t)g_memory_base +
                                    (uintptr_t)(m + 1) * g_memory_size;
            uint64_t mirror_va = (uint64_t)XBOX_MAP_START +
                                 (uint64_t)(m + 1) * g_memory_size;
            /* The write-combined window belongs to contiguous memory (see the
             * contiguous window above), not to a low-RAM mirror. */
            if (g_contig_wc_view &&
                mirror_va < (uint64_t)XBOX_CONTIG_WC_BASE + XBOX_CONTIG_SIZE &&
                mirror_va + g_memory_size > XBOX_CONTIG_WC_BASE) {
                mirrors_skipped++;
                continue;
            }
            g_mirror_views[m] = MapViewOfFileEx(
                g_mapping_handle,
                FILE_MAP_ALL_ACCESS,
                0, 0,
                g_memory_size,
                (LPVOID)mirror_base
            );
            if (g_mirror_views[m]) {
                mirrors_ok++;
            } else {
                fprintf(stderr, "  Mirror %d: FAILED at %p (error %lu)\n",
                        m + 1, (void *)mirror_base, GetLastError());
            }
        }
        fprintf(stderr, "  RAM mirror: %d/%d views mapped (covers %d MB)%s\n",
                mirrors_ok, XBOX_NUM_MIRRORS,
                (int)((mirrors_ok + 1) * g_memory_size / (1024 * 1024)),
                mirrors_skipped ? ", write-combined window left to contiguous memory" : "");
    }

    fprintf(stderr, "xbox_MemoryLayoutInit: complete\n");
    return TRUE;
}

/*
 * Make every RAM mirror read-only, for finding writes that reach low memory
 * through an alias.
 *
 * Xbox RAM is visible at 28 virtual addresses that alias the same pages, so a
 * store to 0x04000004 changes Xbox VA 4 without ever touching VA 4. Both a
 * page-protection watchpoint and a DR0 hardware watchpoint on VA 4 therefore
 * report nothing while the memory demonstrably changes -- which is exactly
 * what happened chasing Halo's fs:[4] corruption.
 *
 * Debug aid, not part of normal startup: a title that legitimately writes
 * through a mirror will fault here too, and the fault address names the alias
 * and the code.
 */
void xbox_ProtectMirrorsForDebug(void)
{
    int n = 0;
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        DWORD old;
        if (g_mirror_views[m] &&
            VirtualProtect(g_mirror_views[m], g_memory_size,
                           PAGE_READONLY, &old)) {
            n++;
        }
    }
    fprintf(stderr, "  Mirrors: %d/%d made read-only (debug)\n",
            n, XBOX_NUM_MIRRORS);
}

BOOL xbox_Nv2aEnableTrapping(void)
{
    DWORD old_protect = 0;

    if (!g_nv2a_memory) {
        fprintf(stderr, "  NV2A: no aperture to trap\n");
        return FALSE;
    }

    /* Stop the ack thread first -- see xbox_Nv2aAckStop(). */
    xbox_Nv2aAckStop();

    if (!VirtualProtect(g_nv2a_memory, XBOX_NV2A_SIZE,
                        PAGE_NOACCESS, &old_protect)) {
        fprintf(stderr, "  NV2A: failed to trap aperture (error %lu); "
                "falling back to plain RAM with no ack thread\n",
                GetLastError());
        return FALSE;
    }

    fprintf(stderr, "  NV2A register aperture: %u MB at Xbox VA 0x%08X now "
            "TRAPPING (routed to GPU emulation)\n",
            XBOX_NV2A_SIZE / (1024 * 1024), XBOX_NV2A_BASE);
    return TRUE;
}

/*
 * Trap the APU register window so accesses route to the xemu-derived MCPX APU
 * model in src/apu/ instead of reading and writing zeroed RAM.
 *
 * Only the first 512 KB of the 8 MB MCPX aperture moves. Everything above it
 * -- AC97, USB, NIC -- keeps the plain-RAM treatment the aperture comment in
 * xbox_MemoryLayoutInit() describes, because nothing models those and a read
 * of zero there is survivable where a fault is not.
 *
 * PAGE_NOACCESS rather than the NV2A-adjacent alternative of trapping writes
 * only: this model has to serve READS as well. The whole reason the aperture
 * is being trapped is a guest busy-wait that polls for a completion value, and
 * a poll that keeps reading back stale RAM never terminates no matter how
 * faithfully the writes are handled.
 */
BOOL xbox_ApuEnableTrapping(void)
{
    DWORD old_protect = 0;

    if (!g_mcpx_regs) {
        fprintf(stderr, "  APU: no MCPX aperture to trap\n");
        return FALSE;
    }

    xbox_Nv2aAckStop();

    if (!VirtualProtect(g_mcpx_regs, XBOX_APU_SIZE,
                        PAGE_NOACCESS, &old_protect)) {
        fprintf(stderr, "  APU: failed to trap register window (error %lu); "
                "falling back to plain RAM\n", GetLastError());
        return FALSE;
    }

    fprintf(stderr, "  APU register window: %u KB at Xbox VA 0x%08X now "
            "TRAPPING (routed to MCPX APU emulation)\n",
            XBOX_APU_SIZE / 1024, XBOX_MCPX_BASE);
    return TRUE;
}

void xbox_MemoryLayoutShutdown(void)
{
    if (g_kernel_memory) {
        /* Only a page of its own when the contiguous window failed; otherwise
         * it is storage inside that window's view, released with it below. */
        if (!g_contig_memory)
            VirtualFree(g_kernel_memory, 0, MEM_RELEASE);
        g_kernel_memory = NULL;
    }
    if (g_contig_wc_view) {
        UnmapViewOfFile(g_contig_wc_view);
        g_contig_wc_view = NULL;
    }
    if (g_contig_memory) {
        UnmapViewOfFile(g_contig_memory);
        g_contig_memory = NULL;
    }
    if (g_contig_mapping) {
        CloseHandle(g_contig_mapping);
        g_contig_mapping = NULL;
    }
    if (g_nv2a_ack_thread) {
        InterlockedExchange(&g_nv2a_ack_stop, 1);
        WaitForSingleObject(g_nv2a_ack_thread, 1000);
        CloseHandle(g_nv2a_ack_thread);
        g_nv2a_ack_thread = NULL;
    }
    if (g_tick_thread) {
        InterlockedExchange(&g_tick_stop, 1);
        WaitForSingleObject(g_tick_thread, 1000);
        CloseHandle(g_tick_thread);
        g_tick_thread = NULL;
    }
    if (g_nv2a_memory) {
        VirtualFree(g_nv2a_memory, 0, MEM_RELEASE);
        g_nv2a_memory = NULL;
    }
    /* Unmap mirror views first */
    for (int m = 0; m < XBOX_NUM_MIRRORS; m++) {
        if (g_mirror_views[m]) {
            UnmapViewOfFile(g_mirror_views[m]);
            g_mirror_views[m] = NULL;
        }
    }
    /* Unmap base view */
    if (g_memory_base) {
        UnmapViewOfFile(g_memory_base);
        g_memory_base = NULL;
        g_memory_size = 0;
    }
    /* Close file mapping handle */
    if (g_mapping_handle) {
        CloseHandle(g_mapping_handle);
        g_mapping_handle = NULL;
    }
    fprintf(stderr, "xbox_MemoryLayoutShutdown: released\n");
}

BOOL xbox_IsXboxAddress(uintptr_t address)
{
    return (address >= XBOX_BASE_ADDRESS &&
            address < XBOX_BASE_ADDRESS + g_memory_size);
}

void *xbox_GetMemoryBase(void)
{
    return g_memory_base;
}

ptrdiff_t xbox_GetMemoryOffset(void)
{
    return g_memory_offset;
}

/* ── Dynamic heap allocator ────────────────────────────────
 *
 * Simple bump allocator for MmAllocateContiguousMemory and similar.
 * Returns Xbox VAs within the mapped region so MEM32() works correctly.
 * No free support (bump-only for now).
 */
static uint32_t g_heap_next = XBOX_HEAP_BASE;

static int g_heap_alloc_count = 0;

/* Block table backing xbox_HeapFree. A bump pointer alone never reclaims,
 * which is fine for a title that allocates once and fatal for a debug build
 * that churns. Flat array rather than an intrusive list: allocations come back
 * in bump order, so index order is address order and coalescing is a
 * neighbour check. */
#define XBOX_HEAP_MAX_BLOCKS 65536
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_heap_blocks[XBOX_HEAP_MAX_BLOCKS];
static int g_heap_block_count = 0;

/*
 * Simulated stacks for spawned threads.
 *
 * The main thread owns the top of the XBOX_STACK region and grows down; every
 * other guest stack comes out of the worker-slice table at the bottom (see
 * XBOX_WORKER_STACK_* in xbox_memory_layout.h). A spawned game thread gets two
 * adjacent slices, 512 KB. Xbox VAs, not host memory: recompiled code addresses
 * its stack through MEM32() like any other Xbox pointer.
 *
 * This used to be a separate bump allocator over the same bottom of the region.
 * The interrupt-delivery threads take worker slices, so both were live at once
 * and handed out the same memory: in Breakdown the fourth interrupt thread ran
 * its service routine at 60 Hz on the pak loader thread's stack (both at top
 * 0x0087FFF0), zeroing the loader's job-priority limit, so it skipped every job
 * and base.pak never finished loading.
 */
uint32_t xbox_AllocThreadStack(void)
{
    int slot = xbox_worker_stack_alloc_span(2);
    if (slot < 0) {
        return 0;
    }
    /* Top of the upper slice, 16-byte aligned, growing down across both. */
    return XBOX_WORKER_STACK_TOP(slot + 1);
}

/* Give back the two slices xbox_AllocThreadStack claimed for stack_top. The
 * slices were never freed before: Breakdown starts a short-lived loader thread
 * on every area load, and after about a dozen the pool ran dry, the next
 * worker ran inline on the loading thread and loading hung. */
void xbox_FreeThreadStack(uint32_t stack_top)
{
    if (stack_top < XBOX_WORKER_STACK_BASE || stack_top >= XBOX_WORKER_STACK_END)
        return;
    int upper = (int)((stack_top + 16 - XBOX_WORKER_STACK_BASE) / XBOX_WORKER_STACK_SIZE) - 1;
    xbox_worker_stack_free(upper);
    xbox_worker_stack_free(upper - 1);
}

uint32_t xbox_HeapAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    if (alignment < 4) alignment = 4;

    /* Enforce minimum allocation size.
     * The Xbox D3D8 code sometimes computes resource sizes from GPU
     * capabilities that return 0 (since we don't have real NV2A hardware),
     * resulting in zero-size allocations. With a bump allocator, these all
     * return the same address, causing overlapping structures. Enforce a
     * minimum of 4096 bytes so each allocation gets its own memory. */
    if (size < 16) size = 16;

    /* Reuse a freed block first. Without this the heap only ever grows: Halo's
     * debug build allocates and releases heavily through init, exhausted all
     * 48 MB in 4,726 allocations, and its second D3D CreateDevice then failed
     * with E_OUTOFMEMORY -- which the title reports by clearing
     * global_d3d_device, so the rasterizer asserts and startup stops. */
    for (int i = 0; i < g_heap_block_count; i++) {
        if (!g_heap_blocks[i].free || g_heap_blocks[i].size < size) {
            continue;
        }
        if (g_heap_blocks[i].addr & (alignment - 1)) {
            continue;   /* wrong alignment for this request */
        }
        g_heap_blocks[i].free = 0;
        result = g_heap_blocks[i].addr;
        memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
        return result;
    }

    /* Align the next pointer */
    result = (g_heap_next + alignment - 1) & ~(alignment - 1);

    /* `result + size` is 32-bit and WRAPS, so the obvious form of this check
     * (result + size > XBOX_HEAP_TOP) passes for a wild size and lets the
     * memset below run off the end of the mapping. Breakdown hit exactly
     * that: a D3D caps query whose result was never written (its indirect
     * jump-table arm failed to resolve, so the output variable kept garbage)
     * produced size = 0xFFFFE09F; result + size wrapped to ~0x019DE09F,
     * sailed under the heap top, and the zero-fill walked ~4 GB past the
     * mapping into an access violation inside memset -- a crash whose stack
     * pointed here, nowhere near the code that computed the bad size.
     * Subtracting instead keeps everything in range and cannot wrap, so a
     * bogus request now fails loudly as out-of-memory with the size printed.
     * HeroLab, Xbox Recompiler project, task 999ce5ca (2026-09-04). */
    if (result > XBOX_HEAP_TOP || size > XBOX_HEAP_TOP - result) {
        fprintf(stderr, "xbox_HeapAlloc: out of memory (requested %u, used %u/%u)\n",
                size, g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        /* Who ate the heap? Group live blocks by size -- an exhausted heap is
         * nearly always one request size repeated, and the count names it. */
        {
            static int dumped = 0;
            static struct { uint32_t size; int n; } hist[256];
            if (!dumped) {
                int used = 0;
                dumped = 1;
                for (int i = 0; i < g_heap_block_count; i++) {
                    int j = 0;
                    if (g_heap_blocks[i].free || !g_heap_blocks[i].size) continue;
                    while (j < used && hist[j].size != g_heap_blocks[i].size) j++;
                    if (j == used) {
                        if (used == 256) continue;   /* ponytail: 256 distinct sizes is plenty */
                        hist[used].size = g_heap_blocks[i].size;
                        hist[used++].n = 0;
                    }
                    hist[j].n++;
                }
                for (int j = 0; j < used; j++) {
                    if ((uint64_t)hist[j].n * hist[j].size < 1024 * 1024) continue;
                    fprintf(stderr, "  [HEAP] %d live blocks of %u bytes (%u KB)\n",
                            hist[j].n, hist[j].size,
                            (unsigned)((uint64_t)hist[j].n * hist[j].size / 1024));
                }
                fflush(stderr);
            }
        }
        return 0;
    }

    g_heap_next = result + size;

    /* Zero-fill the allocated block (Xbox memory is always zeroed) */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_heap_block_count < XBOX_HEAP_MAX_BLOCKS) {
        g_heap_blocks[g_heap_block_count].addr = result;
        g_heap_blocks[g_heap_block_count].size = size;
        g_heap_blocks[g_heap_block_count].free = 0;
        g_heap_block_count++;
    }

    g_heap_alloc_count++;
    /* Rate-limited: a debug title makes thousands of these and the log is a
     * diagnostic, not a transaction record. */
    if (g_heap_alloc_count <= 32 || (g_heap_alloc_count % 512) == 0) {
        fprintf(stderr, "  [HEAP] #%d: size=%u align=%u → 0x%08X..0x%08X (used %u/%u)\n",
                g_heap_alloc_count, size, alignment, result, result + size,
                g_heap_next - XBOX_HEAP_BASE,
                (unsigned)(XBOX_HEAP_TOP - XBOX_HEAP_BASE));
        fflush(stderr);
    }

    return result;
}

void xbox_HeapFree(uint32_t xbox_va)
{
    static int frees = 0, matched = 0;

    if (!xbox_va) {
        return;
    }
    frees++;
    if (frees <= 8) {
        fprintf(stderr, "  [HEAP] free #%d va=0x%08X blocks=%d\n",
                frees, xbox_va, g_heap_block_count);
        fflush(stderr);
    }
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr != xbox_va || g_heap_blocks[i].free) {
            continue;
        }
        g_heap_blocks[i].free = 1;
        if (++matched % 512 == 0) {
            fprintf(stderr, "  [HEAP] frees=%d matched=%d blocks=%d\n",
                    frees, matched, g_heap_block_count);
            fflush(stderr);
        }

        /* Coalesce with neighbours. Blocks are recorded in bump order, so
         * index order is address order and adjacency is a simple end==start
         * test. Keeps large contiguous requests satisfiable after a lot of
         * small churn. */
        if (i + 1 < g_heap_block_count && g_heap_blocks[i + 1].free &&
            g_heap_blocks[i].addr + g_heap_blocks[i].size == g_heap_blocks[i + 1].addr) {
            g_heap_blocks[i].size += g_heap_blocks[i + 1].size;
            g_heap_blocks[i + 1].size = 0;
            g_heap_blocks[i + 1].addr = 0;
        }
        if (i > 0 && g_heap_blocks[i - 1].free &&
            g_heap_blocks[i - 1].addr + g_heap_blocks[i - 1].size == g_heap_blocks[i].addr) {
            g_heap_blocks[i - 1].size += g_heap_blocks[i].size;
            g_heap_blocks[i].size = 0;
            g_heap_blocks[i].addr = 0;
        }
        return;
    }
}

/* ================================================================
 * Contiguous (physical) memory window
 * ================================================================
 *
 * MmAllocateContiguousMemory hands out physically contiguous pages. On
 * hardware those come from the same 64 MB the title's own allocator draws on,
 * but from the TOP down, while the title's heap grows up from the bottom --
 * which is how a retail title fits both into 64 MB at all.
 *
 * These used to be satisfied from xbox_HeapAlloc, on the reasoning that the
 * result had to be somewhere MEM32() works. That is true but expensive: on
 * Breakdown it put ~39 MB of framebuffers and audio pools into the 48.5 MB our
 * layout leaves above XBOX_HEAP_BASE, and the title's next arena request then
 * failed -- taking the CRT's out-of-memory path down with it (HeroLab, Xbox
 * Recompiler, task 999ce5ca). The dedicated window at XBOX_CONTIG_BASE is
 * backed for its full length and MEM32() works there just as well, so serve
 * them from it and leave the heap to the title.
 *
 * Top-down for two reasons: it matches the hardware, and it keeps the bump
 * pointer away from the bottom of the window, where the fake kernel PE page
 * (0x80010000) and the pinned-physical addresses honoured by
 * bridge_MmAllocateContiguousMemoryEx both live. The floor below is the
 * boundary between the two; a pinned request above it would collide, but
 * pinning is how a title asks for a LOW physical address (XPhysicalAlloc
 * passes the address it wants), so in practice the two never meet.
 */
#define XBOX_CONTIG_FLOOR   (XBOX_CONTIG_BASE + 1024u * 1024u)
#define XBOX_CONTIG_TOP     (XBOX_CONTIG_BASE + XBOX_CONTIG_SIZE)

static uint32_t g_contig_next = XBOX_CONTIG_TOP;
static int g_contig_alloc_count = 0;

/* Same flat table as the heap's, for the same reason -- but allocations come
 * back in DESCENDING address order here, so block i+1 is the neighbour BELOW
 * block i and the coalescing tests are mirrored. */
#define XBOX_CONTIG_MAX_BLOCKS 4096
static struct { uint32_t addr; uint32_t size; uint8_t free; }
    g_contig_blocks[XBOX_CONTIG_MAX_BLOCKS];
static int g_contig_block_count = 0;

int xbox_IsContigAddress(uint32_t xbox_va)
{
    return xbox_va >= XBOX_CONTIG_BASE && xbox_va < XBOX_CONTIG_TOP;
}

uint32_t xbox_ContigAlloc(uint32_t size, uint32_t alignment)
{
    uint32_t result;

    /* Contiguous memory is page memory; a caller asking for less is asking for
     * something the hardware would not have given it either. */
    if (alignment < 4096) alignment = 4096;
    if (size < 16) size = 16;

    /* If the window never mapped, the title still needs memory from somewhere
     * and the heap is the only other backed region. Warned about at init. */
    if (!g_contig_memory) {
        return xbox_HeapAlloc(size, alignment);
    }

    for (int i = 0; i < g_contig_block_count; i++) {
        if (!g_contig_blocks[i].free || g_contig_blocks[i].size < size) {
            continue;
        }
        if (g_contig_blocks[i].addr & (alignment - 1)) {
            continue;   /* wrong alignment for this request */
        }
        g_contig_blocks[i].free = 0;
        result = g_contig_blocks[i].addr;
        memset((void *)((uintptr_t)result + g_memory_offset), 0, size);
        return result;
    }

    /* Growing down, so the bounds check is a subtraction and cannot wrap the
     * way `base + size` does -- the same trap xbox_HeapAlloc documents above.
     * Test before subtracting, then re-test after aligning down, because the
     * alignment can push the result below the floor on its own. */
    if (size > g_contig_next - XBOX_CONTIG_FLOOR) {
        fprintf(stderr, "xbox_ContigAlloc: out of contiguous memory "
                "(requested %u, %u free of %u)\n",
                size, g_contig_next - XBOX_CONTIG_FLOOR,
                (unsigned)(XBOX_CONTIG_TOP - XBOX_CONTIG_FLOOR));
        return 0;
    }
    result = (g_contig_next - size) & ~(alignment - 1);
    if (result < XBOX_CONTIG_FLOOR) {
        fprintf(stderr, "xbox_ContigAlloc: out of contiguous memory "
                "(requested %u align %u, %u free of %u)\n",
                size, alignment, g_contig_next - XBOX_CONTIG_FLOOR,
                (unsigned)(XBOX_CONTIG_TOP - XBOX_CONTIG_FLOOR));
        return 0;
    }
    g_contig_next = result;

    /* The console hands out zeroed pages here and titles rely on it. */
    memset((void *)((uintptr_t)result + g_memory_offset), 0, size);

    if (g_contig_block_count < XBOX_CONTIG_MAX_BLOCKS) {
        g_contig_blocks[g_contig_block_count].addr = result;
        g_contig_blocks[g_contig_block_count].size = size;
        g_contig_blocks[g_contig_block_count].free = 0;
        g_contig_block_count++;
    }

    g_contig_alloc_count++;
    if (g_contig_alloc_count <= 32 || (g_contig_alloc_count % 512) == 0) {
        fprintf(stderr, "  [CONTIG] #%d: size=%u align=%u → 0x%08X..0x%08X "
                "(used %u/%u)\n",
                g_contig_alloc_count, size, alignment, result, result + size,
                XBOX_CONTIG_TOP - g_contig_next,
                (unsigned)(XBOX_CONTIG_TOP - XBOX_CONTIG_FLOOR));
        fflush(stderr);
    }

    return result;
}

void xbox_ContigFree(uint32_t xbox_va)
{
    if (!xbox_va) {
        return;
    }
    for (int i = 0; i < g_contig_block_count; i++) {
        if (g_contig_blocks[i].addr != xbox_va || g_contig_blocks[i].free) {
            continue;
        }
        g_contig_blocks[i].free = 1;

        /* Mirrored from xbox_HeapFree: index order is descending address
         * order, so blocks[i+1] sits immediately BELOW blocks[i]. */
        if (i + 1 < g_contig_block_count && g_contig_blocks[i + 1].free &&
            g_contig_blocks[i + 1].addr + g_contig_blocks[i + 1].size ==
                g_contig_blocks[i].addr) {
            g_contig_blocks[i + 1].size += g_contig_blocks[i].size;
            g_contig_blocks[i].size = 0;
            g_contig_blocks[i].addr = 0;
            return;
        }
        if (i > 0 && g_contig_blocks[i - 1].free &&
            g_contig_blocks[i].addr + g_contig_blocks[i].size ==
                g_contig_blocks[i - 1].addr) {
            g_contig_blocks[i].size += g_contig_blocks[i - 1].size;
            g_contig_blocks[i - 1].size = 0;
            g_contig_blocks[i - 1].addr = 0;
        }
        return;
    }
}

uint32_t xbox_AllocationSize(uint32_t xbox_va)
{
    if (!xbox_va) {
        return 0;
    }
    /* Contiguous memory is handed out in whole pages, and every block starts
     * on a page boundary below the one before it, so the rounded size is
     * both what the console reports and still inside this block. */
    for (int i = 0; i < g_contig_block_count; i++) {
        if (g_contig_blocks[i].addr == xbox_va && !g_contig_blocks[i].free) {
            return (g_contig_blocks[i].size + 4095u) & ~4095u;
        }
    }
    /* Heap blocks are bump-allocated at 16-byte alignment: rounding would run
     * into the next block, so report exactly what was handed out. */
    for (int i = 0; i < g_heap_block_count; i++) {
        if (g_heap_blocks[i].addr == xbox_va && !g_heap_blocks[i].free) {
            return g_heap_blocks[i].size;
        }
    }
    return 0;
}

HANDLE xbox_GetMappingHandle(void)
{
    return g_mapping_handle;
}
