// tiny386 core: i386.c (see tab5_config.h)
#include "tab5_config.h"
#pragma GCC optimize("O3")

// the translator to RISC-V (t386_jit.h): its code cache in PSRAM, which this chip revision can execute. It takes what
// PSRAM has free when it starts (after the PC and its pictures) but 1.5 MB, for what comes after (WiFi's packets,
// uploads, disks): a code cache of 3 to 8 MB.
#define T386_JIT
#define T386_D32_EXTERN   // (DOS/32A's image: t386_d32_data.c has it, in flash)
#define T386_JIT_CACHE_SIZE (3 << 20)
#define T386_JIT_CACHE_MAX (8 << 20)
#define T386_JIT_ROOM() t386_jit_room()
#define T386_JIT_PAGEMAP(fill) t386_jit_pagemap(fill)
// the fast path's pre-decoded blocks (t386_fast_pd.h): only while the translator is off, in its code cache (PSRAM
// has little room left: WiFi's packets, uploads)
#define T386_PD_ARENA 0
#define T386_PD_ALLOC(n) heap_caps_calloc(1, (n), MALLOC_CAP_SPIRAM)
#include <stdio.h>
#include "esp_heap_caps.h"
#include "esp_cache.h"
#include "esp_cpu.h"
#include "esp_mmu_map.h"
#include "hal/mmu_hal.h"
#include "hal/mmu_ll.h"
static void* t386_jit_alloc(size_t n) { return heap_caps_aligned_calloc(128, 1, n, MALLOC_CAP_SPIRAM); }
// (experiment, serial "hot N": tables of the translator in internal RAM, which needs no second-level cache, when
// Wi-Fi leaves it free; bit 2 the indirect jump cache, bit 4 the block hash and the pages' block lists)
int t386_hot;
// The indirect jump cache (128 KB) in internal RAM while Wi-Fi has not been started (tab5_386.ino sets
// t386_ijc_internal at the start; Wi-Fi's driver takes 130 to 160 KB of internal RAM once it starts, and without
// it 187 KB is free): a big protected-mode system runs 10 to 14% more instructions in the same time.
// 40 KB is left for the others (USB devices, the card's DMA). t386_ijc_to_psram moves it out when Wi-Fi is asked for.
int t386_ijc_internal;
static bool t386_ijc_is_internal;
static void* t386_jit_alloc_hot(int bit, size_t n)
{
	const size_t free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL), largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
	const bool ijc = bit == 2 && t386_ijc_internal && !(t386_hot & 2048) &&
			 largest >= n + 4096 && free >= n + (40 << 10);
	void *p = (t386_hot & bit) || ijc ? heap_caps_aligned_calloc(128, 1, n, MALLOC_CAP_INTERNAL) : NULL;
	if (bit == 2) t386_ijc_is_internal = p != NULL;
	// (static data grown by a kilobyte has cost this silently before: said aloud here, where the memory is asked
	// for (jit_init, at the translator's first step: after all that setup() allocates), and in the serial "hot")
	if (bit == 2 && !p && t386_ijc_internal && !(t386_hot & 2048))
		fprintf(stderr, "WARNING: Wi-Fi is off but the translator's jump cache is in PSRAM: too little internal RAM in one piece (%u free, largest block %u, %u wanted)\n",
			(unsigned)free, (unsigned)largest, (unsigned)n);
	return p ? p : t386_jit_alloc(n);
}
#define T386_JIT_ALLOC_HOT(bit, n) t386_jit_alloc_hot(bit, n)
static size_t t386_jit_room(void)
{
  const size_t free = heap_caps_get_free_size(MALLOC_CAP_SPIRAM), keep = (t386_hot & 256) ? 1 << 19 : 3 << 19;   // (serial "hot")
  return free > keep ? free - keep : 0;
}
// The part of the picture's buffer that only modes larger than 720 x 480 use (tab5_386.ino sets the piece and draws
// from core 0) is the translator's while no such mode is on: its links' table (t386_jit.h, T386_JIT_BORROW; core 1).
// t386_lend_state: 0 nobody's, 1 the translator's, 2 the picture's; taken from 0 by compare and swap, set back to 0
// by the one that has it. t386_lend_want: the picture needs it, the translator gives it back between two steps.
uint8_t *t386_lend_mem;
size_t t386_lend_size;
int t386_lend_state;
volatile int t386_lend_want;
static void *t386_jit_borrow(size_t *n)
{
	int nobody = 0;
	if (!t386_lend_mem || !__atomic_compare_exchange_n(&t386_lend_state, &nobody, 1, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST))
		return NULL;
	*n = t386_lend_size;
	return t386_lend_mem;
}
static void t386_jit_borrow_back(void)
{
	t386_lend_want = 0;
	__atomic_store_n(&t386_lend_state, 0, __ATOMIC_SEQ_CST);
}
#define T386_JIT_BORROW(n) t386_jit_borrow(n)
#define T386_JIT_BORROW_WANTED() t386_lend_want
#define T386_JIT_BORROW_BACK() t386_jit_borrow_back()
// The Cirrus blitter's large plain copies in the background (t386_cirrus.h, cl_dma_try): the AXI DMA's async memcpy,
// PSRAM to PSRAM. It writes the source's cache lines back itself and drops the destination's before it starts;
// t386_cl_dma_end drops them again once it has ended (the CPU, or the picture's renderer on core 0, may have read
// some meanwhile; the L1 data cache is the two cores' one). The driver is set up on the first copy, on core 1: its
// interrupt there, which only says the copy has ended.
#include "esp_async_memcpy.h"
static async_memcpy_handle_t t386_mcp;
static volatile int t386_mcp_done = 1;
static bool t386_mcp_failed;
static bool t386_mcp_cb(async_memcpy_handle_t h, async_memcpy_event_t* e, void* arg)
{
	(void) h, (void) e, (void) arg;
	t386_mcp_done = 1;
	return false;
}
bool t386_cl_dma_start(void* dst, const void* src, size_t n)
{
	if (!t386_mcp && !t386_mcp_failed) {
		async_memcpy_config_t c = ASYNC_MEMCPY_DEFAULT_CONFIG();
		c.backlog = 2;
		c.dma_burst_size = 64;
		if (esp_async_memcpy_install_gdma_axi(&c, &t386_mcp) != ESP_OK) t386_mcp = NULL, t386_mcp_failed = true;
	}
	if (!t386_mcp) return false;
	t386_mcp_done = 0;
	if (esp_async_memcpy(t386_mcp, dst, (void*) src, n, t386_mcp_cb, NULL) == ESP_OK) return true;
	t386_mcp_done = 1;
	return false;
}
int t386_cl_dma_done(void) { return t386_mcp_done; }
void t386_cl_dma_end(void* dst, size_t n) { esp_cache_msync(dst, n, ESP_CACHE_MSYNC_FLAG_DIR_M2C); }
uint32_t t386_cl_dma_align(void) { return 128; }   // (PSRAM's cache line: the destination's lines are dropped whole)

// The pagemap (a byte per 4 KB page of the 4 GB address space: 1 MB of addresses) in 128 KB of PSRAM. The MMU maps
// PSRAM in 64 KB pages: the first of the range (pages up to 256 MB, where RAM is) onto a page of its own, the 15 others
// all onto one page that holds fill, which nothing writes. (Both pages from the heap, kept, their heap addresses no
// longer used: their lines written back and dropped from the caches first, so none is written back over them later.)
static uint8_t* t386_jit_pagemap(uint8_t fill)
{
  const size_t PG = 0x10000;
  uint8_t* own = (uint8_t*)heap_caps_aligned_alloc(PG, PG, MALLOC_CAP_SPIRAM);
  uint8_t* same = (uint8_t*)heap_caps_aligned_alloc(PG, PG, MALLOC_CAP_SPIRAM);
  esp_paddr_t p_own, p_same;
  mmu_target_t target;
  void* map = NULL;
  if (!own || !same || esp_mmu_vaddr_to_paddr(own, &p_own, &target) != ESP_OK ||
      esp_mmu_vaddr_to_paddr(same, &p_same, &target) != ESP_OK || target != MMU_TARGET_PSRAM0 || (p_own | p_same) % PG ||
      // a 1 MB range of addresses for it (mapped onto the start of PSRAM, then each page where it belongs)
      esp_mmu_map(0, 16 * PG, MMU_TARGET_PSRAM0, MMU_MEM_CAP_READ | MMU_MEM_CAP_WRITE | MMU_MEM_CAP_8BIT | MMU_MEM_CAP_32BIT,
                  ESP_MMU_MMAP_FLAG_PADDR_SHARED, &map) != ESP_OK) {
    heap_caps_free(own);
    heap_caps_free(same);
    return NULL;
  }
  esp_cache_msync(own, PG, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
  esp_cache_msync(same, PG, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
  uint32_t len;
  for (int i = 0; i < 16; i++)
    mmu_hal_map_region(MMU_LL_PSRAM_MMU_ID, MMU_TARGET_PSRAM0, (uint32_t)map + i * PG, i ? p_same : p_own, PG, &len);
  esp_cache_msync(map, 16 * PG, ESP_CACHE_MSYNC_FLAG_DIR_M2C);   // (nothing of the start of PSRAM kept for it)
  uint8_t* p = (uint8_t*)map;
  memset(p + PG, fill, PG);
  esp_cache_msync(p + PG, PG, ESP_CACHE_MSYNC_FLAG_DIR_C2M | ESP_CACHE_MSYNC_FLAG_INVALIDATE);
  for (int i = 2; i < 16; i++)   // (a check: the other 14 pages show it)
    if (p[i * PG] != fill || p[i * PG + PG - 1] != fill) abort();
  return p;
}
uint32_t t386_sync_calls, t386_sync_cycles;   // (serial "S")
// New code, written through the L1 data cache, for the instruction fetch: the L1 data cache's lines written back to
// the L2 cache (which both share), then the L1 instruction caches' lines dropped. (esp_cache_msync on PSRAM also wrote
// L2 back to PSRAM and dropped the lines from L1 data and L2: ~4000 cycles a call, and the new code fetched from PSRAM
// again.) Under esp_cache_msync's own lock: core 0's cache operations use the same controller. The stores are done
// first (fence: none left in the store buffer when the cache controller writes the lines back), and the core's own
// fetch forgets what it fetched before (fence.i).
// Each operation is done twice, as ESP-IDF's own version of the ROM's write-back routine does
// (esp_rom_cache_writeback_esp32p4*.c); this build links the ROM's. With one pass, the instruction fetch now and then
// ran a block as first emitted, before its jumps were patched: a branch to its own stub still pointing at itself
// was caught with a debugger, while memory held it patched.
#include "soc/cache_reg.h"
#include "esp32p4/rom/cache.h"
#include "esp_private/esp_cache_private.h"
static void t386_cache_op(uint32_t map, uint32_t op, uintptr_t a, uint32_t n) {
  REG_WRITE(CACHE_SYNC_MAP_REG, map);
  REG_WRITE(CACHE_SYNC_ADDR_REG, a);
  REG_WRITE(CACHE_SYNC_SIZE_REG, n);
  for (int i = 0; i < 2; i++) {
    REG_WRITE(CACHE_SYNC_CTRL_REG, op);
    while (!REG_GET_BIT(CACHE_SYNC_CTRL_REG, CACHE_SYNC_DONE)) {}
  }
}
static void t386_jit_sync(void* p, size_t n) {
  const uint32_t c0 = esp_cpu_get_cycle_count();
  uintptr_t a = (uintptr_t)p & ~(uintptr_t)127, e = ((uintptr_t)p + n + 127) & ~(uintptr_t)127;
  asm volatile("fence rw, rw" ::: "memory");
  esp_cache_sync_ops_enter_critical_section();
  t386_cache_op(CACHE_MAP_L1_DCACHE, CACHE_WRITEBACK_ENA, a, e - a);
  t386_cache_op(CACHE_MAP_L1_ICACHE_MASK, CACHE_INVALIDATE_ENA, a, e - a);
  esp_cache_sync_ops_exit_critical_section();
  asm volatile("fence.i" ::: "memory");
  t386_sync_cycles += esp_cpu_get_cycle_count() - c0;
  t386_sync_calls++;
}
// several ranges at once, in one critical section and with one fence.i (t386_jit.h, jit_sync_flush)
#define T386_JIT_SYNC_MANY
static void t386_jit_sync_many(void* const* p, const size_t* n, int count) {
  const uint32_t c0 = esp_cpu_get_cycle_count();
  asm volatile("fence rw, rw" ::: "memory");
  esp_cache_sync_ops_enter_critical_section();
  for (int i = 0; i < count; i++) {
    uintptr_t a = (uintptr_t)p[i] & ~(uintptr_t)127, e = ((uintptr_t)p[i] + n[i] + 127) & ~(uintptr_t)127;
    t386_cache_op(CACHE_MAP_L1_DCACHE, CACHE_WRITEBACK_ENA, a, e - a);
    t386_cache_op(CACHE_MAP_L1_ICACHE_MASK, CACHE_INVALIDATE_ENA, a, e - a);
  }
  esp_cache_sync_ops_exit_critical_section();
  asm volatile("fence.i" ::: "memory");
  t386_sync_cycles += esp_cpu_get_cycle_count() - c0;
  t386_sync_calls++;
}

#include "t386_cpu_wrap.h"
#include "i386.c"
#undef cpui386_step
#undef cpui386_reset
#include "t386_fast.h"

// Tab5 additions with access to the CPU's internals.
#include "esp_memory_utils.h"
void t386_cpu_report(CPUI386* cpu, char* buf, int len) {
  snprintf(buf, len, "cpu state %p %s (%u bytes) | tlb %p %s", cpu, esp_ptr_external_ram(cpu) ? "PSRAM" : "internal",
           (unsigned)sizeof(*cpu), cpu->tlb.tab, esp_ptr_external_ram(cpu->tlb.tab) ? "PSRAM" : "internal");
}

// The hardware interrupts taken and the INT instructions run since the last call, the most first (serial "cpu")
extern unsigned t386_int_hw[256], t386_int_vec[256];
static int t386_top(char* buf, int len, unsigned* count) {
    int n = 0;
    for (int k = 0; k < 8 && n < len - 24; k++) {
        int best = -1;
        for (int v = 0; v < 256; v++)
            if (count[v] && (best < 0 || count[v] > count[best])) best = v;
        if (best < 0) break;
        n += snprintf(buf + n, len - n, " %02x: %u", best, count[best]);
        count[best] = 0;
    }
    memset(count, 0, 256 * sizeof(unsigned));
    return n;
}
void t386_irq_report(char* buf, int len) {
    int n = snprintf(buf, len, "since the last report: irqs by vector");
    n += t386_top(buf + n, len - n, t386_int_hw);
    n += snprintf(buf + n, len - n, " | INT instructions by vector");
    t386_top(buf + n, len - n, t386_int_vec);
}

// The guest CPU's registers and the code at CS:EIP (serial "cpu"): where a program is, e.g. one that hangs.
// A byte of the guest's memory at a linear address, through its page tables when paging is on (-1: not mapped)
int t386_lin_peek(CPUI386* cpu, uword lin) {
    uword phys = lin;
    if (cpu->cr0 & 0x80000000u) {
        const uword pde_at = (cpu->cr3 & ~0xfffu) + (lin >> 22) * 4;
        if (pde_at + 4 > (uword)cpu->phys_mem_size) return -1;
        uword pde, pte;
        memcpy(&pde, cpu->phys_mem + pde_at, 4);
        if (!(pde & 1)) return -1;
        const uword pte_at = (pde & ~0xfffu) + ((lin >> 12) & 0x3ff) * 4;
        if (pte_at + 4 > (uword)cpu->phys_mem_size) return -1;
        memcpy(&pte, cpu->phys_mem + pte_at, 4);
        if (!(pte & 1)) return -1;
        phys = (pte & ~0xfffu) | (lin & 0xfff);
    }
    return phys < (uword)cpu->phys_mem_size ? (u8)cpu->phys_mem[phys] : -1;
}

void t386_cpu_regs(CPUI386* cpu, char* buf, int len) {
    const uword cs_base = cpu->seg[SEG_CS].base, lin = cs_base + cpu->ip;
    int n = snprintf(buf, len,
                     "cs:eip %04x:%08x (lin %08x) ss:esp %04x:%08x ds %04x es %04x | eax %08x ebx %08x ecx %08x edx %08x "
                     "esi %08x edi %08x ebp %08x | flags %08x (IF %d) cr0 %08x cr3 %08x %s%s | code",
                     (unsigned)cpu->seg[SEG_CS].sel, (unsigned)cpu->ip, (unsigned)lin, (unsigned)cpu->seg[SEG_SS].sel,
                     (unsigned)REGi(4), (unsigned)cpu->seg[SEG_DS].sel, (unsigned)cpu->seg[SEG_ES].sel,
                     (unsigned)REGi(0), (unsigned)REGi(3), (unsigned)REGi(1), (unsigned)REGi(2), (unsigned)REGi(6),
                     (unsigned)REGi(7), (unsigned)REGi(5), (unsigned)cpu->flags, !!(cpu->flags & IF), (unsigned)cpu->cr0,
                     (unsigned)cpu->cr3, cpu->halt ? "halted " : "", cpu->intr ? "irq pending" : "");
    for (int i = 0; i < 16 && n < len - 4; ++i) {
        const int b = t386_lin_peek(cpu, lin + i);
        n += b < 0 ? snprintf(buf + n, len - n, " --") : snprintf(buf + n, len - n, " %02x", b);
    }
}

#ifdef T386_JIT
// The indirect jump cache out of internal RAM, for Wi-Fi's driver (net.h, wifi_enable). The caller holds the PC
// between steps (pc_hold). False: no PSRAM for it, it stays (and Wi-Fi will find too little internal RAM).
bool t386_ijc_to_psram(void)
{
	t386_ijc_internal = 0;
	if (!t386_ijc_is_internal) return true;
	void *p = t386_jit_alloc(t386_jit_ijc_bytes());
	if (!p) return false;
	heap_caps_free(t386_jit_ijc_move(p));
	t386_ijc_is_internal = false;
	return true;
}
int t386_ijc_where(void) { return t386_ijc_is_internal; }
#else
bool t386_ijc_to_psram(void) { return true; }
int t386_ijc_where(void) { return 0; }
#endif
