// A translator from x86 code to RISC-V (a JIT), in front of the fast path (t386_fast.h) and tiny386. Included after
// t386_fast.h when T386_JIT is defined; the includer provides the platform part (see "platform" below).
// Built on tiny386's internal definitions (Copyright (c) 2024-2025 Chunhui He, BSD-3-Clause: LICENSES/).
//
// Code runs as blocks: straight runs of x86 instructions (up to a jump or something the translator leaves alone),
// translated once to RISC-V and kept in a code cache, found by their linear address, CS base and mode. Blocks jump
// to each other directly once both exist. Real mode, virtual-8086 mode and protected mode are translated: without
// paging linear addresses are physical, so guest memory is one host array; with paging (JM_PAGED) accesses go through
// the fast path's TLB, and a block stays within one page. For whatever a block can't do, the fast path (and through it
// tiny386) runs the code.
//
// While translated code runs, the x86 registers live in RISC-V registers s1-s8 (callee-saved, so they survive calls
// into C); s0 holds the CPU, s9 guest RAM, s10 a byte per 4 KB page of the guest's physical address space (pagemap:
// 0 RAM; 1, 2 RAM whose writes must be checked because translated code lies there or begins just after it; 0x80
// not RAM, through tiny386's callbacks), s11 the instructions left to run before interrupts are looked at. Flags
// stay lazy as in tiny386 (cpu->cc); the last flag-setting instruction's operands are kept in t3-t5 (and a7) and
// written to cpu->cc only when code outside the block may read them, so CMP + Jcc becomes a compare-and-branch.
// An instruction without a translation of its own is run in place by the fast path (registers stored around it).
//
// Writes to RAM holding translated code invalidate the blocks there: translated code and the fast path check the
// pagemap, tiny386 calls T386_RAM_WRITE (vendor/patches/0005), ISA DMA T386_DMA_WRITE. A block that overwrites
// itself runs to its end first (as a 486's prefetch queue would).

// ---- platform: the includer defines
//   void *t386_jit_alloc(size_t)                 zeroed memory, executable (the code cache) and writable; NULL if none
//   void t386_jit_sync(void *p, size_t n)        make code written at p executable (caches)
//   T386_JIT_CACHE_SIZE                          bytes of code cache
//   size_t T386_JIT_ROOM(void), T386_JIT_CACHE_MAX  (optional) the bytes all of the translator's memory may take when it
//                                                starts: the code cache gets what its tables leave of them, at least
//                                                T386_JIT_CACHE_SIZE and at most T386_JIT_CACHE_MAX
//   u8 *T386_JIT_PAGEMAP(u8 fill)                (optional) the pagemap's 1 MB, its bytes from JIT_MAP_OWN on (pages
//                                                past 256 MB) holding fill and never written; NULL if none

bool t386_jit_enabled = true;   // (serial "jit 0|1" on the Tab5: the fast path alone, for comparing)

// The two biggest functions of the translator compiled for size: on the Tab5 its code runs from flash, and a
// translation spends most of its time waiting for it there (instructions per cycle 0.31). Smaller, they wait less:
// 47.4 -> 42.7 us a block (Linux starting; the whole translator for size, or -O2: 45.6, 44.7).
#if defined(__GNUC__) && !defined(__clang__)
#define JIT_SMALL __attribute__((optimize("Os")))
#else
#define JIT_SMALL
#endif

// ---------------------------------------------------------------------------------------------------------------
// RISC-V instructions

enum {
	X0 = 0, RA = 1, SP = 2, T0 = 5, T1 = 6, T2 = 7, S0 = 8, S1 = 9, A0 = 10, A1 = 11, A2 = 12, A3 = 13, A4 = 14,
	A5 = 15, A6 = 16, A7 = 17, S2 = 18, S3 = 19, S4 = 20, S5 = 21, S6 = 22, S7 = 23, S8 = 24, S9 = 25, S10 = 26,
	S11 = 27, T3 = 28, T4 = 29, T5 = 30, T6 = 31,
};
// x86 EAX ECX EDX EBX ESP EBP ESI EDI
static const u8 jg[8] = { S1, S2, S3, S4, S5, S6, S7, S8 };
#define R_CPU S0
#define R_MEM S9
#define R_MAP S10
#define R_BUDGET S11
// the pending flags (see above): dst, src1, src2, and CF / dst2 where the operation keeps it apart
#define F_DST T3
#define F_SRC1 T4
#define F_SRC2 T5
#define F_CF A7

static u32 *jp_, *jlimit;   // where code is being emitted (read as jp, below), and how far it may go
static bool joverflow;      // the block didn't fit: abandoned

// 16-bit instructions (RV32C), two at a time. An instruction that has a 16-bit form (EC) stays a 32-bit one until
// another such comes; then both are made 16 bits long, and the instructions between them (EN: those that don't
// depend on where they are) move down by two bytes. So the code before and after is still made of whole words:
// every label, return address and data word is where it would be, and all that is counted in words stays right.
// Which instructions may change so: only those nobody has the address of. Reading jp (to make a label, to
// measure) keeps what was emitted before it as it is, and the instruction after it; so does E, for jumps, calls
// and words that are data. Not in stubs and routines (jc_raw), whose callers count their words.
int t386_jit_rvc = 1;         // serial "jit rvc 0": off
int t386_jit_live = 1;        // serial "jit live 0": rewritten operands read through s9 (four instructions, not two)
static bool jc_raw = true;    // none now
static u32 *jc_first;         // an instruction with a 16-bit form (jc_first16), waiting for another: what follows
static u32 jc_first16;        // it can move
static bool jc_hold;          // jp was read: the next instruction stays as it is
static long long jit_stat_pairs;
typedef u16 __attribute__((may_alias)) jc_half;

static inline void E(u32 insn)   // a word that stays where it is
{
	jc_first = NULL;
	jc_hold = false;
	if (jp_ < jlimit) *jp_++ = insn;
	else joverflow = true;
}
static inline void EN(u32 insn)   // an instruction that can move
{
	jc_hold = false;
	if (jp_ < jlimit) *jp_++ = insn;
	else joverflow = true;
}
static void EC(u32 insn, u32 c16)   // an instruction that can move, and its 16-bit form
{
	if (jc_first) {   // (nothing read jp since, nothing else was emitted with E)
		jc_half *const h = (jc_half *) jc_first;
		h[0] = jc_first16;
		memmove(h + 1, h + 2, (size_t) ((u8 *) jp_ - (u8 *) (h + 2)));
		((jc_half *) jp_)[-1] = c16;
		jc_first = NULL;
		jit_stat_pairs++;
		return;
	}
	if (jp_ >= jlimit) { joverflow = true; return; }
	if (!jc_raw && !jc_hold) { jc_first = jp_; jc_first16 = c16; }
	jc_hold = false;
	*jp_++ = insn;
}
static inline u32 **jc_jp(void) { jc_first = NULL; jc_hold = true; return &jp_; }
#define jp (*jc_jp())
#define JC_P(r) ((unsigned) (r) - 8 < 8)   // x8-x15: the registers of the short forms
#define RV_R(f7, rs2, rs1, f3, rd, op) ((u32) (f7) << 25 | (u32) (rs2) << 20 | (u32) (rs1) << 15 | (u32) (f3) << 12 | (u32) (rd) << 7 | (op))
#define RV_I(imm, rs1, f3, rd, op) (((u32) (imm) & 0xfff) << 20 | (u32) (rs1) << 15 | (u32) (f3) << 12 | (u32) (rd) << 7 | (op))
#define RV_S(imm, rs2, rs1, f3) ((((u32) (imm) >> 5) & 0x7f) << 25 | (u32) (rs2) << 20 | (u32) (rs1) << 15 | (u32) (f3) << 12 | ((u32) (imm) & 0x1f) << 7 | 0x23)
static inline u32 rv_b(int off, int rs2, int rs1, int f3)
{
	u32 o = off;
	return ((o >> 12) & 1) << 31 | ((o >> 5) & 0x3f) << 25 | (u32) rs2 << 20 | (u32) rs1 << 15 | (u32) f3 << 12 |
	       ((o >> 1) & 0xf) << 8 | ((o >> 11) & 1) << 7 | 0x63;
}
static inline u32 rv_jal(int off, int rd)
{
	u32 o = off;
	return ((o >> 20) & 1) << 31 | ((o >> 1) & 0x3ff) << 21 | ((o >> 11) & 1) << 20 | ((o >> 12) & 0xff) << 12 |
	       (u32) rd << 7 | 0x6f;
}

static inline int rv_jal_off(u32 insn)   // a JAL's offset
{
	u32 o = ((insn >> 31) & 1) << 20 | ((insn >> 21) & 0x3ff) << 1 | ((insn >> 20) & 1) << 11 | ((insn >> 12) & 0xff) << 12;
	return (s32) (o << 11) >> 11;
}

static inline void e_addi(int rd, int rs, int imm)
{
	const u32 w = RV_I(imm, rs, 0, rd, 0x13);
	if (rd && imm >= -32 && imm < 32 && (rs == rd ? imm != 0 : rs == 0))   // c.addi, c.li
		EC(w, (rs ? 0x0001 : 0x4001) | ((u32) imm >> 5 & 1) << 12 | (u32) rd << 7 | ((u32) imm & 31) << 2);
	else if (rd && rs && !imm) EC(w, 0x8002 | (u32) rd << 7 | (u32) rs << 2);   // c.mv
	else EN(w);
}
static inline void e_slti(int rd, int rs, int imm) { EN(RV_I(imm, rs, 2, rd, 0x13)); }
static inline void e_sltiu(int rd, int rs, int imm) { EN(RV_I(imm, rs, 3, rd, 0x13)); }
static inline void e_xori(int rd, int rs, int imm) { EN(RV_I(imm, rs, 4, rd, 0x13)); }
static inline void e_ori(int rd, int rs, int imm) { EN(RV_I(imm, rs, 6, rd, 0x13)); }
static inline void e_andi(int rd, int rs, int imm)
{
	const u32 w = RV_I(imm, rs, 7, rd, 0x13);
	if (rd == rs && JC_P(rd) && imm >= -32 && imm < 32)
		EC(w, 0x8801 | ((u32) imm >> 5 & 1) << 12 | (u32) (rd - 8) << 7 | ((u32) imm & 31) << 2);
	else EN(w);
}
static inline void e_slli(int rd, int rs, int sh)
{
	const u32 w = RV_I(sh & 31, rs, 1, rd, 0x13);
	if (rd == rs && rd && (sh & 31)) EC(w, 0x0002 | (u32) rd << 7 | (u32) (sh & 31) << 2);
	else EN(w);
}
static inline void e_srli(int rd, int rs, int sh)
{
	const u32 w = RV_I(sh & 31, rs, 5, rd, 0x13);
	if (rd == rs && JC_P(rd) && (sh & 31)) EC(w, 0x8001 | (u32) (rd - 8) << 7 | (u32) (sh & 31) << 2);
	else EN(w);
}
static inline void e_srai(int rd, int rs, int sh)
{
	const u32 w = RV_I(0x400 | (sh & 31), rs, 5, rd, 0x13);
	if (rd == rs && JC_P(rd) && (sh & 31)) EC(w, 0x8401 | (u32) (rd - 8) << 7 | (u32) (sh & 31) << 2);
	else EN(w);
}
static inline void e_add(int rd, int a, int b)
{
	const u32 w = RV_R(0, b, a, 0, rd, 0x33);
	if (!rd) EN(w);
	else if (rd == a && b) EC(w, 0x9002 | (u32) rd << 7 | (u32) b << 2);   // c.add
	else if (rd == b && a) EC(w, 0x9002 | (u32) rd << 7 | (u32) a << 2);
	else if (!a && b) EC(w, 0x8002 | (u32) rd << 7 | (u32) b << 2);        // c.mv
	else if (!b && a) EC(w, 0x8002 | (u32) rd << 7 | (u32) a << 2);
	else EN(w);
}
// (c.sub, c.xor, c.or, c.and)
static inline void e_op2c(u32 w, u32 c, int rd, int a, int b, bool swap)
{
	if (rd == a && JC_P(rd) && JC_P(b)) EC(w, c | (u32) (rd - 8) << 7 | (u32) (b - 8) << 2);
	else if (swap && rd == b && JC_P(rd) && JC_P(a)) EC(w, c | (u32) (rd - 8) << 7 | (u32) (a - 8) << 2);
	else EN(w);
}
static inline void e_sub(int rd, int a, int b) { e_op2c(RV_R(0x20, b, a, 0, rd, 0x33), 0x8c01, rd, a, b, false); }
static inline void e_sll(int rd, int a, int b) { EN(RV_R(0, b, a, 1, rd, 0x33)); }
static inline void e_slt(int rd, int a, int b) { EN(RV_R(0, b, a, 2, rd, 0x33)); }
static inline void e_sltu(int rd, int a, int b) { EN(RV_R(0, b, a, 3, rd, 0x33)); }
static inline void e_xor(int rd, int a, int b) { e_op2c(RV_R(0, b, a, 4, rd, 0x33), 0x8c21, rd, a, b, true); }
static inline void e_srl(int rd, int a, int b) { EN(RV_R(0, b, a, 5, rd, 0x33)); }
static inline void e_sra(int rd, int a, int b) { EN(RV_R(0x20, b, a, 5, rd, 0x33)); }
static inline void e_or(int rd, int a, int b) { e_op2c(RV_R(0, b, a, 6, rd, 0x33), 0x8c41, rd, a, b, true); }
static inline void e_and(int rd, int a, int b) { e_op2c(RV_R(0, b, a, 7, rd, 0x33), 0x8c61, rd, a, b, true); }
static inline void e_mul(int rd, int a, int b) { EN(RV_R(1, b, a, 0, rd, 0x33)); }
static inline void e_mulh(int rd, int a, int b) { EN(RV_R(1, b, a, 1, rd, 0x33)); }
static inline void e_mulhu(int rd, int a, int b) { EN(RV_R(1, b, a, 3, rd, 0x33)); }
static inline void e_lui(int rd, u32 imm)
{
	const u32 w = (imm & 0xfffff000) | (u32) rd << 7 | 0x37;
	const s32 v = (s32) imm >> 12;
	if (rd && rd != 2 && v && v >= -32 && v < 32) EC(w, 0x6001 | ((u32) v >> 5 & 1) << 12 | (u32) rd << 7 | ((u32) v & 31) << 2);
	else EN(w);
}
static inline void e_auipc(int rd, u32 imm) { E((imm & 0xfffff000) | (u32) rd << 7 | 0x17); }
static inline void e_lb(int rd, int rs, int off) { EN(RV_I(off, rs, 0, rd, 0x03)); }
static inline void e_lh(int rd, int rs, int off) { EN(RV_I(off, rs, 1, rd, 0x03)); }
static inline void e_lw(int rd, int rs, int off)
{
	const u32 w = RV_I(off, rs, 2, rd, 0x03), o = off;
	if (JC_P(rd) && JC_P(rs) && !(o & ~0x7cu))
		EC(w, 0x4000 | (o >> 3 & 7) << 10 | (u32) (rs - 8) << 7 | (o >> 2 & 1) << 6 | (o >> 6 & 1) << 5 | (u32) (rd - 8) << 2);
	else if (rs == 2 && rd && !(o & ~0xfcu))   // c.lwsp
		EC(w, 0x4002 | (o >> 5 & 1) << 12 | (u32) rd << 7 | (o >> 2 & 7) << 4 | (o >> 6 & 3) << 2);
	else EN(w);
}
static inline void e_lbu(int rd, int rs, int off) { EN(RV_I(off, rs, 4, rd, 0x03)); }
static inline void e_lhu(int rd, int rs, int off) { EN(RV_I(off, rs, 5, rd, 0x03)); }
static inline void e_sb(int rs2, int rs1, int off) { EN(RV_S(off, rs2, rs1, 0)); }
static inline void e_sh(int rs2, int rs1, int off) { EN(RV_S(off, rs2, rs1, 1)); }
static inline void e_sw(int rs2, int rs1, int off)
{
	const u32 w = RV_S(off, rs2, rs1, 2), o = off;
	if (JC_P(rs2) && JC_P(rs1) && !(o & ~0x7cu))
		EC(w, 0xc000 | (o >> 3 & 7) << 10 | (u32) (rs1 - 8) << 7 | (o >> 2 & 1) << 6 | (o >> 6 & 1) << 5 | (u32) (rs2 - 8) << 2);
	else if (rs1 == 2 && !(o & ~0xfcu))   // c.swsp
		EC(w, 0xc002 | (o >> 2 & 15) << 9 | (o >> 6 & 3) << 7 | (u32) rs2 << 2);
	else EN(w);
}
static inline void e_jalr(int rd, int rs, int off) { E(RV_I(off, rs, 0, rd, 0x67)); }
static inline void e_mv(int rd, int rs) { if (rd != rs) e_addi(rd, rs, 0); }
static inline void e_nop(void) { e_addi(X0, X0, 0); }

// rd = a 32-bit constant
static void e_li(int rd, u32 v)
{
	s32 lo = (s32) (v << 20) >> 20;   // the low 12 bits, sign-extended as addi takes them
	u32 hi = v - (u32) lo;
	if (hi == 0) {
		e_addi(rd, X0, lo);
	} else {
		e_lui(rd, hi);
		if (lo) e_addi(rd, rd, lo);
	}
}

// loads and stores at an absolute address (lui + offset)
static void e_lw_abs(int rd, const void *p)
{
	u32 a = (u32) (uintptr_t) p;
	s32 lo = (s32) (a << 20) >> 20;
	e_lui(rd, a - (u32) lo);
	e_lw(rd, rd, lo);
}
static void e_sw_abs(int rs, int tmp, const void *p)
{
	u32 a = (u32) (uintptr_t) p;
	s32 lo = (s32) (a << 20) >> 20;
	e_lui(tmp, a - (u32) lo);
	e_sw(rs, tmp, lo);
}

// branches and jumps to code not emitted yet: a label is the address of the instruction to patch
enum { BEQ = 0, BNE = 1, BLT = 4, BGE = 5, BLTU = 6, BGEU = 7 };
static u32 *e_branch(int f3, int a, int b)   // patched by j_bind
{
	u32 *at = jp;
	E(rv_b(0, b, a, f3));
	return at;
}
static u32 *e_jump(void)
{
	u32 *at = jp;
	E(rv_jal(0, X0));
	return at;
}
// point the branch or jump at to target (within reach: blocks are kept small)
static void j_bind(u32 *at, const u32 *target)
{
	if (joverflow || !at)
		return;
	int off = (int) ((const u8 *) target - (const u8 *) at);
	u32 insn = *at;
	if ((insn & 0x7f) == 0x63) {
		if (off < -4096 || off > 4094) { joverflow = true; return; }
		*at = rv_b(off, (insn >> 20) & 31, (insn >> 15) & 31, (insn >> 12) & 7);
	} else {
		*at = rv_jal(off, (insn >> 7) & 31);
	}
}
static void e_branch_to(int f3, int a, int b, const u32 *target)
{
	u32 *at = e_branch(f3, a, b);
	j_bind(at, target);
}

// a call to an absolute address, ra the link
static void e_call_abs(const void *fn)
{
	u32 t = (u32) (uintptr_t) fn;
	s32 lo = (s32) (t << 20) >> 20;
	e_lui(RA, t - (u32) lo);
	e_jalr(RA, RA, lo);
}

// a call to code in the cache (a shared routine): a jal if it is near enough
static void e_call_near(const u32 *target)
{
	int off = (int) ((const u8 *) target - (const u8 *) jp);
	if (off >= -(1 << 20) && off < (1 << 20)) E(rv_jal(off, RA));
	else e_call_abs(target);
}

// a call to a C function (absolute address) through t386_jit_thunk, which keeps every register but a0
void t386_jit_thunk(void);
static void e_call(const void *fn)
{
	u32 f = (u32) (uintptr_t) fn, t = (u32) (uintptr_t) t386_jit_thunk;
	s32 flo = (s32) (f << 20) >> 20, tlo = (s32) (t << 20) >> 20;
	e_lui(T6, f - (u32) flo);
	e_addi(T6, T6, flo);
	e_lui(RA, t - (u32) tlo);
	e_jalr(RA, RA, tlo);
}

// ---------------------------------------------------------------------------------------------------------------
// entering and leaving translated code (assembly; the CPU structure's layout is checked below)

_Static_assert(offsetof(CPUI386, gprx) == 0, "registers at the start of the CPU state");
_Static_assert(offsetof(CPUI386, next_ip) == 36, "next_ip");

int t386_jit_enter(CPUI386 *cpu, const void *code, int budget, u8 *mem, u8 *map);
void t386_jit_exit(void);
int t386_jit_budget_left;     // s11 when translated code was left
u32 *t386_jit_link_slot;      // a2 when it was left: the exit to link (EXIT_LINK)
#define jit_budget_left t386_jit_budget_left
#define jit_link_slot t386_jit_link_slot

// The register that holds the host address of a group's bytes (shared TLB lookups, below). The firmware's code never
// uses tp (no thread-local variables; an interrupt and a task switch save and restore it with the other registers:
// tools/build.sh checks, tools/tp_check.py)
#define R_GRP 4
#define R_GRP_NAME "tp"

__asm__(
	"	.text\n"
	"	.align 2\n"
	"	.globl t386_jit_enter\n"
	"	.type t386_jit_enter, @function\n"
	// a0 cpu, a1 code, a2 budget, a3 guest RAM, a4 pagemap
	"t386_jit_enter:\n"
	"	addi sp, sp, -112\n"
	"	fsw fs0, 64(sp)\n"   // (x87 runs keep the x87's registers in fs0-fs9: jx_run)
	"	fsw fs1, 68(sp)\n"
	"	fsw fs2, 72(sp)\n"
	"	fsw fs3, 76(sp)\n"
	"	fsw fs4, 80(sp)\n"
	"	fsw fs5, 84(sp)\n"
	"	fsw fs6, 88(sp)\n"
	"	fsw fs7, 92(sp)\n"
	"	fsw fs8, 96(sp)\n"
	"	fsw fs9, 100(sp)\n"
	"	sw ra, 60(sp)\n"
	"	sw s0, 56(sp)\n"
	"	sw s1, 52(sp)\n"
	"	sw s2, 48(sp)\n"
	"	sw s3, 44(sp)\n"
	"	sw s4, 40(sp)\n"
	"	sw s5, 36(sp)\n"
	"	sw s6, 32(sp)\n"
	"	sw s7, 28(sp)\n"
	"	sw s8, 24(sp)\n"
	"	sw s9, 20(sp)\n"
	"	sw s10, 16(sp)\n"
	"	sw s11, 12(sp)\n"
	"	mv s0, a0\n"
	"	lw s1, 0(s0)\n"
	"	lw s2, 4(s0)\n"
	"	lw s3, 8(s0)\n"
	"	lw s4, 12(s0)\n"
	"	lw s5, 16(s0)\n"
	"	lw s6, 20(s0)\n"
	"	lw s7, 24(s0)\n"
	"	lw s8, 28(s0)\n"
	"	mv s9, a3\n"
	"	mv s10, a4\n"
	"	mv s11, a2\n"
	"	jr a1\n"
	"	.size t386_jit_enter, .-t386_jit_enter\n"
	// from translated code: a0 the exit reason, a1 the next eip, a2 the exit to link (EXIT_LINK)
	"	.globl t386_jit_exit\n"
	"	.type t386_jit_exit, @function\n"
	"t386_jit_exit:\n"
	"	sw s1, 0(s0)\n"
	"	sw s2, 4(s0)\n"
	"	sw s3, 8(s0)\n"
	"	sw s4, 12(s0)\n"
	"	sw s5, 16(s0)\n"
	"	sw s6, 20(s0)\n"
	"	sw s7, 24(s0)\n"
	"	sw s8, 28(s0)\n"
	"	sw a1, 36(s0)\n"
	"	lui t0, %hi(t386_jit_budget_left)\n"
	"	sw s11, %lo(t386_jit_budget_left)(t0)\n"
	"	lui t0, %hi(t386_jit_link_slot)\n"
	"	sw a2, %lo(t386_jit_link_slot)(t0)\n"
	"	lw ra, 60(sp)\n"
	"	lw s0, 56(sp)\n"
	"	lw s1, 52(sp)\n"
	"	lw s2, 48(sp)\n"
	"	lw s3, 44(sp)\n"
	"	lw s4, 40(sp)\n"
	"	lw s5, 36(sp)\n"
	"	lw s6, 32(sp)\n"
	"	lw s7, 28(sp)\n"
	"	lw s8, 24(sp)\n"
	"	lw s9, 20(sp)\n"
	"	lw s10, 16(sp)\n"
	"	lw s11, 12(sp)\n"
	"	flw fs0, 64(sp)\n"
	"	flw fs1, 68(sp)\n"
	"	flw fs2, 72(sp)\n"
	"	flw fs3, 76(sp)\n"
	"	flw fs4, 80(sp)\n"
	"	flw fs5, 84(sp)\n"
	"	flw fs6, 88(sp)\n"
	"	flw fs7, 92(sp)\n"
	"	flw fs8, 96(sp)\n"
	"	flw fs9, 100(sp)\n"
	"	addi sp, sp, 112\n"
	"	ret\n"
	"	.size t386_jit_exit, .-t386_jit_exit\n"
	// a call into C from translated code: t6 the function, a0-a3 its arguments; returns a0, keeps the rest
	"	.globl t386_jit_thunk\n"
	"	.type t386_jit_thunk, @function\n"
	"t386_jit_thunk:\n"
	"	addi sp, sp, -64\n"
	"	sw ra, 60(sp)\n"
	"	sw t0, 56(sp)\n"
	"	sw t1, 52(sp)\n"
	"	sw t2, 48(sp)\n"
	"	sw t3, 44(sp)\n"
	"	sw t4, 40(sp)\n"
	"	sw t5, 36(sp)\n"
	"	sw a1, 32(sp)\n"
	"	sw a2, 28(sp)\n"
	"	sw a3, 24(sp)\n"
	"	sw a4, 20(sp)\n"
	"	sw a5, 16(sp)\n"
	"	sw a6, 12(sp)\n"
	"	sw a7, 8(sp)\n"
#ifdef JIT_CALLCOUNT
	"	sw a0, 4(sp)\n"
	"	sw t6, 0(sp)\n"
	"	mv a0, t6\n"
	"	mv a1, ra\n"
	"	lw a2, 76(sp)\n"   // (a shared routine's saved ra: the block's call to it)
	"	call t386_jit_cc_note\n"
	"	lw a0, 4(sp)\n"
	"	lw t6, 0(sp)\n"
	"	lw a1, 32(sp)\n"
	"	lw a2, 28(sp)\n"
	"	lw a3, 24(sp)\n"
	"	lw a4, 20(sp)\n"
	"	lw a5, 16(sp)\n"
	"	lw a6, 12(sp)\n"
	"	lw a7, 8(sp)\n"
#endif
	"	jalr ra, t6\n"
	"	lw ra, 60(sp)\n"
	"	lw t0, 56(sp)\n"
	"	lw t1, 52(sp)\n"
	"	lw t2, 48(sp)\n"
	"	lw t3, 44(sp)\n"
	"	lw t4, 40(sp)\n"
	"	lw t5, 36(sp)\n"
	"	lw a1, 32(sp)\n"
	"	lw a2, 28(sp)\n"
	"	lw a3, 24(sp)\n"
	"	lw a4, 20(sp)\n"
	"	lw a5, 16(sp)\n"
	"	lw a6, 12(sp)\n"
	"	lw a7, 8(sp)\n"
	"	addi sp, sp, 64\n"
	"	ret\n"
	"	.size t386_jit_thunk, .-t386_jit_thunk\n"
	// the slow paths of guest memory accesses, shared by all blocks: t0 the linear address, t6 the value
	// (written, or read); every other register but ra kept
	"	.macro JSAVE\n"
	"	addi sp, sp, -64\n"
	"	sw ra, 60(sp)\n"
	"	sw t0, 56(sp)\n"
	"	sw t1, 52(sp)\n"
	"	sw t2, 48(sp)\n"
	"	sw t3, 44(sp)\n"
	"	sw t4, 40(sp)\n"
	"	sw t5, 36(sp)\n"
	"	sw a0, 32(sp)\n"
	"	sw a1, 28(sp)\n"
	"	sw a2, 24(sp)\n"
	"	sw a3, 20(sp)\n"
	"	sw a4, 16(sp)\n"
	"	sw a5, 12(sp)\n"
	"	sw a6, 8(sp)\n"
	"	sw a7, 4(sp)\n"
	"	.endm\n"
	"	.macro JRESTORE\n"
	"	lw ra, 60(sp)\n"
	"	lw t0, 56(sp)\n"
	"	lw t1, 52(sp)\n"
	"	lw t2, 48(sp)\n"
	"	lw t3, 44(sp)\n"
	"	lw t4, 40(sp)\n"
	"	lw t5, 36(sp)\n"
	"	lw a0, 32(sp)\n"
	"	lw a1, 28(sp)\n"
	"	lw a2, 24(sp)\n"
	"	lw a3, 20(sp)\n"
	"	lw a4, 16(sp)\n"
	"	lw a5, 12(sp)\n"
	"	lw a6, 8(sp)\n"
	"	lw a7, 4(sp)\n"
	"	addi sp, sp, 64\n"
	"	ret\n"
	"	.endm\n"
	"	.macro JENTRY name, size, common\n"
	"	.globl \\name\n"
	"\\name:\n"
	"	JSAVE\n"
#ifdef JIT_CALLCOUNT
	"	sw t6, 0(sp)\n"
	"	la a0, \\name\n"
	"	mv a1, ra\n"
	"	li a2, 0\n"
	"	call t386_jit_cc_note\n"
	"	lw t0, 56(sp)\n"
	"	lw t6, 0(sp)\n"
#endif
	"	li a1, \\size\n"
	"	j \\common\n"
	"	.endm\n"
	"	JENTRY t386_jit_rd1, 1, 1f\n"
	"	JENTRY t386_jit_rd2, 2, 1f\n"
	"	JENTRY t386_jit_rd4, 4, 1f\n"
	"1:	mv a0, t0\n"
	"	call t386_jit_h_read\n"
	"	mv t6, a0\n"
	"	JRESTORE\n"
	"	JENTRY t386_jit_wr1, 1, 2f\n"
	"	JENTRY t386_jit_wr2, 2, 2f\n"
	"	JENTRY t386_jit_wr4, 4, 2f\n"
	"	JENTRY t386_jit_wrr1, 0x101, 2f\n"   // (0x100: the instruction can be done again: jit_h_write)
	"	JENTRY t386_jit_wrr2, 0x102, 2f\n"
	"	JENTRY t386_jit_wrr4, 0x104, 2f\n"
	"2:	mv a0, t0\n"
	"	mv a2, t6\n"
	"	call t386_jit_h_write\n"
	"	mv t6, a0\n"   // (nonzero: translated code overwritten)
	"	JRESTORE\n"
	// a dead block's guarded entry (jit_invalidate): lui ra / jalr ra here in place of its first two words
	"	.globl t386_jit_dead_exit\n"
	"t386_jit_dead_exit:\n"
	"	addi a2, ra, -8\n"
	"	li a0, 5\n"   // EXIT_DEAD
	"	j t386_jit_exit\n"
	// an exit for the interpreter (jt_stub_leave): lui ra / jalr ra here, then the x86 address, and for
	// t386_jit_leave_f the routine that writes out the pending flags (jit_fstore: it uses t6 only, and F_CF where
	// the flags have nothing in it)
	"	.globl t386_jit_leave_f\n"
	"t386_jit_leave_f:\n"
	"	mv a2, ra\n"
	"	lw t6, 4(ra)\n"
	"	jalr ra, t6, 0\n"
	"	mv ra, a2\n"
	"	.globl t386_jit_leave\n"
	"t386_jit_leave:\n"
	"	lw a1, 0(ra)\n"
	"	li a0, 2\n"   // EXIT_INTERP
	"	j t386_jit_exit\n"
	"	JENTRY t386_jit_rmw1, 1, 3f\n"
	"	JENTRY t386_jit_rmw2, 2, 3f\n"
	"	JENTRY t386_jit_rmw4, 4, 3f\n"
	"3:	mv a0, t0\n"
	"	call t386_jit_h_rmw\n"
	"	mv t6, a0\n"
	"	JRESTORE\n"
	// with paging (t386_jit_h_p*, a1 nonzero for a fault): an access that would fault returns past the stub's
	// instructions after the call (a read's mv and jump, a write's jump), to its exit
	"	JENTRY t386_jit_prd1, 1, 4f\n"
	"	JENTRY t386_jit_prd2, 2, 4f\n"
	"	JENTRY t386_jit_prd4, 4, 4f\n"
	"4:	mv a0, t0\n"
	"	call t386_jit_h_pread\n"
	"	mv t6, a0\n"
	"	beqz a1, 7f\n"
	"	lw a0, 60(sp)\n"
	"	addi a0, a0, 8\n"
	"	sw a0, 60(sp)\n"
	"7:	JRESTORE\n"
	"	JENTRY t386_jit_pwr1, 0x101, 5f\n"   // (0x100: as t386_jit_wrr*)
	"	JENTRY t386_jit_pwr2, 0x102, 5f\n"
	"	JENTRY t386_jit_pwr4, 0x104, 5f\n"
	"	JENTRY t386_jit_pwn1, 1, 5f\n"
	"	JENTRY t386_jit_pwn2, 2, 5f\n"
	"	JENTRY t386_jit_pwn4, 4, 5f\n"
	"5:	mv a0, t0\n"
	"	mv a2, t6\n"
	"	call t386_jit_h_pwrite\n"
	"	beqz a1, 8f\n"
	"	lw a0, 60(sp)\n"
	"	addi a0, a0, 4\n"
	"	sw a0, 60(sp)\n"
	"8:	JRESTORE\n"
	"	JENTRY t386_jit_prmw1, 1, 6f\n"
	"	JENTRY t386_jit_prmw2, 2, 6f\n"
	"	JENTRY t386_jit_prmw4, 4, 6f\n"
	"6:	mv a0, t0\n"
	"	call t386_jit_h_prmw\n"
	"	mv t6, a0\n"
	"	JRESTORE\n"
	// a group's lookup that found nothing (STUB_GRP: t0, t1 its span's first and last byte): R_GRP from
	// t386_jit_h_grp, every other register kept
	"	JENTRY t386_jit_grpr, 0, 9f\n"
	"	JENTRY t386_jit_grpw, 1, 9f\n"
	"9:	mv a3, a1\n"
	"	mv a0, t0\n"
	"	mv a1, t1\n"
	"	mv a2, ra\n"
	"	call t386_jit_h_grp\n"
	"	mv " R_GRP_NAME ", a0\n"
	"	JRESTORE\n"
	// ... from the compact stubs (jt_stub_compact): ra their data word. A read (called with its return in t6)
	// returns the value in t6, to the routine that moves it to its register; a write (the value in t6) goes on at
	// the stub's resume; an access that would fault leaves for the interpreter as jt_stub_leave's exit does
	"	.macro JREST\n"   // (JRESTORE but a6, without the return)
	"	lw ra, 60(sp)\n"
	"	lw t0, 56(sp)\n"
	"	lw t1, 52(sp)\n"
	"	lw t2, 48(sp)\n"
	"	lw t3, 44(sp)\n"
	"	lw t4, 40(sp)\n"
	"	lw t5, 36(sp)\n"
	"	lw a0, 32(sp)\n"
	"	lw a1, 28(sp)\n"
	"	lw a2, 24(sp)\n"
	"	lw a3, 20(sp)\n"
	"	lw a4, 16(sp)\n"
	"	lw a5, 12(sp)\n"
	"	lw a7, 4(sp)\n"
	"	addi sp, sp, 64\n"
	"	.endm\n"
	"	JENTRY t386_jit_cprd1, 1, .Ljc_rd\n"
	"	JENTRY t386_jit_cprd2, 2, .Ljc_rd\n"
	"	JENTRY t386_jit_cprd4, 4, .Ljc_rd\n"
	".Ljc_rd:\n"
	"	sw t6, 0(sp)\n"
	"	mv a0, t0\n"
	"	call t386_jit_h_pread\n"
	"	bnez a1, .Ljc_fault\n"
	"	mv t6, a0\n"
	"	lw a6, 0(sp)\n"
	"	JREST\n"
	"	jr a6\n"
	"	JENTRY t386_jit_cpwr1, 0x101, .Ljc_wr\n"   // (0x100: as t386_jit_wrr*)
	"	JENTRY t386_jit_cpwr2, 0x102, .Ljc_wr\n"
	"	JENTRY t386_jit_cpwr4, 0x104, .Ljc_wr\n"
	"	JENTRY t386_jit_cpwn1, 1, .Ljc_wr\n"
	"	JENTRY t386_jit_cpwn2, 2, .Ljc_wr\n"
	"	JENTRY t386_jit_cpwn4, 4, .Ljc_wr\n"
	".Ljc_wr:\n"
	"	mv a0, t0\n"
	"	mv a2, t6\n"
	"	call t386_jit_h_pwrite\n"
	"	bnez a1, .Ljc_fault\n"
	"	JREST\n"   // (on at the stub's resume: back from its data word by its low 13 bits, in words)
	"	lw a6, 0(ra)\n"
	"	slli a6, a6, 19\n"
	"	srli a6, a6, 17\n"
	"	sub a6, ra, a6\n"
	"	jr a6\n"
	// a push's (jit_r_push: called with its return in t1, ra the block's data word): back to it once written
	"	JENTRY t386_jit_cpsh2, 0x102, .Ljc_psh\n"
	"	JENTRY t386_jit_cpsh4, 0x104, .Ljc_psh\n"
	".Ljc_psh:\n"
	"	mv a0, t0\n"
	"	mv a2, t6\n"
	"	call t386_jit_h_pwrite\n"
	"	bnez a1, .Ljc_fault\n"
	"	JREST\n"
	"	jr t1\n"
	// a pop's (jit_r_pop: called with its return in t1, ra the block's data word): back with the value in t6
	"	JENTRY t386_jit_cpop2, 2, .Ljc_pop\n"
	"	JENTRY t386_jit_cpop4, 4, .Ljc_pop\n"
	".Ljc_pop:\n"
	"	mv a0, t0\n"
	"	call t386_jit_h_pread\n"
	"	bnez a1, .Ljc_fault\n"
	"	mv t6, a0\n"
	"	JREST\n"
	"	jr t1\n"
	".Ljc_fault:\n"
	"	lw a0, 60(sp)\n"
	"	call t386_jit_h_cfault\n"
	"	JREST\n"
	"	lui a6, %hi(t386_jit_cf_refund)\n"
	"	lw a6, %lo(t386_jit_cf_refund)(a6)\n"
	"	add s11, s11, a6\n"
	"	lui a6, %hi(t386_jit_cf_f)\n"
	"	lw t6, %lo(t386_jit_cf_f)(a6)\n"
	"	beqz t6, 1f\n"
	"	jalr ra, t6, 0\n"   // (the pending flags written out: jit_fstore, which uses t6 only)
	"1:	lui a1, %hi(t386_jit_cf_eip)\n"
	"	lw a1, %lo(t386_jit_cf_eip)(a1)\n"
	"	li a0, 2\n"   // EXIT_INTERP
	"	j t386_jit_exit\n"
	);
void t386_jit_rd1(void), t386_jit_rd2(void), t386_jit_rd4(void);
void t386_jit_wr1(void), t386_jit_wr2(void), t386_jit_wr4(void);
void t386_jit_wrr1(void), t386_jit_wrr2(void), t386_jit_wrr4(void);
void t386_jit_rmw1(void), t386_jit_rmw2(void), t386_jit_rmw4(void);
void t386_jit_prd1(void), t386_jit_prd2(void), t386_jit_prd4(void);
void t386_jit_pwr1(void), t386_jit_pwr2(void), t386_jit_pwr4(void);
void t386_jit_pwn1(void), t386_jit_pwn2(void), t386_jit_pwn4(void);
void t386_jit_prmw1(void), t386_jit_prmw2(void), t386_jit_prmw4(void);
void t386_jit_grpr(void), t386_jit_grpw(void);
void t386_jit_cprd1(void), t386_jit_cprd2(void), t386_jit_cprd4(void);
void t386_jit_cpwr1(void), t386_jit_cpwr2(void), t386_jit_cpwr4(void);
void t386_jit_cpwn1(void), t386_jit_cpwn2(void), t386_jit_cpwn4(void);
void t386_jit_cpsh2(void), t386_jit_cpsh4(void);
void t386_jit_cpop2(void), t386_jit_cpop4(void);
void t386_jit_dead_exit(void);
void t386_jit_leave(void), t386_jit_leave_f(void);

// why translated code was left (a0 at t386_jit_exit)
enum {
	EXIT_JUMP,     // to cpu->next_ip, found through the block table
	EXIT_LINK,     // a direct jump to cpu->next_ip whose exit (jit_link_slot) is to be linked to the block there
	EXIT_INTERP,   // the instruction at cpu->next_ip needs the interpreter
	EXIT_BUDGET,   // no instructions left for this step: at cpu->next_ip
	EXIT_STOP,     // the interpreter, run from inside a block, stopped (exception, halt, interrupt due, ...)
	EXIT_DEAD,     // a jump into a dead block's guarded entry (jit_invalidate): its code at jit_link_slot
	EXIT_LINKF,    // EXIT_LINK from an exit with the call that stores the flags in the word before it (jt_link_exit_fl)
};

// ---------------------------------------------------------------------------------------------------------------
// the code cache

// what a translation depends on besides its address and CS base
enum { JM_CODE16 = 1, JM_PROTECTED = 2, JM_STACK16 = 4, JM_IO = 8 /* IN and OUT need no permission check */,
       JM_PAGED = 16 /* paging: accesses through the fast path's TLB, the block within one page (jit_translate) */,
       JM_VM = 32 /* virtual-8086 mode: as real mode (no JM_PROTECTED), at CPL 3, never JM_IO (IN, OUT: the I/O
		     permission bitmap); INT, IRET, PUSHF, POPF, CLI, STI (IOPL-sensitive): the interpreter */,
       JM_FLAT = 64 /* protected mode with DS, ES and SS based at 0 (Linux, flat DOS extenders): their bases aren't
		       added. A block left when one gets another base: jit_h_ldseg, jit_after; links: same mode only */,
       JM_BASED = 128 /* 32-bit protected mode, not JM_FLAT, with DS, ES and SS based where CS is (DOS extenders
		       that give a program its own base, e.g. 0x10000000): their base is the block's CS base, a constant
		       in the code, not loaded for each access (jt_base_imm). Left as JM_FLAT is (jit_h_ldseg, jit_after); links: same mode */ };

typedef struct JitLink {        // an exit of some block jumping straight into this one
	u32 *slot;              // the exit (two words: jt_link_exit_cs)
	u32 *rt;                // ... and the routine it called before (jit_t_lexit, the copy it reached)
	u32 store;              // the word before the exit, if it is the call that stores the flags (EXIT_LINKF), else 0:
	                        // the jump is there instead of it while the link skips it (jit_link_skip)
	struct JitLink *next;
} JitLink;

// A block's record: 64 bytes, each in one cache line (jit_split), what a lookup reads first. (96 bytes at
// first, with pointers where the numbers are: the records and the links took as much memory as the code.)
typedef u16 jbx;                // a block in a list: its number in jit_blocks + 1, or 0 for none (jit_blk, jit_bx)
typedef struct JitBlock {
	uword lin, cs_base;     // translated from the code at linear address lin, CS based at cs_base
	uword phys;             // ... at physical address phys (= lin without paging): writes there invalidate it
	u32 *code;
	jbx hnext;              // in the table
	u8 mode;                // JM_*
	u8 dead : 1;            // invalidated (its code stays until the cache is emptied)
	u8 checked : 1;         // self-checking (self-modifying code: see jit_translate), not invalidated by writes
	u8 guarded : 1;         // dead, its entry a jump to t386_jit_dead_exit and the links into it kept (jit_revive)
	u8 crossing : 1;        // with paging, its last instruction runs on into the next page, which (as found then)
	                        // lies after its page in RAM: jit_crossing_ok
	u8 idle : 1;            // a loop that only waits (jit_waits_only): to itself, the same each time round
	u8 stale : 1;           // dead, by a write to an operand a translation made now reads where it is: not revived
	u8 dead_in : 1;         // it overwrites the arithmetic flags before anything in it reads them or can leave it:
	                        // a link into it needs none stored (jit_link_skip)
	u16 nbytes;             // x86 code bytes from lin
	jbx bnext;              // in its bucket's list (jit_buckets)
	jbx pnext[2];           // in the lists of the (up to two) pages its code lies on
	jbx gnext;              // dead: in the graveyard's list (jit_grave)
	u8 fails;               // checked: how often its first instruction was found changed (and see gmiss)
	u8 nsegs;               // protected mode: the segments it checks on entry aren't null (JIT_NULLSEGS)
	u16 gmiss;              // when it was last left for a span no group can have (t386_jit_h_grp: fails counts them)
	u8 ndyn;                // rewritten operands it reads where they are (jit_dynimm), and ...
	u32 born;               // cpu->cycle when it was translated
	const u16 *dyn;         // ... each one's place (bytes from phys << 3 | size; after its code): writes to just
	                        // those don't invalidate it
	u32 *xentry;            // with paging, the entry for jumps from other pages (jit_xentry), or NULL
	union {
		struct { u32 xepoch, xmap; };   // ... and what it checks: ftlb_flushes and the TLB when the dispatcher
		                                // last found it
		u32 entry[2];           // guarded (dead, links into it kept; never with paging): its first two words, as
		                        // they were
	};
	JitLink *links;
	const u8 *src;          // the x86 bytes it was translated from (jit_src), or NULL
} JitBlock;
_Static_assert(sizeof(void *) != 4 || sizeof(JitBlock) == 64, "JitBlock: 64 bytes");

#define JIT_HASH 32768   // (in PSRAM: the blocks are, and a chain walked is a cache miss a block)
#ifndef JIT_MIN_BLOCKS   // (-DJIT_MIN_BLOCKS=...: with a small T386_JIT_CACHE_SIZE, a cache emptied and shared out often)
#define JIT_MIN_BLOCKS 16384
#endif
#define JIT_CACHE_PER_BLOCK 256   // a block in the table per this many bytes of code cache (beyond JIT_MIN_BLOCKS:
                                  // blocks take 240 (Linux) to 400 bytes of code)
static int jit_max_blocks;            // (jit_init)
// The code cache and the tables of blocks and of their links are one piece of memory (jit_init): the cache from its
// start, the tables at its end, a block of the table per jit_per_block bytes of cache. Each time the cache is emptied
// because one of the two was full, jit_per_block follows what a block took (jit_resplit): a big protected-mode system's blocks
// take 145 bytes, Linux's 240, and with a fixed share the table was full with the cache 60% used. A program's start in
// such a system runs two to three times the blocks the table holds, and all of them are translated again after each
// emptying. t386_jit_per_block (measurement, serial "hot" bits 32 and 64): a fixed number instead.
int t386_jit_per_block;
#define JIT_PER_BLOCK_FIRST 192
static size_t jit_per_block = JIT_PER_BLOCK_FIRST;
static u8 *jit_arena_end;
static size_t jit_arena_size;
static long jit_stat_splits;   // (jit_split after a full cache)
// The links' table in memory the platform lends while it has no use for it (T386_JIT_BORROW(&bytes): the piece, or
// NULL; the Tab5's buffer for pictures larger than 720 x 480), which leaves their part of the piece above to the
// cache and the blocks. Taken with the cache empty (jit_borrow), given back between two steps when
// T386_JIT_BORROW_WANTED() says so (jit_exec_in: T386_JIT_BORROW_BACK() once nothing of it is in use).
static JitLink *jit_lent;
static size_t jit_lent_size;
// jit_block_of's index (the dispatcher asks at each EXIT_LINK, EXIT_BUDGET, EXIT_DEAD; a binary search over the
// blocks in PSRAM was a cache miss a step, 2.5% of a big protected-mode system's startup): jit_chunk[c], the last
// block whose code starts at or before the c'th 256 bytes of the cache; set as blocks are made (in the order of their
// code), up to jit_chunk_next. 0xffff: none.
#define JIT_CHUNK_SHIFT 8
static u16 *jit_chunk;
static uword jit_chunk_next;
static jbx *jit_hash;                 // [JIT_HASH]
static JitBlock *jit_blocks;          // [jit_max_blocks]
static inline JitBlock *jit_blk(jbx x) { return x ? &jit_blocks[x - 1] : NULL; }
static inline jbx jit_bx(const JitBlock *b) { return (jbx) (b - jit_blocks + 1); }
static int jit_nblocks;
static JitLink *jit_links;            // [jit_max_links]
static int jit_nlinks;
// The links' share of the piece (unless lent memory holds them, two a block): jit_lshare links per 16 blocks. Two a
// block at first, and always in earlier versions; Linux's blocks take 0.8. At an emptying for a full table or cache it
// follows what the blocks took, a quarter and an eighth of a link over (jit_translate). A table out of links leaves
// exits to the dispatcher each time: after JIT_NOLINK_MAX of those the cache is emptied as for a full table, and
// the share is half as large again. t386_jit_lshare (serial "jit lshare N"): a fixed number
// (32: as before); 0: as described.
int t386_jit_lshare;
#define JIT_LSHARE_FIRST 32
static unsigned jit_lshare = JIT_LSHARE_FIRST;
static int jit_max_links;
static u32 jit_nolink;                // exits left unlinked for want of a link, since the cache was emptied
#define JIT_NOLINK_MAX 2048
static JitLink *jit_link_free;        // links into blocks that died, for others (jit_invalidate): with blocks
                                      // revived instead of made, the cache is seldom emptied, which frees them all
static u32 *jit_cache, *jit_cache_end, *jit_cache_free;
static size_t jit_cache_size;
static u32 *jit_cache_base;           // after the code made at the start (shared routines): blocks from here
static jbx *jit_page_blocks;          // per 4 KB page of RAM: the blocks translated from there
// Dead blocks (without paging) whose code could serve again: a program loaded where it was before, code a program
// patches and puts back (a RETF in a game's compiled scalers), FreeDOS's installer running a program a package. Each block
// keeps the x86 bytes it was translated from (jit_src, emptied with the cache); one found dead with the same
// address, CS base and mode, and those bytes in RAM again, is put back in place of a translation (jit_revive).
#define JIT_GRAVE 4096
#define JIT_SRC_BYTES (512 << 10)
static jbx *jit_grave;                // [JIT_GRAVE], by physical address
static u8 *jit_src, *jit_src_free;
static long jit_stat_revived;
static inline unsigned jit_grave_hash(uword phys) { return (phys ^ (phys >> 11)) & (JIT_GRAVE - 1); }
// Per 256 bytes of RAM: the blocks that start there. A write finds the blocks it hits in the few buckets from
// JIT_BLOCK_BYTES before it (a page's list can be long: a game's compiled sprite or wall scalers, each a block, that
// it writes into as it draws).
#define JIT_BUCKET_SHIFT 8
#define JIT_BLOCK_BYTES 1040   // a block's code is less than this (jit_translate: up to 1024 + one instruction)
static jbx *jit_buckets;
static u8 *jit_codelines;             // a bit per 64 bytes of RAM: translated code there (writes elsewhere in a
                                      // page with code go ahead: code and data often share pages)
// Self-modifying code: a block address whose translation keeps being overwritten soon after it was made is left
// to the interpreter for a while (loading programs overwrites many blocks, each once).
// (A write to an operand that a translation made now reads where it is doesn't count: jit_invalidate. Before, a
// block with more such operands than it took writes to be called self-modifying never learnt the rest: a 3D game's
// column and span drawers, a dozen rewritten operands a loop.)
#define JIT_SMC 1024
static struct JitSmc { uword lin; u32 count, last; u32 learnt; } *jit_smc;   // [JIT_SMC] (PSRAM, as the tables below:
									      // internal RAM is what WiFi's DMA needs)
static inline unsigned jit_smc_hash(uword lin) { return (lin ^ (lin >> 10)) & (JIT_SMC - 1); }
#define JIT_SMC_LEARNT 64             // operands learnt for one block without a quiet spell: no more (two that share
                                      // a place in jit_dynimm would have it translated for ever)
#define JIT_SMC_SOON 1000000          // overwritten within this many instructions of the last time
#define JIT_SMC_TIMES 4               // this many times in a row: interpreted
#define JIT_SMC_HOLD 20000000         // for this many instructions after the last time

// Immediates (and 32-bit displacements) a program rewrites as it runs (3D renderers' column and span drawers set
// their step so before each column, or their colormap's address and more once a frame):
// writes of up to 4 bytes into an operand of a block translated not long before (jit_invalidate, jit_write_operand),
// and writes elsewhere that invalidated such a block again (a Jcc's opcode). An instruction whose immediate is one
// of them is translated to read it where it is (jt_imm_live; the kinds that can't: the interpreter), and its block
// isn't invalidated by writes to it, as each would make it translated again.
#define JIT_DYNIMM 2048               // (in sets of four)
#define JIT_MAX_DYN 32                // ... of them in one block (a game's four-column drawer: 16 in its loop)
#define JIT_DYN_SOON 16000000         // (the same block overwritten twice within this many instructions: a renderer
                                      // may patch its drawers' displacements once a frame, ~2 M instructions apart)
static struct JitDynimm { uword phys; u8 len; } *jit_dynimm;   // [JIT_DYNIMM]
static unsigned jit_dynimm_turn;
static inline struct JitDynimm *jit_dynimm_set(uword p) { return &jit_dynimm[((p ^ (p >> 9)) & (JIT_DYNIMM / 4 - 1)) * 4]; }
// The pages some address in the table has been in (a bit each, of 4096: pages 16 MB apart share one): the table
// is asked about every operand of every instruction translated, and few pages have any (a big protected-mode
// system's start, a hundred thousand blocks: a second longer with the table's four sets an operand read each time).
static u32 *jit_dynimm_pages;   // [128]
static inline bool jit_dynimm_page(uword p) { return jit_dynimm_pages[(p >> 17) & 127] >> ((p >> 12) & 31) & 1; }

// the write of len bytes at p: one from now on; false if it was already
static bool jit_dynimm_add(uword p, int len)
{
	struct JitDynimm *d = jit_dynimm_set(p), *to = NULL;
	for (int k = 0; k < 4; k++) {
		if (d[k].phys == p) {
			if (d[k].len == len) return false;
			to = &d[k];
			break;
		}
		if (!to && d[k].phys == (uword) -1) to = &d[k];
	}
	if (!to) to = &d[jit_dynimm_turn++ & 3];
	to->phys = p;
	to->len = len;
	jit_dynimm_pages[(p >> 17) & 127] |= 1u << ((p >> 12) & 31);
	return true;
}

// is the immediate of size bytes at physical address at one (or holds one)?
static bool jit_imm_dynamic(uword at, int size)
{
	if (!jit_dynimm_page(at) && !jit_dynimm_page(at + size - 1)) return false;
	for (int i = 0; i < size; i++) {
		const struct JitDynimm *d = jit_dynimm_set(at + i);
		for (int k = 0; k < 4; k++)
			if (d[k].phys == at + i && i + d[k].len <= size) return true;
	}
	return false;
}

// is the write [addr, addr + len) within one of b's rewritten operands?
static inline bool jit_dyn_covers(const JitBlock *b, uword addr, int len)
{
	for (int i = 0; i < b->ndyn; i++) {
		uword at = b->phys + (b->dyn[i] >> 3);
		if (addr >= at && addr + len <= at + (b->dyn[i] & 7)) return true;
	}
	return false;
}
static unsigned jit_generation;       // counts emptyings of the cache
// Writes found to invalidate nothing (the blocks there read those bytes where they run: dyn), until a block with
// bytes in the write's pages is next put in the buckets: one game's ray caster rewrites a Jcc for every ray,
// another's drawers some hundred operands before their loops (t386_code_write). Each page (pages 4 MB apart
// share one) counts the blocks put there; a write is known safe while its pages' counts are what they were.
// (t386_jit_safew 0: 64 of them, and a block put anywhere forgets them all: the second game's writes then found
// the blocks in their buckets again nearly every time, 5% of the time.)
#define JIT_SAFEW 1024
#define JIT_PGEN 1024
static struct JitSafew { uword addr; u32 added; int len; } *jit_safew;   // [JIT_SAFEW]
static u32 *jit_pgen;                 // [JIT_PGEN] blocks put in the page's buckets
static u32 jit_added;                 // counts blocks put in the buckets
int t386_jit_safew = 1;               // (serial "jit safew 0|1")
static long jit_stat_cw[2];           // writes into lines with code that t386_code_write looked at, known safe
static long jit_stat_invalidated, jit_stat_exit[7], jit_stat_volatile, jit_stat_skips, jit_stat_vgain;
static long long jit_stat_ins, jit_stat_bytes;   // (past 2^31 in a long session)
// the last invalidations (serial "jit inv"): the block, the write, where the writer was
static struct { uword lin, waddr, cs, eip; u32 age; u16 nbytes; u8 wlen, how; } jit_inv_log[32];
static long jit_stat_learnt, jit_stat_dyn;   // rewritten operands learnt (jit_invalidate), and translated to be read where they are
static unsigned jit_inv_n;
static uword jit_waddr;
static int jit_wlen;
static uword jit_last_volatile;
uword jit_trace_waddr;
static uword jit_pages;               // pages of RAM
// Pages watched for writes besides those with translated code: the page tables of the direct regions (t386_fast.h,
// struct ftlb_run). They are marked as pages with code in every line, so that every way of writing there comes to
// t386_code_write (or t386_jit_h_rmw), which tells ftlb_dir_pt_written.
#define JIT_WATCH 32
static u8 *jit_watch;                    // a bit a page of RAM
static uword jit_watch_list[JIT_WATCH];
static int jit_nwatch;
static inline bool jit_watched(uword p) { return jit_nwatch && p < jit_pages && (jit_watch[p >> 3] >> (p & 7) & 1); }

// serial "jit watch": the writes that came to each watched page, and why the cache was emptied
#define JIT_WSTAT 64
static struct { uword pg; u32 writes, first_cycle; } jit_wstat[JIT_WSTAT];
static int jit_wstat_last;
static u32 jit_stat_rewatch, jit_stat_why[4];   // emptyings: table full, cache full, a new region, others
static void jit_watch_count(uword p, u32 cycle)
{
	int i = jit_wstat_last;
	if (jit_wstat[i].pg != p || !jit_wstat[i].writes) {
		int least = 0;
		for (i = 0; i < JIT_WSTAT; i++) {
			if (jit_wstat[i].pg == p && jit_wstat[i].writes) break;
			if (jit_wstat[i].writes < jit_wstat[least].writes) least = i;
		}
		if (i == JIT_WSTAT) { i = least; jit_wstat[i].pg = p; jit_wstat[i].writes = 0; jit_wstat[i].first_cycle = cycle; }
		jit_wstat_last = i;
	}
	jit_wstat[i].writes++;
}

static void jit_dir_rewatch(void);
static void jit_dir_unwatch(uword p);
static bool jit_ready;
static CPUI386 *jit_cpu;

// t386_pagemap, a byte per 4 KB page of the address space: translated code's accesses go inline to RAM if it is 0
// (loads: if it is >= 0). PM_SLOW (the sign bit) sends both to the slow path: on its own, for RAM pages just before
// MMIO or the end of RAM (where an access of 2 or 4 bytes may run on into them); with PM_NOT_RAM, for those.
// PM_ROM: the VGA BIOS's pages (i386.c's rom_wp), loads inline, stores to the slow path, where they are dropped.
enum { PM_RAM = 0, PM_CODE = 1, PM_CODE_NEXT = 2, PM_ROM = 0x20, PM_NOT_RAM = 0x40, PM_SLOW = 0x80,
       PM_IO = PM_SLOW | PM_NOT_RAM };
#define JIT_MAP_OWN (1u << 16)   // pages that can be RAM (256 MB): beyond, PM_IO alone (see T386_JIT_PAGEMAP)
static inline bool pm_io(uword p) { return (t386_pagemap[p] & PM_IO) == PM_IO; }

static inline unsigned jit_hash_of(uword lin) { return (lin ^ (lin >> 14)) & (JIT_HASH - 1); }

// Where indirect jumps (RET, JMP and CALL through a register or memory) find their block from translated code:
// sets of two entries by linear address, the newer first; filled by the dispatcher (the entry there before goes
// second, the second one out); an invalidated block's entry is emptied. The set: the top bits of the address, its
// high bits folded into its low ones, times 2^32 / phi. (lin ^ lin >> 10, at first, put pairs of Linux's console
// code that run for every line in one slot, each pushing the other out: 34 thousand trips through the dispatcher a
// second. Then the product's top bits alone, one entry a slot, 1024 of them: lynx parsing a page, with Linux's
// own, missed ~20 thousand times a second, its three busiest targets in one slot. Two entries a set and the fold:
// QEMU's trace of that parse, 6.2% of its indirect jumps missing -> 0.8% with 512 sets (the 16 KB of before),
// 0.2% with 1024. But 1024 took 16 KB more internal RAM, and Wi-Fi, which takes what's left when it starts, then
// moved files ~13% slower.) A big protected-mode system's 16-bit code (every RET a target, each call site its own)
// missed 512 sets nearly every time: typing in its text editor, 15 thousand trips through the dispatcher a second,
// 83% of them to an address without an entry; with 4096 sets 96% fewer. So now 4096, in PSRAM (128 KB; internal RAM
// 16 KB freed).
#ifdef JIT_IJC_BITS_OVR   // (measurement: another size)
#define JIT_IJC_BITS JIT_IJC_BITS_OVR
#else
#define JIT_IJC_BITS 12   // (sets)
#endif
#define JIT_IJC (1 << JIT_IJC_BITS)
#define JIT_IJC_MUL 0x9e3779b1u
static struct JitIjc { uword lin, cs_base, mode; u32 *code; } *jit_ijc;   // [2 * JIT_IJC] (jit_init)
// The sets given an entry with paging since the last TLB flush (jit_ijc_unmap marks only theirs stale; more than
// JIT_IJC_LIVE of them: all looked at)
#define JIT_IJC_LIVE 2048
static u16 *jit_ijc_live;
static int jit_ijc_nlive;
static inline void jit_ijc_note(unsigned set)
{
	if (jit_ijc_nlive < JIT_IJC_LIVE) jit_ijc_live[jit_ijc_nlive] = set;
	jit_ijc_nlive++;
}
// A TLB flush (a write to CR3: a few hundred a second while Linux forks, 65 a second while a big protected-mode
// system starts) ends what such an entry stands on, that its linear address holds its block's code: the page may be
// another now. But
// mostly it is not (the kernel's code, a program's own in its parent and child), and each entry emptied then cost a
// trip through the dispatcher and a block lookup when its jump next came. So paged entries stay, marked
// (JIT_IJC_STALE in mode: no jump matches one), with where their code was in RAM (jit_ijc_phys); the routine, missing,
// finding one for the address and CS but not the mode, asks t386_jit_h_ijc, which looks the address up as the
// dispatcher would (the TLB, else the page tables as they are when the jump is made: what a CPU does on the first
// use after a flush) and, the page being the same, takes the mark off. The entries from other pages the same way
// (jit_xentry, t386_jit_h_xval). Entries for code without paging stand on no TLB: they stay as they are. Serial
// "jit reval 0": all emptied, as before.
#define JIT_IJC_STALE 0x80000000u
static uword *jit_ijc_phys;   // [2 * JIT_IJC] (-1: a block across two pages, never kept)
static bool jit_ijc_paged;    // an entry for paged code was made or kept since the last flush (else none to mark)
int t386_jit_reval = 1;
static int jit_reval = 1;     // (as the routines in the cache were made with)
static long jit_stat_reval[4];   // jump cache entries kept so, and not (another page there); entries from other pages
u32 *t386_jit_h_ijc(uword lin, uword eip, uword key, uword mode);
u32 t386_jit_h_xval(u32 *xe);
// sets in use: 2^jit_ijc_bits of the JIT_IJC (serial "jit ijc 9..12", to compare: the routines made again)
int t386_jit_ijc_bits = JIT_IJC_BITS;
static int jit_ijc_bits = JIT_IJC_BITS;
static inline unsigned jit_ijc_hash(uword lin) { return (u32) ((lin ^ lin >> 15) * JIT_IJC_MUL) >> (32 - jit_ijc_bits); }

// The linear pages whose code has entries that hold until the next TLB flush (the jump cache's, the blocks' entries
// from other pages: jit_xentry), a bit each by a hash of the page number: an INVLPG for a page without one leaves
// them be (jit_lin_code_at, from t386_invlpg); one for a page that may have code empties everything, as a flush.
#define JIT_LIN_CODE 8192   // (bits)
static u8 jit_lin_code[JIT_LIN_CODE / 8];
static inline unsigned jit_lin_code_hash(uword pg) { return (pg ^ pg >> 13) & (JIT_LIN_CODE - 1); }
static inline void jit_lin_code_set(uword first, uword last)   // (a block's first and last byte)
{
	unsigned h = jit_lin_code_hash(first >> 12);
	jit_lin_code[h >> 3] |= 1 << (h & 7);
	if ((first ^ last) >> 12) {
		h = jit_lin_code_hash(last >> 12);
		jit_lin_code[h >> 3] |= 1 << (h & 7);
	}
}
static bool jit_lin_code_at(uword pg)
{
	const unsigned h = jit_lin_code_hash(pg);
	return jit_lin_code[h >> 3] >> (h & 7) & 1;
}

// The TLB was flushed: the indirect jump cache's entries for paged code may have another mapping now (marked, to
// be looked up again when next jumped to: above; the rest go)
static void jit_ijc_unmap(void)
{
	memset(jit_lin_code, 0, sizeof(jit_lin_code));
	if (!jit_reval) {
		memset(jit_ijc, 0xff, sizeof(*jit_ijc) * 2 * JIT_IJC);
		return;
	}
	if (!jit_ijc_paged) return;
	jit_ijc_paged = false;
	if (jit_ijc_nlive <= JIT_IJC_LIVE) {
		for (int i = 0; i < jit_ijc_nlive; i++)
			for (struct JitIjc *e = &jit_ijc[jit_ijc_live[i]]; e < &jit_ijc[jit_ijc_live[i] + 2]; e++)
				if ((e->mode & (JIT_IJC_STALE | JM_PAGED)) == JM_PAGED) e->mode |= JIT_IJC_STALE;
	} else {
		for (struct JitIjc *e = jit_ijc; e < jit_ijc + 2 * JIT_IJC; e++)
			if ((e->mode & (JIT_IJC_STALE | JM_PAGED)) == JM_PAGED) e->mode |= JIT_IJC_STALE;   // (not the empty ones)
	}
	jit_ijc_nlive = 0;
}

static void jit_rt_restore(void);

#ifdef T386_TRACE
// (a debugging build, DEFS=-DT386_TRACE) the dispatcher's last steps, invalidations and emptyings, in
// a ring; frozen when the guest reboots or real mode runs past 1 MB + 64 KB; serial "trace" prints it
#define JIT_TRACE_N 1024
enum { TR_BLOCK, TR_COLD, TR_INTERP, TR_INVAL, TR_FLUSH, TR_CORRUPT };
// (on the Tab5 in memory a restart keeps: after a panic, the trace up to it, frozen by the boot's reset vector)
#ifdef ESP_PLATFORM
#include "esp_attr.h"
#define JIT_TRACE_KEEP __NOINIT_ATTR
#else
#define JIT_TRACE_KEEP
#endif
static JIT_TRACE_KEEP struct JitTrace { u32 a, b, c; u8 kind; } jit_trace[JIT_TRACE_N];
static JIT_TRACE_KEEP u32 jit_trace_n, jit_trace_magic;
static bool jit_trace_frozen;
static void jit_trace_boot(void)   // (jit_init) a trace from before a restart kept, frozen
{
	if (jit_trace_magic == 0x7a11b0a7) {
		jit_trace_frozen = true;
	} else {
		jit_trace_magic = 0x7a11b0a7;
		jit_trace_n = 0;
	}
}
static inline void jit_tr(u8 kind, u32 a, u32 b, u32 c)
{
	if (jit_trace_frozen) return;
	struct JitTrace *t = &jit_trace[jit_trace_n++ & (JIT_TRACE_N - 1)];
	t->kind = kind, t->a = a, t->b = b, t->c = c;
}
void t386_trace_report(void (*out)(const char *))
{
	static const char *const names[] = { "block", "cold", "interp", "inval", "flush", "changed" };
	char line[96];
	snprintf(line, sizeof line, "trace: %u steps, %s", (unsigned) jit_trace_n, jit_trace_frozen ? "frozen" : "running");
	out(line);
	const u32 end = jit_trace_n;   // (as it is now: the guest may go on adding while this is printed)
	for (u32 k = end > JIT_TRACE_N ? end - JIT_TRACE_N : 0; k < end; k++) {
		const struct JitTrace *t = &jit_trace[k & (JIT_TRACE_N - 1)];
		snprintf(line, sizeof line, "%5u %-6s %08x %08x %08x", (unsigned) (end - k), names[t->kind],
			 (unsigned) t->a, (unsigned) t->b, (unsigned) t->c);
		out(line);
	}
}
void t386_trace_thaw(void) { jit_trace_frozen = false; jit_trace_n = 0; }
#define JIT_TR(kind, a, b, c) jit_tr(kind, a, b, c)
// each block's code summed when it is made and when a jump in it is patched, and all of them checked now and then
// (jit_sums_check): code that changes after that, by whatever wrote there, freezes the trace; serial "trace" shows
// the block, its words then
static u32 *jit_sums;
static JitBlock *jit_bad_block;
static u32 jit_bad_words[48], jit_bad_sum, jit_bad_now;
static void jit_sum_set(JitBlock *b);
static void jit_sum_of(const u32 *p);
static void jit_sums_check(void);
#define JIT_SUM_SET(b) jit_sum_set(b)
#define JIT_SUM_OF(p) jit_sum_of(p)
void t386_trace_bad(void (*out)(const char *))
{
	char line[96];
	if (!jit_bad_block) { out("code sums: all as made"); return; }
	snprintf(line, sizeof line, "code sums: block %08x (code %p) %08x, made %08x", (unsigned) jit_bad_block->lin,
		 (void *) jit_bad_block->code, (unsigned) jit_bad_now, (unsigned) jit_bad_sum);
	out(line);
	for (int i = 0; i < 48; i += 6) {
		snprintf(line, sizeof line, "  %08x %08x %08x %08x %08x %08x", (unsigned) jit_bad_words[i],
			 (unsigned) jit_bad_words[i + 1], (unsigned) jit_bad_words[i + 2], (unsigned) jit_bad_words[i + 3],
			 (unsigned) jit_bad_words[i + 4], (unsigned) jit_bad_words[i + 5]);
		out(line);
	}
}
#else
#define JIT_TR(kind, a, b, c)
#define JIT_SUM_SET(b)
#define JIT_SUM_OF(p)
#endif

#ifdef JIT_CALLCOUNT
// JIT_CALLCOUNT builds, serial "jit calls": the calls from translated code into C (through t386_jit_thunk, and the
// memory accesses' slow paths t386_jit_rd1 ...), by the function called and the place it was called from: a block's
// instruction, or for the shared routines that call for a block (jit_r_cf, jit_r_callc, jit_r_interp: the block's
// return address is at 12(sp) there) the block's call to them. Emptied with the cache (the places are gone then).
struct JitCc { u32 fn, site, via, n; };   // via: 1 + where in the shared routines the call was made, 0 from a block
#define JIT_CC_N 8192
static struct JitCc *jit_cc;
static u32 jit_cc_calls, jit_cc_lost, jit_cc_cleared, jit_cc_cycle0;
static volatile bool jit_cc_on;
static u32 jit_cc_in_rt(u32 pc);
void t386_jit_cc_note(u32 fn, u32 ra, u32 ra2)
{
	if (!jit_cc_on) return;
	jit_cc_calls++;
	const u32 via = jit_cc_in_rt(ra);
	if (via) ra = ra2;
	u32 h = (fn * 0x9e3779b1u ^ ra * 0x85ebca6bu) >> 19;
	for (int k = 0; k < 16; k++, h = (h + 1) & (JIT_CC_N - 1)) {
		struct JitCc *e = &jit_cc[h];
		if (!e->n) e->fn = fn, e->site = ra, e->via = via;
		else if (e->fn != fn || e->site != ra) continue;
		e->n++;
		return;
	}
	jit_cc_lost++;
}
#endif

// Empty the cache: all translations go.
static void jit_flush(void)
{
#ifdef JIT_CALLCOUNT
	if (jit_cc && jit_cc_on) memset(jit_cc, 0, sizeof(struct JitCc) * JIT_CC_N), jit_cc_cleared++;
#endif
	JIT_TR(TR_FLUSH, jit_generation, 0, 0);
	jit_rt_restore();
	jit_generation++;
	memset(jit_ijc, 0xff, sizeof(*jit_ijc) * 2 * JIT_IJC);
	if (jit_hash) memset(jit_hash, 0, sizeof(jbx) * JIT_HASH);
	jit_nblocks = 0;
	jit_nlinks = 0;
	jit_nolink = 0;
	jit_link_free = NULL;
	jit_cache_free = jit_cache_base;
	if (jit_page_blocks) memset(jit_page_blocks, 0, jit_pages * sizeof(jbx));
	if (jit_buckets) memset(jit_buckets, 0, (jit_pages << (12 - JIT_BUCKET_SHIFT)) * sizeof(jbx));
	if (t386_pagemap) {
		for (uword p = 0; p < jit_pages; p++)
			t386_pagemap[p] &= ~(PM_CODE | PM_CODE_NEXT);
	}
	if (jit_codelines) memset(jit_codelines, 0, jit_pages * 8);
	for (int i = 0; i < jit_nwatch; i++) {   // (the watched pages stay so)
		t386_pagemap[jit_watch_list[i]] |= PM_CODE;
		memset(jit_codelines + jit_watch_list[i] * 8, 0xff, 8);
	}
	if (jit_grave) memset(jit_grave, 0, sizeof(jbx) * JIT_GRAVE);
	jit_chunk_next = 0;
	jit_src_free = jit_src;
}

static bool jit_lines_code(uword addr, int len);

// the buckets that blocks with bytes in [addr, end) can start in
static inline uword jit_first_bucket(uword addr)
{
	return (addr > JIT_BLOCK_BYTES ? addr - JIT_BLOCK_BYTES : 0) >> JIT_BUCKET_SHIFT;
}
static inline uword jit_last_bucket(uword end)
{
	uword last = (end - 1) >> JIT_BUCKET_SHIFT, nb = jit_pages << (12 - JIT_BUCKET_SHIFT);
	return last < nb ? last : nb - 1;
}

// is there translated code exactly in [addr, addr + len)? (the lines first, then the blocks there)
static bool jit_bytes_code(uword addr, int len)
{
	if (!jit_lines_code(addr, len)) return false;
	uword end = addr + len;
	for (uword k = jit_first_bucket(addr); k <= jit_last_bucket(end); k++)
		for (JitBlock *b = jit_blk(jit_buckets[k]); b; b = jit_blk(b->bnext))
			if (b->phys < end && b->phys + b->nbytes > addr) return true;
	return false;
}

// is the block at lin self-modifying (see jit_smc)?
static bool jit_volatile(uword lin)
{
	unsigned h = jit_smc_hash(lin);
	return jit_smc[h].lin == lin && jit_smc[h].count >= JIT_SMC_TIMES && (u32) jit_cpu->cycle - jit_smc[h].last < JIT_SMC_HOLD;
}

// Code is translated once it has been reached t386_jit_hot times (from the dispatcher; counted by physical address,
// in a table where others may share its count): a large protected-mode program runs much of its code a few times
// only, and translating it all filled the cache over and over. Until then the fast path runs it, JIT_COLD_RUN
// instructions at a time.
int t386_jit_hot = 8;   // (serial "jit hot N")
#define JIT_COLD_RUN 8
static u8 *jit_heat;   // [8192]
static bool jit_warm(uword phys, bool count)
{
	u8 *h = &jit_heat[(phys * 0x9e3779b1u) >> 19];
	if (*h >= t386_jit_hot) return true;
	if (count) (*h)++;
	return false;
}

// is there translated code in [addr, addr + len)?
static bool jit_lines_code(uword addr, int len)
{
	for (uword l = addr >> 6; l <= (addr + len - 1) >> 6; l++)
		if (l < jit_pages * 64 && (jit_codelines[l >> 3] >> (l & 7) & 1)) return true;
	return false;
}

static void jit_set_lines(uword addr, uword len)
{
	for (uword l = addr >> 6; l <= (addr + len - 1) >> 6; l++)
		if (l < jit_pages * 64) jit_codelines[l >> 3] |= 1 << (l & 7);
}

// page p's lines, from the blocks still there
static void jit_page_lines(uword p)
{
	if (jit_watched(p)) { memset(jit_codelines + p * 8, 0xff, 8); return; }
	memset(jit_codelines + p * 8, 0, 8);
	for (JitBlock *b = jit_blk(jit_page_blocks[p]); b; b = jit_blk(b->pnext[b->phys >> 12 == p ? 0 : 1])) {
		uword a = b->phys, e = b->phys + b->nbytes;
		if (a < p << 12) a = p << 12;
		if (e > (p + 1) << 12) e = (p + 1) << 12;
		jit_set_lines(a, e - a);
	}
}

static void jit_make_fstores(void);
static void jit_make_routines(void);
static void jit_rt_save(void);
static void jit_make_vga_writes(void);
static void jit_make_shared(void);
static u32 *jit_r_ijc, *jit_r_stop, *jit_r_interp, *jit_r_callc;   // the shared routines blocks jump to (jit_make_shared)
static u32 *jit_r_x87wb;   // an x87 run's registers written back (jx_run), the state described by the two words after the call
static u32 *jit_r_ldseg;   // ... loads a data segment register from jit_segc (jt_seg_load)
static u32 *jit_r_cf, *jit_r_cond;   // ... and call: CF, a condition, of flags not known in the block (jt_cf, jt_cond)
static u32 *jit_r_condk[8];          // ... the conditions worked out in the cache, by Jcc's nibble >> 1 (2, 4, 6, 7)
static u32 *jit_r_tlb[2][3], *jit_r_tlbs[6][2][3];   // (jit_r_tlbs: the segment's base added to t0 first)
static u32 *jit_r_tlbg[2];   // a group's lookup (jt_grp_lead)
static u32 *jit_t_grp[4];    // ... and where it goes when it finds nothing (t386_jit_grpr, t386_jit_grpw; 2, 3: with paging)
static u32 *jit_t_prd[3], *jit_t_pwr[2][3], *jit_t_prmw[3], *jit_t_leave, *jit_t_leave_f;   // (trampolines: jit_tramp)
static u32 *jit_t_exit[5];   // leave with a reason, the x86 address in the word after the call (jt_exit)
static u32 *jit_t_lexit;     // ... EXIT_LINK, a linkable exit not linked yet (jt_link_exit_cs)
static u32 *jit_t_lexit_f;   // ... EXIT_LINKF, one with the flags' store before it (jt_link_exit_fl)
static u32 *jit_t_bexit;     // ... EXIT_BUDGET at the block's start (its stub, one word: the dispatcher finds the address)
static u32 *jit_t_cprd[3][32], *jit_t_cpwr[2][3][32];   // the compact stubs' routines, by size and register
static u32 *jit_r_push[2][2][9];   // with paging, a push (jt_push_call): 16-bit stack or not, 2 or 4 bytes, of a0, s1-s8
static u32 *jit_r_pop[2][2][18];   // ... a pop (jt_pop_call): into a0, a1, s1-s8, or (2 bytes) the low half of s1-s8

#ifndef T386_JIT_CACHE_MAX
#define T386_JIT_CACHE_MAX T386_JIT_CACHE_SIZE
#endif
// the piece of memory shared out: a block of the table (and its two links, unless lent memory holds the links) per
// `per` bytes of code cache. Only with the cache empty (no block, no link: jit_flush).
static void jit_split(size_t per)
{
	if (t386_jit_lshare) jit_lshare = t386_jit_lshare < 8 ? 8 : t386_jit_lshare > 32 ? 32 : t386_jit_lshare;
	if (per < 96) per = 96;
	if (per > 512) per = 512;
	size_t n = (size_t) ((unsigned long long) jit_arena_size * 16 /
			     ((per + sizeof(JitBlock)) * 16 + (jit_lent ? 0 : jit_lshare * sizeof(JitLink))));
	if (n > 65000) n = 65000;   // (jit_chunk's numbers)
	if (jit_lent && n > jit_lent_size / (2 * sizeof(JitLink))) n = jit_lent_size / (2 * sizeof(JitLink));
	jit_per_block = per;
	jit_max_blocks = (int) n;
	jit_blocks = (JitBlock *) (((uintptr_t) jit_arena_end & ~(uintptr_t) 63) - n * sizeof(JitBlock));   // (a record a cache line)
	jit_max_links = jit_lent ? (int) (2 * n) : (int) (n * jit_lshare / 16);
	jit_links = jit_lent ? jit_lent : (JitLink *) ((u8 *) jit_blocks - jit_max_links * sizeof(JitLink));
	jit_cache_end = (u32 *) ((uintptr_t) (jit_lent ? (void *) jit_blocks : (void *) jit_links) & ~(uintptr_t) 63);
	jit_cache_size = (size_t) ((u8 *) jit_cache_end - (u8 *) jit_cache);
}

// the platform's piece for the links, if it has one to lend now (with the cache empty; jit_split follows)
static bool jit_borrow(void)
{
#ifdef T386_JIT_BORROW
	size_t n = 0;
	void *p = jit_lent ? NULL : T386_JIT_BORROW(&n);
	if (p) {
		jit_lent = (JitLink *) p;
		jit_lent_size = n;
		return true;
	}
#endif
	return false;
}

// The code cache's size (in bytes, a multiple of 64 KB): T386_JIT_CACHE_SIZE, or with T386_JIT_ROOM what the room left
// by the tables holds, a JitBlock and two JitLinks in the table for each JIT_CACHE_PER_BLOCK bytes of code (the
// pagemap among the tables unless map_made)
static size_t jit_cache_bytes(bool map_made)
{
#ifdef T386_JIT_ROOM
	const size_t room = T386_JIT_ROOM();
	const size_t tables = sizeof(jbx) * (JIT_HASH + jit_pages + (jit_pages << (12 - JIT_BUCKET_SHIFT))) +
			      (map_made ? 0 : 1 << 20) + jit_pages * 8 + sizeof(*jit_smc) * JIT_SMC +
			      sizeof(*jit_dynimm) * JIT_DYNIMM + 8192 + sizeof(jbx) * JIT_GRAVE + JIT_SRC_BYTES;
	// (all of the tables jit_init makes: the room left after the cache is what Wi-Fi's buffers, uploads and the disks
	// need, and when PSRAM runs out they take internal RAM, which the card's DMA needs. Leaving out jit_src and
	// jit_grave, the room was 0.5 MB less: the web page's card reads failed for want of a DMA buffer.)
	const size_t per = JIT_CACHE_PER_BLOCK + sizeof(JitBlock) + 2 * sizeof(JitLink) +
			   sizeof(u16) * (JIT_CACHE_PER_BLOCK >> JIT_CHUNK_SHIFT);   // (jit_chunk)
	size_t n = room > tables ? (room - tables) / per * JIT_CACHE_PER_BLOCK & ~(size_t) 0xffff : 0;
	if (n < T386_JIT_CACHE_SIZE) n = T386_JIT_CACHE_SIZE;
	if (n > T386_JIT_CACHE_MAX) n = T386_JIT_CACHE_MAX;
	return n;
#else
	(void) map_made;
	return T386_JIT_CACHE_SIZE;
#endif
}

#ifndef T386_JIT_ALLOC_HOT
#define T386_JIT_ALLOC_HOT(bit, n) t386_jit_alloc(n)
#endif

// The indirect jump cache in another piece of memory (as large), between two steps: empty there, and before any
// translated code runs again the routines that hold its address are made anew and the cache emptied (jit_exec_in).
// Returns the old piece.
static bool jit_ijc_moved;
size_t t386_jit_ijc_bytes(void) { return sizeof(*jit_ijc) * 2 * JIT_IJC; }
void *t386_jit_ijc_move(void *to)
{
	void *old = jit_ijc;
	memset(to, 0xff, sizeof(*jit_ijc) * 2 * JIT_IJC);
	jit_ijc = (struct JitIjc *) to;
	jit_ijc_nlive = 0;
	jit_ijc_moved = true;
	return old;
}

static void jit_ff_test(void);   // (jit x87ff: the FPU's flags as it needs them)
static bool jit_init(CPUI386 *cpu)
{
	if (jit_ready) return true;
#ifdef T386_TRACE
	jit_trace_boot();
#endif
	jit_cpu = cpu;
	jit_pages = cpu->phys_mem_size >> 12;
	// the pagemap first (the platform's: the room left for the rest is measured after it)
	uword map_n = 1u << 20;   // (its bytes to set)
	u8 *map = NULL;
#ifdef T386_JIT_PAGEMAP
	if ((map = T386_JIT_PAGEMAP(PM_IO)))
		map_n = JIT_MAP_OWN;
#endif
	// the cache and the tables of blocks and links: what a cache with a block per JIT_CACHE_PER_BLOCK bytes and its
	// tables take, in one piece (jit_split)
	jit_cache_size = jit_cache_bytes(map != NULL);
	if (!map) map = (u8 *) t386_jit_alloc(1 << 20);
	jit_max_blocks = jit_cache_size / JIT_CACHE_PER_BLOCK > JIT_MIN_BLOCKS ? jit_cache_size / JIT_CACHE_PER_BLOCK : JIT_MIN_BLOCKS;
	jit_arena_size = jit_cache_size + (sizeof(JitBlock) + 2 * sizeof(JitLink)) * jit_max_blocks;
	jit_hash = (jbx *) t386_jit_alloc(sizeof(jbx) * JIT_HASH);
	jit_chunk = (u16 *) t386_jit_alloc(sizeof(u16) * ((jit_arena_size >> JIT_CHUNK_SHIFT) + 1));   // (NULL: searched)
	jit_ijc = (struct JitIjc *) T386_JIT_ALLOC_HOT(2, sizeof(*jit_ijc) * 2 * JIT_IJC);
	jit_ijc_live = (u16 *) t386_jit_alloc(sizeof(u16) * JIT_IJC_LIVE);
	jit_ijc_phys = (uword *) t386_jit_alloc(sizeof(uword) * 2 * JIT_IJC);   // (NULL: no entry kept)
	if (!jit_ijc_phys) jit_reval = t386_jit_reval = 0;
	jit_page_blocks = (jbx *) T386_JIT_ALLOC_HOT(4, sizeof(jbx) * jit_pages);
	// (t386_wmay after the buckets, in their memory: a small one of its own came out of internal RAM on the Tab5,
	// and the jump cache no longer fitted there)
	const size_t nbuckets = sizeof(jbx) * (jit_pages << (12 - JIT_BUCKET_SHIFT));
	jit_buckets = (jbx *) t386_jit_alloc(nbuckets + jit_pages / 8 + 1);
	t386_wmay = jit_buckets ? (u8 *) jit_buckets + nbuckets : NULL;
	if (t386_wmay) memset(t386_wmay, 0xff, jit_pages / 8 + 1);
	jit_codelines = (u8 *) T386_JIT_ALLOC_HOT(4, jit_pages * 8);
	jit_smc = (struct JitSmc *) t386_jit_alloc(sizeof(*jit_smc) * JIT_SMC);
	jit_dynimm = (struct JitDynimm *) t386_jit_alloc(sizeof(*jit_dynimm) * JIT_DYNIMM);
	jit_dynimm_pages = (u32 *) t386_jit_alloc(128 * sizeof(u32));
	jit_safew = (struct JitSafew *) t386_jit_alloc(sizeof(*jit_safew) * JIT_SAFEW);
	jit_pgen = (u32 *) t386_jit_alloc(sizeof(u32) * JIT_PGEN);
	jit_heat = (u8 *) t386_jit_alloc(8192);
	jit_grave = (jbx *) t386_jit_alloc(sizeof(jbx) * JIT_GRAVE);
	jit_src = (u8 *) t386_jit_alloc(JIT_SRC_BYTES);   // (without them, no block is revived)
	// the cache last, in what the tables left (smaller if no piece of memory is that big)
	while (!(jit_cache = (u32 *) t386_jit_alloc(jit_arena_size)) && jit_arena_size > T386_JIT_CACHE_SIZE + (1 << 20))
		jit_arena_size -= 1 << 18;
	if (!jit_cache || !jit_hash || !jit_ijc || !jit_ijc_live || !jit_page_blocks || !jit_buckets || !map || !jit_codelines ||
	    !jit_smc || !jit_dynimm || !jit_dynimm_pages || !jit_heat || !jit_safew || !jit_pgen) {
		fprintf(stderr, "jit: no memory, not used\n");
		t386_jit_enabled = false;
		return false;
	}
	jit_arena_end = (u8 *) jit_cache + jit_arena_size;
	jit_borrow();
	jit_split(t386_jit_per_block >= 96 && t386_jit_per_block <= 512 ? (size_t) t386_jit_per_block : JIT_PER_BLOCK_FIRST);
	// not RAM: beyond it, and the VGA window (tiny386 keeps its own data in that part of the RAM array)
	for (uword p = 0; p < map_n; p++)
		map[p] = p >= jit_pages || (p >= 0xa0 && p < 0xc0) ? PM_IO : PM_RAM;
	for (uword p = 0; p + 1 < (1u << 20) && p < map_n; p++)   // the RAM page before VGA memory, and the last one
		if (map[p] == PM_RAM && map[p + 1] == PM_IO) map[p] = PM_SLOW;
	for (uword p = 0xc0; p < 0xc0 + ((cpu_rom_wp_len + 0xfff) >> 12) && p < map_n; p++) map[p] |= PM_ROM;
	t386_pagemap = map;
	jp = jit_cache;
	jlimit = jit_cache_end;
	joverflow = false;
	memset(jit_dynimm, 0xff, sizeof(*jit_dynimm) * JIT_DYNIMM);
	jit_ff_test();
	jit_make_routines();
	jit_rt_save();
	jit_cache_base = jp;
	t386_jit_sync(jit_cache, (u8 *) jp - (u8 *) jit_cache);
	jit_flush();
	jit_watch = (u8 *) t386_jit_alloc((jit_pages + 7) / 8);
	ftlb_dir_rewatch = jit_dir_rewatch;
	ftlb_dir_unwatch = jit_dir_unwatch;
	ftlb_on_flush = jit_ijc_unmap;
	ftlb_on_invlpg = jit_lin_code_at;
	jit_ready = true;
	return true;
}

// (phys: where lin is in RAM now; with paging the same linear address can hold other code)
static long jit_stat_finds, jit_stat_found, jit_stat_probes;   // lookups, those that found a block, blocks looked at
static JitBlock *jit_find(uword lin, uword cs_base, u8 mode, uword phys)
{
	jit_stat_finds++;
	jbx *const head = &jit_hash[jit_hash_of(lin)];
	JitBlock *b;
	for (jbx *pp = head; (b = jit_blk(*pp)); pp = &b->hnext) {
		jit_stat_probes++;
		if (b->lin == lin && b->cs_base == cs_base && b->mode == mode && b->phys == phys && !b->dead) {
			jit_stat_found++;
			if (pp != head) {   // to the front: found first next time
				*pp = b->hnext;
				b->hnext = *head;
				*head = jit_bx(b);
			}
			return b;
		}
	}
	return NULL;
}

// Patch an exit (two instructions at slot) to jump to target.
// Code the dispatcher makes or patches (new blocks, links into them, their entries from other pages, routine
// copies) is made executable in one go just before translated code runs again (jit_sync_flush, before
// t386_jit_enter): one critical section and one fence.i for all of it (a big protected-mode system's startup
// synced 8-17 thousand times a second, 3-7% of core 1). Changes that blocks running now may reach (invalidations,
// unlinks) sync at once.
#define JIT_SYNC_Q 8
static void *jit_syncq_p[JIT_SYNC_Q];
static size_t jit_syncq_n[JIT_SYNC_Q];
static int jit_syncq;
#ifndef T386_JIT_SYNC_MANY
static void t386_jit_sync_many(void *const *p, const size_t *n, int count)
{
	for (int i = 0; i < count; i++) t386_jit_sync(p[i], n[i]);
}
#endif
static void jit_sync_flush(void)
{
	if (!jit_syncq) return;
	t386_jit_sync_many(jit_syncq_p, jit_syncq_n, jit_syncq);
	jit_syncq = 0;
}
static void jit_sync_later(void *p, size_t n)
{
	if (jit_syncq == JIT_SYNC_Q) jit_sync_flush();
	jit_syncq_p[jit_syncq] = p;
	jit_syncq_n[jit_syncq++] = n;
}

// A linkable exit (two words: jal ra to jit_t_lexit, the x86 address) now a jump to target: a jal if it is near
// enough (the address stays), else auipc / jalr in both words
static void jit_jump_words(u32 *at, const u32 *target)
{
	int off = (int) ((const u8 *) target - (const u8 *) at);
	if (off >= -(1 << 20) && off < (1 << 20)) {
		at[0] = rv_jal(off, X0);
	} else {
		s32 lo = (s32) ((u32) off << 20) >> 20;
		at[0] = ((u32) off - (u32) lo) | (u32) T6 << 7 | 0x17;   // auipc t6, hi
		at[1] = RV_I(lo, T6, 0, X0, 0x67);                       // jalr x0, lo(t6)
	}
}
static void jit_patch_jump(u32 *slot, const u32 *target)
{
	jit_jump_words(slot, target);
	jit_sync_later(slot, 8);   // (the dispatcher's: before translated code runs again)
	JIT_SUM_OF(slot);
}

// A link from an exit with the flags' store before it (JitLink.store) into a block that overwrites the flags unread
// (JitBlock.dead_in): the jump goes where the call was, and nothing is stored on the way (serial "jit flrelax 4").
// What the block does first can't change while the link skips: a write to its code makes it dead, and then
// (jit_link_unskip) the flags are stored again before whatever is at its address next.
static void jit_link_skip(JitLink *l, const u32 *target, bool later)
{
	jit_jump_words(l->slot - 1, target);
	if (later) jit_sync_later(l->slot - 1, 8);   // (the dispatcher's: before translated code runs again)
	else t386_jit_sync(l->slot - 1, 8);
	JIT_SUM_OF(l->slot);
}
static bool jit_link_skips(const JitLink *l) { return l->store && l->slot[-1] != l->store; }
// ... and the call back, the jump after it as any link's (now: not only the dispatcher's)
static void jit_link_unskip(JitLink *l, const u32 *target)
{
	l->slot[-1] = l->store;
	jit_jump_words(l->slot, target);
	t386_jit_sync(l->slot - 1, 12);
	JIT_SUM_OF(l->slot);
}

// Arithmetic flags at exits that only a fault takes (serial "jit flrelax 0|1|2"; the blocks are made again). With
// paging every memory access may fault and leave its block, so an instruction's flags had to be kept for each
// access after it, even when the next ADD or CMP overwrites them unread: most of the flags' work was for page
// faults that never came (a 3D game under a DOS extender: 4% of the time). 1: a read counts as it does without paging,
// where it can't leave the block. 2: nor does a plain store (MOV, PUSH, POP to memory).
// What it changes: at a page fault of such an access (2: also at a store into translated code, which leaves for the
// interpreter to do it), CF PF AF ZF SF OF may be an earlier instruction's when the code after the access, as it was
// translated, overwrites them before it reads them. A fault handler finds them so in the frame's EFLAGS and gives
// them back to code that doesn't read them; a debugger showing the faulting instruction's flags would show those.
// With 2, a store that turns a later instruction of its own block into one that reads the flags gets them so too
// (none seen). The other flags (IF, DF, TF, IOPL...) are exact, and all of them are without paging, at every other
// exit and under the trap flag. 0: exact everywhere.
// 3: 2, and without paging too a plain store keeps no flags for the one way it leaves its block there, a store
// into translated code (3D games under DOS extenders and every real-mode program run without paging; before,
// each of their stores kept the flags of the instruction before it alive). The flags after such a store are as above.
// 4: 3, and a block's end doesn't store its last flags when it jumps straight into a block that overwrites them
// before anything in it reads them or (by the rules above) can leave it: the call that stores them is part of
// each linkable exit, and such a link jumps from its place (jt_link_exit_fl, jit_link_skip). What it changes: an
// interrupt taken at the start of such a block (its entry found no instructions left for the step) pushes the
// arithmetic flags of an earlier instruction, and the block overwrites them when it goes on; a fault of that
// block's first reads or plain stores finds them so too. When the block's code is written to, the links into it
// store the flags again (jit_invalidate), so whatever is there next has them exact (a debugger's breakpoint).
// 5 (the default): 4, and a read-modify-write of memory (ADD [m], r; INC [m]; SHL [m], 1...) counts as a
// plain store does. When it leaves its block (a fault, or its bytes aren't plain RAM: the interpreter does the
// instruction again from its start), the flags before it are an earlier instruction's unless it or the code after
// it, as translated, reads them: ADD, OR, AND, SUB, XOR and NEG overwrite all six themselves, INC and DEC all but CF.
// Before, a block that began with one took the flags in, and every jump into it stored them first.
int t386_jit_flrelax = 5;
static int jit_flrelax = 5;
// INC and DEC keep CF and set the other flags. Serial "jit flcf": 0 as at first (an INC or DEC reads the flags
// before it, whatever follows: at a block's start, CF through jit_r_cf, a call into C when the flags there are
// lazy); 1 CF and the other flags followed apart in a block (pass 2), so an INC or DEC whose flags are overwritten
// before anything reads them asks for no CF, and the instructions before it keep none for it; 2 and jit_r_cf works
// CF out itself for the commonest lazy flags (SUB/CMP, ADD, AND/OR/XOR/TEST); 3 and the
// conditions of flags not known in the block (a Jcc or SETcc at a block's start, or after BT) are worked out in
// the cache too where the lazy state gives them at once (jit_r_condk: ZF and SF always, the signed orders after
// SUB/CMP and the logical operations; CF through jit_r_cf), in C (jit_r_cond) only for OF, PF and the rest;
// 4 (the default) and an INC or DEC whose flags are read, with the flags before it in cpu->cc (a block's
// start), leaves CF there: no call to jit_r_cf for it, the store of its flags makes cpu->cc's CF plain if it is
// lazy (PF_INCC, PF_DECC), and CF is asked for only if something in the block reads it. Before, a loop's
// `dec ecx / jnz` block fetched CF every time round to store it back.
int t386_jit_flcf = 4;
static int jit_flcf = 4;

// With paging, the accesses of a block at one base's addresses share a TLB lookup (jt_grp_try); serial "jit grp":
// 0 none, 1 groups of two accesses not on the stack or three of any kind, 2 (the default) of any two
int t386_jit_grp = 2;
static int jit_grp = 2;
// Without paging the same, with one check of the page map (jt_grp_lead; three accesses or more: a lookup is some
// fifteen instructions); serial "jit grpu": 0 none, 1 accesses with 16-bit addresses (real mode's, a 16-bit
// stack's), 2 (the default) those with 32-bit addresses too (protected mode without paging: a DOS extender's)
int t386_jit_grpu = 2;
static int jit_grpu = 2;
static int jit_rvc = 1;   // (t386_jit_rvc as the code in the cache was made with)
static int jit_live = 1;  // (t386_jit_live, the same)
static u8 *jit_mem_at;    // guest RAM's host address as the code in the cache has it (jt_host_hi)
// blocks with groups, groups, their accesses as planned, and as made; lookups that went to C, those of them the
// block was left for, blocks made again without groups
static long jit_stat_grp[7];
// The blocks (by linear address) to make without groups: left too often for what a group can't have (t386_jit_h_grp)
#define JIT_GRP_OFF 256
static uword jit_grp_off[JIT_GRP_OFF];   // (the address + 1: 0 is none)
static bool jit_grp_hold;   // the next block made is the rest of one left at a group's lookup: without groups
#define JIT_GRP_FAILS 8     // a block is left so this often, each time within JIT_GRP_SOON of the last: no groups
#define JIT_GRPU_FAILS 1    // ... without paging (what its check refuses is refused again: the same stack, the same page)
#define JIT_GRP_SOON 16     // (cpu->cycle >> 20: millions of instructions)
static inline unsigned jit_grp_off_hash(uword lin) { return (lin ^ lin >> 8) & (JIT_GRP_OFF - 1); }

// With paging, a direct jump into another page's block goes through that block's xentry, made here when it is first
// linked so: it goes on into the block if no TLB flush came since the dispatcher last found the block for its linear
// address (its physical page as then: an OS changes page tables, then empties the TLB) and the TLB is the one for the
// same privilege level; else it leaves for the dispatcher (EXIT_JUMP), which finds the block anew (and brings the
// two words up to date) or another one. The jump cache's entries hold as long, by the same reasoning (jit_ijc_unmap).
// (Before, these jumps all went through the dispatcher: some 30 thousand a second while Linux's console prints.)
// On by default. They were off for a while: Linux crashed the translator under qemu-riscv32 with them on, and the
// firmware stopped twice on the Tab5. But qemu crashed with them off too, and the stops came from the code sync
// (t386_i386.c, since fixed); since then Linux ran 12 boots with a mixed load with them on, no failure. Serial
// "jit xlink 0" turns them off.
#ifndef T386_JIT_XLINK
#define T386_JIT_XLINK 3
#endif
// Paged accesses' TLB lookups: 1, in the block itself (jt_ptlb: no call and return, more code); 0, through the
// routines (jit_r_tlb). Serial "jit tlbinline N"; a change empties the code cache (jit_exec_in, on core 1).
#ifndef T386_JIT_TLB_INLINE
#define T386_JIT_TLB_INLINE 0
#endif
int t386_jit_tlb_inline = T386_JIT_TLB_INLINE;
// Paged writes beside translated code done in translated code (jit_emit_ctagw): serial "jit ctagw 0|1" (the
// routines are made again with the cache, when it is next emptied: jit_exec_in empties it on a change)
int t386_jit_ctagw = 1;
// ... and read-modify-writes there (ADD [m], r ...: jit_t_prmw's routine checks the same before C): serial
// "jit ctagrmw 0|1", made again as "jit ctagw"
int t386_jit_ctagrmw = 1;
static int jit_ctagrmw = 1;
static long jit_stat_prmw[2];   // read-modify-writes that went to C (t386_jit_h_prmw); of those, to a page with code
int t386_jit_idle = 1;            // (serial "jit idle N") loops that only wait halt the CPU (jit_idle_check)
uint32_t t386_jit_idle_halts;     // ... how often (serial "S")
static int jit_ctagw = 1;
static int jit_tlb_inline = T386_JIT_TLB_INLINE;   // (what the cache's blocks were made with)
// A paged access checks a direct region before the TLB (t386_fast.h, struct ftlb_dir) if the address it has as its
// block is made lies in one: that region (jt_sample: the address from the registers as they are then, at the block's
// start; an access is in the same region nearly every time, the stack's in the stack's, a texture's in the heap's).
// Others look the page up as before: the check would only add to them. When a large region is first found the
// cache is emptied, for the blocks made before it (jit_exec).
static uword jt_sample;       // the linear address of the access whose address was last made (jt_ea, jt_stack_ea,
static bool jt_sample_ok;     // jt_grp_ea), as the registers are now
static int jt_dir_k;          // the TLB of the block being made (1: privilege level 3)
static u32 jit_dir_flushed;   // cpu->cycle when the cache was emptied for a new region
static long jit_stat_dirsites;   // accesses translated with a region's check
// the region the sampled address is in, for a read or a write of bytes from it, or -1
static int jt_dir_slot(int write, int bytes)
{
	if (!jt_sample_ok || !t386_dir) return -1;
	jt_sample_ok = false;
	const struct ftlb_dir *const d = ftlb_tabs[jt_dir_k].dir;
	for (int i = 0; i < FTLB_DIRS; i++)
		if (write ? jt_sample - d[i].wlo < d[i].wlim && jt_sample + bytes - 1 - d[i].wlo < d[i].wlim
			  : jt_sample - d[i].rlo < d[i].rlim && jt_sample + bytes - 1 - d[i].rlo < d[i].rlim) {
			jit_stat_dirsites++;
			return i;
		}
	return -1;
}
static int jit_dir_was = 1;   // (t386_dir when the cache's blocks were made)
static int jit_d32_was = 1;   // (t386_d32_mode likewise: t386_d32.h)
int t386_jit_xlink = T386_JIT_XLINK;   // (serial "jit xlink N") 1: links into other pages' blocks (jit_xentry); 2: blocks across a
                          // page's end (jit_crossing_ok)
static u32 *jit_xentry(JitBlock *b)
{
	if (!(t386_jit_xlink & 1)) return NULL;
#ifdef T386_TRACE
	return NULL;   // (the code sums take what follows a block for its own: jit_sums_check)
#endif
	if (!(b->mode & JM_PAGED)) return b->code;   // (never asked: its two words are a guarded block's, JitBlock.entry)
	if (b->xentry) return b->xentry;
	if (jit_cache_end - jit_cache_free < 4096 + (56 << 10) / 4 + 32) return NULL;   // (what jit_translate leaves free)
	u32 *x = jit_cache_free;
	jp = x;
	jlimit = x + 32;
	joverflow = false;
	b->xepoch = ftlb_flushes;
	b->xmap = (u32) (uintptr_t) ftlb;
	jit_lin_code_set(b->lin, b->lin + b->nbytes - 1);
	e_li(T6, (u32) (uintptr_t) &b->xepoch);
	e_lw(A0, T6, 0);
	e_lw(A1, T6, 4);
	u32 *other_tlb = e_branch(BNE, A1, R_MAP);
	e_li(A1, (u32) (uintptr_t) &ftlb_flushes);
	e_lw(A1, A1, 0);
	u32 *flushed = e_branch(BNE, A0, A1);
	const u32 *const on = jp;
	{
		int off = (int) ((const u8 *) b->code - (const u8 *) jp);
		s32 lo = (s32) ((u32) off << 20) >> 20;
		e_auipc(T6, (u32) off - (u32) lo);
		e_jalr(X0, T6, lo);
	}
	j_bind(other_tlb, jp);
	j_bind(flushed, jp);
	if (jit_reval) {   // its page still the same, looked up now (t386_jit_h_xval: the two words brought up to date)
		e_mv(A0, T6);
		e_call((const void *) t386_jit_h_xval);
		e_branch_to(BNE, A0, X0, on);
	}
	e_li(A1, b->lin - b->cs_base);   // (the eip)
	e_li(A0, EXIT_JUMP);
	{
		u32 t = (u32) (uintptr_t) t386_jit_exit;
		s32 lo = (s32) (t << 20) >> 20;
		e_lui(T6, t - (u32) lo);
		e_jalr(X0, T6, lo);
	}
	if (joverflow) return NULL;
	jit_cache_free = jp;
	jit_sync_later(x, (u8 *) jp - (u8 *) x);
	return b->xentry = x;
}

// A write over many blocks (a program loaded over another's code): their pages' lists and lines once, at its end,
// not once a block (each a walk of the page's list: a game's or FreeDOS's installer's pages hold hundreds)
#define JIT_BATCH_PAGES 16
static bool jit_batch;
static uword jit_batch_pages[JIT_BATCH_PAGES];
static int jit_batch_n;
static bool jit_batch_page(uword p)   // is page p (now) one whose dead blocks go at the write's end?
{
	if (!jit_batch) return false;
	for (int i = 0; i < jit_batch_n; i++)
		if (jit_batch_pages[i] == p) return true;
	if (jit_batch_n == JIT_BATCH_PAGES) return false;
	jit_batch_pages[jit_batch_n++] = p;
	return true;
}
static void jit_batch_end(void)
{
	for (int i = 0; i < jit_batch_n; i++) {
		const uword p = jit_batch_pages[i];
		for (jbx *q = &jit_page_blocks[p]; *q;) {
			JitBlock *const o = jit_blk(*q);
			const int k = o->phys >> 12 == p ? 0 : 1;
			if (o->dead) *q = o->pnext[k]; else q = &o->pnext[k];
		}
		if (!jit_page_blocks[p] && !jit_watched(p)) t386_pagemap[p] &= ~PM_CODE;
		jit_page_lines(p);
	}
	jit_batch = false;
	jit_batch_n = 0;
}

// Every jump into b back to its exit (a jal to jit_t_lexit, the x86 address), and its link for another
static void jit_unlink_into(JitBlock *b)
{
	for (JitLink *l = b->links, *next; l; l = next) {   // back to jit_t_lexit, and the link for another
		next = l->next;
		if (l->store) l->slot[-1] = l->store;   // (jit_link_skip)
		l->slot[0] = rv_jal((int) ((u8 *) l->rt - (u8 *) l->slot), RA);
		l->slot[1] = b->lin - b->cs_base;   // (its x86 address: overwritten by a far jump)
		t386_jit_sync(l->slot - (l->store != 0), l->store ? 12 : 8);
		JIT_SUM_OF(l->slot);
		l->next = jit_link_free;
		jit_link_free = l;
	}
	b->links = NULL;
}

static bool jit_write_operand(const JitBlock *b);
// Unlink every jump into b (they go back to their stubs) and take it out of the table and the page lists.
static void jit_invalidate(JitBlock *b)
{
	if (b->dead) return;
	b->dead = 1;
	jit_stat_invalidated++;
	{
		unsigned i = jit_inv_n++ & 31;
		jit_inv_log[i].lin = b->lin;
		jit_inv_log[i].nbytes = b->nbytes;
		jit_inv_log[i].waddr = jit_waddr;
		jit_inv_log[i].wlen = jit_wlen;
		jit_inv_log[i].cs = jit_cpu->seg[SEG_CS].sel;
		jit_inv_log[i].eip = jit_cpu->next_ip;
		jit_inv_log[i].age = jit_cpu->cycle - b->born;
	}
	JIT_TR(TR_INVAL, b->lin, jit_waddr, jit_wlen << 16 | b->nbytes);
	{   // self-modifying?
		u32 now = jit_cpu->cycle;
		struct JitSmc *m = &jit_smc[jit_smc_hash(b->phys)];
		const bool again = m->lin == b->phys, soon = now - m->last < JIT_SMC_SOON;
		bool operand = false;
		if (jit_wlen && jit_wlen <= 4 && now - b->born < JIT_DYN_SOON) {   // (a write did it: jit_waddr; see jit_dynimm)
			// into an operand of a block made not long ago: the program rewrites it. The next translation reads it
			// where it is, and this one, which has its value, is of no use again (jit_revive). The block isn't
			// self-modifying for that.
			operand = jit_write_operand(b);
			if (operand) {
				jit_dynimm_add(jit_waddr, jit_wlen);
				b->stale = 1;
				if (!again || !soon) { m->lin = b->phys; m->count = 0; m->learnt = 0; }
				if (m->learnt < JIT_SMC_LEARNT) m->learnt++;
				else operand = false;
			} else if (again && now - m->last < JIT_DYN_SOON) {   // elsewhere, again (a Jcc's opcode: op_dyn)
				jit_dynimm_add(jit_waddr, jit_wlen);
			}
		}
		jit_inv_log[(jit_inv_n - 1) & 31].how = operand ? 1 : b->stale ? 2 : 0;
		if (operand) {
			jit_stat_learnt++;
		} else if (again && soon && now - b->born < JIT_SMC_SOON) {
			m->count++;
		} else {
			m->lin = b->phys;
			m->count = 1;
			m->learnt = 0;
		}
		m->last = now;
	}
	if (b->stale) b->src = NULL;
	if (b->src && !(b->mode & JM_PAGED) && !b->crossing) {   // (jit_revive)
		// its entry jumps out now, and the links into it stay for when it lives again (if another block takes
		// its place, they go: EXIT_DEAD). One cache sync instead of one for each link, and each again to relink.
		b->entry[0] = b->code[0];
		b->entry[1] = b->code[1];
		u32 t = (u32) (uintptr_t) t386_jit_dead_exit;
		s32 lo = (s32) (t << 20) >> 20;
		b->code[0] = (t - (u32) lo) | (u32) RA << 7 | 0x37;   // lui ra
		b->code[1] = RV_I(lo, RA, 0, RA, 0x67);               // jalr ra, lo(ra)
		t386_jit_sync(b->code, 8);
		JIT_SUM_OF(b->code);
		b->guarded = 1;
		// (what is at its address next may read the flags: stored again on the way here. jit_revive)
		for (JitLink *l = b->links; l; l = l->next)
			if (jit_link_skips(l)) jit_link_unskip(l, b->code);
	} else {
		jit_unlink_into(b);
	}
	struct JitIjc *ij = &jit_ijc[2 * jit_ijc_hash(b->lin)];
	for (int k = 0; k < 2; k++)
		if (ij[k].code == b->code) ij[k].lin = ij[k].mode = -1;
	const jbx bx = jit_bx(b);
	jbx *pp = &jit_hash[jit_hash_of(b->lin)];
	while (*pp && *pp != bx) pp = &jit_blk(*pp)->hnext;
	if (*pp) *pp = b->hnext;
	if (b->phys < (uword) jit_pages << 12) {
		pp = &jit_buckets[b->phys >> JIT_BUCKET_SHIFT];
		while (*pp && *pp != bx) pp = &jit_blk(*pp)->bnext;
		if (*pp) *pp = b->bnext;
	}
	uword p0 = b->phys >> 12, p1 = (b->phys + b->nbytes - 1) >> 12;
	if (!jit_batch_page(p0) || (p1 != p0 && !jit_batch_page(p1))) {   // (else at the write's end: jit_batch_end)
		for (int k = 0; k < 2; k++) {
			uword p = k ? p1 : p0;
			if (k && p1 == p0) break;
			jbx *q = &jit_page_blocks[p];
			while (*q && *q != bx) q = &jit_blk(*q)->pnext[jit_blk(*q)->phys >> 12 == p ? 0 : 1];
			if (*q) *q = b->pnext[k];
			if (!jit_page_blocks[p] && !jit_watched(p)) t386_pagemap[p] &= ~PM_CODE;
			jit_page_lines(p);
		}
	}
	if (b->src) {   // (jit_revive)
		jbx *g = &jit_grave[jit_grave_hash(b->phys)];
		b->gnext = *g;
		*g = bx;
	}
}

// A write of len bytes at physical address addr, to a page with translated code: the blocks it overlaps go.
void t386_code_write(uword addr, int len)
{
	if (!jit_ready || len <= 0 || addr >= (uword) jit_cpu->phys_mem_size || !jit_lines_code(addr, len)) return;
	if (jit_nwatch)   // a region's page table?
		for (uword p = addr >> 12; p <= (addr + len - 1) >> 12; p++)
			if (jit_watched(p)) {
				ftlb_dir_pt_written(p, p == addr >> 12 ? (addr & 0xfff) >> 2 : 0,
				                    p == (addr + len - 1) >> 12 ? ((addr + len - 1) & 0xfff) >> 2 : 1023);
				jit_watch_count(p, jit_cpu->cycle);
			}
	jit_waddr = addr;
	jit_wlen = len;
	struct JitSafew *sw;
	u32 added;
	static int mode = 1;
	if (mode != t386_jit_safew) { memset(jit_safew, 0, sizeof(*jit_safew) * JIT_SAFEW); mode = t386_jit_safew; }   // (counted otherwise)
	if (mode && len <= 4096) {   // (two pages at most: their counts are all that tell)
		sw = &jit_safew[(addr ^ (addr >> 10)) & (JIT_SAFEW - 1)];
		added = jit_pgen[(addr >> 12) & (JIT_PGEN - 1)] + jit_pgen[((addr + len - 1) >> 12) & (JIT_PGEN - 1)];   // (only grows)
	} else {
		sw = &jit_safew[(addr ^ (addr >> 6)) & 63];
		added = jit_added;
	}
	jit_stat_cw[0]++;
	if (sw->addr == addr && sw->len == len && sw->added == added) { jit_stat_cw[1]++; jit_wlen = 0; return; }
	uword end = addr + len;
	bool hit = false;
	jit_batch = len > 64;
	for (uword k = jit_first_bucket(addr); k <= jit_last_bucket(end); k++) {
		JitBlock *b = jit_blk(jit_buckets[k]);
		while (b) {
			JitBlock *next = jit_blk(b->bnext);   // (invalidating takes b, and only b, out of the bucket)
			if (b->phys < end && b->phys + b->nbytes > addr && !jit_dyn_covers(b, addr, len)) {
				jit_invalidate(b);
				hit = true;
			}
			b = next;
		}
	}
	if (jit_batch) jit_batch_end();
	if (!hit) { sw->addr = addr; sw->len = len; sw->added = added; }
	jit_wlen = 0;   // (invalidations from now on aren't this write's)
}

// ISA DMA (t386_i8257.c) and anything else outside the CPU writing guest RAM
void t386_ram_written(uword addr, int len)
{
	if (!t386_pagemap || len <= 0 || addr >= (uword) jit_cpu->phys_mem_size) return;
	uword last = addr + (uword) len - 1;
	if (last < addr || last >= (uword) jit_cpu->phys_mem_size) last = jit_cpu->phys_mem_size - 1;
	for (uword p = addr >> 12; p <= last >> 12; p++)   // every page it covers
		if (t386_pagemap[p] & (PM_CODE | PM_CODE_NEXT)) {
			t386_code_write(addr, last - addr + 1);
			return;
		}
}

// A new block's pages now hold code: their writes go through t386_code_write. The fast path's TLB may already
// let it write there: those entries go.
static void jit_mark_code_page(uword p, u8 how)
{
	if (p >= jit_pages) return;
	if (t386_pagemap[p] & how) return;   // (no new entries could have been made for it since)
	t386_pagemap[p] |= how;
	ftlb_dir_code_page(jit_cpu, p);
	if (jit_cpu->cr0 & CR0_PG) {   // any entry may map the page: those that do, by their host address
		// (none does if no write entry was made for the page since the last time: t386_wmay. Code pages are
		// seldom written, and the search of both tables, for each page's first block after the cache was emptied,
		// was an eighth of the translator's time in Linux.)
		if (t386_wmay && !(t386_wmay[p >> 3] >> (p & 7) & 1)) return;
		const uintptr_t host = (uintptr_t) jit_cpu->phys_mem + (p << 12);
		for (int k = 0; k < 2; k++)
			for (int i = 0; i < FTLB_N; i++) {
				struct ftlb_entry *e = &ftlb_both(k)[i];
				if (e->wtag != (uword) -1 && (uintptr_t) (e->wtag << 12) + e->delta == host) e->wtag = -1;
			}
		ftlb_vic_code_page(host);
		if (t386_wmay) t386_wmay[p >> 3] &= ~(1 << (p & 7));
		return;
	} else {
		struct ftlb_entry *e = &ftlb[p & (FTLB_N - 1)];
		if (e->wtag == p) e->wtag = -1;
	}
	ftlb_vic_code_page((uintptr_t) jit_cpu->phys_mem + (p << 12));
}

// Page p left the kept entries' set (t386_fast.h, ftlb_dir_pt_written): no longer watched, unless a region's too
static void jit_dir_unwatch(uword p)
{
	if (!jit_watch || !jit_watched(p)) return;
	for (int k = 0; k < 2 * FTLB_DIRS; k++) {
		const struct ftlb_run *const u = &ftlb_dirs[k / FTLB_DIRS][k % FTLB_DIRS];
		for (int c = 0; u->n && c < u->npde; c++)
			if (u->pde[c] >> 12 == p) return;
	}
	for (int i = 0; i < jit_nwatch; i++)
		if (jit_watch_list[i] == p) { jit_watch_list[i] = jit_watch_list[--jit_nwatch]; break; }
	jit_watch[p >> 3] &= ~(1 << (p & 7));
	if (!jit_page_blocks[p]) t386_pagemap[p] &= ~PM_CODE;
	jit_page_lines(p);
}

// The regions changed (t386_fast.h, ftlb_dir_rewatch): their page tables are the pages watched, no others
static void jit_dir_rewatch(void)
{
	jit_stat_rewatch++;
	if (!jit_watch) return;
	for (int i = 0; i < jit_nwatch; i++) {   // none
		const uword p = jit_watch_list[i];
		jit_watch[p >> 3] &= ~(1 << (p & 7));
	}
	const int was = jit_nwatch;
	jit_nwatch = 0;
	for (int i = 0; i < was; i++) {
		const uword p = jit_watch_list[i];
		if (!jit_page_blocks[p]) t386_pagemap[p] &= ~PM_CODE;
		jit_page_lines(p);
	}
	for (int k = 0; k < 2 * FTLB_DIRS; k++) {
		struct ftlb_run *const u = &ftlb_dirs[k / FTLB_DIRS][k % FTLB_DIRS];
		if (!u->n) continue;
		u->watched = u->npde != 0;
		for (int c = 0; c < u->npde; c++) {
			const uword p = u->pde[c] >> 12;
			if (p >= jit_pages) { u->watched = 0; continue; }
			if (!(jit_watch[p >> 3] >> (p & 7) & 1)) {
				if (jit_nwatch == JIT_WATCH) { u->watched = 0; continue; }
				jit_watch_list[jit_nwatch++] = p;
				jit_watch[p >> 3] |= 1 << (p & 7);
			}
			jit_mark_code_page(p, PM_CODE);   // (the TLB's write entries for it go)
			memset(jit_codelines + p * 8, 0xff, 8);
		}
	}
	for (int i = 0; i < keep_npt; i++) {   // and the kept entries' page tables (t386_fast.h, ftlb_keep), as there is room
		const uword p = keep_pt[i].pg;
		keep_pt[i].watched = 0;
		if (p >= jit_pages) continue;
		if (!(jit_watch[p >> 3] >> (p & 7) & 1)) {
			if (jit_nwatch == JIT_WATCH) continue;
			jit_watch_list[jit_nwatch++] = p;
			jit_watch[p >> 3] |= 1 << (p & 7);
		}
		jit_mark_code_page(p, PM_CODE);
		memset(jit_codelines + p * 8, 0xff, 8);
		keep_pt[i].watched = 1;
	}
}

static void jit_add_block(JitBlock *b)
{
	const jbx bx = jit_bx(b);
	unsigned h = jit_hash_of(b->lin);
	b->hnext = jit_hash[h];
	jit_hash[h] = bx;
	jit_added++;   // (jit_safew)
	b->bnext = jit_buckets[b->phys >> JIT_BUCKET_SHIFT];   // (writes are to physical addresses)
	jit_buckets[b->phys >> JIT_BUCKET_SHIFT] = bx;
	uword p0 = b->phys >> 12, p1 = (b->phys + b->nbytes - 1) >> 12;
	jit_pgen[p0 & (JIT_PGEN - 1)]++;
	if (p1 != p0) jit_pgen[p1 & (JIT_PGEN - 1)]++;
	b->pnext[0] = jit_page_blocks[p0];
	jit_page_blocks[p0] = bx;
	jit_mark_code_page(p0, PM_CODE);
	if (p1 != p0) {
		b->pnext[1] = jit_page_blocks[p1];
		jit_page_blocks[p1] = bx;
		jit_mark_code_page(p1, PM_CODE);
	}
	if ((b->phys & 0xfff) < 3 && p0)   // a write crossing into the block from the page before
		jit_mark_code_page(p0 - 1, PM_CODE_NEXT);
	jit_set_lines(b->phys, b->nbytes);
}

// ---------------------------------------------------------------------------------------------------------------
// decoding

typedef struct {
	uword eip;
	u8 len;
	u8 op;                  // the opcode byte (the second one after 0F)
	u8 two;                 // 0F xx
	u8 opsz16, adsz16, rep;
	s8 seg;                 // segment override, or -1
	u8 has_modrm, mod, reg, rm;
	u8 ends;                // the block ends with it
	u8 may_exit;            // it may leave the block before it runs (its memory accesses: not plain RAM, a fault)
	// a memory operand (mod != 3): base + (index << scale) + disp, default segment dseg; -1: none
	s8 base, index;
	u8 scale;
	s8 dseg;
	u32 disp;
	u32 imm, imm2;          // immediates (imm2: ENTER's second, a far pointer's selector)
	u8 imm_at, imm_sz;      // where the (first) immediate is in the instruction, its size (0: none)
	u8 imm_dyn;             // ... is rewritten by the program (jit_dynimm): read where it runs, not translated in
	u8 op_dyn;              // a short Jcc whose opcode the program rewrites (jit_dynimm): read where it runs
	u8 disp_at, disp_dyn;   // where a 32-bit displacement is (0: none), and the same for it (span drawers)
	u8 kind;                // K_*: how it is translated
	u8 fl;                  // FL_*: what it does with the flags
	u8 fl_live;             // its flags are read after it (pass 2)
	u8 fl_cf;               // CF is read after it (pass 2; an INC or DEC with fl_live 0 and this leaves the flags alone)
} JIns;

// what an instruction does with the flags
enum {
	FL_NONE,      // nothing
	FL_WRITE,     // sets all of tiny386's lazy state, reading none of it
	FL_READ,      // reads (Jcc, SETcc, ...) or reads and changes (INC/DEC: CF; interpreted instructions: anything)
};

// opcode properties, one-byte opcodes: bit 0 modrm, bits 1-3 immediate: 1 imm8, 2 imm16/32 (operand size),
// 3 imm16, 4 imm16 + imm8, 5 far pointer, 6 offset (address size), 7 a near jump's rel16/32 (operand size)
#define P_M 1
#define P_I8 (1 << 1)
#define P_IV (2 << 1)
#define P_I16 (3 << 1)
#define P_I16I8 (4 << 1)
#define P_FAR (5 << 1)
#define P_MOFFS (6 << 1)
#define P_JV (7 << 1)
#define P_BAD 0x80
static const u8 jit_op1[256] = {
	/* 00 */ P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0, P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0,
	/* 10 */ P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0, P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0,
	/* 20 */ P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0, P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0,
	/* 30 */ P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0, P_M, P_M, P_M, P_M, P_I8, P_IV, 0, 0,
	/* 40 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	/* 50 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
	/* 60 */ 0, 0, P_M, P_M, 0, 0, 0, 0, P_IV, P_M | P_IV, P_I8, P_M | P_I8, 0, 0, 0, 0,
	/* 70 */ P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8,
	/* 80 */ P_M | P_I8, P_M | P_IV, P_M | P_I8, P_M | P_I8, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M,
	/* 90 */ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, P_FAR, 0, 0, 0, 0, 0,
	/* a0 */ P_MOFFS, P_MOFFS, P_MOFFS, P_MOFFS, 0, 0, 0, 0, P_I8, P_IV, 0, 0, 0, 0, 0, 0,
	/* b0 */ P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_IV, P_IV, P_IV, P_IV, P_IV, P_IV, P_IV, P_IV,
	/* c0 */ P_M | P_I8, P_M | P_I8, P_I16, 0, P_M, P_M, P_M | P_I8, P_M | P_IV, P_I16I8, 0, P_I16, 0, 0, P_I8, 0, 0,
	/* d0 */ P_M, P_M, P_M, P_M, P_I8, P_I8, 0, 0, P_M, P_M, P_M, P_M, P_M, P_M, P_M, P_M,
	/* e0 */ P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_I8, P_IV, P_JV, P_FAR, P_I8, 0, 0, 0, 0,
	/* f0 */ 0, 0, 0, 0, 0, 0, P_M, P_M, 0, 0, 0, 0, 0, 0, P_M, P_M,
};

// two-byte opcodes the decoder knows (the rest end a block: tiny386 decodes them)
static u8 jit_op2(u8 op)
{
	if (op >= 0x80 && op <= 0x8f) return P_JV;
	if (op >= 0x90 && op <= 0x9f) return P_M;
	switch (op) {
	case 0x00: case 0x01: case 0x02: case 0x03: case 0x20: case 0x21: case 0x22: case 0x23:
	case 0xa3: case 0xa5: case 0xab: case 0xad: case 0xaf: case 0xb0: case 0xb1: case 0xb2: case 0xb3:
	case 0xb4: case 0xb5: case 0xb6: case 0xb7: case 0xbb: case 0xbc: case 0xbd: case 0xbe: case 0xbf:
	case 0xc0: case 0xc1:
		return P_M;
	case 0xa4: case 0xac: case 0xba:
		return P_M | P_I8;
	case 0x06: case 0x08: case 0x09: case 0x31: case 0xa0: case 0xa1: case 0xa2: case 0xa8: case 0xa9:
	case 0xc8: case 0xc9: case 0xca: case 0xcb: case 0xcc: case 0xcd: case 0xce: case 0xcf:
		return 0;
	}
	return P_BAD;
}

// Decode the instruction at p (host address of guest code; at most max bytes readable), as tiny386 would.
// False if it can't be decoded here.
static bool jit_decode(const u8 *p, int max, bool code16, JIns *in)
{
	memset(in, 0, sizeof(*in));
	in->seg = -1;
	in->base = in->index = in->dseg = -1;
	in->opsz16 = in->adsz16 = code16;
	int n = 0;
	u8 b;
	for (;;) {
		if (n >= max || n >= 15) return false;
		b = p[n++];
		switch (b) {
		case 0x26: in->seg = SEG_ES; continue;
		case 0x2e: in->seg = SEG_CS; continue;
		case 0x36: in->seg = SEG_SS; continue;
		case 0x3e: in->seg = SEG_DS; continue;
		case 0x64: in->seg = SEG_FS; continue;
		case 0x65: in->seg = SEG_GS; continue;
		case 0x66: in->opsz16 = !code16; continue;
		case 0x67: in->adsz16 = !code16; continue;
		case 0xf3: in->rep = 1; continue;
		case 0xf2: in->rep = 2; continue;
		case 0xf0: continue;
		}
		break;
	}
	u8 prop;
	if (b == 0x0f) {
		if (n >= max) return false;
		in->two = 1;
		b = p[n++];
		prop = jit_op2(b);
	} else {
		prop = jit_op1[b];
	}
	if (prop & P_BAD) return false;
	in->op = b;
	if (prop & P_M) {
		if (n >= max) return false;
		u8 m = p[n++];
		in->has_modrm = 1;
		in->mod = m >> 6;
		in->reg = (m >> 3) & 7;
		in->rm = m & 7;
		if (in->two && b >= 0x20 && b <= 0x23)   // MOV to/from control and debug registers: the byte only
			in->mod = 3;
		if (in->mod != 3) {
			if (in->adsz16) {
				static const s8 b16[8] = { 3, 3, 5, 5, 6, 7, 5, 3 }, i16[8] = { 6, 7, 6, 7, -1, -1, -1, -1 };
				if (in->mod == 0 && in->rm == 6) {
					if (n + 2 > max) return false;
					in->disp = p[n] | p[n + 1] << 8;
					n += 2;
					in->dseg = SEG_DS;
				} else {
					in->base = b16[in->rm];
					in->index = i16[in->rm];
					in->dseg = (in->rm == 2 || in->rm == 3 || in->rm == 6) ? SEG_SS : SEG_DS;
					if (in->mod == 1) {
						if (n >= max) return false;
						in->disp = (u32) (s8) p[n++];
					} else if (in->mod == 2) {
						if (n + 2 > max) return false;
						in->disp = p[n] | p[n + 1] << 8;
						n += 2;
					}
				}
			} else {
				in->dseg = SEG_DS;
				if (in->rm == 4) {
					if (n >= max) return false;
					u8 sib = p[n++];
					int sb = sib & 7, si = (sib >> 3) & 7;
					if (sb == 5 && in->mod == 0) {
						if (n + 4 > max) return false;
						in->disp_at = n;
						in->disp = p[n] | p[n + 1] << 8 | p[n + 2] << 16 | (u32) p[n + 3] << 24;
						n += 4;
					} else {
						in->base = sb;
						if (sb == 4 || sb == 5) in->dseg = SEG_SS;
					}
					if (si != 4) {
						in->index = si;
						in->scale = sib >> 6;
					}
				} else if (in->rm == 5 && in->mod == 0) {
					if (n + 4 > max) return false;
					in->disp_at = n;
					in->disp = p[n] | p[n + 1] << 8 | p[n + 2] << 16 | (u32) p[n + 3] << 24;
					n += 4;
				} else {
					in->base = in->rm;
					if (in->rm == 5) in->dseg = SEG_SS;
				}
				if (in->mod == 1) {
					if (n >= max) return false;
					in->disp += (u32) (s8) p[n++];
				} else if (in->mod == 2) {
					if (n + 4 > max) return false;
					in->disp_at = n;
					in->disp += p[n] | p[n + 1] << 8 | p[n + 2] << 16 | (u32) p[n + 3] << 24;
					n += 4;
				}
			}
		}
	}
	// immediates; F6/F7 /0 /1 have one besides
	int imm = (prop >> 1) & 7;
	if (!in->two && (b == 0xf6 || b == 0xf7) && in->reg < 2) imm = b == 0xf6 ? 1 : 2;
	int sz = 0, sz2 = 0;
	switch (imm) {
	case 1: sz = 1; break;
	case 2: sz = in->opsz16 ? 2 : 4; break;
	case 3: sz = 2; break;
	case 4: sz = 2; sz2 = 1; break;
	case 5: sz = in->opsz16 ? 2 : 4; sz2 = 2; break;
	case 6: sz = in->adsz16 ? 2 : 4; break;
	case 7: sz = in->opsz16 ? 2 : 4; break;
	}
	if (n + sz + sz2 > max) return false;
	in->imm_at = n;
	in->imm_sz = sz;
	for (int i = 0; i < sz; i++) in->imm |= (u32) p[n + i] << (8 * i);
	n += sz;
	for (int i = 0; i < sz2; i++) in->imm2 |= (u32) p[n + i] << (8 * i);
	n += sz2;
	in->len = n;
	return true;
}

// ---------------------------------------------------------------------------------------------------------------
// translating

// how an instruction is translated
enum {
	K_INTERP,     // run in place by the fast path
	K_REPSTR,     // REP MOVS, STOS, LODS: plain RAM, forwards, a page at a time (jt_repstr); else as K_INTERP
	K_REPCMP,     // REPE/REPNE CMPS, SCAS: the same way, by jit_h_repcmp (jt_repcmp)
	K_NOP, K_ALU, K_TEST, K_MOV, K_LEA, K_INCDEC, K_PUSH, K_POP, K_XCHG, K_CBW, K_CWD, K_MOVX, K_SHIFT, K_NOTNEG,
	K_SHXD, K_BT, K_IMUL, K_JCC, K_JMP, K_CALL, K_RET, K_LOOP, K_JMPI, K_CALLI, K_SETCC, K_MOVSEG, K_POPSEG, K_LDSEG, K_LEAVE,
	K_CLD, K_STD, K_ADCSBB, K_ROT, K_SHIFTCL, K_MULDIV, K_IN, K_OUT, K_STR, K_FLAGOP, K_PUSHA, K_POPA, K_XLAT,
	K_LAHF, K_SAHF, K_PUSHF, K_POPF, K_PMFAR, K_ROTCL, K_FPU,
	K_RCX,        // RCL, RCR by CL or by an immediate other than 1 (jit_h_rcx)
	K_BCD,        // DAA, DAS, AAA, AAS, AAM (not by 0), AAD (jit_h_bcd)
	K_LARLSL,     // LAR, LSL in protected mode (jit_h_larlsl: tiny386's larsl_helper)
	K_SHXD16,     // 16-bit SHLD, SHRD (jit_h_shxd16: tiny386's SHLD_helper, SHRD_helper)

	K_JMPF, K_CALLF, K_RETF, K_FARIND, K_INT, K_IRET,   // real mode
	K_ENTER, K_BSCAN, K_BSWAP, K_RDTSC, K_FWAIT, K_CMPXCHG, K_XADD,
};
// pending flags (see the top): the kind of the last flag-setting instruction whose result is in t3-t5, a7
enum {
	PF_NONE,      // the flags are in cpu->cc / cpu->flags
	PF_DEAD,      // overwritten before anything reads them: nothing kept
	PF_ADD, PF_SUB, PF_LOGIC, PF_INC, PF_DEC, PF_NEG, PF_SHL, PF_SHR, PF_SAR, PF_IMUL16, PF_IMUL32,
	PF_ADC, PF_SBB,   // F_CF: the carry in (tiny386's op is ADC/SBB with it, ADD/SUB without)
	PF_INCC, PF_DECC, // INC, DEC whose CF is where it was, in cpu->cc (jit_flcf 4): nothing in F_CF
	PF_LAST = PF_DECC,
};

#define CPU_OFF(f) ((int) offsetof(CPUI386, f))
typedef __typeof__(((CPUI386 *) 0)->seg[0]) JSeg;
#define SEG_SEL_OFF(s) (CPU_OFF(seg) + (s) * (int) sizeof(JSeg))
#define SEG_BASE_OFF(s) (SEG_SEL_OFF(s) + (int) offsetof(JSeg, base))
#define SEG_LIMIT_OFF(s) (SEG_SEL_OFF(s) + (int) offsetof(JSeg, limit))
#define SEG_FLAGS_OFF(s) (SEG_SEL_OFF(s) + (int) offsetof(JSeg, flags))

typedef struct {
	u8 kind;            // STUB_*
	u8 size, reg;
	u32 *at;            // the branch or jump to it
	u32 *more[5];       // (STUB_EXIT, STUB_CHECK0: more branches to it)
	u32 *resume;        // where to go back to
	uword eip;          // an exit's x86 address
	u32 *slot;          // a linkable exit's two instructions
	u8 pf, pf_stored;   // the pending flags where it was made (an exit writes them out)
	int pf_bits;
	int refund;         // instructions of the block from the one it is made in (charged on entry, not done if it
	                    // leaves the block)
	u8 redo;            // a write's: the instruction can be done again from its start (nothing else changed yet)
	u8 vga;             // a write's: tried as a store to the VGA's one plane first (jt_store): the usual check here
	u8 sext;            // an unpaged read's (MOVSX): fast path used lb/lh, slow stub sign-extends the loaded value
	const void *fn;     // STUB_FCALL's helper, and its a1, a2 (-1: as they are)
	s32 a1, a2;
	u8 x87;             // made in an x87 run (jx_run): its registers are written back (x87d0, x87d1) before leaving
	u32 x87d0, x87d1;
	u8 x87ff, x87run;   // ... with results not checked yet (jit x87ff): the FPU's flags first, the run's start if raised
	u32 *far;           // with paging: the branch taken by an address outside the direct region (jt_ptlb), whose
	u32 *back;          // page is then looked up in the TLB as before, and back here if it is there
	u8 far_w, far_k;    // ... for a write; the access's size (0-2), or 3: a group's span (jt_grp_lead)
} JStub;
enum { STUB_READ, STUB_WRITE, STUB_EXIT, STUB_LINK, STUB_BUDGET, STUB_STOP, STUB_RMW, STUB_CHECK0, STUB_IRQ, STUB_FCALL,
       STUB_X87 /* an x87 run's check failed: its registers written back, on in the instructions' usual code */,
       STUB_GRP /* a group's lookup found nothing (jt_grp_lead): the TLB filled, or the interpreter */ };
static uword jit_check_fail_lin = -1;   // a self-checking block whose first instruction changed (STUB_CHECK0)

#define JIT_MAX_INS 48
static JIns jt_ins[JIT_MAX_INS];
#define JIT_MAX_STUBS (JIT_MAX_INS * 4 + 8)
static JStub *jt_stubs;   // [JIT_MAX_STUBS]
static int jt_nstubs;
static bool jt_stubs_full;   // a block needed more: it is translated again, shorter
static int jt_refund;        // for the stubs of the instruction being emitted
static u8 jt_mode;
static uword jt_cs_base;
static uword jt_phys_off;   // the block's physical address - its linear address
static uword jt_lin;   // the block's linear address
static int jit_interp_reason;   // jit_h_interp's verdict when it stops a block
static bool jit_exception;      // ... and an exception is to be delivered
// The segments null now (fast_nullsegs), which blocks check on entry against those they use: a byte of the CPU state,
// in the padding after code16 (tiny386 never writes it), so the check reads it from s0 (no address to build there)
#define JIT_NS_OFF (CPU_OFF(code16) + 1)
_Static_assert(offsetof(CPUI386, sp_mask) >= offsetof(CPUI386, code16) + 2, "a spare byte after code16");
#define JIT_NULLSEGS(cpu) (((u8 *) (cpu))[JIT_NS_OFF])

static int jt_pf, jt_pf_bits;
static bool jt_pf_stored;


static uword jt_cur_eip;   // the instruction being translated (an access's stub leaves at it on a fault)
static bool jt_no_redo;    // ... has moved (E)SP: a later write's stub can't send it to the interpreter to redo

// The state of an x87 run being translated (jx_run): stack slots relative to TOP at its start ((TOP0 + r) & 7 is the
// x87 register), each in a host register of the pool or not (-1), those written; TOP now - TOP0
#define JX_POOL 10
static const u8 jx_pool[JX_POOL] = { 8, 9, 18, 19, 20, 21, 22, 23, 24, 25 };   // fs0-fs9 (kept across calls)
static bool jx_on;
static int jx_d;
static bool jx_ff_open;   // (jit x87ff) results since the run's start not checked yet: its stubs look at fflags first
static int jx_ff_run;     // ... the run's index in the block (jx_restart)
#define JX_MAX_RUNS 24
static u32 *jx_restart[JX_MAX_RUNS];   // each such run's usual code from its start
static int jx_nruns;
static s8 jx_reg[8];
static u8 jx_dirty, jx_refc[JX_POOL];
struct JxTags { u8 empty, full; };   // changes relative to TOP at run entry
static struct JxTags jx_tags;
static u32 jx_d0(void)   // the pool register of each slot, 4 bits each (15: none)
{
	u32 d = 0;
	for (int r = 7; r >= 0; r--) d = d << 4 | (jx_reg[r] < 0 ? 15u : (u32) jx_reg[r]);
	return d;
}
// The stub carries the dirty slots, net TOP movement and both occupancy masks in a single word.
static u32 jx_d1(void)
{
	return jx_dirty | (u32) (jx_d & 7) << 8 | (u32) jx_tags.empty << 11 | (u32) jx_tags.full << 19;
}

static JStub *jt_stub(int kind)
{
	static JStub spare;   // (when they have run out: the block is thrown away)
	if (jt_nstubs == JIT_MAX_STUBS) jt_stubs_full = true;
	JStub *st = jt_stubs_full ? &spare : &jt_stubs[jt_nstubs++];
	memset(st, 0, sizeof(*st));
	st->kind = kind;
	st->pf = jt_pf;
	st->pf_bits = jt_pf_bits;
	st->pf_stored = jt_pf_stored;
	st->refund = jt_refund;
	st->eip = jt_cur_eip;
	st->redo = !jt_no_redo;
	if (jx_on) {
		st->x87 = 1;
		st->x87d0 = jx_d0();
		st->x87d1 = jx_d1();
		st->x87ff = jx_ff_open;
		st->x87run = (u8) jx_ff_run;
	}
	return st;
}

// leave translated code: reason, next eip
static void jt_exit(int reason, uword eip)
{
	if (jit_t_exit[reason]) {   // a jal to the shared exit for the reason, the x86 address after it
		e_call_near(jit_t_exit[reason]);
		E(eip);
		return;
	}
	e_li(A1, eip);
	e_li(A0, reason);
	u32 t = (u32) (uintptr_t) t386_jit_exit;
	s32 lo = (s32) (t << 20) >> 20;
	e_lui(T6, t - (u32) lo);
	e_jalr(X0, T6, lo);
}

static void jt_ijc_exit(int csreg);

// an exit to another block at eip, linkable: two instructions, jumping to a stub until linked. With paging, one in
// another page goes through the indirect jump cache (links stay within a page). cs_base: CS's base there (a far JMP
// or CALL's new one: with the block's, a far call under a memory manager's paging looked up the target's offset in
// the old code segment, and ran whatever block was there)
static void jt_link_exit_cs(uword eip, uword cs_base)   // (the slot: jal ra to jit_t_lexit, the x86 address)
{
	if ((jt_mode & JM_PAGED) && (cs_base + eip) >> 12 != jt_lin >> 12) {
		e_li(A1, eip);
		if (cs_base == jt_cs_base) {
			jt_ijc_exit(-1);
		} else {
			e_li(A2, cs_base);
			jt_ijc_exit(A2);
		}
		return;
	}
	E(rv_jal((int) ((u8 *) jit_t_lexit - (u8 *) jp), RA));   // (the routines' copy is in reach: jit_translate)
	E(eip);
}

static void jt_link_exit(uword eip) { jt_link_exit_cs(eip, jt_cs_base); }
static void jt_flags_store(void);
static u32 *jt_fstore_of(int pf, int pf_bits);
static bool jt_pf_late(void);

// ... with the flags stored on the way if they are pending: at once (jt_flags_store), or (jt_pf_late: no store
// came before) by the call in the word before the exit, which a link into a block that needs none skips
// (jit_link_skip). A block's exits each have their own then: the flags stay pending for the next one.
static void jt_link_exit_fl(uword eip)
{
	if (!jt_pf_late()) {
		jt_flags_store();
		jt_link_exit(eip);
		return;
	}
	u32 *const f = jt_fstore_of(jt_pf, jt_pf_bits);
	const int off = (int) ((u8 *) f - (u8 *) jp);
	if (((jt_mode & JM_PAGED) && (jt_cs_base + eip) >> 12 != jt_lin >> 12) || off < -(1 << 20) || off >= (1 << 20)) {
		const bool stored = jt_pf_stored;   // (not for the block's other exit)
		jt_flags_store();
		jt_link_exit(eip);
		jt_pf_stored = stored;
		return;
	}
	E(rv_jal(off, RA));
	E(rv_jal((int) ((u8 *) jit_t_lexit_f - (u8 *) jp), RA));
	E(eip);
}

// ---- registers
static inline int jt_sext(int d, int s, int bits)
{
	if (bits == 32) { e_mv(d, s); return d; }
	e_slli(d, s, 32 - bits);
	e_srai(d, d, 32 - bits);
	return d;
}
static inline void jt_zext(int d, int s, int bits)
{
	if (bits == 32) e_mv(d, s);
	else if (bits == 8) e_andi(d, s, 255);
	else { e_slli(d, s, 16); e_srli(d, d, 16); }
}
// register r's value (bits wide) into d, zero-extended
static void jt_get_r(int d, int r, int bits)
{
	if (bits == 32) e_mv(d, jg[r]);
	else if (bits == 16) jt_zext(d, jg[r], 16);
	else if (r < 4) e_andi(d, jg[r], 255);
	else { e_srli(d, jg[r - 4], 8); e_andi(d, d, 255); }
}
// register r = the low bits of s (zext: s is zero-extended already)
static void jt_set_r(int r, int s, int bits, bool zext)
{
	if (bits == 32) {
		e_mv(jg[r], s);
	} else if (bits == 16) {
		e_lui(T6, 0xffff0000);
		e_and(jg[r], jg[r], T6);
		if (s != X0) {
			if (!zext) { e_slli(A6, s, 16); e_srli(A6, A6, 16); s = A6; }
			e_or(jg[r], jg[r], s);
		}
	} else if (r < 4) {
		e_andi(jg[r], jg[r], -256);
		if (s != X0) {
			if (!zext) { e_andi(A6, s, 255); s = A6; }
			e_or(jg[r], jg[r], s);
		}
	} else {
		int h = jg[r - 4];
		e_li(T6, 0xffff00ff);
		e_and(h, h, T6);
		if (s != X0) {
			e_andi(A6, s, 255);
			e_slli(A6, A6, 8);
			e_or(h, h, A6);
		}
	}
}

// Guest RAM stays where it is for as long as the code in the cache lives (jit_mem_at: t386_jit_exec empties the cache
// if it ever moved), so the host address of a physical one is known here: d = its upper part, the low 12 bits
// returned, for the load's offset (lui + load: two instructions; through s9 it took four). Serial "jit live 0": as
// before, d = the whole address and 0 returned.
static int jt_host_hi(int d, uword phys)
{
	if (!jit_live) {
		e_li(d, phys);
		e_add(d, d, R_MEM);
		return 0;
	}
	const u32 a = (u32) (uintptr_t) jit_mem_at + phys;
	const s32 lo = (s32) (a << 20) >> 20;
	e_lui(d, a - (u32) lo);
	return lo;
}

// ---- memory
// t0 = the linear address of the instruction's memory operand, + extra (a far pointer's selector: after its offset,
// not wrapped to 16 bits with the address, as tiny386 reads it)
// t0 += segment seg's base; with paging, done by the TLB's lookup that comes next (jt_ptlb: jit_r_tlbs), two words
// fewer in the block
static int jt_seg_pending = -1;
static inline bool jt_based(int seg)   // is seg's base added? (JM_FLAT: not DS's, ES's, SS's)
{
	return !(jt_mode & JM_FLAT) || seg == SEG_CS || seg == SEG_FS || seg == SEG_GS;
}
static inline bool jt_base_imm(int seg)   // ... as a constant, the block's CS base? (JM_BASED: DS's, ES's, SS's)
{
	return (jt_mode & JM_BASED) && (seg == SEG_DS || seg == SEG_ES || seg == SEG_SS);
}
// rd += segment seg's base (tmp: a register it may use)
static void jt_add_base(int rd, int seg, int tmp)
{
	if (!jt_based(seg)) return;
	if (jt_base_imm(seg)) e_li(tmp, jt_cs_base);
	else e_lw(tmp, R_CPU, SEG_BASE_OFF(seg));
	e_add(rd, rd, tmp);
}
static void jt_seg_base(int seg)
{
	if (jt_seg_pending >= 0) joverflow = true;   // (one not used: a mistake here; the block is not made)
	if (!jt_based(seg)) return;
	if (jt_base_imm(seg)) {
		jt_add_base(T0, seg, T1);
		return;
	}
	if (jt_mode & JM_PAGED) {
		jt_seg_pending = seg;
		return;
	}
	e_lw(T1, R_CPU, SEG_BASE_OFF(seg));
	e_add(T0, T0, T1);
}
static void jt_ea_indexed(const JIns *in, int extra, bool bit_index)
{
	const int seg = in->seg >= 0 ? in->seg : in->dseg;
	// (JM_BASED: the base a part of the displacement, an address alone no longer for it; not with 16-bit addresses,
	// which wrap before the base is added, nor a displacement read where it runs)
	const bool fold = !in->adsz16 && !in->disp_dyn && jt_base_imm(seg);
	u32 disp = in->disp + extra + (fold ? jt_cs_base : 0);
	if (!in->adsz16) {   // (jt_dir_slot)
		jt_sample = (in->base >= 0 ? jit_cpu->gprx[in->base].r32 : 0) +
			    (in->index >= 0 ? jit_cpu->gprx[in->index].r32 << in->scale : 0) + in->disp + extra + jit_cpu->seg[seg].base;
		if (bit_index) jt_sample = bit_string_addr(jt_sample, (s32) jit_cpu->gprx[in->reg].r32, 32, false);
		jt_sample_ok = true;
	}
	if (in->adsz16) {
		int from = X0;
		disp = in->disp;
		if (in->base >= 0 && in->index >= 0) { e_add(T0, jg[in->base], jg[in->index]); from = T0; }
		else if (in->base >= 0) from = jg[in->base];
		if (from == X0) e_li(T0, disp & 0xffff);   // an address alone: within 64 KB already
		else if (!(disp & 0xffff)) jt_zext(T0, from, 16);
		else {
			if ((s32) disp >= -2048 && (s32) disp < 2048) e_addi(T0, from, disp);
			else { e_li(T1, disp); e_add(T0, from, T1); }
			jt_zext(T0, T0, 16);
		}
		if (extra) e_addi(T0, T0, extra);
	} else {
		int from = -1;   // (T0, or the register that holds the sum so far)
		if (in->index >= 0) {
			if (in->scale) { e_slli(T0, jg[in->index], in->scale); from = T0; }
			else from = jg[in->index];
		}
		if (in->base >= 0) {
			if (from >= 0) { e_add(T0, from, jg[in->base]); from = T0; }
			else from = jg[in->base];
		}
		if (in->disp_dyn) {   // rewritten by the program: read where it is (as jt_imm)
			const int lo = jt_host_hi(T1, jt_cs_base + in->eip + jt_phys_off + in->disp_at);
			e_lw(T1, T1, lo);
			if (extra) e_addi(T1, T1, extra);
			if (from < 0) e_mv(T0, T1);
			else e_add(T0, from, T1);
		}
		else if (from < 0) e_li(T0, disp);
		else if (!disp) e_mv(T0, from);   // (nothing when the sum is in t0 already)
		else if ((s32) disp >= -2048 && (s32) disp < 2048) e_addi(T0, from, disp);
		else { e_li(T1, disp); e_add(T0, from, T1); }
	}
	if (bit_index) {   // K_BT with a register index and a dword memory operand
		jt_get_r(A0, in->reg, 32);
		e_srai(A1, A0, 5);
		e_slli(A1, A1, 2);
		e_add(T0, T0, A1);
		if (in->adsz16) jt_zext(T0, T0, 16);
	}
	if (!fold) jt_seg_base(seg);
}
static void jt_ea(const JIns *in, int extra)
{
	jt_ea_indexed(in, extra, false);
}
static void jt_ea_linear(void)   // after jt_ea: t0 the linear address now (not only in the TLB's lookup)
{
	if (jt_seg_pending < 0) return;
	e_lw(T1, R_CPU, SEG_BASE_OFF(jt_seg_pending));
	e_add(T0, T0, T1);
	jt_seg_pending = -1;
}

// t0 = the linear address of the stack slot at (E)SP + d
static void jt_stack_ea(int d)
{
	jt_sample = jit_cpu->gprx[4].r32 + d;
	if (jt_mode & JM_STACK16) jt_sample &= 0xffff;
	jt_sample += jit_cpu->seg[SEG_SS].base;
	jt_sample_ok = true;
	e_addi(T0, jg[4], d);
	if (jt_mode & JM_STACK16) jt_zext(T0, T0, 16);
	jt_seg_base(SEG_SS);
}

// load bytes from linear address t0 into d (zero-extended). (An access that runs on into the next page is checked
// by its first page alone: the page before MMIO or the end of RAM is PM_SLOW, and so is the one before a page whose
// code starts in its first 3 bytes for writes, PM_CODE_NEXT.)
// With paging (JM_PAGED): t1 = the host address of the access at t0, through the fast path's TLB (R_MAP holds
// its address in such blocks), or to st: a miss, or (bytes > 1) an access running on into the next page. Uses t6
// and a6. (t0 the linear address after it: jit_r_tlbs add the segment's base. Called: in the blocks the lookups
// made the code longer, and slower, for all the call and the return they saved.)
static u32 *jit_emit_tlb(int write, int bytes);
static void jt_ptlb(JStub *st, int write, int bytes)
{
	const int k = bytes == 1 ? 0 : bytes == 2 ? 1 : 2, seg = jt_seg_pending;
	jt_seg_pending = -1;
	if (jit_tlb_inline) {   // (as the routine, its miss straight to the stub)
		if (seg >= 0) {
			e_lw(T6, R_CPU, SEG_BASE_OFF(seg));
			e_add(T0, T0, T6);
		}
		st->at = jit_emit_tlb(write, bytes);
		return;
	}
	const int dir = seg < 0 ? jt_dir_slot(write, bytes) : -1;
	if (dir >= 0) {   // in its direct region (t386_fast.h, struct ftlb_dir)? Else the lookup, in the stub
		e_lw(T6, R_MAP, write ? FTLB_DIR_OFF(dir, wlo) : FTLB_DIR_OFF(dir, rlo));
		e_lw(A6, R_MAP, write ? FTLB_DIR_OFF(dir, wlim) : FTLB_DIR_OFF(dir, rlim));
		e_sub(T1, T0, T6);
		e_lw(T6, R_MAP, FTLB_DIR_OFF(dir, add));   // (scheduled before bgeu: hides load-use latency; st->far clobbers t6)
		st->far = e_branch(BGEU, T1, A6);
		e_add(T1, T0, T6);
		st->back = jp;
		st->far_w = write;
		st->far_k = k;
		return;
	}
	e_call_near(seg >= 0 ? jit_r_tlbs[seg][write][k] : jit_r_tlb[write][k]);
	st->at = e_branch(BEQ, T1, X0);
}

static void jt_load_s(int d, int bytes, bool sext)
{
	JStub *st = jt_stub(STUB_READ);
	if (jt_mode & JM_PAGED) {
		st->size = bytes;
		st->reg = d;
		jt_ptlb(st, 0, bytes);
		if (bytes == 1) e_lbu(d, T1, 0);
		else if (bytes == 2) e_lhu(d, T1, 0);
		else e_lw(d, T1, 0);
		st->resume = jp;
		return;
	}
	jt_sample_ok = false;   // (the address was this access's: jt_store)
	e_srli(T1, T0, 12);
	e_add(T1, T1, R_MAP);
	e_lb(T1, T1, 0);
	st->at = e_branch(BLT, T1, X0);
	st->size = bytes;
	st->reg = d;
	st->sext = sext && bytes < 4;
	e_add(T1, T0, R_MEM);
	if (bytes == 1) { if (sext) e_lb(d, T1, 0); else e_lbu(d, T1, 0); }
	else if (bytes == 2) { if (sext) e_lh(d, T1, 0); else e_lhu(d, T1, 0); }
	else e_lw(d, T1, 0);
	st->resume = jp;
}
static void jt_load(int d, int bytes) { jt_load_s(d, bytes, false); }

// Without paging, a byte's store whose address lies in the VGA's window at A0000 as its block is made (jt_sample),
// while one plane is written (a 3D game's columns, a plane at a time; t386_vga_fw.h: T386_FW_PLANE1), is tried as that
// first, in the block: the window's check and the plane's place, ten instructions, where the usual check, its stub
// and the routine (jit_vga_wr) took some thirty for the same byte. An address outside the window, or another write
// mode by then: the usual check, in the stub. Serial "jit vgain 0|1"; the blocks are made again.
int t386_jit_vgain = 1;
static int jit_vgain = 1;

// store bytes of s at linear address t0
static void jt_store(int s, int bytes)
{
	JStub *st = jt_stub(STUB_WRITE);
	if (jt_mode & JM_PAGED) {
		st->size = bytes;
		st->reg = s;
		jt_ptlb(st, 1, bytes);
		if (bytes == 1) e_sb(s, T1, 0);
		else if (bytes == 2) e_sh(s, T1, 0);
		else e_sw(s, T1, 0);
		st->resume = jp;
		return;
	}
	const bool sampled = jt_sample_ok;
	jt_sample_ok = false;
	if (jit_vgain && bytes == 1 && sampled && jt_sample - 0xa0000 < 0x10000 && t386_vga_fw.in_plane1 && s != T0 &&
	    s != T1 && s != T6) {
		const u32 a = (u32) (uintptr_t) &t386_vga_fw.in_plane1;
		const s32 lo = (s32) (a << 20) >> 20;
		st->vga = 1;
		st->size = 1;
		st->reg = s;
		e_lui(T1, -0xa0000);
		e_add(T1, T0, T1);                    // t1: the offset in the window
		e_srli(T6, T1, 16);
		st->at = e_branch(BNE, T6, X0);
		e_lui(T6, a - (u32) lo);
		e_lw(T6, T6, lo);                     // the plane's byte for offset 0, or NULL
		st->more[0] = e_branch(BEQ, T6, X0);
		e_slli(T1, T1, 2);
		e_add(T1, T1, T6);
		e_sb(s, T1, 0);
		st->resume = jp;
		jit_stat_vgain++;
		return;
	}
	e_srli(T1, T0, 12);
	e_add(T1, T1, R_MAP);
	e_lb(T1, T1, 0);
	st->at = e_branch(BNE, T1, X0);
	st->size = bytes;
	st->reg = s;
	e_add(T1, T0, R_MEM);
	if (bytes == 1) e_sb(s, T1, 0);
	else if (bytes == 2) e_sh(s, T1, 0);
	else e_sw(s, T1, 0);
	st->resume = jp;
}

// read-modify-write: t1 = the host address of the operand at t0, or the instruction goes to the interpreter
// (MMIO, or translated code in those bytes)
static void jt_rmw_addr(const JIns *in, int bytes)
{
	JStub *st = jt_stub(STUB_RMW);
	if (jt_mode & JM_PAGED) {
		st->eip = in->eip;
		st->size = bytes;
		jt_ptlb(st, 1, bytes);
		st->resume = jp;
		return;
	}
	e_srli(T1, T0, 12);
	e_add(T1, T1, R_MAP);
	e_lb(T1, T1, 0);
	st->at = e_branch(BNE, T1, X0);
	st->eip = in->eip;
	st->size = bytes;
	e_add(T1, T0, R_MEM);
	st->resume = jp;
}
static void jt_host_load(int d, int bytes)
{
	if (bytes == 1) e_lbu(d, T1, 0);
	else if (bytes == 2) e_lhu(d, T1, 0);
	else e_lw(d, T1, 0);
}
static void jt_host_store(int s, int bytes)
{
	if (bytes == 1) e_sb(s, T1, 0);
	else if (bytes == 2) e_sh(s, T1, 0);
	else e_sw(s, T1, 0);
}

// ---- flags
// The stores that write the pending flags to cpu->cc (in tiny386's form), inline.
static bool jt_fs_making;
static u32 *jit_fs_fix[8];   // (the INC and DEC stores' calls of jit_r_cf, PF_INCC and PF_DECC of three sizes)
static int jit_fs_nfix;
static void jt_flags_store_code(void)
{
	if (jt_pf <= PF_DEAD || jt_pf_stored) return;
	int op = 0, mask = CF | PF | ZF | SF | OF, bits = jt_pf_bits, b3 = bits == 8 ? 0 : bits == 16 ? 1 : 2;
	switch (jt_pf) {
	case PF_ADD: case PF_SUB:
		op = jt_pf == PF_ADD ? CC_ADD : CC_SUB;
		mask |= AF;
		e_sw(F_SRC1, R_CPU, CPU_OFF(cc.src1));
		e_sw(F_SRC2, R_CPU, CPU_OFF(cc.src2));
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		break;
	case PF_ADC: case PF_SBB:   // op: CC_ADD - carry / CC_SUB - carry (CC_ADC, CC_ADD, CC_SBB, CC_SUB)
		e_sw(F_SRC1, R_CPU, CPU_OFF(cc.src1));
		e_sw(F_SRC2, R_CPU, CPU_OFF(cc.src2));
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		e_li(T6, jt_pf == PF_ADC ? CC_ADD : CC_SUB);
		e_sub(T6, T6, F_CF);
		e_sw(T6, R_CPU, CPU_OFF(cc.op));
		e_li(T6, mask | AF);
		e_sw(T6, R_CPU, CPU_OFF(cc.mask));
		jt_pf_stored = true;
		return;
	case PF_LOGIC:
		op = jt_pf_bits >> 8;   // CC_AND/OR/XOR, kept above the width
		bits &= 0xff;
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		break;
	case PF_INC: case PF_DEC:
		op = (jt_pf == PF_INC ? CC_INC8 : CC_DEC8) + b3;
		mask = PF | AF | ZF | SF | OF;
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, ~CF);
		e_or(T6, T6, F_CF);
		e_sw(T6, R_CPU, CPU_OFF(flags));
		break;
	case PF_INCC: case PF_DECC: {   // CF is cpu->cc's: into cpu->flags first if it is lazy there (the mask below says it isn't)
		op = (jt_pf == PF_INCC ? CC_INC8 : CC_DEC8) + b3;
		mask = PF | AF | ZF | SF | OF;
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));
		e_andi(T6, T6, CF);
		u32 *const there = e_branch(BEQ, T6, X0);
		e_lw(T6, R_CPU, CPU_OFF(cc.op));   // (F_CF holds nothing with these flags: its register for the work)
		e_addi(F_CF, T6, -CC_SUB);
		u32 *const sub = e_branch(BEQ, F_CF, X0);
		e_addi(F_CF, T6, -CC_AND);
		e_sltiu(F_CF, F_CF, 3);   // (CC_AND, CC_OR, CC_XOR)
		u32 *const zero = e_branch(BNE, F_CF, X0);
		e_addi(SP, SP, -16);      // the others: jit_r_cf
		e_sw(RA, SP, 12);
		if (jt_fs_making) {   // (jit_make_fstores: jit_r_cf is made after them, the call filled in then)
			jit_fs_fix[jit_fs_nfix++] = jp;
			E(0);
		} else {
			e_call_near(jit_r_cf);
		}
		e_lw(RA, SP, 12);
		e_addi(SP, SP, 16);
		u32 *const set1 = e_jump();
		j_bind(zero, jp);
		e_mv(T6, X0);
		u32 *const set2 = e_jump();
		j_bind(sub, jp);
		e_lw(T6, R_CPU, CPU_OFF(cc.src1));
		e_lw(F_CF, R_CPU, CPU_OFF(cc.src2));
		e_sltu(T6, T6, F_CF);
		j_bind(set1, jp);
		j_bind(set2, jp);
		e_lw(F_CF, R_CPU, CPU_OFF(flags));
		e_andi(F_CF, F_CF, ~CF);
		e_or(F_CF, F_CF, T6);
		e_sw(F_CF, R_CPU, CPU_OFF(flags));
		j_bind(there, jp);
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		break;
	}
	case PF_NEG:
		op = CC_NEG8 + b3;
		mask |= AF;
		e_sw(F_SRC1, R_CPU, CPU_OFF(cc.src1));
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		break;
	case PF_SHL: case PF_SAR:
		op = jt_pf == PF_SHL ? CC_SHL : CC_SAR;
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		e_sw(F_CF, R_CPU, CPU_OFF(cc.dst2));
		break;
	case PF_SHR:
		op = CC_SHR;
		e_sw(F_SRC1, R_CPU, CPU_OFF(cc.src1));
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		e_sw(F_CF, R_CPU, CPU_OFF(cc.dst2));
		break;
	case PF_IMUL16: case PF_IMUL32:
		op = jt_pf == PF_IMUL16 ? CC_IMUL16 : CC_IMUL32;
		mask |= AF;
		e_sw(F_SRC1, R_CPU, CPU_OFF(cc.src1));
		e_sw(F_SRC2, R_CPU, CPU_OFF(cc.src2));
		e_sw(F_DST, R_CPU, CPU_OFF(cc.dst));
		if (jt_pf == PF_IMUL32) e_sw(F_CF, R_CPU, CPU_OFF(cc.dst2));
		break;
	}
	e_li(T6, op);
	e_sw(T6, R_CPU, CPU_OFF(cc.op));
	e_li(T6, mask);
	e_sw(T6, R_CPU, CPU_OFF(cc.mask));
	jt_pf_stored = true;
}

// ... as a call: they are made once per kind and width (jit_fstore), at the start of the code cache
static u32 *jit_fstore[PF_LAST + 1][3][4];

// the routine that writes out the pending flags pf (pf_bits) as a call (NULL: none made for them, inline)
static u32 *jt_fstore_of(int pf, int pf_bits)
{
	int bits = pf_bits & 0xff, w = bits == 8 ? 0 : bits == 16 ? 1 : 2;
	int lop = pf == PF_LOGIC ? (pf_bits >> 8) - CC_AND + 1 : 0;
	return jit_fstore[pf][w][lop];
}

static void jt_flags_store(void)
{
	if (jt_pf <= PF_DEAD || jt_pf_stored) return;
	u32 *f = jt_fstore_of(jt_pf, jt_pf_bits);
	if (f) e_call_near(f);
	else jt_flags_store_code();
	jt_pf_stored = true;
}

// The flags are pending and their store can wait for the block's exits (jt_link_exit_fl)
static bool jt_pf_late(void)
{
	return jit_flrelax >= 4 && jt_pf > PF_DEAD && !jt_pf_stored && jt_fstore_of(jt_pf, jt_pf_bits);
}

static void jit_make_fstores(void)   // (jp: where)
{
	jt_fs_making = true;
	jit_fs_nfix = 0;
	for (int k = PF_ADD; k <= PF_LAST; k++)
		for (int w = 0; w < 3; w++)
			for (int lop = 0; lop < (k == PF_LOGIC ? 4 : 1); lop++) {
				if (k == PF_LOGIC && !lop) continue;
				jit_fstore[k][w][lop] = jp;
				jt_pf = k;
				jt_pf_bits = (8 << w) | (k == PF_LOGIC ? (CC_AND + lop - 1) << 8 : 0);
				jt_pf_stored = false;
				jt_flags_store_code();
				e_jalr(X0, RA, 0);
			}
	jt_fs_making = false;
}

// Writes that aren't to plain RAM (the STUB_WRITE stubs) come here first: video memory in the VGA's simple write modes
// (t386_vga_fw.h: column-drawn walls, EGA tiles, mode 13h) is written in place, without going through
// t386_jit_wr1/2/4, tiny386's callbacks and vga.c; anything else goes on to them. Made at the start of the code cache,
// once per size: t0 the linear address, t6 the value; every other register but ra and t6 kept, as there.
#include "t386_vga_fw.h"
static u32 *jit_vga_wr[2][3];   // [redo: t386_jit_wrr*, jit_h_write][size]

static void jit_make_vga_writes(void)
{
	static void (*const slows[2][3])(void) = { { t386_jit_wr1, t386_jit_wr2, t386_jit_wr4 },
						    { t386_jit_wrr1, t386_jit_wrr2, t386_jit_wrr4 } };
	const u32 fw = (u32) (uintptr_t) &t386_vga_fw;
	for (int r = 0; r < 2; r++)
	for (int w = 0; w < 3; w++) {
		void (*const *slow)(void) = slows[r];
		const int n = 1 << w;
		jit_vga_wr[r][w] = jp;
		e_addi(SP, SP, -32);
		e_sw(T1, SP, 24);
		e_sw(T2, SP, 20);
		e_sw(T3, SP, 16);
		e_lui(T1, 0xa0000);
		e_sub(T1, T0, T1);                          // t1: the offset in the window at A0000
		e_li(T2, 0x10000 - n);
		u32 *out1 = e_branch(BLTU, T2, T1);         // (not all of it in A0000-AFFFF)
		e_li(T2, fw);
		e_lw(T3, T2, offsetof(struct T386VgaFw, kind));
		e_addi(T3, T3, -T386_FW_PLANE1);
		u32 *plane1 = e_branch(BEQ, T3, X0);
		e_addi(T3, T3, T386_FW_PLANE1 - T386_FW_LINEAR);
		u32 *other = e_branch(BNE, T3, X0);
		e_lw(T3, T2, offsetof(struct T386VgaFw, ram));   // mode 13h, all planes: the bytes as they come
		e_add(T1, T1, T3);
		for (int i = 0; i < n; i++) {
			e_sb(T6, T1, i);
			if (i < n - 1) e_srli(T6, T6, 8);
		}
		u32 *done0 = e_jump();
		j_bind(plane1, jp);
		e_lw(T3, T2, offsetof(struct T386VgaFw, plane1));   // one plane (mode Y): the bytes to it, no more saved
		e_slli(T1, T1, 2);
		e_add(T1, T1, T3);
		for (int i = 0; i < n; i++) {
			e_sb(T6, T1, 4 * i);
			if (i < n - 1) e_srli(T6, T6, 8);
		}
		j_bind(done0, jp);
		u32 *restore = jp;   // (t1-t3 back, t6 0: no code overwritten)
		e_lw(T1, SP, 24);
		e_lw(T2, SP, 20);
		e_lw(T3, SP, 16);
		e_addi(SP, SP, 32);
		e_mv(T6, X0);                               // (no code overwritten)
		e_jalr(X0, RA, 0);
		j_bind(out1, jp);
		// RAM with translated code in its page, but not in the 64-byte lines written (jit_codelines; DOS's data
		// beside its code), and not into the next page: written here (else jit_h_write, t386_code_write)
		u32 *slowpath[4];
		int ns = 0;
		e_srli(T1, T0, 12);
		e_add(T1, T1, R_MAP);
		e_lbu(T1, T1, 0);
		e_andi(T1, T1, ~(PM_CODE | PM_CODE_NEXT) & 0xff);
		slowpath[ns++] = e_branch(BNE, T1, X0);
		if (n > 1) {
			e_addi(T1, T0, n - 1);
			e_xor(T1, T1, T0);
			e_srli(T1, T1, 12);
			slowpath[ns++] = e_branch(BNE, T1, X0);
		}
		e_li(T3, (u32) (uintptr_t) jit_codelines);
		for (int k = 0; k < (n > 1 ? 2 : 1); k++) {   // the first byte's line, and the last's
			e_addi(T1, T0, k ? n - 1 : 0);
			e_srli(T1, T1, 6);
			e_srli(T2, T1, 3);
			e_add(T2, T2, T3);
			e_lbu(T2, T2, 0);
			e_andi(T1, T1, 7);
			e_srl(T2, T2, T1);
			e_andi(T2, T2, 1);
			slowpath[ns++] = e_branch(BNE, T2, X0);
		}
		e_add(T1, T0, R_MEM);
		if (n == 1) e_sb(T6, T1, 0); else if (n == 2) e_sh(T6, T1, 0); else e_sw(T6, T1, 0);
		j_bind(e_jump(), restore);
		for (int k = 0; k < ns; k++) j_bind(slowpath[k], jp);
		e_sw(RA, SP, 28);                           // the others: ra, t4 and t5 saved too
		e_sw(T4, SP, 12);
		e_sw(T5, SP, 8);
		u32 *out1b = e_jump();
		j_bind(other, jp);
		e_lw(T3, T2, offsetof(struct T386VgaFw, kind));
		e_sw(RA, SP, 28);
		e_sw(T4, SP, 12);
		e_sw(T5, SP, 8);
		u32 *out2 = e_branch(BEQ, T3, X0);
		e_lw(T4, T2, offsetof(struct T386VgaFw, ram));
		e_li(T5, T386_FW_CHAIN4);
		u32 *chain4 = e_branch(BEQ, T3, T5);
		e_slli(T1, T1, 2);
		e_add(T4, T4, T1);                          // t4: the four planes' bytes at that offset, a word
		e_lw(T5, T2, offsetof(struct T386VgaFw, wm));
		e_li(T1, T386_FW_LATCH);
		u32 *latch = e_branch(BEQ, T3, T1);
		e_li(T1, T386_FW_WM0);
		u32 *wmodes = e_branch(BGEU, T3, T1);       // (T386_FW_WM0, 2, 3: the last kinds)
		for (int i = 0; i < n; i++) {               // planar: the byte to the planes in wm
			e_andi(T1, T6, 0xff);
			e_slli(T2, T1, 8);
			e_or(T1, T1, T2);
			e_slli(T2, T1, 16);
			e_or(T1, T1, T2);
			e_lw(T3, T4, 4 * i);
			e_xor(T1, T1, T3);
			e_and(T1, T1, T5);
			e_xor(T3, T3, T1);
			e_sw(T3, T4, 4 * i);
			if (i < n - 1) e_srli(T6, T6, 8);
		}
		u32 *done1 = e_jump();
		j_bind(latch, jp);                          // write mode 1: the latches to the planes in wm
		e_lw(T1, T2, offsetof(struct T386VgaFw, latch));
		e_lw(T1, T1, 0);
		for (int i = 0; i < n; i++) {
			e_lw(T3, T4, 4 * i);
			e_xor(T2, T1, T3);
			e_and(T2, T2, T5);
			e_xor(T3, T3, T2);
			e_sw(T3, T4, 4 * i);
		}
		u32 *done2 = e_jump();
		j_bind(wmodes, jp);   // write modes 0 (all of it), 2, 3, as vga.c's vga_mem_write: t1 the value, t3 the bit mask
		for (int i = 0; i < n; i++) {
#define FWO(f) ((int) offsetof(struct T386VgaFw, f))
			e_andi(T1, T6, 0xff);
			e_li(T2, fw);
			e_lw(T3, T2, FWO(kind));
			e_addi(T3, T3, -T386_FW_WM2);
			u32 *m2 = e_branch(BEQ, T3, X0);
			e_lw(T3, T2, FWO(rot));                 // modes 0 and 3: the byte rotated right
			e_srl(T3, T1, T3);
			e_lw(T2, T2, FWO(rot8));
			e_sll(T1, T1, T2);
			e_or(T1, T1, T3);
			e_li(T2, fw);
			e_lw(T3, T2, FWO(kind));
			e_addi(T3, T3, -T386_FW_WM3);
			u32 *m3 = e_branch(BEQ, T3, X0);
			e_andi(T1, T1, 0xff);                   // mode 0: the byte in each plane, set/reset's where it takes
			e_li(T3, 0x01010101);
			e_mul(T1, T1, T3);
			e_lw(T3, T2, FWO(nsetm));
			e_and(T1, T1, T3);
			e_lw(T3, T2, FWO(srv));
			e_or(T1, T1, T3);
			e_lw(T3, T2, FWO(bm32));
			u32 *got0 = e_jump();
			j_bind(m3, jp);                         // mode 3: set/reset's colour; the mask: the byte & the bit mask
			e_lw(T3, T2, FWO(bm8));
			e_and(T1, T1, T3);
			e_li(T3, 0x01010101);
			e_mul(T3, T1, T3);
			e_lw(T1, T2, FWO(srv));
			u32 *got3 = e_jump();
			j_bind(m2, jp);                         // mode 2: the byte's low 4 bits a colour
			e_andi(T1, T1, 15);
			e_slli(T1, T1, 2);
			e_lw(T3, T2, FWO(m16));
			e_add(T1, T1, T3);
			e_lw(T1, T1, 0);
			e_lw(T3, T2, FWO(bm32));
			j_bind(got0, jp);
			j_bind(got3, jp);
			e_sw(T3, SP, 0);                        // (the bit mask, while t3 holds the latches)
			e_lw(T3, T2, FWO(latch));
			e_lw(T3, T3, 0);
			e_lw(T2, T2, FWO(op));                  // the logical operation with the latches
			u32 *none = e_branch(BEQ, T2, X0);
			e_addi(T2, T2, -1);
			u32 *and_ = e_branch(BEQ, T2, X0);
			e_addi(T2, T2, -1);
			u32 *or_ = e_branch(BEQ, T2, X0);
			e_xor(T1, T1, T3);
			u32 *opd1 = e_jump();
			j_bind(and_, jp);
			e_and(T1, T1, T3);
			u32 *opd2 = e_jump();
			j_bind(or_, jp);
			e_or(T1, T1, T3);
			j_bind(none, jp);
			j_bind(opd1, jp);
			j_bind(opd2, jp);
			e_xor(T1, T1, T3);                      // the masked dots from the value, the others the latches'
			e_lw(T2, SP, 0);
			e_and(T1, T1, T2);
			e_xor(T1, T1, T3);
			e_lw(T3, T4, 4 * i);                    // to the planes in wm
			e_xor(T1, T1, T3);
			e_and(T1, T1, T5);
			e_xor(T3, T3, T1);
			e_sw(T3, T4, 4 * i);
			if (i < n - 1) e_srli(T6, T6, 8);
#undef FWO
		}
		u32 *done3 = e_jump();
		j_bind(chain4, jp);                         // chain 4: each byte if its plane (address & 3) is in pm
		e_lw(T5, T2, offsetof(struct T386VgaFw, pm));
		e_add(T4, T4, T1);
		for (int i = 0; i < n; i++) {
			e_addi(T2, T1, i);
			e_andi(T2, T2, 3);
			e_srl(T2, T5, T2);
			e_andi(T2, T2, 1);
			u32 *skip = e_branch(BEQ, T2, X0);
			e_sb(T6, T4, i);
			j_bind(skip, jp);
			if (i < n - 1) e_srli(T6, T6, 8);
		}
		u32 *out3 = e_jump();
		j_bind(out1b, jp);
		j_bind(out2, jp);
		e_call_abs((const void *) slow[w]);         // (t0 and t6 as they came; t6 its answer)
		u32 *slow_done = e_jump();
		j_bind(done1, jp);
		j_bind(done2, jp);
		j_bind(done3, jp);
		j_bind(out3, jp);
		e_mv(T6, X0);                               // (video memory: no code overwritten)
		j_bind(slow_done, jp);
		e_lw(RA, SP, 28);
		e_lw(T1, SP, 24);
		e_lw(T2, SP, 20);
		e_lw(T3, SP, 16);
		e_lw(T4, SP, 12);
		e_lw(T5, SP, 8);
		e_addi(SP, SP, 32);
		e_jalr(X0, RA, 0);
	}
}

static void jt_set_pf(int kind, int bits)
{
	jt_pf = kind;
	jt_pf_bits = bits;
	jt_pf_stored = false;
}

static int jit_h_cond(CPUI386 *cpu, int c) { return fast_cond(cpu, c); }
static int jit_h_cf(CPUI386 *cpu) { return get_CF(cpu); }

// d = CF of the current flags (0/1)
static void jt_cf(int d)
{
	switch (jt_pf) {
	case PF_ADD: e_sltu(d, F_DST, F_SRC2); break;
	case PF_SUB: e_sltu(d, F_SRC1, F_SRC2); break;
	case PF_ADC:   // dst < src2, or dst == src2 with a carry in
		e_xor(A6, F_DST, F_SRC2);
		e_sltiu(A6, A6, 1);
		e_and(A6, A6, F_CF);
		e_sltu(d, F_DST, F_SRC2);
		e_or(d, d, A6);
		break;
	case PF_SBB:   // src1 < src2, or equal with a borrow in
		e_xor(A6, F_SRC1, F_SRC2);
		e_sltiu(A6, A6, 1);
		e_and(A6, A6, F_CF);
		e_sltu(d, F_SRC1, F_SRC2);
		e_or(d, d, A6);
		break;
	case PF_LOGIC: e_mv(d, X0); break;
	case PF_INC: case PF_DEC: case PF_SHL: case PF_SHR: case PF_SAR: if (d != F_CF) e_mv(d, F_CF); break;
	case PF_NEG: e_sltu(d, X0, F_DST); break;
	case PF_IMUL16:
		jt_sext(A6, F_DST, 16);
		e_xor(d, A6, F_DST);
		e_sltu(d, X0, d);
		break;
	case PF_IMUL32:
		e_srai(A6, F_DST, 31);
		e_xor(d, A6, F_CF);
		e_sltu(d, X0, d);
		break;
	default:   // in cpu->cc: from cpu->flags unless CF is lazy (a shared routine)
		e_call_near(jit_r_cf);
		if (d != T6) e_mv(d, T6);
		break;
	}
}

// d = condition c (Jcc's low nibble) of the current flags, 0/1
static void jt_cond(int c, int d)
{
	int k = jt_pf, bits = jt_pf_bits & 0xff;
	if (k <= PF_DEAD) {   // (shared routines)
		const int base = c >> 1;
		if (jit_flcf >= 3 && base == 1) {
			jt_cf(d);
		} else if (jit_flcf >= 3 && base == 3) {   // CF or ZF
			e_call_near(jit_r_condk[2]);
			e_call_near(jit_r_cf);   // (it keeps a0)
			e_or(d, A0, T6);
		} else if (jit_flcf >= 3 && jit_r_condk[base]) {
			e_call_near(jit_r_condk[base]);
			if (d != A0) e_mv(d, A0);
		} else {
			e_li(A1, c);
			e_call_near(jit_r_cond);
			if (d != A0) e_mv(d, A0);
			return;
		}
		if (c & 1) e_xori(d, d, 1);
		return;
	}
	if (k == PF_INCC) k = PF_INC;   // (CF, where it is read below: jt_cf, from cpu->cc)
	else if (k == PF_DECC) k = PF_DEC;
	switch (c >> 1) {
	case 0:   // OF
		switch (k) {
		case PF_ADD: case PF_ADC:
			e_xor(A6, F_SRC1, F_SRC2);
			e_xori(A6, A6, -1);
			e_xor(d, F_DST, F_SRC2);
			e_and(d, d, A6);
			e_srli(d, d, 31);
			break;
		case PF_SUB: case PF_SBB:
			e_xor(A6, F_SRC1, F_SRC2);
			e_xor(d, F_DST, F_SRC1);
			e_and(d, d, A6);
			e_srli(d, d, 31);
			break;
		case PF_LOGIC: case PF_SAR: e_mv(d, X0); break;
		case PF_INC: case PF_NEG: case PF_DEC:
			e_li(A6, k == PF_DEC ? (bits == 8 ? 0x7f : bits == 16 ? 0x7fff : 0x7fffffff)
					     : (bits == 8 ? 0xffffff80 : bits == 16 ? 0xffff8000 : 0x80000000));
			e_xor(d, F_DST, A6);
			e_sltiu(d, d, 1);
			break;
		case PF_SHL: e_srli(d, F_DST, 31); e_xor(d, d, F_CF); break;
		case PF_SHR: e_srli(d, F_SRC1, 31); break;
		default: jt_cf(d); break;   // IMUL
		}
		break;
	case 1: jt_cf(d); break;
	case 2: e_sltiu(d, F_DST, 1); break;
	case 3:
		jt_cf(d);
		e_sltiu(A6, F_DST, 1);
		e_or(d, d, A6);
		break;
	case 4: e_slt(d, F_DST, X0); break;
	case 5: {   // PF: parity of the low byte
		u32 t = (u32) (uintptr_t) parity_tab;
		s32 lo = (s32) (t << 20) >> 20;
		e_andi(d, F_DST, 255);
		e_lui(A6, t - (u32) lo);
		e_add(d, d, A6);
		e_lbu(d, d, lo);
		break;
	}
	case 6: case 7:
		if (k == PF_SUB) {
			e_slt(d, F_SRC1, F_SRC2);
		} else {
			jt_cond(0, d);              // OF
			e_slt(A5, F_DST, X0);      // SF
			e_xor(d, d, A5);
		}
		if (c >> 1 == 7) {
			e_sltiu(A6, F_DST, 1);
			e_or(d, d, A6);
		}
		break;
	}
	if (c & 1) e_xori(d, d, 1);
}

// a branch taken when condition c holds (to be bound)
static u32 *jt_branch_cond(int c)
{
	int k = jt_pf;
	if (k == PF_SUB) {   // CMP: compare the operands
		switch (c) {
		case 0x2: return e_branch(BLTU, F_SRC1, F_SRC2);
		case 0x3: return e_branch(BGEU, F_SRC1, F_SRC2);
		case 0x4: return e_branch(BEQ, F_SRC1, F_SRC2);
		case 0x5: return e_branch(BNE, F_SRC1, F_SRC2);
		case 0x6: return e_branch(BGEU, F_SRC2, F_SRC1);
		case 0x7: return e_branch(BLTU, F_SRC2, F_SRC1);
		case 0xc: return e_branch(BLT, F_SRC1, F_SRC2);
		case 0xd: return e_branch(BGE, F_SRC1, F_SRC2);
		case 0xe: return e_branch(BGE, F_SRC2, F_SRC1);
		case 0xf: return e_branch(BLT, F_SRC2, F_SRC1);
		}
	}
	if (k > PF_DEAD) {
		switch (c) {
		case 0x4: return e_branch(BEQ, F_DST, X0);
		case 0x5: return e_branch(BNE, F_DST, X0);
		case 0x8: return e_branch(BLT, F_DST, X0);
		case 0x9: return e_branch(BGE, F_DST, X0);
		}
	}
	if (k == PF_LOGIC) {
		switch (c) {
		case 0x6: return e_branch(BEQ, F_DST, X0);
		case 0x7: return e_branch(BNE, F_DST, X0);
		case 0xc: return e_branch(BLT, F_DST, X0);
		case 0xd: return e_branch(BGE, F_DST, X0);
		case 0xe: return e_branch(BGE, X0, F_DST);
		case 0xf: return e_branch(BLT, X0, F_DST);
		}
	}
	jt_cond(c, T0);
	return e_branch(BNE, T0, X0);
}

// ---- helpers called from translated code
static u32 jit_h_read(uword lin, int size)
{
	CPUI386 *cpu = jit_cpu;
	if (size > 1 && (lin & 0xfff) + size > 0x1000) {   // into the next page (which may be MMIO): a byte at a time
		u32 v = 0;
		for (int i = 0; i < size; i++) v |= jit_h_read(lin + i, 1) << (8 * i);
		return v;
	}
	if (in_iomem(lin) && cpu->cb.iomem_read8) return fast_io_read(cpu, lin, size);
	if (lin + size > (uword) cpu->phys_mem_size) return 0;   // as tiny386
	u8 *p = cpu->phys_mem + lin;
	return size == 1 ? *p : size == 2 ? *(u16a *) p : *(u32a *) p;
}

u32 t386_jit_h_read(uword lin, int size) { return jit_h_read(lin, size); }

// a read-modify-write in a page whose writes are checked: 1 if those bytes are plain RAM all the same
int t386_jit_h_rmw(uword lin, int size)
{
	if (pm_io(lin >> 12) || pm_io((lin + size - 1) >> 12)) return 0;
	if (lin + size > (uword) jit_cpu->phys_mem_size || FTLB_ROM_PAGE(lin)) return 0;
	if (jit_nwatch)   // (a region's page table: t386_code_write)
		for (uword p = lin >> 12; p <= (lin + size - 1) >> 12; p++)
			if (jit_watched(p)) {
				ftlb_dir_pt_written(p, p == lin >> 12 ? (lin & 0xfff) >> 2 : 0,
				                    p == (lin + size - 1) >> 12 ? ((lin + size - 1) & 0xfff) >> 2 : 1023);
				jit_watch_count(p, jit_cpu->cycle);
			}
	return !jit_bytes_code(lin, size);
}

static u32 jit_h_write(uword lin, int size, u32 v, bool redo);
u32 t386_jit_h_write(uword lin, int size, u32 v) { return jit_h_write(lin, size & 0xff, v, size >> 8); }
int t386_jit_h_rmw(uword lin, int size);

// A write that would overwrite translated code: the block it came from may be gone (a block can run far past a
// 486's prefetch queue). With redo (nothing else of its instruction done yet), it isn't done, and 1 sends the
// instruction to the interpreter (STUB_WRITE), then the new code runs; without (real mode's far CALL and INT, after
// a push), it is done, and the block goes on.
static u32 jit_h_write(uword lin, int size, u32 v, bool redo)
{
	CPUI386 *cpu = jit_cpu;
	if (size > 1 && (lin & 0xfff) + size > 0x1000) {   // into the next page: a byte at a time
		for (int i = 0; i < size; i++)
			if (jit_h_write(lin + i, 1, v >> (8 * i), redo)) return 1;
		return 0;
	}
	if (in_iomem(lin) && cpu->cb.iomem_write8) { fast_io_write(cpu, lin, size, v); return 0; }
	if (lin + size > (uword) cpu->phys_mem_size || rom_wp(cpu, lin)) return 0;
	long inv = jit_stat_invalidated;
	t386_code_write(lin, size);   // (if there is code in those lines)
	if (redo && jit_stat_invalidated != inv) return 1;
	u8 *p = cpu->phys_mem + lin;
	if (size == 1) *p = v; else if (size == 2) *(u16a *) p = v; else *(u32a *) p = v;
	return 0;
}

// ... with paging (JM_PAGED blocks, on a miss in the TLB): through the fast path's TLB and tiny386's page tables. An
// access that would fault sets jit_pfault, and the stub leaves the block for the interpreter, which redoes the
// instruction and raises the fault.
static int jit_pfault;

// the physical address of lin for a write, if it can be written (RAM); -1 if not
static uword jit_pwrite_addr(CPUI386 *cpu, uword lin)
{
	uword pa;
	if (!translate_lpgno(cpu, 2, lin >> 12, lin, cpu->cpl, &pa)) return (uword) -1;
	pa = (pa & ~0xfff) | (lin & 0xfff);
	return pa;
}

// A REP string instruction's side whose page isn't in the fast path's TLB (jt_repstr_side, with paging): the page
// tables walked and the TLB filled, as a load's or store's miss does, so that the instruction stays in translated
// code: the host address of lin, or 0 for the interpreter (a fault, not plain RAM, the linear frame buffer, or a
// write into a page with translated code: ftlb_miss takes care of one access there, not of a page's part)
static uintptr_t jit_h_reptlb(uword lin, int write)
{
	CPUI386 *cpu = jit_cpu;
	uword pa;
	struct ftlb_entry *e = &ftlb[(lin >> 12) & (FTLB_N - 1)];
	if (e->rtag != lin >> 12 && ftlb_vic_take(e, lin >> 12) && (write ? e->wtag : e->rtag) == lin >> 12) {
		const uintptr_t host = lin + e->delta;   // (pushed out of its slot before: back without a walk)
		if ((uword) (host - (uintptr_t) t386_lfb_ram) >= t386_lfb_size) return host;
	}
	if (!translate_lpgno(cpu, write ? 2 : 1, lin >> 12, lin, cpu->cpl, &pa)) return 0;
	pa &= ~0xfff;
	if (in_iomem(pa) || pa >= (uword) cpu->phys_mem_size) return 0;
	if (pa - t386_lfb_base < t386_lfb_size) return 0;
	if (write && (t386_pagemap[pa >> 12] & 3)) return 0;
	return (uintptr_t) ftlb_miss(cpu, lin, 1, write);
}
static uintptr_t jit_h_reptlb_r(uword lin) { return jit_h_reptlb(lin, 0); }
static uintptr_t jit_h_reptlb_w(uword lin) { return jit_h_reptlb(lin, 1); }

static u32 jit_h_pread(uword lin, int size)
{
	CPUI386 *cpu = jit_cpu;
	jit_pfault = 0;
	if (size > 1 && (lin & 0xfff) + size > 0x1000) {   // into the next page: a byte at a time
		u32 v = 0;
		for (int i = 0; i < size && !jit_pfault; i++) v |= jit_h_pread(lin + i, 1) << (8 * i);
		return v;
	}
	u8 *host;
	uword pa;
	int w = fast_where(cpu, lin, size, 0, &host, &pa);
	if (w == 1) return size == 1 ? *host : size == 2 ? *(u16a *) host : *(u32a *) host;
	if (w == 2) return fast_io_read(cpu, pa, size);
	jit_pfault = 1;
	return 0;
}

static u32 jit_h_pwrite(uword lin, int size, u32 v, bool redo)
{
	CPUI386 *cpu = jit_cpu;
	jit_pfault = 0;
	if (size > 1 && (lin & 0xfff) + size > 0x1000) {   // both pages writable first (no half-done store), then bytes
		if (jit_pwrite_addr(cpu, lin) == (uword) -1 || jit_pwrite_addr(cpu, lin + size - 1) == (uword) -1) {
			jit_pfault = 1;
			return 0;
		}
		for (int i = 0; i < size && !jit_pfault; i++) jit_h_pwrite(lin + i, 1, v >> (8 * i), redo);
		return 0;
	}
	u8 *host;
	uword pa;
	long inv = jit_stat_invalidated;   // (overwriting translated code: as jit_h_write)
	int w = fast_where(cpu, lin, size, 1, &host, &pa);
	if (w == 1) {   // (into a page with translated code, the fast path's TLB reports the write: ftlb_miss)
		if (redo && jit_stat_invalidated != inv) { jit_pfault = 1; return 0; }
		if (size == 1) *host = v; else if (size == 2) *(u16a *) host = v; else *(u32a *) host = v;
		return 0;
	}
	if (w == 2) {
		fast_io_write(cpu, pa, size, v);
		return 0;
	}
	// translated code in that page (the TLB doesn't map it for writes), or a fault
	pa = jit_pwrite_addr(cpu, lin);
	if (pa == (uword) -1 || in_iomem(pa) || pa + size > (uword) cpu->phys_mem_size) {
		jit_pfault = 1;
		return 0;
	}
	if (rom_wp(cpu, pa)) return 0;   // (the VGA BIOS: read-only, i386.c)
	t386_code_write(pa, size);
	if (redo && jit_stat_invalidated != inv) { jit_pfault = 1; return 0; }
	u8 *p = cpu->phys_mem + pa;
	if (size == 1) *p = v; else if (size == 2) *(u16a *) p = v; else *(u32a *) p = v;
	return 0;
}

// read-modify-write: the host address if those bytes are plain RAM that can be written, else 0 (the interpreter)
static u32 jit_h_prmw(uword lin, int size)
{
	u8 *host;
	uword pa;
	if ((lin & 0xfff) + size > 0x1000) return 0;
	return fast_where(jit_cpu, lin, size, 1, &host, &pa) == 1 ? (u32) (uintptr_t) host : 0;
}
uint64_t t386_jit_h_pread(uword lin, int size) { u32 v = jit_h_pread(lin, size); return v | (uint64_t) jit_pfault << 32; }
static JitBlock *jit_block_of(const u32 *pc);
static void jit_invalidate(JitBlock *b);
// A group's lookup found nothing (STUB_GRP, at ra in its block): the page tables walked and the TLB filled as an
// access's miss would, and the host address of lin, if the bytes from lin to last are RAM (or the frame buffer) in
// one page that can be read (write: written). Else 0, and the block is left for the interpreter: a fault, which
// an access of the group raises there, or a span no group can have (in two pages, a device's memory, written and in
// a page with translated code or in the frame buffer with its marks full: ftlb_miss). The next block made, the rest
// of this one, is made without groups (the same lookup, most likely); and a block left JIT_GRP_FAILS times running
// for what no group can have is made again without them.
uintptr_t t386_jit_h_grp(uword lin, uword last, const u32 *ra, int write)
{
	CPUI386 *cpu = jit_cpu;
	const uword pg = lin >> 12, cr2 = cpu->cr2;
	uword pa;
	bool never = true;
	jit_stat_grp[4]++;
	if (!(cpu->cr0 & (1u << 31))) ;   // (no paging: the block's own check has said all there is)
	else if (last >> 12 == pg) {
		struct ftlb_entry *v = &ftlb[pg & (FTLB_N - 1)];
		if (v->rtag != pg && ftlb_vic_take(v, pg) && (write ? v->wtag : v->rtag) == pg)
			return (uintptr_t) (lin + v->delta);   // (pushed out of its slot before: back without a walk)
		if (!translate_lpgno(cpu, write ? 2 : 1, pg, lin, cpu->cpl, &pa)) {
			cpu->cr2 = cr2;   // (not raised here)
			never = false;
		} else if (!write || pa >= (uword) cpu->phys_mem_size || !(t386_pagemap[pa >> 12] & 3)) {
			u8 *host = ftlb_miss(cpu, lin, 1, write);
			const struct ftlb_entry *e = &ftlb[pg & (FTLB_N - 1)];
			if (host && (write ? e->wtag : e->rtag) == pg) return (uintptr_t) host;
		}
	}
	jit_stat_grp[5]++;
	jit_grp_hold = true;
	JitBlock *b = never ? jit_block_of(ra) : NULL;
	if (b && !b->dead) {
		const u16 now = cpu->cycle >> 20;
		if ((u16) (now - b->gmiss) > JIT_GRP_SOON) b->fails = 0;
		b->gmiss = now;
		if (++b->fails > (cpu->cr0 & (1u << 31) ? JIT_GRP_FAILS : JIT_GRPU_FAILS)) {
			jit_grp_off[jit_grp_off_hash(b->lin)] = b->lin + 1;
			b->stale = 1;   // (not revived: that would be the block with its groups again, left again, and
			jit_invalidate(b);   // after a few rounds taken for code that rewrites itself; seen in a memory benchmark)
			jit_stat_grp[6]++;
		}
	}
	return 0;
}
// a compact stub's access would fault (or overwrite translated code): its x86 address, the instructions to refund
// and the routine that writes out the pending flags (or 0), from its data word w (jt_stub_compact)
u32 t386_jit_cf_eip, t386_jit_cf_refund, t386_jit_cf_f;
static JitBlock *jit_block_of(const u32 *pc);
void t386_jit_h_cfault(const u32 *w)
{
	const JitBlock *b = jit_block_of(w);
	uword eip = b->lin - b->cs_base + (w[0] >> 19 & 0xfff);
	t386_jit_cf_eip = (b->mode & JM_CODE16) ? eip & 0xffff : eip;
	t386_jit_cf_refund = w[0] >> 13 & 63;
	t386_jit_cf_f = (w[0] >> 31) ? w[1] : 0;
}
uint64_t t386_jit_h_pwrite(uword lin, int size, u32 v)
{
	jit_h_pwrite(lin, size & 0xff, v, size >> 8);
	return (uint64_t) jit_pfault << 32;
}
// (a read-modify-write that would overwrite translated code: the interpreter's, once the code there is gone)
u32 t386_jit_h_prmw(uword lin, int size)
{
	long inv = jit_stat_invalidated;
	const struct ftlb_entry *e = &ftlb[(lin >> 12) & (FTLB_N - 1)];
	jit_stat_prmw[0]++;
	jit_stat_prmw[1] += e->ctag == lin >> 12;
	u32 host = jit_h_prmw(lin, size);
	return jit_stat_invalidated != inv ? 0 : host;
}

// port I/O (real mode) and the flag instructions that go through tiny386's helpers
static u32 jit_h_in(int port, int size)
{
	CPUI386 *cpu = jit_cpu;
	return size == 1 ? cpu->cb.io_read8(cpu->cb.io, port) : size == 2 ? cpu->cb.io_read16(cpu->cb.io, port)
								  : cpu->cb.io_read32(cpu->cb.io, port);
}
static u32 jit_h_out(int port, int size, u32 v)
{
	CPUI386 *cpu = jit_cpu;
	if (size == 1) cpu->cb.io_write8(cpu->cb.io, port, v);
	else if (size == 2) cpu->cb.io_write16(cpu->cb.io, port, v);
	else cpu->cb.io_write32(cpu->cb.io, port, v);
	return 0;
}
static u32 jit_h_lahf(CPUI386 *cpu) { LAHF() return cpu->flags & 0xff; }   // (flags in cpu->cc)
static u32 jit_h_sahf(CPUI386 *cpu, u32 ah)
{
	cpu->cc.mask &= OF;
	cpu->flags = (cpu->flags & (wordmask ^ 0xff)) | (ah & 0xff);
	cpu->flags &= EFLAGS_MASK;
	cpu->flags |= 0x2;
	return 0;
}
// RCL, RCR (kind & 0x100) of x (bits = kind & 63 wide) by cnt, as tiny386's RCL_helper and RCR_helper: by (cnt & 31)
// mod (bits + 1); jit_rcx_by that count (0: nothing at all, nothing stored); CF and OF set (the pending flags stored)
static u32 jit_rcx_by;
static u32 jit_h_rcx(CPUI386 *cpu, u32 x, u32 cnt, u32 kind)
{
	const int bits = kind & 63;
	const u32 y = (cnt & 0x1f) % (bits + 1);
	jit_rcx_by = y;
	if (!y) return x;
	const u32 cf = get_CF(cpu);
	u32 res;
	int cf1, of1;
	if (!(kind & 0x100)) {
		res = (x << y) | (cf << (y - 1)) | (y != 1 ? (x >> (bits + 1 - y)) : 0);
		cf1 = (x >> (bits - y)) & 1;
		of1 = ((res >> (bits - 1)) & 1) ^ cf1;
	} else {
		res = (x >> y) | (cf << (bits - y)) | (y != 1 ? (x << (bits + 1 - y)) : 0);
		cf1 = ((x << (bits - y)) >> (bits - 1)) & 1;
		of1 = ((res ^ (res << 1)) >> (bits - 1)) & 1;
	}
	SET_BIT(cpu->flags, cf1, CF);
	SET_BIT(cpu->flags, of1, OF);
	cpu->cc.mask &= ~(CF | OF);
	return res;
}

// DAA, DAS, AAA, AAS, AAM (by imm, not 0), AAD of ax (op: the opcode), as tiny386's __DAA_helper and the rest: the new
// AX (the pending flags stored first)
static u32 jit_h_bcd(CPUI386 *cpu, u32 ax, u32 op, u32 imm)
{
	u32 al = ax & 0xff, ah = (ax >> 8) & 0xff;
	switch (op) {
	case 0x27: case 0x2f: {   // DAA, DAS
		const int cf = get_CF(cpu), das = op == 0x2f;
		u32 a = al;
		cpu->flags &= ~CF;
		if ((al & 0xf) > 9 || get_AF(cpu)) {
			a = (das ? al - 6 : al + 6) & 0xff;
			if (cf || (das ? al < 6 : al > 0xff - 6)) cpu->flags |= CF;
			cpu->flags |= AF;
		} else {
			cpu->flags &= ~AF;
		}
		if (al > 0x99 || cf) {
			a = (das ? a - 0x60 : a + 0x60) & 0xff;
			cpu->flags |= CF;
		}
		cpu->cc.dst = sext8(a);
		cpu->cc.mask = ZF | SF | PF;
		return (ax & 0xff00) | a;
	}
	case 0x37: case 0x3f:   // AAA, AAS (ZF SF PF of the result before: tiny386 leaves cc.dst)
		if ((al & 0xf) > 9 || get_AF(cpu)) {
			if (op == 0x37) {
				ax = (ax + 0x106) & 0xffff;
			} else {
				ax = (ax - 6) & 0xffff;
				ax = (ax & 0xff) | ((((ax >> 8) - 1) & 0xff) << 8);
			}
			cpu->flags |= AF | CF;
		} else {
			cpu->flags &= ~(AF | CF);
		}
		cpu->cc.mask = ZF | SF | PF;
		return (ax & 0xff00) | (ax & 0xf);
	default: {   // AAM, AAD
		u32 res;
		imm &= 0xff;
		if (op == 0xd4) { ah = al / imm; res = al % imm; }
		else { res = (al + ah * imm) & 0xff; ah = 0; }
		cpu->flags &= ~(OF | AF | CF);
		cpu->cc.dst = sext8(res);
		cpu->cc.mask = ZF | SF | PF;
		return ah << 8 | res;
	}
	}
}

// 16-bit SHLD (op & 0x100 clear) or SHRD of x with y by op & 0xff, as tiny386's SHLD_helper and SHRD_helper (its
// operands swapped beyond 16, and its flags in cc): the result; jit_shxd_by the count (0: nothing at all)
static u32 jit_shxd_by;
static u32 jit_h_shxd16(CPUI386 *cpu, u32 x, u32 y, u32 op)
{
	int count = op & 0x1f;
	jit_shxd_by = count;
	if (!count) return x;
	x &= 0xffff;
	y &= 0xffff;
	if (!(op & 0x100)) {
		cpu->cc.src1 = sext16(x);
		if (16 < count) { u32 z = x; x = y; y = z; count -= 16; }
		cpu->cc.dst = sext16((x << count) | (y >> (16 - count)));
		cpu->cc.dst2 = count == 1 ? sext16(x) : sext16((x << (count - 1)) | (y >> (16 - (count - 1))));
		cpu->cc.op = CC_SHLD;
	} else {
		if (16 < count) { u32 z = x; x = y; y = z; count -= 16; }
		cpu->cc.src1 = sext16(x);
		cpu->cc.dst = sext16((x >> count) | (y << (16 - count)));
		cpu->cc.dst2 = count == 1 ? sext16(x) : sext16((x >> (count - 1)) | (y << (16 - (count - 1))));
		cpu->cc.op = CC_SHRD;
	}
	cpu->cc.mask = CF | PF | ZF | SF | OF;
	return cpu->cc.dst;
}

// LAR (op 2), LSL (op 3) of selector sel, as tiny386's LARdw/LSLdw (larsl_helper): 0 if it raises an exception (the
// interpreter redoes it), else 1 with ZF clear or 2 with ZF set and the access rights or limit in jit_larlsl_v (the
// pending flags stored first; ZF set in cpu->flags as tiny386 does)
static uword jit_larlsl_v;
static int jit_h_larlsl(CPUI386 *cpu, u32 sel, u32 op)
{
	uword res = 0;
	int zf;
	if (!larsl_helper(cpu, sel, op == 2 ? &res : NULL, op == 2 ? NULL : &res, &zf)) return 0;
	if (zf) cpu->flags |= ZF; else cpu->flags &= ~ZF;
	cpu->cc.mask &= ~ZF;
	jit_larlsl_v = res;
	return 1 + !!zf;
}

// POPF of v (n bytes; not in virtual-8086 mode), as the fast path: 1 if the block is to be left after it (an
// interrupt now enabled and waiting, or IOPL changed: JM_IO)
static int jit_h_popf(CPUI386 *cpu, uword v, int n)
{
	uword mask = VM, iopl = cpu->flags & IOPL;
	if (cpu->cr0 & 1) {
		if (cpu->cpl > 0) mask |= IOPL;
		if (get_IOPL(cpu) < cpu->cpl) mask |= IF;
	}
	if (n == 2) cpu->flags = (cpu->flags & (0xffff0000 | mask)) | (v & 0xffff & ~mask);
	else cpu->flags = (cpu->flags & mask) | (v & ~mask);
	cpu->flags &= cpu->flags_mask;
	cpu->flags |= 0x2;
	cpu->cc.mask = 0;
	return FAST_STOP_DUE(cpu) || (cpu->flags & IOPL) != iopl;
}
// RDTSC: tiny386's time stamp, the high half in jit_tsc_hi
static u32 jit_tsc_hi;
static u32 jit_h_rdtsc(void)
{
	uint64_t t = get_nticks();
	jit_tsc_hi = t >> 32;
	return (u32) t;
}
static u32 jit_h_pushf(CPUI386 *cpu)
{
	refresh_flags(cpu);
	cpu->cc.mask = 0;
	return cpu->flags & ~(RF | VM);
}

// An instruction run in place by the fast path (registers and flags are in *cpu). 0: the block goes on; 2: it jumped
// to CS:next_ip, in the same mode (the block there through the indirect jump cache); else the block is left
// (jit_interp_reason, cpu->next_ip).
static u32 *jit_interp_ops;   // [4 * 540] (PSRAM): by mode (real, virtual-8086, 16-bit and 32-bit protected), then   // instructions run in place, by opcode (0F xx at 256 + xx; FE/FF /r at 512 + 8 * (op &
				  // 1) + r; REP A4-AF at 528 + op - A4): serial "jit ops"

// A protected-mode load of DS ES FS or GS from translated code (jt_seg_load): 0 done; 1 not (a null selector, or it
// would fault): the interpreter does the instruction.
// An x87 instruction (D8-DF) from translated code (K_FPU): tiny386's fpu_exec1 or fpu_exec2 straight away, as its ESC
// does, without leaving the block (it went to the interpreter: x87-heavy code ran at ~1.5 M instructions a second, most
// of it getting there). op: the opcode | ModR/M << 8 | 16-bit operand size << 16; seg, off: the memory operand's. 0: on;
// 1: the block is left (an exception, delivered from the dispatcher; or a store overwrote translated code).
// the frequent memory forms: helpers in the FPU's own file (t386_fpu_jit.h), the operand loaded or stored here
void t386_fpu_arith_f32(FPU *fpu, int g, u32 bits);
void t386_fpu_arith_f64(FPU *fpu, int g, u32 lo, u32 hi);
void t386_fpu_arith_i32(FPU *fpu, int g, u32 v);
void t386_fpu_arith_i16(FPU *fpu, int g, u32 v);
void t386_fpu_ld_f32(FPU *fpu, u32 bits);
void t386_fpu_ld_f64(FPU *fpu, u32 lo, u32 hi);
void t386_fpu_ld_i32(FPU *fpu, u32 v);
void t386_fpu_ld_i16(FPU *fpu, u32 v);
u32 t386_fpu_st_f32(FPU *fpu);
uint64_t t386_fpu_st_f64(FPU *fpu);
uint64_t t386_fpu_st_i32(FPU *fpu);   // (the value, a0; the flags to set after the store, a1)
uint64_t t386_fpu_st_i16(FPU *fpu);
void t386_fpu_set_cw(FPU *fpu, u32 cw);
u32 t386_fpu_get_cw(FPU *fpu);
void t386_fpu_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fadd_f32(FPU *fpu, u32 bits);
void t386_fpu_fmul_f32(FPU *fpu, u32 bits);
void t386_fpu_fsub_f32(FPU *fpu, u32 bits);
void t386_fpu_fsubr_f32(FPU *fpu, u32 bits);
void t386_fpu_fdiv_f32(FPU *fpu, u32 bits);
void t386_fpu_fdivr_f32(FPU *fpu, u32 bits);
void t386_fpu_fadd_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fmul_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fsub_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fsubr_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fdiv_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fdivr_reg(FPU *fpu, u32 op_group, u32 i);
// (by group, FCOM FCOMP left out)
// jit x87fi 1: FIADD.. m32 inline (and in x87 runs) when the integer is a single exactly; FLD/FSTP m80 by helpers of
// their own, not the interpreter (serial "jit x87fi 0|1": the blocks made again)
int t386_jit_x87fi = 1;
static int jit_x87fi = 1;
void t386_fpu_arith_i32v(FPU *fpu, uint32_t v, u32 g);   // (FIADD.. m32 when the inline code can't: the operand first)
void t386_fpu_ld_f80(FPU *fpu, uint32_t m0, uint32_t m1, uint32_t hi);   // FLD m80
uint64_t t386_fpu_st_f80(FPU *fpu);   // FSTP m80: the mantissa; its sign and exponent in t386_fpu_st80_hi
extern uint32_t t386_fpu_st80_hi;
static const void *const jt_fpu_f32_helper[8] = {
	(const void *) t386_fpu_fadd_f32, (const void *) t386_fpu_fmul_f32, NULL, NULL, (const void *) t386_fpu_fsub_f32,
	(const void *) t386_fpu_fsubr_f32, (const void *) t386_fpu_fdiv_f32, (const void *) t386_fpu_fdivr_f32,
};
static const void *const jt_fpu_reg_helper[8] = {
	(const void *) t386_fpu_fadd_reg, (const void *) t386_fpu_fmul_reg, NULL, NULL, (const void *) t386_fpu_fsub_reg,
	(const void *) t386_fpu_fsubr_reg, (const void *) t386_fpu_fdiv_reg, (const void *) t386_fpu_fdivr_reg,
};
void t386_fpu_fld_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fxch_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fst_reg(FPU *fpu, u32 op_group, u32 i);
void t386_fpu_fstp_reg(FPU *fpu, u32 op_group, u32 i);
#include "t386_fpu_layout.h"
u32 t386_fpu_get_sw(FPU *fpu);
size_t t386_fpu_state_size(void);
bool t386_fpu_same(const FPU *a, const FPU *b);
// ---- the x87 inline, with the registers the helpers keep as singles (t386_fpu_jit.h, vendor/patches/0013): when
// the registers used are kept as singles, the operands and the result normal singles, and for the arithmetic the
// control word's precision and rounding those of the block's translation (single, and a renderer that chops: its
// rounding mode is in the instruction); else (zeros, another control word...) the helper, called from the end of
// the inline code. a0 the FPU, a3 TOP, a4 the registers kept as singles (sv); f0, f1 for the arithmetic.
static struct T386FpuLayout jt_fl;   // (t386_fpu_layout, at the first use)
static u32 jt_x87_cw;                // the control word when the block was translated: precision and rounding
static u32 *jt_fslow[8];             // branches to the helper's call
static bool jt_fcall_here;            // (jit_translate) the helper's calls in place, not after the block
static bool jt_x87_routine;           // (jit_x87_routine_of) making one: jt_fpu_slow returns (and clears it)
static int jt_nfslow;

static inline void e_fmv_w_x(int fd, int rs) { E(RV_R(0x78, 0, rs, 0, fd, 0x53)); }
static inline void e_fmv_x_w(int rd, int fs) { E(RV_R(0x70, 0, fs, 0, rd, 0x53)); }
static inline void e_fop_s(int f7, int rm, int fd, int a, int b) { E(RV_R(f7, b, a, rm, fd, 0x53)); }
static inline void e_fcvt_w_s(int rd, int fs, int rm) { E(RV_R(0x60, 0, fs, rm, rd, 0x53)); }
static inline void e_fcvt_s_w(int fd, int rs) { E(RV_R(0x68, 0, rs, 0, fd, 0x53)); }
static inline void e_flw(int fd, int rs, int imm) { E(RV_I(imm, rs, 2, fd, 0x07)); }
static inline void e_fsw(int fs, int rs, int imm)
{
	E((((u32) imm >> 5) & 0x7f) << 25 | (u32) fs << 20 | (u32) rs << 15 | 2u << 12 | ((u32) imm & 0x1f) << 7 | 0x27);
}
static inline void e_fmv_s(int fd, int fs) { E(RV_R(0x10, fs, fs, 0, fd, 0x53)); }   // (fsgnj.s)
static inline void e_fclass_s(int rd, int fs) { E(RV_R(0x70, 0, fs, 1, rd, 0x53)); }
#define CSR_FFLAGS 0x001   // the FPU's accrued exceptions: NV 10h, DZ 08h, OF 04h, UF 02h, NX 01h
static inline void e_csrr(int rd, int csr) { E((u32) csr << 20 | 2 << 12 | (u32) rd << 7 | 0x73); }   // (csrrs rd, csr, zero)
static inline void e_csrwi(int csr, int imm) { E((u32) csr << 20 | (u32) imm << 15 | 5 << 12 | 0x73); }   // (csrrwi zero, csr, imm)
static inline void e_feq_s(int rd, int a, int b) { E(RV_R(0x50, b, a, 2, rd, 0x53)); }
static inline void e_flt_s(int rd, int a, int b) { E(RV_R(0x50, b, a, 1, rd, 0x53)); }
static const u8 jt_x87_rm[4] = { 0, 2, 3, 1 };
// FLDCW's operand as it is in memory now, read with the registers as the block starts (or -1): the control word the
// rest of the block is translated for. The code after an FLDCW ran with the control word from the block's start, its
// inline code going to the helpers each time (a program's float-to-int conversion: FNSTCW, the rounding set to chop,
// FLDCW, FISTP, FLDCW back, ~33 thousand FLDCWs a second); what it assumes is checked where it matters (the runs'
// start, the inline code), so a wrong guess costs only the helpers it cost anyway. The TLB's mapping only, no walk.
static int jt_predict_cw(const JIns *in)
{
	CPUI386 *cpu = jit_cpu;
	if (!cpu || in->disp_dyn) return -1;
	u32 ea = in->disp;
	if (in->base >= 0) ea += cpu->gprx[in->base].r32;
	if (in->index >= 0) ea += cpu->gprx[in->index].r32 << (in->adsz16 ? 0 : in->scale);
	if (in->adsz16) ea &= 0xffff;
	const uword lin = cpu->seg[in->seg >= 0 ? in->seg : in->dseg].base + ea;
	if ((lin & 0xfff) == 0xfff) return -1;
	uword pa = lin;
	if (jt_mode & JM_PAGED) {
		const struct ftlb_entry *e = &ftlb[(lin >> 12) & (FTLB_N - 1)];
		if (e->rtag != lin >> 12) return -1;
		pa = (uword) (lin + e->delta - (uintptr_t) cpu->phys_mem);
	}
	if (pa + 2 > (uword) cpu->phys_mem_size || pm_io(pa >> 12)) return -1;
	return cpu->phys_mem[pa] | cpu->phys_mem[pa + 1] << 8;
}   // the x87's RC: nearest, down, up, chop as RISC-V's rne rdn rup rtz

static void jt_fslow_if(int f3, int a, int b)
{
	if (jt_nfslow < 8) jt_fslow[jt_nfslow++] = e_branch(f3, a, b);
	else joverflow = true;
}
static void jt_fpu_begin(void)   // a0 the FPU, a3 TOP, a4 sv
{
	if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
	jt_nfslow = 0;
	e_lw(A0, R_CPU, CPU_OFF(fpu));
	e_lw(A3, A0, jt_fl.top);
	e_lbu(A4, A0, jt_fl.sv);
}
static void jt_fpu_sti(int d, int i)   // d = ST(i)'s register, (TOP + i) & 7
{
	e_addi(d, A3, i);
	e_andi(d, d, 7);
}
static void jt_fpu_kept(int idx)   // the helper unless register idx (0-7, in a register) is kept as a single
{
	e_srl(T6, A4, idx);
	e_andi(T6, T6, 1);
	jt_fslow_if(BEQ, T6, X0);
}
static void jt_fpu_sb(int d, int addr, int idx)   // addr = the FPU + idx * 4 (sb[idx] at jt_fl.sb), d = sb[idx]
{
	e_slli(addr, idx, 2);
	e_add(addr, addr, A0);
	if (d != X0) e_lw(d, addr, jt_fl.sb);
}
static bool jt_fpu_single(void)   // the block translated in single precision: inline arithmetic
{
	return (jt_x87_cw & 0x300) == 0;
}
static void jt_fpu_cw_as_translated(void)   // the helper unless the control word's PC and RC are the translation's
{
	e_lhu(T6, A0, jt_fl.cw);
	e_srli(T6, T6, 8);   // (PC and RC: bits 8-11, out of the immediates' 12 signed bits)
	e_andi(T6, T6, 0xf);
	if (jt_x87_cw & 0xc00) e_xori(T6, T6, (jt_x87_cw >> 8) & 0xc);
	jt_fslow_if(BNE, T6, X0);
}
static void jt_fpu_exp_in(int r, int lo, int n)   // the helper unless r's exponent is lo .. lo + n - 1
{
	e_srli(T6, r, 23);
	e_andi(T6, T6, 0xff);
	e_addi(T6, T6, -lo);
	e_sltiu(T6, T6, n);
	jt_fslow_if(BEQ, T6, X0);
}
// register idx changed: rawtagw's bit (its 80 bits, rawst, no longer its value: FNSAVE makes them again). Also for
// a register kept as a single already, when inline arithmetic overwrites its value
static void jt_fpu_dirty(int idx)
{
	e_li(T6, 1);
	e_sll(T6, T6, idx);
	e_lbu(T1, A0, jt_fl.rawtagw);
	e_or(T1, T1, T6);
	e_sb(T1, A0, jt_fl.rawtagw);
}
static void jt_fpu_mark(int idx)   // register idx kept as a single, written: sv's and rawtagw's bit (a4 = sv)
{
	jt_fpu_dirty(idx);
	e_or(A4, A4, T6);
	e_sb(A4, A0, jt_fl.sv);
}
static void jt_fpu_set_top(int r)   // TOP = r & 7 (r changed)
{
	e_andi(r, r, 7);
	e_sw(r, A0, jt_fl.top);
}
// Test logical slots before any guest effects. Only the exceptional path needs the scalar fault handlers.
static u32 *jt_fpu_tag_guard(u8 full, u8 empty)
{
	if (full & empty) return e_jump();
	if (!full && empty == 0x80) {   // (a push's register alone, the most frequent: the byte's sign)
		e_lb(T6, A0, jt_fl.empty);
		return e_branch(BGE, T6, X0);
	}
	e_lbu(T6, A0, jt_fl.empty);
	e_andi(T6, T6, full | empty);
	if (!empty) return e_branch(BNE, T6, X0);
	if (!full && !(empty & (empty - 1))) return e_branch(BEQ, T6, X0);
	e_li(T1, empty);
	return e_branch(BNE, T6, T1);
}

static void jt_fpu_guard_one(u8 full, u8 empty)
{
	if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
	e_lw(A0, R_CPU, CPU_OFF(fpu));
	JStub *st = jt_stub(STUB_EXIT);
	st->at = jt_fpu_tag_guard(full, empty);
}

// What the block's code so far has established about the registers, as a check that passed or as an instruction's
// effect (bit i: ST(i), TOP as it is now): nothing at the block's start, nor after an instruction whose effect is
// not followed here. A check for what is known already is left out (most of them: straight-line x87 code pushes
// into the register it popped a moment ago, and reads what it pushed). An instruction's failed check leaves the
// block (STUB_EXIT), so code after it runs only when it passed.
static u8 jt_tk_full, jt_tk_empty;
struct JtTagUse { u8 full, empty, fill; s8 d; bool known; };   // needs; ST(i) filled; TOP's move (-1: a push)
static void jt_tk_apply(const struct JtTagUse *u)
{
	if (!u->known) {
		jt_tk_full = jt_tk_empty = 0;
		return;
	}
	jt_tk_full = (jt_tk_full & ~u->empty) | u->full | u->fill;
	jt_tk_empty = (jt_tk_empty | u->empty) & ~(u->full | u->fill);
	if (u->d < 0) {   // a push: ST(0) holds something now, whatever it is
		jt_tk_full = (u8) (jt_tk_full << 1) | 1;
		jt_tk_empty = (u8) (jt_tk_empty << 1);
	}
	for (int k = 0; k < u->d; k++) {   // pops: the register left is empty
		jt_tk_full >>= 1;
		jt_tk_empty = jt_tk_empty >> 1 | 0x80;
	}
}
static void jt_fpu_guard_use(const struct JtTagUse *u)
{
	u8 full = u->full, empty = u->empty;
	if (!(full & empty) && !(full & jt_tk_empty) && !(empty & jt_tk_full)) {   // (else: it fails, as it must)
		full &= ~jt_tk_full;
		empty &= ~jt_tk_empty;
	}
	if (full | empty) jt_fpu_guard_one(full, empty);
	jt_tk_apply(u);
}

// Update occupancy after all checks and memory accesses have succeeded. A0 still points to the FPU.
static void jt_fpu_tag_change(int delta, u8 fill)
{
	e_lbu(T6, A0, jt_fl.empty);
	if (fill) e_andi(T6, T6, ~fill);
	if (delta < 0) e_slli(T6, T6, 1);
	if (delta > 0) {
		e_srli(T6, T6, 1);
		e_ori(T6, T6, 0x80);
	}
	e_sb(T6, A0, jt_fl.empty);
}

static void jt_fpu_nz(int r)   // the helper unless r is a normal single or a zero
{
	e_slli(T6, r, 1);
	u32 *zero = e_branch(BEQ, T6, X0);
	jt_fpu_exp_in(r, 1, 254);
	j_bind(zero, jp);
}
// dst = a op b as fparith's group g does it (5, 7: b op a); the helper unless the result is the x87's (as
// t386_hw_f32: well inside a single's range, or an exact zero: a sum's or a difference's, or with a zero operand)
static void jt_fpu_arith(int g, int dst, int a, int b)
{
	static const u8 f7[8] = { 0x00, 0x08, 0, 0, 0x04, 0x04, 0x0c, 0x0c };
	const bool rev = g == 5 || g == 7;
	e_fmv_w_x(0, a);
	e_fmv_w_x(1, b);
	e_fop_s(f7[g], jt_x87_rm[(jt_x87_cw >> 10) & 3], 0, rev ? 1 : 0, rev ? 0 : 1);
	e_fmv_x_w(dst, 0);
	e_srli(T6, dst, 23);
	e_andi(T6, T6, 0xff);
	e_addi(T6, T6, -2);
	e_sltiu(T6, T6, 252);
	u32 *ok = e_branch(BNE, T6, X0), *ok2 = NULL;
	e_slli(T6, dst, 1);
	jt_fslow_if(BNE, T6, X0);
	if (g == 1 || g >= 6) {   // FMUL FDIV(R): a zero operand
		e_slli(T6, a, 1);
		ok2 = e_branch(BEQ, T6, X0);
		e_slli(T6, b, 1);
		jt_fslow_if(BNE, T6, X0);
	}
	j_bind(ok, jp);
	j_bind(ok2, jp);
}
static JStub *jt_stub(int kind);
// CR0's EM or TS: #NM, raised by the interpreter (CWSDPMI's task switches set TS). Once a block, until an instruction
// that may change CR0 (jt_x87_nm_ok: MOV CR0, CLTS, a task switch: the interpreter's or a far transfer's)
static bool jt_x87_nm_ok;
static void jt_fpu_nm(void)
{
	if (jt_x87_nm_ok) return;
	e_lw(T6, R_CPU, CPU_OFF(cr0));
	e_andi(T6, T6, 0xc);
	JStub *nm = jt_stub(STUB_EXIT);
	nm->at = e_branch(BNE, T6, X0);
	jt_x87_nm_ok = true;
}
// The inline code's end: its branches to the helper go to a call of fn (a0 the FPU, a1 and a2 set unless -1) after
// the block (STUB_FCALL), which comes back here. (Out of the way: the code run is shorter, by a jump too.)
static void jt_fpu_slow(const void *fn, int a1, int a2)
{
	if (jt_x87_routine) {   // (jit_x87_routine_of) a return; the helper's call, the return address kept
		jt_x87_routine = false;
		e_jalr(X0, RA, 0);
		for (int k = 0; k < jt_nfslow; k++) j_bind(jt_fslow[k], jp);
		e_addi(SP, SP, -16);
		e_sw(RA, SP, 12);
		e_lw(A0, R_CPU, CPU_OFF(fpu));
		if (a1 >= 0) e_li(A1, a1);
		if (a2 >= 0) e_li(A2, a2);
		e_call_abs(fn);
		e_lw(RA, SP, 12);
		e_addi(SP, SP, 16);
		e_jalr(X0, RA, 0);
		return;
	}
	if (jt_nfslow > 6 || jt_fcall_here) {   // (more than a stub's branches, or a long block: the call here)
		u32 *done = e_jump();
		for (int k = 0; k < jt_nfslow; k++) j_bind(jt_fslow[k], jp);
		e_lw(A0, R_CPU, CPU_OFF(fpu));
		if (a1 >= 0) e_li(A1, a1);
		if (a2 >= 0) e_li(A2, a2);
		e_call_abs(fn);
		j_bind(done, jp);
		return;
	}
	JStub *st = jt_stub(STUB_FCALL);
	for (int k = 0; k < jt_nfslow; k++) {
		if (k) st->more[k - 1] = jt_fslow[k];
		else st->at = jt_fslow[k];
	}
	st->fn = fn;
	st->a1 = a1;
	st->a2 = a2;
	st->resume = jp;
}

// register forms (ESC, group, ST(i)) t386_fpu_reg does: those that can't fault and don't need the CPU
static bool jt_fpu_reg_form(int esc, int g, int i)
{
	switch (esc) {
	case 0: case 4: case 6: return true;                          // arithmetic, compares (DE D9: FCOMPP)
	case 1: return g <= 1 || g >= 6 || (g == 4 && (i <= 1 || i == 4 || i == 5)) || (g == 5 && i <= 6);
	case 5: return g >= 1 && g <= 5;                              // FXCH FST FSTP FUCOM FUCOMP
	}
	return false;
}
enum { FF_NONE, FF_ARITH, FF_ARITHG, FF_LD, FF_ST, FF_STP, FF_LDCW, FF_STCW };   // (FF_ARITHG: the group's own helper)
struct JitFpuForm { u8 how, bytes; const void *fn; };
// ESC (D8-DF) / group with a memory operand: how, the operand's size, the helper; FF_NONE: jit_h_fpu
static struct JitFpuForm jt_fpu_form(int esc, int g)
{
	switch (esc) {
	case 0:
		if (jt_fpu_f32_helper[g]) return (struct JitFpuForm) { FF_ARITHG, 4, jt_fpu_f32_helper[g] };
		return (struct JitFpuForm) { FF_ARITH, 4, (const void *) t386_fpu_arith_f32 };
	case 2: return (struct JitFpuForm) { FF_ARITH, 4, (const void *) t386_fpu_arith_i32 };
	case 4: return (struct JitFpuForm) { FF_ARITH, 8, (const void *) t386_fpu_arith_f64 };
	case 6: return (struct JitFpuForm) { FF_ARITH, 2, (const void *) t386_fpu_arith_i16 };
	case 1:
		if (g == 0) return (struct JitFpuForm) { FF_LD, 4, (const void *) t386_fpu_ld_f32 };
		if (g == 2 || g == 3) return (struct JitFpuForm) { g == 3 ? FF_STP : FF_ST, 4, (const void *) t386_fpu_st_f32 };
		if (g == 5) return (struct JitFpuForm) { FF_LDCW, 2, (const void *) t386_fpu_set_cw };
		if (g == 7) return (struct JitFpuForm) { FF_STCW, 2, (const void *) t386_fpu_get_cw };
		break;
	case 3:
		if (g == 0) return (struct JitFpuForm) { FF_LD, 4, (const void *) t386_fpu_ld_i32 };
		if (g == 2 || g == 3) return (struct JitFpuForm) { g == 3 ? FF_STP : FF_ST, 4, (const void *) t386_fpu_st_i32 };
		if (g == 5 && jit_x87fi) return (struct JitFpuForm) { FF_LD, 10, (const void *) t386_fpu_ld_f80 };   // (gcc's
		if (g == 7 && jit_x87fi) return (struct JitFpuForm) { FF_STP, 10, (const void *) t386_fpu_st_f80 };  // spills)
		break;
	case 5:
		if (g == 0) return (struct JitFpuForm) { FF_LD, 8, (const void *) t386_fpu_ld_f64 };
		if (g == 2 || g == 3) return (struct JitFpuForm) { g == 3 ? FF_STP : FF_ST, 8, (const void *) t386_fpu_st_f64 };
		break;
	case 7:
		if (g == 0) return (struct JitFpuForm) { FF_LD, 2, (const void *) t386_fpu_ld_i16 };
		if (g == 2 || g == 3) return (struct JitFpuForm) { g == 3 ? FF_STP : FF_ST, 2, (const void *) t386_fpu_st_i16 };
		break;
	}
	return (struct JitFpuForm) { FF_NONE, 0, NULL };
}

static long jit_stat_fpu;     // (serial "jit")
#ifdef T386_FPU_STATS
static u32 jit_fpu_form[128];
static u32 jx_cwmiss[256];   // runs sent to their usual code by the control word: (now's PC RC) << 4 | the translation's
static struct { u32 blk, run, cwt, n, cwnow; } jx_cwrun[64];   // ... by run (its block, its first instruction)
void t386_jit_cwmiss(u32 blk, u32 run, u32 cwt, u32 cwnow)
{
	unsigned h = (run * 2654435761u) >> 26;
	for (int k = 0; k < 64; k++, h = (h + 1) & 63)
		if (!jx_cwrun[h].n || (jx_cwrun[h].run == run && jx_cwrun[h].cwt == cwt)) {
			jx_cwrun[h].blk = blk; jx_cwrun[h].run = run; jx_cwrun[h].cwt = cwt; jx_cwrun[h].cwnow = cwnow;
			jx_cwrun[h].n++;
			return;
		}
}  // x87 instructions run by translated code, by ESC * 16 + (register form) * 8 + group
extern uint32_t t386_fpu_stat[];
#endif
static int jit_h_fpu(CPUI386 *cpu, u32 op, uword seg, uword off, uword eip, uword next)
{
	const int esc = (op & 0xff) - 0xd8, modrm = (op >> 8) & 0xff;
	const long inv = jit_stat_invalidated;
	bool ok = true;
	jit_stat_fpu++;
	cpu->ip = eip;
	cpu->next_ip = next;
	if (cpu->cr0 & 0xc) {   // EM or TS: #NM (CWSDPMI's task switches set TS)
		cpu->excno = EX_NM;
		ok = false;
	} else if (cpu->fpu) {
		if ((modrm >> 6) != 3) ok = fpu_exec2(cpu->fpu, cpu, (op >> 16) & 1, esc, (modrm >> 3) & 7, seg, off);
		else ok = fpu_exec1(cpu->fpu, cpu, esc, (modrm >> 3) & 7, modrm & 7);
	}
	if (!ok) {
		jit_exception = true;
		jit_interp_reason = EXIT_STOP;
		return 1;
	}
	if (jit_stat_invalidated != inv) {   // (an FST/FIST/FSAVE over translated code: on from the dispatcher)
		jit_interp_reason = EXIT_JUMP;
		return 1;
	}
	return 0;
}

static long jit_stat_pm[8];   // protected mode from translated code: segment loads, far CALL, JMP, RETF, IRET, INT

// Segment loads in 16-bit protected-mode programs come by the tens of thousands a second (a 16-bit GUI: ES and DS,
// around every far pointer), each through tiny386's set_seg: the thunk, the descriptor's two words through the TLB,
// its checks. jit_segc remembers what the last load of a selector found: the descriptor's two words, where they
// are in host memory, and the base, limit and flags they gave. jit_r_ldseg (jit_make_runtime), called by blocks,
// takes a load from there when the selector is the entry's, nothing that decides where the descriptor is has
// changed (CR0, the table's base and limit, the TLB's emptyings and INVLPGs: the page's mapping), and the two words
// are still what they were; else the block goes on to jit_h_ldseg as before, which fills the entry.
// Serial "jit segc 0|1".
typedef struct {
	u32 sel;          // the selector, all 16 bits (0: free; a null selector is never kept)
	const u32 *host;  // its descriptor
	u32 w1, w2;       // ... as read
	u32 base, limit, flags;   // what set_seg made of them
	u32 gen;          // t386_tlb_gen + t386_tlb_page_gen (both only grow: the sum changes when either does)
	u32 cr0;
	u32 tboff;        // the table: where its base is in the CPU state (the limit follows), and both
	u32 tbase, tlimit;
} JSegC;
#define JIT_SEGC_N 64
static JSegC jit_segc[JIT_SEGC_N];
int t386_jit_segc = 1;
static int jit_segc_on = 1;
static long jit_stat_segc[2];   // entries filled; loads taken from the cache
_Static_assert(offsetof(JSeg, limit) == offsetof(JSeg, base) + 4, "a segment's limit follows its base");
_Static_assert(offsetof(CPUI386, gdt.limit) == offsetof(CPUI386, gdt.base) + 4, "the GDT's limit follows its base");
_Static_assert(sizeof(JSegC) == 48 && sizeof(JSeg) == 16, "jit_r_ldseg's index, and its segment number");

static void jit_segc_fill(CPUI386 *cpu, int s, uword sel)   // after set_seg(s, sel) passed
{
	const uword off = sel & ~7;
	const u32 tboff = sel & 4 ? (u32) SEG_BASE_OFF(SEG_LDT) : (u32) CPU_OFF(gdt.base);
	const u32 *tb = (const u32 *) ((const u8 *) cpu + tboff);
	uword la = tb[0] + off, pa = la;
	if ((la & 0xfff) > 0xff8 || (la & 3)) return;
	if (cpu->cr0 & CR0_PG) {
		struct tlb_entry *ent = &(cpu->tlb.tab[(la >> 12) % tlb_size]);
		if (ent->lpgno != la >> 12 || ent->pte_lookup[0][0]) return;
		pa = ent->xaddr ^ la;
	}
	if (in_iomem(pa) || pa + 8 > (uword) cpu->phys_mem_size) return;
	JSegC *e = &jit_segc[(sel >> 3) % JIT_SEGC_N];
	e->host = (const u32 *) (cpu->phys_mem + pa);
	e->w1 = e->host[0];
	e->w2 = e->host[1];
	e->base = cpu->seg[s].base;
	e->limit = cpu->seg[s].limit;
	e->flags = cpu->seg[s].flags;
	e->gen = t386_tlb_gen + t386_tlb_page_gen;
	e->cr0 = cpu->cr0;
	e->tboff = tboff;
	e->tbase = tb[0];
	e->tlimit = tb[1];
	e->sel = sel;
	jit_stat_segc[0]++;
}

static int jit_h_ldseg(CPUI386 *cpu, int s, uword sel)   // (s | (JM_FLAT | JM_BASED) << 8: the block's)
{
	const int m = s >> 8;
	s &= 0xff;
	sel &= 0xffff;
	jit_stat_pm[0]++;
	__typeof__(cpu->seg[0]) was = cpu->seg[s];
	if (!(sel & ~3) || !set_seg(cpu, s, sel)) return 1;
	if ((s == SEG_DS || s == SEG_ES) && (((m & JM_FLAT) && cpu->seg[s].base) ||
					     ((m & JM_BASED) && cpu->seg[s].base != cpu->seg[SEG_CS].base))) {   // the interpreter loads it, after the block
		cpu->seg[s] = was;
		return 1;
	}
	JIT_NULLSEGS(cpu) = fast_nullsegs(cpu);
	if (jit_segc_on && s != SEG_SS && s != SEG_CS) jit_segc_fill(cpu, s, sel);
	return 0;
}

static long jit_stat_nulled;   // the dispatcher found a block using a null segment: the interpreter
static long jit_stat_ileave[3];   // jit_h_interp left the block: for another mode; SS or a null segment; a jump
static u8 jit_run_mode;          // the mode of the blocks running (they reach only blocks of their JM_FLAT)

// JM_FLAT and JM_BASED also mean that DS and ES aren't null selectors (jit_mode_of), so their blocks don't check those
// two on entry: blocks are entered by the dispatcher in the mode it finds, or by links and the jump cache from blocks
// of the same mode; inside them neither can become null (a translated load of a null selector leaves the block
// before it, jt_seg_load; an instruction done in C that makes one null leaves it, jit_after's JIT_NULLSEGS test).
// Serial "jit nsflat 0|1": the blocks are made again.
int t386_jit_nsflat = 1;
static int jit_nsflat = 1;
// Serial "jit short 0|1": ADD/SUB/AND/OR/XOR/CMP m32, r32 with the register as it is, not copied
// first (one instruction less). The blocks are made again.
int t386_jit_short = 1;
static int jit_short = 1;
static inline bool jit_dses_null(const CPUI386 *cpu)
{
	return (cpu->seg[SEG_DS].limit == 0 && !(cpu->seg[SEG_DS].sel & ~3)) ||
	       (cpu->seg[SEG_ES].limit == 0 && !(cpu->seg[SEG_ES].sel & ~3));
}

// the state that decides whether a block can go on after an instruction done outside it (jit_after)
struct JitBefore {
	uword cr0, cr3, cs_base, cs_sel, ss_sel, ss_base, sp_mask, iopl, vm;
	bool code16;
	int cpl;
	long inv;
	unsigned tlb_gen;   // t386_tlb_gen (tiny386's TLB emptied), t386_tlb_page_gen (INVLPG)
	unsigned page_gen;
};
static void jit_before(CPUI386 *cpu, struct JitBefore *b)
{
	b->cr0 = cpu->cr0;
	b->cr3 = cpu->cr3;
	b->cs_base = cpu->seg[SEG_CS].base;
	b->cs_sel = cpu->seg[SEG_CS].sel;
	b->ss_sel = cpu->seg[SEG_SS].sel;
	b->ss_base = cpu->seg[SEG_SS].base;
	b->sp_mask = cpu->sp_mask;
	b->iopl = cpu->flags & IOPL;
	b->vm = cpu->flags & VM;
	b->code16 = cpu->code16;
	b->cpl = cpu->cpl;
	b->inv = jit_stat_invalidated;
	b->tlb_gen = t386_tlb_gen;
	b->page_gen = t386_tlb_page_gen;
}
static int jit_after(CPUI386 *cpu, const struct JitBefore *b, bool ok, uword next);

static bool jit_count_ops;   // counting the instructions run in place, by opcode (since the first "jit ops")
static int jit_h_interp(CPUI386 *cpu, uword eip, uword next)
{
	if (jit_count_ops) {   // (counted by opcode: serial "jit ops"; with paging, if the TLB has the page)
		uword l = cpu->seg[SEG_CS].base + eip;
		if (cpu->cr0 & CR0_PG) {
			struct ftlb_entry *e = &ftlb[(l >> 12) & (FTLB_N - 1)];
			l = e->rtag == l >> 12 ? (uword) (l + e->delta - (uintptr_t) cpu->phys_mem) : (uword) cpu->phys_mem_size;
		}
		const u8 *p = cpu->phys_mem + l;
		int k = 0, rep = 0;
		while (k < 14 && l + k < (uword) cpu->phys_mem_size &&
		       (p[k] == 0x66 || p[k] == 0x67 || p[k] == 0xf2 || p[k] == 0xf3 || p[k] == 0xf0 || p[k] == 0x26 ||
			p[k] == 0x2e || p[k] == 0x36 || p[k] == 0x3e || p[k] == 0x64 || p[k] == 0x65))
			rep |= p[k] == 0xf2 || p[k] == 0xf3, k++;
		if (!jit_interp_ops) jit_interp_ops = (u32 *) t386_jit_alloc(4 * 540 * sizeof(u32));
		if (jit_interp_ops && l + k + 2 < (uword) cpu->phys_mem_size)
			jit_interp_ops[540 * (!(cpu->cr0 & 1) ? 0 : (cpu->flags & VM) ? 1 : cpu->code16 ? 2 : 3) + (p[k] == 0x0f ? 256 + p[k + 1] : p[k] >= 0xfe ? 512 + 8 * (p[k] & 1) + ((p[k + 1] >> 3) & 7) :
				       rep && p[k] >= 0xa4 && p[k] <= 0xaf ? 528 + p[k] - 0xa4 : p[k])]++;
	}
	struct JitBefore st;
	jit_before(cpu, &st);
	cpu->next_ip = eip;
	cpu->cycle--;   // (fast_exec counts the instruction, and so does the block)
	return jit_after(cpu, &st, fast_exec(cpu, 1), next);
}

// What an instruction done outside translated code changed: 0 the block goes on (at next); 2 it jumped to
// CS:next_ip in the same mode; 1 the block is left (jit_interp_reason).
static int jit_after(CPUI386 *cpu, const struct JitBefore *b, bool ok, uword next)
{
	if (!ok) {   // an exception: delivered once out of the block
		jit_exception = true;
		jit_interp_reason = EXIT_STOP;
		return 1;
	}
	if (cpu->halt || FAST_STOP_DUE(cpu)) {
		jit_interp_reason = EXIT_STOP;
		return 1;
	}
	jit_interp_reason = EXIT_JUMP;
	if (jit_stat_invalidated != b->inv)   // it overwrote translated code (this block's, maybe): on from the dispatcher
		return 1;
	if (cpu->cr0 != b->cr0 || cpu->cr3 != b->cr3 || (cpu->flags & VM) != b->vm || cpu->code16 != b->code16 ||
	    cpu->sp_mask != b->sp_mask || (cpu->flags & IOPL) != b->iopl || cpu->cpl != b->cpl)
		return jit_stat_ileave[0]++, 1;
	// tiny386 emptied its TLB, or an INVLPG a page's entries: the block leaves, the mapping of its own code may be
	// another now (the fast path, after the instruction, may already have emptied its TLB and the jump cache:
	// compared with before, not with ftlb_gen)
	if (t386_tlb_gen != b->tlb_gen || t386_tlb_page_gen != b->page_gen)
		return jit_stat_ileave[0]++, 1;
	if ((b->cr0 & 1) && !b->vm) {   // protected mode: blocks check on entry that the segments they use aren't null
		if (cpu->seg[SEG_SS].sel != b->ss_sel || cpu->seg[SEG_SS].base != b->ss_base) return jit_stat_ileave[1]++, 1;
		if ((jit_run_mode & JM_FLAT) && (cpu->seg[SEG_DS].base | cpu->seg[SEG_ES].base))
			return jit_stat_ileave[0]++, 1;   // (as for another mode)
		if ((jit_run_mode & JM_BASED) && (cpu->seg[SEG_DS].base != cpu->seg[SEG_CS].base ||
						  cpu->seg[SEG_ES].base != cpu->seg[SEG_CS].base ||
						  cpu->seg[SEG_SS].base != cpu->seg[SEG_CS].base))
			return jit_stat_ileave[0]++, 1;   // (CS too: a far jump's blocks are JM_BASED for their own CS)
		unsigned ns = fast_nullsegs(cpu);
		if (ns & ~JIT_NULLSEGS(cpu)) return jit_stat_ileave[1]++, 1;   // one now null: its accesses fault
		JIT_NULLSEGS(cpu) = ns;                 // (16-bit protected-mode code loads ES and DS all the time)
	}
	if (cpu->next_ip != next || cpu->seg[SEG_CS].base != b->cs_base || cpu->seg[SEG_CS].sel != b->cs_sel)
		return jit_stat_ileave[2]++, 2;   // a jump (far CALL, RETF, ...) in the same mode: on through the indirect jump cache
	return 0;
}

// A far CALL or JMP (direct, or through memory: the pointer read by the block), RETF, IRET or INT in protected
// mode, from translated code (K_PMFAR): tiny386's pmcall, pmret or call_isr, as the fast path does them, without
// going through it. op: the opcode (9A for a CALL, EA for a JMP), | 0x100 for a 16-bit operand size; a: the offset,
// RETF's bytes to drop or INT's number; sel: the selector. As jit_h_interp's.
// Far CALLs and RETFs at the same privilege level to a code segment (a 16-bit GUI: thousands a second, each a
// far call between its modules) without tiny386's pmcall and pmret, which read the descriptor twice (to check it,
// then in set_seg) and reach the stack through translate: the descriptor from jit_segc (as a data segment's load
// takes it, the same checks that it is still what it was), checked as pmcall / __pmiret_check_cs_same check it,
// the two stack slots through the fast path's TLB. Anything else (a gate, another privilege level, an expand-down
// stack, a slot beyond SS's limit or across a page, a descriptor not in the cache) goes the usual way, whose CS
// load then fills the cache. Serial "jit farfast 0|1".
int t386_jit_farfast = 1;
static long jit_stat_farfast[2];   // done here; went the usual way

static const JSegC *jit_segc_get(CPUI386 *cpu, uword sel)
{
	const JSegC *e = &jit_segc[(sel >> 3) % JIT_SEGC_N];
	if (!jit_segc_on || e->sel != sel || e->gen != t386_tlb_gen + t386_tlb_page_gen || e->cr0 != cpu->cr0) return NULL;
	const u32 *tb = (const u32 *) ((const u8 *) cpu + e->tboff);
	if (tb[0] != e->tbase || tb[1] != e->tlimit || e->host[0] != e->w1 || e->host[1] != e->w2) return NULL;
	return e;
}

// The host address of size bytes at SS:off, if SS is expand-up, holds them, and the fast path's TLB maps their page
// as RAM (write: for writing; a page with translated code: its blocks there go first, as for any write)
static u8 *jit_far_stack(CPUI386 *cpu, uword off, int size, int write)
{
	const uword fl = cpu->seg[SEG_SS].flags;
	if ((fl & 0xc) == 0x4 || off > cpu->seg[SEG_SS].limit - (size - 1) || cpu->seg[SEG_SS].limit < (uword) size - 1)
		return NULL;
	const uword lin = cpu->seg[SEG_SS].base + off;
	u8 *host;
	uword pa;
	if ((lin & 0xfff) > (uword) (0x1000 - size) || fast_where(cpu, lin, size, write, &host, &pa) != 1) return NULL;
	return host;
}

// A code segment's descriptor (w2) as CS for a far CALL or RETF at privilege level cpl to selector sel: allowed?
static inline bool jit_far_cs_ok(uword w2, uword sel, int cpl)
{
	const int dpl = (w2 >> 13) & 3;
	if (!((w2 >> 12) & 1) || !((w2 >> 8) & 8) || !((w2 >> 15) & 1)) return false;   // a code segment, present
	if ((w2 >> 8) & 4) return dpl <= cpl && (int) (sel & 3) == cpl;                  // conforming
	return dpl == cpl && (int) (sel & 3) == cpl;
}

static bool jit_far_fast(CPUI386 *cpu, int op, bool opsz16, uword a, uword sel)
{
	const int n = opsz16 ? 2 : 4;
	const uword mask = cpu->seg[SEG_SS].flags & SEG_B_BIT ? 0xffffffff : 0xffff;
	const uword sp = REGi(4);
	const JSegC *e;
	if (op == 0x9a) {   // CALL ptr16:16 / ptr16:32
		sel &= 0xffff;
		if (!(sel & ~3) || !(e = jit_segc_get(cpu, sel)) || !jit_far_cs_ok(e->w2, sel, cpu->cpl)) return false;
		u8 *h1 = jit_far_stack(cpu, (sp - n) & mask, n, 1), *h2 = h1 ? jit_far_stack(cpu, (sp - 2 * n) & mask, n, 1) : NULL;
		if (!h2) return false;
		const u32 v1 = cpu->seg[SEG_CS].sel, v2 = cpu->next_ip;
		memcpy(h1, &v1, n);
		memcpy(h2, &v2, n);
		set_sp(sp - 2 * n, mask);
		cpu->next_ip = a;
	} else {   // RETF [imm16]
		const u8 *h1 = jit_far_stack(cpu, sp & mask, n, 0), *h2 = h1 ? jit_far_stack(cpu, (sp + n) & mask, n, 0) : NULL;
		if (!h2) return false;
		u32 ip = 0;
		u16 cs;
		memcpy(&ip, h1, n);
		memcpy(&cs, h2, 2);
		sel = cs;
		if (!(sel & ~3) || !(e = jit_segc_get(cpu, sel)) || !jit_far_cs_ok(e->w2, sel, cpu->cpl)) return false;
		set_sp(sp + 2 * n + a, mask);
		cpu->next_ip = ip;
	}
	cpu->seg[SEG_CS].sel = sel;
	cpu->seg[SEG_CS].base = e->base;
	cpu->seg[SEG_CS].limit = e->limit;
	cpu->seg[SEG_CS].flags = e->flags;
	cpu->code16 = !(e->flags & SEG_D_BIT);
	return true;
}

static int jit_h_pmfar(CPUI386 *cpu, u32 op, uword a, uword sel, uword eip, uword next)
{
	struct JitBefore st;
	jit_before(cpu, &st);
	const bool opsz16 = (op >> 8) & 1;
	bool ok;
	cpu->ip = eip;
	cpu->next_ip = next;
	jit_stat_pm[(op & 0xff) == 0x9a ? 1 : (op & 0xff) == 0xea ? 2 : (op & 0xff) == 0xcf ? 4 : (op & 0xff) == 0xcd ? 5 : 3]++;
	const int o = op & 0xff;
	if (o == 0x9a || o == 0xca || o == 0xcb) {
		if (t386_jit_farfast && jit_far_fast(cpu, o, opsz16, a, sel)) {
			jit_stat_farfast[0]++;
			return jit_after(cpu, &st, true, next);
		}
		jit_stat_farfast[1]++;
		ok = o == 0x9a ? pmcall(cpu, opsz16, a, sel, false) : pmret(cpu, opsz16, a, false);
		if (ok && jit_segc_on) jit_segc_fill(cpu, SEG_CS, cpu->seg[SEG_CS].sel);
		ftlb_check(cpu);
		return jit_after(cpu, &st, ok, next);
	}
	switch (op & 0xff) {
	case 0x9a: ok = pmcall(cpu, opsz16, a, sel, false); break;
	case 0xea: ok = pmcall(cpu, opsz16, a, sel, true); break;
	case 0xcf: ok = pmret(cpu, opsz16, 0, true); break;
	case 0xcd:   // (as tiny386's INT: ip the return address while the gate is taken)
		t386_int_vec[a & 0xff]++;
		cpu->ip = next;
		ok = call_isr(cpu, a & 0xff, false, 0);
		if (!ok) cpu->ip = eip;
		break;
	default: ok = pmret(cpu, opsz16, a, false); break;   // RETF
	}
	ftlb_check(cpu);   // (the privilege level may be another; a task switch empties the TLB)
	return jit_after(cpu, &st, ok, next);
}

// The shared routines blocks jump to (made at the start of the cache, after the flags' and the VGA writes'):
// jit_r_ijc: on to the block at linear address t0 through the indirect jump cache (t6 the CS key: its base, xor
//   R_MAP with paging; a3 the mode), or leave for the dispatcher at a1 (EXIT_JUMP).
// jit_r_stop: after jit_h_interp stopped a block (a0, a3 the mode): a jump in the same mode (2) on through
//   jit_r_ijc, else leave with jit_interp_reason at cpu->next_ip.
// jit_r_interp: called with a1, a2 the instruction's address and the next: jit_h_interp, with the guest registers
//   in *cpu (stored before, loaded after); a0 its verdict, every other register but t6 and ra kept.
static u32 *jit_tramp(const void *fn)   // a jump to fn, ra kept
{
	u32 *at = jp, t = (u32) (uintptr_t) fn;
	s32 lo = (s32) (t << 20) >> 20;
	e_lui(A6, t - (u32) lo);
	e_jalr(X0, A6, lo);
	return at;
}

// t1 = the host address of the access at t0 (write: for a write) through the fast path's TLB, or a branch to bind
// to its miss returned (or, bytes > 1, an access running on into the next page); uses t6 and a6
static u32 *jit_emit_tlb(int write, int bytes)
{
	if (bytes > 1) {   // the entry of the first byte's page, checked against the last byte's
		e_addi(T1, T0, bytes - 1);
		e_srli(T1, T1, 12);
		e_srli(A6, T0, 12);
		e_andi(T6, A6, FTLB_N - 1);
	} else {
		e_srli(T1, T0, 12);
		e_andi(T6, T1, FTLB_N - 1);
	}
	e_slli(T6, T6, 4);
	e_add(T6, T6, R_MAP);
	e_lw(A6, T6, write ? (int) offsetof(struct ftlb_entry, wtag) : (int) offsetof(struct ftlb_entry, rtag));
	e_lw(T6, T6, (int) offsetof(struct ftlb_entry, delta));   // (before the compare: the loads overlap)
	u32 *miss = e_branch(BNE, A6, T1);
	e_add(T1, T0, T6);
	return miss;
}

// With paging, a write the TLB doesn't map for writes because the page holds translated code (ftlb_miss: ctag),
// when its bytes aren't in a 64-byte line with code (jit_codelines): written here, without the C helper's round
// trip (t386_jit_cpwr* -> jit_h_pwrite -> fast_where -> ftlb_miss -> t386_code_write: ~a quarter of a loop's time in
// a program whose data shares pages with its code, under a memory manager's paging). Called as the compact write
// stubs' C path is: t0 the linear address, t6 the value, ra the stub's data word; keeps every register but t6 and a6
// (t1-t3 saved on the stack). Not such a write: on to slow (the C path), with the registers as they came. The
// linear frame buffer's pages have such entries too (t386_fast.h, ftlb_lfb_write: a page whose write entry was
// taken back, or with every arming slot used): not RAM, their writes mark the screen in C. (Up to 1.7.0 they were
// taken for RAM: a bit read past jit_codelines' end, and where it was 0 a store that marked nothing.)
// resume NULL: a read-modify-write's check (jit_t_prmw: t0 the linear address, back to ra with t6 the host address;
// not such a write: on to slow, the C path, which returns the same way)
static u32 *jit_emit_ctagw(int bytes, const u32 *slow, const u32 *resume)
{
	u32 *at = jp, *no[8];
	int nn = 0;
	e_addi(SP, SP, -16);
	e_sw(T1, SP, 0);
	e_sw(T2, SP, 4);
	e_sw(T3, SP, 8);
	e_srli(A6, T0, 12);   // the page
	e_andi(T1, A6, FTLB_N - 1);
	e_slli(T1, T1, 4);
	e_add(T1, T1, R_MAP);   // its TLB entry
	e_lw(T2, T1, (int) offsetof(struct ftlb_entry, ctag));
	no[nn++] = e_branch(BNE, T2, A6);
	e_lw(T2, T1, (int) offsetof(struct ftlb_entry, rtag));
	no[nn++] = e_branch(BNE, T2, A6);
	if (bytes > 1) {   // (within the page)
		e_addi(T2, T0, bytes - 1);
		e_srli(T2, T2, 12);
		no[nn++] = e_branch(BNE, T2, A6);
	}
	e_lw(T2, T1, (int) offsetof(struct ftlb_entry, delta));
	e_add(T1, T0, T2);   // the host address
	e_sub(T2, T1, R_MEM);   // the physical one
	e_li(T3, (u32) jit_pages << 12);
	no[nn++] = e_branch(BGEU, T2, T3);   // (not in RAM: the linear frame buffer)
	e_srli(A6, T2, 6);   // its line
	if (bytes > 1) {   // (within the line)
		e_addi(T2, T2, bytes - 1);
		e_srli(T2, T2, 6);
		no[nn++] = e_branch(BNE, T2, A6);
	}
	e_srli(T2, A6, 3);
	e_li(T3, (u32) (uintptr_t) jit_codelines);
	e_add(T2, T2, T3);
	e_lbu(T2, T2, 0);
	e_andi(A6, A6, 7);
	e_srl(T2, T2, A6);
	e_andi(T2, T2, 1);
	no[nn++] = e_branch(BNE, T2, X0);   // code in that line: the C path takes it away first
	if (!resume) e_mv(T6, T1);
	else if (bytes == 1) e_sb(T6, T1, 0);
	else if (bytes == 2) e_sh(T6, T1, 0);
	else e_sw(T6, T1, 0);
	e_lw(T1, SP, 0);
	e_lw(T2, SP, 4);
	e_lw(T3, SP, 8);
	e_addi(SP, SP, 16);
	if (resume) j_bind(e_jump(), resume);
	else e_jalr(X0, RA, 0);
	for (int i = 0; i < nn; i++) j_bind(no[i], jp);
	e_lw(T1, SP, 0);
	e_lw(T2, SP, 4);
	e_lw(T3, SP, 8);
	e_addi(SP, SP, 16);
	j_bind(e_jump(), slow);
	return at;
}

// With paging, before a slow path in C: the TLB's second table (t386_fast.h, ftlb_tabs' sec: the entries pushed
// out of their slots). An access whose page has its entry there is made here, through it, and the block goes on:
// two pages in use at once that share a slot are both served in translated code (in C the two would change places
// at every turn, ~280 cycles each; 16 million times in one gzip run on the Tab5). Entered as the slow path is (kind)
// and left as it leaves when all went well; nothing found, or the entry's last granted use (its ctag counts down:
// in C the entry gets its slot back, ftlb_vic_take): on to slow with the registers as they came. t0 the
// linear address; the entry for a write must be one for writes (plain RAM without translated code). Uses a6 where
// the slow path does (the compact stubs, pushes and pops), else no register.
enum { SEC_CRD,    // t386_jit_cprd*: return address in t6, the value back in t6
       SEC_CWR,    // t386_jit_cpwr*, cpwn*: the value in t6, on at resume (the stub's, from ra)
       SEC_PUSH,   // t386_jit_cpsh*: the value in t6, back to t1
       SEC_POP,    // t386_jit_cpop*: the value to t6, back to t1
       SEC_RD,     // t386_jit_prd*: the value to t6, back to ra
       SEC_WR,     // t386_jit_pwr*, pwn*: the value in t6, back to ra
       SEC_RMW,    // t386_jit_prmw*: the host address to t6, back to ra
       SEC_GRP };  // t386_jit_grpr, grpw: t1 the span's last byte; its start's host address to R_GRP, back to ra
static u32 *jit_emit_sec(int kind, int write, int bytes, const u32 *slow, const u32 *resume)
{
	u32 *at = jp, *no[4];
	int nn = 0;
	const bool keep_a6 = kind >= SEC_RD;
	e_addi(SP, SP, -16);
	e_sw(T1, SP, 0);
	e_sw(T2, SP, 4);
	if (keep_a6) e_sw(A6, SP, 8);
	e_srli(A6, T0, 12);   // the page
	if (kind == SEC_GRP) {
		e_srli(T2, T1, 12);
		no[nn++] = e_branch(BNE, T2, A6);
	}
	e_srli(T1, A6, 10);   // its entry in the second table (ftlb_sec_of)
	e_xor(T1, T1, A6);
	e_andi(T1, T1, FTLB_SEC - 1);
	e_slli(T1, T1, 4);
	e_add(T1, T1, R_MAP);
	e_lw(T2, T1, write ? FTLB_SEC_OFF(wtag) : FTLB_SEC_OFF(rtag));
	no[nn++] = e_branch(BNE, T2, A6);
	if (kind != SEC_GRP && bytes > 1) {   // (within the page)
		e_addi(T2, T0, bytes - 1);
		e_srli(T2, T2, 12);
		no[nn++] = e_branch(BNE, T2, A6);
	}
	e_lw(T2, T1, FTLB_SEC_OFF(ctag));   // uses left before C looks at it again
	e_addi(T2, T2, -1);
	e_sw(T2, T1, FTLB_SEC_OFF(ctag));
	no[nn++] = e_branch(BEQ, T2, X0);
	e_lw(T2, T1, FTLB_SEC_OFF(delta));
	e_add(T2, T0, T2);   // the host address
	const bool load = kind == SEC_CRD || kind == SEC_POP || kind == SEC_RD;
	if (kind == SEC_CRD) e_mv(A6, T6);
	if (kind == SEC_RMW) e_mv(T6, T2);
	else if (kind == SEC_GRP) e_mv(R_GRP, T2);
	else if (load) { if (bytes == 1) e_lbu(T6, T2, 0); else if (bytes == 2) e_lhu(T6, T2, 0); else e_lw(T6, T2, 0); }
	else { if (bytes == 1) e_sb(T6, T2, 0); else if (bytes == 2) e_sh(T6, T2, 0); else e_sw(T6, T2, 0); }
	e_lw(T1, SP, 0);
	e_lw(T2, SP, 4);
	if (keep_a6) e_lw(A6, SP, 8);
	e_addi(SP, SP, 16);
	if (kind == SEC_CRD) e_jalr(X0, A6, 0);
	else if (kind == SEC_CWR) j_bind(e_jump(), resume);
	else if (kind == SEC_PUSH || kind == SEC_POP) e_jalr(X0, T1, 0);
	else e_jalr(X0, RA, 0);
	for (int i = 0; i < nn; i++) j_bind(no[i], jp);
	e_lw(T1, SP, 0);
	e_lw(T2, SP, 4);
	if (keep_a6) e_lw(A6, SP, 8);
	e_addi(SP, SP, 16);
	j_bind(e_jump(), slow);
	return at;
}

u32 t386_jit_x87_spill[JX_POOL];   // (jit_r_x87wb: the pool's registers, for t386_jit_x87_wb)
void t386_jit_x87_wb(u32 d0, u32 d1);
static void jit_make_shared(void)
{
	u32 t = (u32) (uintptr_t) t386_jit_exit;
	s32 lo = (s32) (t << 20) >> 20;
	// jit_r_x87wb: an x87 run's registers into the x87's (t386_jit_x87_wb), as the two words after the call say;
	// back after them. Every register a C function may change may change.
	jit_r_x87wb = jp;
	e_addi(SP, SP, -16);
	e_sw(RA, SP, 12);
	e_li(T6, (u32) (uintptr_t) t386_jit_x87_spill);
	for (int p = 0; p < JX_POOL; p++) e_fsw(jx_pool[p], T6, 4 * p);
	e_lw(A0, RA, 0);
	e_lw(A1, RA, 4);
	e_li(T6, (u32) (uintptr_t) t386_jit_x87_wb);
	e_jalr(RA, T6, 0);
	e_lw(RA, SP, 12);
	e_addi(SP, SP, 16);
	e_jalr(X0, RA, 8);
	jit_r_ijc = jp;
	e_srli(T2, T0, 15);   // (jit_ijc_hash, times 32: the set)
	e_xor(T2, T2, T0);
	e_li(T1, JIT_IJC_MUL);
	e_mul(T1, T1, T2);
	e_srli(T1, T1, 32 - jit_ijc_bits);
	e_slli(T1, T1, 5);
	e_li(T2, (u32) (uintptr_t) jit_ijc);
	e_add(T1, T1, T2);
	u32 *miss[6];
	for (int k = 0; k < 2; k++) {   // its two entries (loads interleaved in t2/a6 to hide load-use latency)
		e_lw(T2, T1, 16 * k);
		e_lw(A6, T1, 16 * k + 4);
		miss[3 * k] = e_branch(BNE, T2, T0);
		e_lw(T2, T1, 16 * k + 8);
		miss[3 * k + 1] = e_branch(BNE, A6, T6);
		e_lw(A6, T1, 16 * k + 12);
		miss[3 * k + 2] = e_branch(BNE, T2, A3);
		e_jalr(X0, A6, 0);
		for (int m = 3 * k; m < 3 * k + (jit_reval ? 2 : 3); m++) j_bind(miss[m], jp);
	}
	const u32 *const none = jp;
	e_li(A0, EXIT_JUMP);
	e_lui(T6, t - (u32) lo);
	e_jalr(X0, T6, lo);
	if (jit_reval) {   // the address and CS but not the mode: marked at a TLB flush? (t386_jit_h_ijc: its code, or 0)
		j_bind(miss[2], jp);
		j_bind(miss[5], jp);
		e_mv(A0, T0);
		e_mv(A2, T6);
		e_call((const void *) t386_jit_h_ijc);   // (a1 and the pending flags kept)
		e_branch_to(BEQ, A0, X0, none);
		e_jalr(X0, A0, 0);
	}

	jit_r_stop = jp;
	e_li(T6, 2);
	u32 *other = e_branch(BNE, A0, T6);
	e_lw(A1, R_CPU, CPU_OFF(next_ip));
	e_lw(T6, R_CPU, SEG_BASE_OFF(SEG_CS));
	e_add(T0, A1, T6);
	e_andi(T2, A3, JM_PAGED);
	u32 *flat = e_branch(BEQ, T2, X0);
	e_xor(T6, T6, R_MAP);
	j_bind(flat, jp);
	j_bind(e_jump(), jit_r_ijc);
	j_bind(other, jp);
	e_lw_abs(A0, &jit_interp_reason);
	e_lw(A1, R_CPU, CPU_OFF(next_ip));
	e_lui(T6, t - (u32) lo);
	e_jalr(X0, T6, lo);

	// jit_r_tlb[write][size]: t1 = the host address of the access at t0 through the fast path's TLB (R_MAP: its
	// address, in blocks with paging), or 0: a miss, or (bytes > 1) an access running on into the next page. Uses
	// t6 and a6 (t0 is kept: jt_push).
	// jit_r_tlbs[seg][write][size]: the same, segment seg's base added to t0 first (jt_seg_base)
	for (int seg = -1; seg < 6; seg++)
	for (int w = 0; w < 2; w++)
		for (int k = 0; k < 3; k++) {
			int bytes = 1 << k;
			if (seg >= 0) {
				jit_r_tlbs[seg][w][k] = jp;
				e_lw(T6, R_CPU, SEG_BASE_OFF(seg));
				e_add(T0, T0, T6);
			} else {
				jit_r_tlb[w][k] = jp;
			}
			u32 *miss = jit_emit_tlb(w, bytes);
			e_jalr(X0, RA, 0);
			j_bind(miss, jp);
			e_mv(T1, X0);
			e_jalr(X0, RA, 0);
		}
	// jit_r_tlbg[write]: R_GRP = the host address of the bytes from t0 to t1 (the last one), if they are in one page
	// that the TLB maps (for writes), else 0. Uses t1, t6 and a6 (jt_grp_lead)
	for (int w = 0; w < 2; w++) {
		jit_r_tlbg[w] = jp;
		e_srli(T1, T1, 12);
		e_srli(A6, T0, 12);
		e_andi(T6, A6, FTLB_N - 1);
		e_slli(T6, T6, 4);
		e_add(T6, T6, R_MAP);
		e_lw(A6, T6, w ? (int) offsetof(struct ftlb_entry, wtag) : (int) offsetof(struct ftlb_entry, rtag));
		e_lw(T6, T6, (int) offsetof(struct ftlb_entry, delta));
		u32 *miss = e_branch(BNE, A6, T1);
		e_add(R_GRP, T0, T6);
		e_jalr(X0, RA, 0);
		j_bind(miss, jp);
		e_mv(R_GRP, X0);
		e_jalr(X0, RA, 0);
	}

	// trampolines to the slow paths of accesses with paging and to the exits for the interpreter, which blocks reach
	// with a jal (they use a6, free there)
	static void (*const prd[3])(void) = { t386_jit_prd1, t386_jit_prd2, t386_jit_prd4 };
	static void (*const pwr[2][3])(void) = { { t386_jit_pwn1, t386_jit_pwn2, t386_jit_pwn4 },
						 { t386_jit_pwr1, t386_jit_pwr2, t386_jit_pwr4 } };
	static void (*const prmw[3])(void) = { t386_jit_prmw1, t386_jit_prmw2, t386_jit_prmw4 };
	for (int k = 0; k < 3; k++) {
		jit_t_prd[k] = jit_tramp((const void *) prd[k]);
		jit_t_pwr[0][k] = jit_tramp((const void *) pwr[0][k]);
		jit_t_pwr[1][k] = jit_tramp((const void *) pwr[1][k]);
		jit_t_prmw[k] = jit_tramp((const void *) prmw[k]);
		jit_t_prd[k] = jit_emit_sec(SEC_RD, 0, 1 << k, jit_t_prd[k], NULL);   // (the TLB's second table first)
		jit_t_pwr[0][k] = jit_emit_sec(SEC_WR, 1, 1 << k, jit_t_pwr[0][k], NULL);
		jit_t_pwr[1][k] = jit_emit_sec(SEC_WR, 1, 1 << k, jit_t_pwr[1][k], NULL);
		jit_t_prmw[k] = jit_emit_sec(SEC_RMW, 1, 1 << k, jit_t_prmw[k], NULL);
		if (jit_ctagrmw) jit_t_prmw[k] = jit_emit_ctagw(1 << k, jit_t_prmw[k], NULL);   // (beside translated code)
	}
	jit_t_grp[0] = jit_tramp((const void *) t386_jit_grpr);
	jit_t_grp[1] = jit_tramp((const void *) t386_jit_grpw);
	jit_t_grp[2] = jit_emit_sec(SEC_GRP, 0, 0, jit_t_grp[0], NULL);   // with paging: the TLB's second table first
	jit_t_grp[3] = jit_emit_sec(SEC_GRP, 1, 0, jit_t_grp[1], NULL);
	jit_t_leave = jit_tramp((const void *) t386_jit_leave);
	for (int r = 0; r < 5; r++) {
		u32 *at = jp;
		e_lw(A1, RA, 0);
		e_li(A0, r);
		jit_tramp((const void *) t386_jit_exit);
		jit_t_exit[r] = at;
	}
	jit_t_leave_f = jit_tramp((const void *) t386_jit_leave_f);
	jit_t_bexit = jp;   // (a2: the stub; a1 isn't the address, the block's start: the dispatcher sets it)
	e_addi(A2, RA, -4);
	e_li(A0, EXIT_BUDGET);
	jit_tramp((const void *) t386_jit_exit);
	jit_t_lexit = jp;   // (the exit: the jal before the x86 address)
	e_lw(A1, RA, 0);
	e_addi(A2, RA, -4);
	e_li(A0, EXIT_LINK);
	jit_tramp((const void *) t386_jit_exit);
	jit_t_lexit_f = jp;
	e_lw(A1, RA, 0);
	e_addi(A2, RA, -4);
	e_li(A0, EXIT_LINKF);
	jit_tramp((const void *) t386_jit_exit);
	// the compact stubs' routines (jt_stub_compact), by size and register (not x0-x4, a6): a read's moves the value
	// from t6 and goes on at the stub's resume, a write's moves the value to t6
	static void (*const cprd[3])(void) = { t386_jit_cprd1, t386_jit_cprd2, t386_jit_cprd4 };
	static void (*const cpwr[2][3])(void) = { { t386_jit_cpwn1, t386_jit_cpwn2, t386_jit_cpwn4 },
						  { t386_jit_cpwr1, t386_jit_cpwr2, t386_jit_cpwr4 } };
	u32 *cresume = jp;   // (as the end of t386_jit_cpwr*)
	e_lw(A6, RA, 0);
	e_slli(A6, A6, 19);
	e_srli(A6, A6, 17);
	e_sub(A6, RA, A6);
	e_jalr(X0, A6, 0);
	// jit_r_push[stack16][4 bytes][value]: with paging, a push of a0 or s1-s8 (2 or 4 bytes), as jt_push's code;
	// back after the block's data word (jt_push_call), or as a compact stub at a fault or onto translated code
	for (int k = 0; k < 2; k++) {
		const int n = 2 << k;
		u32 *slow = jit_tramp((const void *) (k ? t386_jit_cpsh4 : t386_jit_cpsh2));
		slow = jit_emit_sec(SEC_PUSH, 1, 2 << k, slow, NULL);
		for (int s16 = 0; s16 < 2; s16++)
			for (int v = 0; v < 9; v++) {
				const int r = v ? jg[v - 1] : A0;
				jit_r_push[s16][k][v] = jp;
				e_addi(T0, jg[4], -n);
				if (s16) jt_zext(T0, T0, 16);
				e_lw(T6, R_CPU, SEG_BASE_OFF(SEG_SS));
				e_add(T0, T0, T6);
				u32 *miss = jit_emit_tlb(1, n);
				if (n == 2) e_sh(r, T1, 0);
				else e_sw(r, T1, 0);
				u32 *done = jp;
				if (s16) {   // (SP from t0, as jt_push)
					e_lw(T6, R_CPU, SEG_BASE_OFF(SEG_SS));
					e_sub(A6, T0, T6);
					jt_set_r(4, A6, 16, true);
				} else {
					e_addi(jg[4], jg[4], -n);
				}
				e_jalr(X0, RA, 4);
				j_bind(miss, jp);
				e_mv(T6, r);
				E(rv_jal((int) ((u8 *) slow - (u8 *) jp), T1));
				j_bind(e_jump(), done);
			}
	}
	// jit_r_pop[stack16][4 bytes][to]: with paging, a pop (2 or 4 bytes) into a0, a1, s1-s8 (zero-extended), or
	// (to 10-17, 2 bytes) the low half of s1-s8, as jt_pop's code; back as the pushes' (jt_pop_call)
	memset(jit_r_pop, 0, sizeof jit_r_pop);
	for (int k = 0; k < 2; k++) {
		const int n = 2 << k;
		u32 *slow = jit_tramp((const void *) (k ? t386_jit_cpop4 : t386_jit_cpop2));
		slow = jit_emit_sec(SEC_POP, 0, 2 << k, slow, NULL);
		for (int s16 = 0; s16 < 2; s16++)
			for (int v = 0; v < (k ? 10 : 18); v++) {
				const int r = v == 0 ? A0 : v == 1 ? A1 : jg[(v - 2) & 7], half = v >= 10, to = half ? A6 : r;
				if (r == jg[4]) continue;   // (not into ESP)
				jit_r_pop[s16][k][v] = jp;
				if (s16) jt_zext(T0, jg[4], 16);
				else e_mv(T0, jg[4]);
				e_lw(T6, R_CPU, SEG_BASE_OFF(SEG_SS));
				e_add(T0, T0, T6);
				u32 *miss = jit_emit_tlb(0, n);
				if (n == 2) e_lhu(to, T1, 0);
				else e_lw(to, T1, 0);
				u32 *done = jp;
				if (half) {   // (as jt_set_r)
					e_lui(T6, 0xffff0000);
					e_and(r, r, T6);
					e_or(r, r, A6);
				}
				if (s16) { e_addi(A6, jg[4], n); jt_set_r(4, A6, 16, false); }
				else e_addi(jg[4], jg[4], n);
				e_jalr(X0, RA, 4);
				j_bind(miss, jp);
				E(rv_jal((int) ((u8 *) slow - (u8 *) jp), T1));
				e_mv(to, T6);
				j_bind(e_jump(), done);
			}
	}
	memset(jit_t_cprd, 0, sizeof jit_t_cprd);
	memset(jit_t_cpwr, 0, sizeof jit_t_cpwr);
	for (int k = 0; k < 3; k++) {
		u32 *rd = jit_tramp((const void *) cprd[k]), *wr[2];
		rd = jit_emit_sec(SEC_CRD, 0, 1 << k, rd, NULL);
		for (int w = 0; w < 2; w++) {
			wr[w] = jit_tramp((const void *) cpwr[w][k]);
			wr[w] = jit_emit_sec(SEC_CWR, 1, 1 << k, wr[w], cresume);
			if (jit_ctagw) wr[w] = jit_emit_ctagw(1 << k, wr[w], cresume);   // (writes beside translated code)
		}
		for (int w = 0; w < 2; w++) {   // (X0: MOV [mem], 0 compact write stub)
			jit_t_cpwr[w][k][X0] = jp;
			e_mv(T6, X0);
			j_bind(e_jump(), wr[w]);
		}
		for (int r = 5; r < 32; r++) {
			if (r == A6) continue;
			jit_t_cprd[k][r] = jp;
			E(rv_jal((int) ((u8 *) rd - (u8 *) jp), T6));
			if (r != T6) e_mv(r, T6);
			j_bind(e_jump(), cresume);
			for (int w = 0; w < 2; w++) {
				jit_t_cpwr[w][k][r] = jp;
				if (r != T6) e_mv(T6, r);
				j_bind(e_jump(), wr[w]);
			}
		}
	}

	// jit_r_cf: t6 = CF (0/1) of the flags in cpu->cc and cpu->flags (jt_cf, when the block doesn't hold them); keeps
	// every other register but ra
	jit_r_cf = jp;
	e_lw(T6, R_CPU, CPU_OFF(cc.mask));
	e_andi(T6, T6, CF);
	{
		u32 *lazy = e_branch(BNE, T6, X0);
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, 1);
		e_jalr(X0, RA, 0);
		j_bind(lazy, jp);
	}
	e_addi(SP, SP, -16);
	e_sw(A0, SP, 8);
	{
		u32 *sub = NULL, *zero = NULL, *add = NULL, *out[3];
		if (jit_flcf >= 2) {   // the commonest lazy flags here (get_CF's cases for them); the others in C
			e_lw(T6, R_CPU, CPU_OFF(cc.op));
			e_addi(A0, T6, -CC_SUB);
			sub = e_branch(BEQ, A0, X0);
			e_addi(A0, T6, -CC_AND);
			e_sltiu(A0, A0, 3);   // (CC_AND, CC_OR, CC_XOR)
			zero = e_branch(BNE, A0, X0);
			e_addi(A0, T6, -CC_ADD);
			add = e_branch(BEQ, A0, X0);
		}
		e_sw(RA, SP, 12);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_cf);
		e_mv(T6, A0);
		e_lw(RA, SP, 12);
		u32 *const leave = jp;
		e_lw(A0, SP, 8);
		e_addi(SP, SP, 16);
		e_jalr(X0, RA, 0);
		if (jit_flcf >= 2) {
			j_bind(sub, jp);
			e_lw(T6, R_CPU, CPU_OFF(cc.src1));
			e_lw(A0, R_CPU, CPU_OFF(cc.src2));
			e_sltu(T6, T6, A0);
			out[0] = e_jump();
			j_bind(add, jp);
			e_lw(T6, R_CPU, CPU_OFF(cc.dst));
			e_lw(A0, R_CPU, CPU_OFF(cc.src2));
			e_sltu(T6, T6, A0);
			out[1] = e_jump();
			j_bind(zero, jp);
			e_mv(T6, X0);
			out[2] = e_jump();
			for (int i = 0; i < 3; i++) j_bind(out[i], leave);
		}
	}
	// jit_r_cond: a0 = condition a1 (Jcc's low nibble, 0/1) of those flags (jt_cond); keeps every other register but
	// ra and t6
	jit_r_cond = jp;
	e_addi(SP, SP, -16);
	e_sw(RA, SP, 12);
	e_mv(A0, R_CPU);
	e_call((const void *) jit_h_cond);
	e_lw(RA, SP, 12);
	e_addi(SP, SP, 16);
	e_jalr(X0, RA, 0);

	// jit_r_condk[c >> 1]: a0 = ZF (2), SF (4), SF != OF (6), ZF or SF != OF (7) of those flags, as tiny386's
	// get_ZF and get_SF give them (the result's, or cpu->flags' bit when the flag isn't lazy) and as fast_cond
	// orders SUB/CMP's operands (kept sign-extended) and reads the logical operations' result (OF 0), when ZF, SF
	// and OF are all lazy; the signed orders of anything else through jit_r_cond. Keep every other register but ra, t6 and (6, 7) a1.
	memset(jit_r_condk, 0, sizeof jit_r_condk);
	for (int k = 2; k <= 4 && jit_flcf >= 3; k += 2) {
		jit_r_condk[k] = jp;
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));
		e_andi(T6, T6, k == 2 ? ZF : SF);
		u32 *conc = e_branch(BEQ, T6, X0);
		e_lw(A0, R_CPU, CPU_OFF(cc.dst));
		if (k == 2) e_sltiu(A0, A0, 1);
		else e_srli(A0, A0, 31);
		e_jalr(X0, RA, 0);
		j_bind(conc, jp);
		e_lw(A0, R_CPU, CPU_OFF(flags));
		e_srli(A0, A0, k == 2 ? 6 : 7);
		e_andi(A0, A0, 1);
		e_jalr(X0, RA, 0);
	}
	for (int k = 6; k <= 7 && jit_flcf >= 3; k++) {
		jit_r_condk[k] = jp;
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));   // ZF, SF and OF lazy (the logical operations leave AF out of the mask)
		e_srli(T6, T6, 6);
		e_andi(T6, T6, (ZF | SF | OF) >> 6);
		e_addi(T6, T6, -((ZF | SF | OF) >> 6));
		u32 *c1 = e_branch(BNE, T6, X0);
		e_lw(T6, R_CPU, CPU_OFF(cc.op));
		e_addi(A0, T6, -CC_SUB);
		u32 *notsub = e_branch(BNE, A0, X0);
		e_lw(A0, R_CPU, CPU_OFF(cc.src1));
		e_lw(T6, R_CPU, CPU_OFF(cc.src2));
		if (k == 6) e_slt(A0, A0, T6);
		else { e_slt(A0, T6, A0); e_xori(A0, A0, 1); }
		e_jalr(X0, RA, 0);
		j_bind(notsub, jp);
		e_addi(A0, T6, -CC_AND);
		e_sltiu(A0, A0, 3);   // (CC_AND, CC_OR, CC_XOR)
		u32 *c2 = e_branch(BEQ, A0, X0);
		e_lw(A0, R_CPU, CPU_OFF(cc.dst));
		if (k == 6) e_srli(A0, A0, 31);
		else e_slti(A0, A0, 1);
		e_jalr(X0, RA, 0);
		j_bind(c1, jp);
		j_bind(c2, jp);
		e_li(A1, 2 * k);
		j_bind(e_jump(), jit_r_cond);
	}

	// jit_r_ldseg: the segment register whose state is at a1 (& ~3) in the CPU's = selector a2, from jit_segc; a0 = 0 done,
	// else nothing done (jit_h_ldseg's turn). Keeps a2 (zero-extended to 16 bits) and all but a0 a1 t6, as the call
	// through the thunk that it stands in for keeps them (LES holds the offset in t2 meanwhile).
	jit_r_ldseg = jp;
	{
		u32 *miss[12];
		int n = 0;
		e_addi(SP, SP, -16);
		e_sw(T0, SP, 12);
		e_sw(T1, SP, 8);
		e_sw(T2, SP, 4);
		jt_zext(A2, A2, 16);
		e_srli(T0, A2, 3);
		e_andi(T0, T0, JIT_SEGC_N - 1);
		e_slli(T1, T0, 5);   // * 48
		e_slli(T0, T0, 4);
		e_add(T0, T0, T1);
		e_li(T1, (u32) (uintptr_t) jit_segc);
		e_add(T0, T0, T1);
		e_lw(T1, T0, offsetof(JSegC, sel));
		miss[n++] = e_branch(BNE, T1, A2);
		e_li(T2, (u32) (uintptr_t) &t386_tlb_gen);
		e_lw(T2, T2, 0);
		e_li(T6, (u32) (uintptr_t) &t386_tlb_page_gen);
		e_lw(T6, T6, 0);
		e_add(T2, T2, T6);
		e_lw(T1, T0, offsetof(JSegC, gen));
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T1, T0, offsetof(JSegC, cr0));
		e_lw(T2, R_CPU, CPU_OFF(cr0));
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T6, T0, offsetof(JSegC, tboff));
		e_add(T6, T6, R_CPU);
		e_lw(T1, T0, offsetof(JSegC, tbase));
		e_lw(T2, T6, 0);
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T1, T0, offsetof(JSegC, tlimit));
		e_lw(T2, T6, 4);
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T6, T0, offsetof(JSegC, host));
		e_lw(T1, T0, offsetof(JSegC, w1));
		e_lw(T2, T6, 0);
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T1, T0, offsetof(JSegC, w2));
		e_lw(T2, T6, 4);
		miss[n++] = e_branch(BNE, T1, T2);
		e_lw(T1, T0, offsetof(JSegC, base));
		e_andi(T6, A1, 1);   // (a1's low bits: the base the block's mode wants)
		u32 *any = e_branch(BEQ, T6, X0);
		miss[n++] = e_branch(BNE, T1, X0);
		j_bind(any, jp);
		e_andi(T6, A1, 2);
		any = e_branch(BEQ, T6, X0);
		e_lw(T2, R_CPU, SEG_BASE_OFF(SEG_CS));
		miss[n++] = e_branch(BNE, T1, T2);
		j_bind(any, jp);
		e_andi(A1, A1, -4);
		e_add(A1, A1, R_CPU);
		e_lw(T2, T0, offsetof(JSegC, limit));
		e_lw(T6, T0, offsetof(JSegC, flags));
		e_sw(A2, A1, 0);
		e_sw(T1, A1, offsetof(JSeg, base));
		e_sw(T2, A1, offsetof(JSeg, limit));
		e_sw(T6, A1, offsetof(JSeg, flags));
		// the segment is not null now (its selector is not): its bit in JIT_NULLSEGS off
		e_addi(A1, A1, -CPU_OFF(seg));
		e_sub(A1, A1, R_CPU);
		e_srli(A1, A1, 4);
		e_li(T1, 1);
		e_sll(T1, T1, A1);
		e_lbu(T2, R_CPU, JIT_NS_OFF);
		e_xori(T1, T1, -1);
		e_and(T2, T2, T1);
		e_sb(T2, R_CPU, JIT_NS_OFF);
		e_li(T1, (u32) (uintptr_t) &jit_stat_segc[1]);
		e_lw(T2, T1, 0);
		e_addi(T2, T2, 1);
		e_sw(T2, T1, 0);
		e_li(A0, 0);
		u32 *done = e_jump();
		for (int i = 0; i < n; i++) j_bind(miss[i], jp);
		e_li(A0, 1);
		j_bind(done, jp);
		e_lw(T0, SP, 12);
		e_lw(T1, SP, 8);
		e_lw(T2, SP, 4);
		e_addi(SP, SP, 16);
		e_jalr(X0, RA, 0);
	}

	// jit_r_callc: as jit_r_interp, for the C function in t6 (through t386_jit_thunk), with a1-a5 its arguments
	jit_r_callc = jp;
	e_addi(SP, SP, -16);
	e_sw(RA, SP, 12);
	for (int i = 0; i < 8; i++) e_sw(jg[i], R_CPU, 4 * i);
	e_mv(A0, R_CPU);
	e_call_abs((const void *) t386_jit_thunk);
	for (int i = 0; i < 8; i++) e_lw(jg[i], R_CPU, 4 * i);
	e_lw(RA, SP, 12);
	e_addi(SP, SP, 16);
	e_jalr(X0, RA, 0);

	jit_r_interp = jp;
	e_addi(SP, SP, -16);
	e_sw(RA, SP, 12);
	for (int i = 0; i < 8; i++) e_sw(jg[i], R_CPU, 4 * i);
	e_mv(A0, R_CPU);
	e_call((const void *) jit_h_interp);
	for (int i = 0; i < 8; i++) e_lw(jg[i], R_CPU, 4 * i);
	e_lw(RA, SP, 12);
	e_addi(SP, SP, 16);
	e_jalr(X0, RA, 0);
}

// The routines blocks call (the flags' stores, the VGA writes, the shared routines and trampolines) are made at the
// start of the cache, and again further on when blocks are made more than JIT_RT_REACH after the last copy, so that
// a jal (+-1 MB) reaches them from every block (e_call_near). Emptying the cache goes back to the first copy.
#define JIT_RT_REACH ((1 << 20) - (64 << 10))
#define JIT_RT_MAX (32 << 10)   // (bytes: more than a copy takes)
static u32 *jit_rt_at;   // the newest copy
static u32 *jit_x87_free, *jit_x87_end;   // its pool for the x87 routines (jit_x87_routine_of)
#define JIT_X87_POOL (24 << 10)   // bytes
#define JIT_X87_MEMO 512
static struct { u32 key; u32 *code; } jit_x87_memo[JIT_X87_MEMO];   // its routines (key 0: none)
static u32 *jit_rt_copy[8], jit_rt_bytes;   // (t386_jit_block_at) the copies, the first first; a copy's size
static int jit_rt_copies;
static u32 *jit_rmw_chk[3];   // (jit_make_rmw_checks)
#define JIT_RT(X) X(jit_fstore) X(jit_rmw_chk) X(jit_vga_wr) X(jit_r_x87wb) X(jit_r_ijc) X(jit_r_stop) X(jit_r_interp) X(jit_r_callc) X(jit_r_cf) X(jit_r_cond) X(jit_r_condk) X(jit_r_ldseg) X(jit_r_tlb) X(jit_r_tlbs) X(jit_r_tlbg) X(jit_t_prd) \
		  X(jit_t_pwr) X(jit_t_prmw) X(jit_t_grp) X(jit_t_leave) X(jit_t_leave_f) X(jit_t_exit) X(jit_t_lexit) X(jit_t_lexit_f) X(jit_t_bexit) X(jit_t_cprd) X(jit_t_cpwr) X(jit_r_push) X(jit_r_pop) X(jit_rt_at) X(jit_x87_free) X(jit_x87_end)
#define JIT_RT_MEMBER(v) __typeof__(v) v;
static struct { JIT_RT(JIT_RT_MEMBER) } jit_rt_first;
static void jit_rt_save(void)
{
#define JIT_RT_SAVE(v) memcpy(&jit_rt_first.v, &v, sizeof v);
	JIT_RT(JIT_RT_SAVE)
}
static void jit_rt_restore(void)
{
#define JIT_RT_RESTORE(v) memcpy(&v, &jit_rt_first.v, sizeof v);
	if (jit_rt_first.jit_rt_at) { JIT_RT(JIT_RT_RESTORE) jit_rt_copies = 1; }
	memset(jit_x87_memo, 0, sizeof jit_x87_memo);   // (the first copy's pool, emptied)
}
// A read-modify-write in a page whose writes are checked (STUB_RMW) comes here first: RAM with translated code in its
// page but not in the 64-byte lines it touches (jit_codelines; data beside code: a DOS program's variables, a
// benchmark's stack in the buffer it copied its loop to) and not into the next page is plain RAM after all, t6 1;
// anything else goes on to t386_jit_rmw1/2/4 (jumped to: they return to the stub). t0 the linear address; every
// register but t6 kept.
static void jit_make_rmw_checks(void)
{
	static void (*const slows[3])(void) = { t386_jit_rmw1, t386_jit_rmw2, t386_jit_rmw4 };
	for (int w = 0; w < 3; w++) {
		const int n = 1 << w;
		jit_rmw_chk[w] = jp;
		e_addi(SP, SP, -16);
		e_sw(T1, SP, 8);
		e_sw(T2, SP, 4);
		e_sw(T3, SP, 0);
		u32 *slow[4];
		int ns = 0;
		e_srli(T1, T0, 12);
		e_add(T1, T1, R_MAP);
		e_lbu(T1, T1, 0);
		e_andi(T1, T1, ~(PM_CODE | PM_CODE_NEXT) & 0xff);
		slow[ns++] = e_branch(BNE, T1, X0);
		if (n > 1) {
			e_addi(T1, T0, n - 1);
			e_xor(T1, T1, T0);
			e_srli(T1, T1, 12);
			slow[ns++] = e_branch(BNE, T1, X0);
		}
		e_li(T3, (u32) (uintptr_t) jit_codelines);
		for (int k = 0; k < (n > 1 ? 2 : 1); k++) {   // the first byte's line, and the last's
			e_addi(T1, T0, k ? n - 1 : 0);
			e_srli(T1, T1, 6);
			e_srli(T2, T1, 3);
			e_add(T2, T2, T3);
			e_lbu(T2, T2, 0);
			e_andi(T1, T1, 7);
			e_srl(T2, T2, T1);
			e_andi(T2, T2, 1);
			slow[ns++] = e_branch(BNE, T2, X0);
		}
		e_lw(T1, SP, 8);
		e_lw(T2, SP, 4);
		e_lw(T3, SP, 0);
		e_addi(SP, SP, 16);
		e_li(T6, 1);
		e_jalr(X0, RA, 0);
		for (int k = 0; k < ns; k++) j_bind(slow[k], jp);
		e_lw(T1, SP, 8);
		e_lw(T2, SP, 4);
		e_lw(T3, SP, 0);
		e_addi(SP, SP, 16);
		const u32 t = (u32) (uintptr_t) slows[w];   // (through t6: ra is the stub's)
		const s32 lo = (s32) (t << 20) >> 20;
		e_lui(T6, t - (u32) lo);
		e_jalr(X0, T6, lo);
	}
}

static void jit_make_routines(void)   // (at jp)
{
	u32 *at = jp;
	jit_make_fstores();
	jit_make_vga_writes();
	jit_make_rmw_checks();
	jit_make_shared();
	for (int i = 0; i < jit_fs_nfix; i++)   // (the INC and DEC stores' calls for a lazy CF)
		*jit_fs_fix[i] = rv_jal((int) ((u8 *) jit_r_cf - (u8 *) jit_fs_fix[i]), RA);
	jit_rt_at = at;
	if ((u8 *) jp - (u8 *) at > JIT_RT_MAX) abort();
	jit_x87_free = jp;   // the pool: empty
	jp += JIT_X87_POOL / 4;
	jit_x87_end = jp;
	memset(jit_x87_memo, 0, sizeof jit_x87_memo);
	jit_rt_bytes = (u8 *) jp - (u8 *) at;
	if (jit_rt_copies < 8) jit_rt_copy[jit_rt_copies++] = at;
}

// The routines made again at the cache's start, and the cache emptied (serial "jit tlbinline", "jit ctagw": core 1,
// between steps, from jit_exec_in)
static void jit_remake_routines(void)
{
	jit_ff_test();
	memset(jit_grp_off, 0, sizeof jit_grp_off);
	memset(jit_stat_grp, 0, sizeof jit_stat_grp);
	jit_grp_hold = false;
	jp = jit_cache;
	jlimit = jit_cache_end;
	joverflow = false;
	jit_make_routines();
	jit_rt_save();
	jit_cache_base = jp;
	t386_jit_sync(jit_cache, (u8 *) jp - (u8 *) jit_cache);
	jit_flush();
}

// ---- classifying
static void jt_classify(JIns *in, u8 mode, bool *ends)
{
	u8 b = in->op;
	bool rm_mode = !(mode & JM_PROTECTED);
	in->kind = K_INTERP;
	in->fl = FL_READ;
	*ends = false;
	if (!in->two && b >= 0xd8 && b <= 0xdf) { in->kind = K_FPU; in->fl = FL_NONE; return; }   // x87 (jit_h_fpu)
	if (in->two) {
		if (b >= 0x80 && b <= 0x8f) { in->kind = K_JCC; *ends = true; }
		else if (b >= 0x90 && b <= 0x9f) in->kind = K_SETCC;
		else if (b == 0xaf) { in->kind = K_IMUL; in->fl = FL_WRITE; }
		else if ((b == 0xba && in->reg >= 4 && (in->mod == 3 || !(in->imm & 0xe0))) ||
			 ((b == 0xa3 || b == 0xab || b == 0xb3 || b == 0xbb) && (in->mod == 3 || !in->opsz16))) {
			in->kind = K_BT;   // BT BTS BTR BTC. They change CF only. (In memory, a bit number in a register can
			in->fl = FL_READ;  // be beyond the operand: 32-bit ones here; an immediate one, below 32 here.)
		}
		else if ((b == 0xa4 || b == 0xac) && !in->opsz16) {   // SHLD, SHRD r/m32, r32, imm8
			if (in->imm & 31) { in->kind = K_SHXD; in->fl = FL_WRITE; }
			else if (in->mod == 3) { in->kind = K_NOP; in->fl = FL_NONE; }   // (by 0: nothing, the flags as they were)
		}
		else if ((b == 0xa5 || b == 0xad) && !in->opsz16) in->kind = K_SHXD;   // ... by CL (FL_READ: by 0, nothing)
		else if (b == 0xa4 || b == 0xa5 || b == 0xac || b == 0xad) in->kind = K_SHXD16;   // 16-bit (FL_READ: by 0)
		else if ((b == 0xbc || b == 0xbd) && !in->opsz16) in->kind = K_BSCAN;   // BSF, BSR (FL_READ: ZF alone changes)
		else if (b >= 0xc8 && b <= 0xcf && !in->opsz16) { in->kind = K_BSWAP; in->fl = FL_NONE; }
		else if (b == 0x31) { in->kind = K_RDTSC; in->fl = FL_NONE; }
		else if (b == 0xb0 || b == 0xb1) { in->kind = K_CMPXCHG; in->fl = FL_WRITE; }
		else if (b == 0xc0 || b == 0xc1) { in->kind = K_XADD; in->fl = FL_WRITE; }
		else if (b == 0xb6 || b == 0xb7 || b == 0xbe || b == 0xbf) { in->kind = K_MOVX; in->fl = FL_NONE; }
		else if (b == 0xa0 || b == 0xa8) { in->kind = K_PUSH; in->fl = FL_NONE; }
		else if (b == 0xa1 || b == 0xa9) { in->kind = K_POPSEG; in->fl = FL_NONE; }
		else if ((b == 0xb4 || b == 0xb5) && in->mod != 3) { in->kind = K_LDSEG; in->fl = FL_NONE; }   // LFS, LGS
		else if ((b == 0x02 || b == 0x03) && (mode & JM_PROTECTED) && !(mode & JM_VM))
			in->kind = K_LARLSL;   // LAR, LSL (FL_READ: ZF alone changes)
		return;
	}
	if (b < 0x40 && (b & 7) < 6) {
		int op = b >> 3;
		if (op != 2 && op != 3) { in->kind = K_ALU; in->fl = FL_WRITE; }
		else in->kind = K_ADCSBB;   // reads CF
		return;
	}
	switch (b) {
	case 0x06: case 0x0e: case 0x16: case 0x1e: in->kind = K_PUSH; in->fl = FL_NONE; return;
	case 0x07: case 0x1f: in->kind = K_POPSEG; in->fl = FL_NONE; return;   // (protected mode: jit_h_ldseg)
	case 0x17:   // POP SS in real mode, as MOV SS (jit_translate keeps the instruction after it in the block)
		if (rm_mode && (mode & JM_STACK16)) { in->kind = K_POPSEG; in->fl = FL_NONE; }
		return;
	case 0x68: case 0x6a: in->kind = K_PUSH; in->fl = FL_NONE; return;
	case 0x69: case 0x6b: in->kind = K_IMUL; in->fl = FL_WRITE; return;
	case 0x80: case 0x81: case 0x82: case 0x83:
		if (in->reg != 2 && in->reg != 3) { in->kind = K_ALU; in->fl = FL_WRITE; }
		else in->kind = K_ADCSBB;
		return;
	case 0x84: case 0x85: case 0xa8: case 0xa9: in->kind = K_TEST; in->fl = FL_WRITE; return;
	case 0x86: case 0x87: in->kind = K_XCHG; in->fl = FL_NONE; return;
	case 0x88: case 0x89: case 0x8a: case 0x8b: case 0xa0: case 0xa1: case 0xa2: case 0xa3:
		in->kind = K_MOV; in->fl = FL_NONE; return;
	case 0x8c: if (in->reg <= 5) { in->kind = K_MOVSEG; in->fl = FL_NONE; } return;
	case 0x8d: if (in->mod != 3) { in->kind = K_LEA; in->fl = FL_NONE; } return;
	case 0x8e:   // (SS too, with a 16-bit stack as it leaves it: jit_translate keeps the instruction after it in the block)
		if (in->reg == SEG_ES || (in->reg == SEG_SS && rm_mode && (mode & JM_STACK16)) || in->reg == SEG_DS ||
		    in->reg == SEG_FS || in->reg == SEG_GS) {
			in->kind = K_MOVSEG;
			in->fl = FL_NONE;
		}
		return;
	case 0x8f:   // POP (to memory: not if its address uses ESP, which it does after ESP moves: the interpreter)
		if (in->reg == 0 && (in->mod == 3 || (in->base != 4 && in->index != 4))) { in->kind = K_POP; in->fl = FL_NONE; }
		return;
	case 0x90: in->kind = K_NOP; in->fl = FL_NONE; return;
	case 0x9b: in->kind = K_FWAIT; in->fl = FL_NONE; return;
	case 0x98: in->kind = K_CBW; in->fl = FL_NONE; return;
	case 0x99: in->kind = K_CWD; in->fl = FL_NONE; return;
	case 0xc0: case 0xc1: case 0xd0: case 0xd1: {
		int bits = (b & 1) ? (in->opsz16 ? 16 : 32) : 8;
		int n = (b < 0xd0 ? in->imm : 1) & 31;
		if (in->reg >= 4 && n > 0 && n < bits) { in->kind = K_SHIFT; in->fl = FL_WRITE; }
		else if (in->reg < 2 && (b < 0xd0 ? in->imm : 1) >= 1 && (b < 0xd0 ? in->imm : 1) < (u32) bits) in->kind = K_ROT;
		else if (in->reg < 4 && in->reg >= 2 && n == 1 && (b >= 0xd0 || in->imm == 1)) in->kind = K_ROT;
		else if (in->reg < 4 && in->reg >= 2 && b < 0xd0) in->kind = K_RCX;   // (FL_READ: CF in, by 0 nothing)
		return;
	}
	case 0xd2: case 0xd3:
		if (in->reg >= 4) in->kind = K_SHIFTCL; else if (in->reg < 2) in->kind = K_ROTCL; else in->kind = K_RCX;
		return;
	case 0x27: case 0x2f: case 0x37: case 0x3f: in->kind = K_BCD; return;   // (FL_READ: CF and AF in)
	case 0xd4: case 0xd5: if (b == 0xd5 || (in->imm & 0xff)) in->kind = K_BCD; return;   // (AAM by 0: #DE, run in place)
	case 0xe4: case 0xe5: case 0xec: case 0xed: if (mode & JM_IO) { in->kind = K_IN; in->fl = FL_NONE; } return;
	case 0xe6: case 0xe7: case 0xee: case 0xef: if (mode & JM_IO) { in->kind = K_OUT; in->fl = FL_NONE; } return;
	case 0xa4: case 0xa5: case 0xaa: case 0xab: case 0xac: case 0xad:
		if (!in->rep) { in->kind = K_STR; in->fl = FL_NONE; }
		else in->kind = K_REPSTR;   // (FL_READ, as run in place)
		return;
	case 0xa6: case 0xa7: case 0xae: case 0xaf:
		if (!in->rep) { in->kind = K_STR; in->fl = FL_WRITE; }
		else in->kind = K_REPCMP;   // (FL_READ: a count of 0 leaves the flags; run in place, it reads them)
		return;
	case 0xf5: case 0xf8: case 0xf9: in->kind = K_FLAGOP; return;
	case 0xfa: case 0xfb: if (mode & JM_IO) { in->kind = K_FLAGOP; in->fl = FL_NONE; } return;   // CLI, STI
	case 0xc8: if (in->imm2 == 0) { in->kind = K_ENTER; in->fl = FL_NONE; } return;   // (nesting level 0)
	case 0x60: in->kind = K_PUSHA; in->fl = FL_NONE; return;
	case 0x61: in->kind = K_POPA; in->fl = FL_NONE; return;
	case 0xd7: in->kind = K_XLAT; in->fl = FL_NONE; return;
	case 0x9f: in->kind = K_LAHF; return;
	case 0x9e: in->kind = K_SAHF; return;
	case 0x9c: if (!(mode & JM_VM)) in->kind = K_PUSHF; return;
	case 0x9d: if (!(mode & JM_VM)) in->kind = K_POPF; return;   // (FL_READ: the flags as they were if it faults)
	case 0xc2: case 0xc3: in->kind = K_RET; *ends = true; return;
	case 0xc4: case 0xc5: if (in->mod != 3) { in->kind = K_LDSEG; in->fl = FL_NONE; } return;
	case 0xc6: case 0xc7: if (in->reg == 0) { in->kind = K_MOV; in->fl = FL_NONE; } return;
	case 0xc9: in->kind = K_LEAVE; in->fl = FL_NONE; return;
	case 0xe0: case 0xe1: in->kind = K_LOOP; *ends = true; return;
	case 0xe2: case 0xe3: in->kind = K_LOOP; in->fl = FL_NONE; *ends = true; return;
	case 0xe8: in->kind = K_CALL; in->fl = FL_NONE; *ends = true; return;
	case 0xe9: case 0xeb: in->kind = K_JMP; in->fl = FL_NONE; *ends = true; return;
	case 0xf6: case 0xf7:
		if (in->reg < 2) { in->kind = K_TEST; in->fl = FL_WRITE; }
		else if (in->reg == 2) { in->kind = K_NOTNEG; in->fl = FL_NONE; }
		else if (in->reg == 3) { in->kind = K_NOTNEG; in->fl = FL_WRITE; }
		else if (in->reg < 6) { in->kind = K_MULDIV; in->fl = FL_WRITE; }
		else { in->kind = K_MULDIV; in->fl = FL_NONE; }   // DIV, IDIV leave the flags
		return;
	case 0xfc: in->kind = K_CLD; in->fl = FL_NONE; return;
	case 0xfd: in->kind = K_STD; in->fl = FL_NONE; return;
	case 0xfe: if (in->reg < 2) in->kind = K_INCDEC; return;
	case 0xff:
		if (in->reg < 2) in->kind = K_INCDEC;
		else if (in->reg == 2) { in->kind = K_CALLI; in->fl = FL_NONE; *ends = true; }
		else if (in->reg == 4) { in->kind = K_JMPI; in->fl = FL_NONE; *ends = true; }
		else if (in->reg == 6) { in->kind = K_PUSH; in->fl = FL_NONE; }
		else if ((in->reg == 3 || in->reg == 5) && rm_mode && in->mod != 3) { in->kind = K_FARIND; in->fl = FL_NONE; *ends = true; }
		else if ((in->reg == 3 || in->reg == 5) && (mode & JM_PROTECTED) && in->mod != 3) { in->kind = K_PMFAR; *ends = true; }
		else *ends = true;   // far CALL, JMP
		return;
	case 0x9a: case 0xea: case 0xca: case 0xcb: case 0xcd: case 0xcf:
		*ends = true;   // far transfers, INT, IRET: in real mode here, else the interpreter; the block ends
		if (rm_mode) {
			in->kind = b == 0x9a ? K_CALLF : b == 0xea ? K_JMPF : b == 0xcd ? K_INT : b == 0xcf ? K_IRET : K_RETF;
			in->fl = b == 0xcd ? FL_READ : FL_NONE;   // (INT pushes the flags)
			if ((b == 0xcf && !in->opsz16) || ((mode & JM_VM) && (b == 0xcd || b == 0xcf))) { in->kind = K_INTERP; in->fl = FL_READ; }
		} else if (mode & JM_PROTECTED) {
			in->kind = K_PMFAR;   // (tiny386's pmcall, pmret, call_isr: jit_h_pmfar)
		}
		return;
	case 0xcc: case 0xce: case 0xf4:
		*ends = true;   // INT3, INTO, HLT: the interpreter
		return;
	}
	if (b >= 0x40 && b <= 0x4f) { in->kind = K_INCDEC; return; }
	if (b >= 0x50 && b <= 0x57) { in->kind = K_PUSH; in->fl = FL_NONE; return; }
	if (b >= 0x58 && b <= 0x5f) { in->kind = K_POP; in->fl = FL_NONE; return; }
	if (b >= 0x70 && b <= 0x7f) { in->kind = K_JCC; *ends = true; return; }
	if (b >= 0x91 && b <= 0x97) { in->kind = K_XCHG; in->fl = FL_NONE; return; }
	if (b >= 0xb0 && b <= 0xbf) { in->kind = K_MOV; in->fl = FL_NONE; return; }
}

// An instruction whose immediate the program rewrites (imm_dyn): can its translation read it where it is (jt_imm)?
// Else the interpreter runs it. Shifts and rotates by a count that may be anything now go as those by CL do; when
// nothing reads their flags they are FL_NONE, which keeps the flags before them only if something reads them after
// (a count of 0 leaves them as they were).
static bool jt_imm_live(JIns *in)
{
	const u8 b = in->op;
	if (in->two) {
		if (b == 0xa4 || b == 0xac) {   // SHLD, SHRD r/m, r, imm8
			in->kind = in->opsz16 ? K_SHXD16 : K_SHXD;
			in->fl = in->opsz16 ? FL_READ : FL_NONE;
			return true;
		}
		return false;
	}
	if (b == 0xc0 || b == 0xc1) {
		in->kind = in->reg >= 4 ? K_SHIFTCL : in->reg < 2 ? K_ROTCL : K_RCX;
		in->fl = in->reg >= 4 ? FL_NONE : FL_READ;
		return true;
	}
	switch (in->kind) {
	case K_ALU: case K_ADCSBB: case K_TEST: return true;
	case K_MOV: return (b >= 0xb0 && b <= 0xbf) || b == 0xc6 || b == 0xc7;
	}
	return false;
}

// Is the write that invalidates b (jit_waddr, jit_wlen) within an immediate or a 32-bit displacement that a
// translation of b made now would read where it is (jit_translate_n's rules)?
static bool jit_write_operand(const JitBlock *b)
{
	if (b->checked || jit_waddr < b->phys || b->phys + b->nbytes > (uword) jit_cpu->phys_mem_size) return false;
	const u8 *const p = jit_cpu->phys_mem + b->phys;
	const uword w = jit_waddr - b->phys;
	for (uword off = 0; off < b->nbytes;) {
		JIns in;
		if (!jit_decode(p + off, b->nbytes - off, b->mode & JM_CODE16, &in)) return false;
		if (w < off + in.len) {
			const uword at = w - off;
			bool ends;
			in.eip = b->lin - b->cs_base + off;
			jt_classify(&in, b->mode, &ends);
			if (in.imm_sz && at >= in.imm_at && at + jit_wlen <= (uword) in.imm_at + in.imm_sz)
				return in.kind == K_INTERP || !ends;
			return in.disp_at && in.mod != 3 && at >= in.disp_at && at + jit_wlen <= (uword) in.disp_at + 4;
		}
		off += in.len;
	}
	return false;
}

// the segments a block's own memory accesses use (protected mode: checked against null selectors on entry)
static unsigned jt_segs_used(const JIns *in)
{
	switch (in->kind) {
	case K_STR:
		return 1 << SEG_ES | 1 << (in->seg >= 0 ? in->seg : SEG_DS);
	case K_XLAT:
		return 1 << (in->seg >= 0 ? in->seg : SEG_DS);
	case K_PUSHA: case K_POPA: case K_PUSHF: case K_POPF:
		return 1 << SEG_SS;
	case K_CALLF: case K_RETF: case K_INT: case K_IRET:
		return 1 << SEG_SS;
	case K_PMFAR:
		return 1 << SEG_SS | (in->op == 0xff ? 1 << (in->seg >= 0 ? in->seg : in->dseg) : 0);
	case K_FARIND:
		return 1 << SEG_SS | 1 << (in->seg >= 0 ? in->seg : in->dseg);
	case K_PUSH: case K_POP: case K_CALL: case K_RET: case K_CALLI: case K_LEAVE: case K_POPSEG: case K_ENTER:
		return 1 << SEG_SS | (in->has_modrm && in->mod != 3 ? 1 << (in->seg >= 0 ? in->seg : in->dseg) : 0);
	case K_MOV:
		if (!in->two && in->op >= 0xa0 && in->op <= 0xa3) return 1 << (in->seg >= 0 ? in->seg : SEG_DS);
		break;
	case K_INTERP:
		return 0;
	case K_REPSTR: case K_REPCMP: {   // MOVS, CMPS: both; STOS, SCAS: ES:(E)DI; LODS: seg:(E)SI
		const unsigned src = 1 << (in->seg >= 0 ? in->seg : SEG_DS);
		const u8 b = in->op;
		return b >= 0xac && b <= 0xad ? src : b == 0xaa || b == 0xab || b >= 0xae ? 1 << SEG_ES : 1 << SEG_ES | src;
	}
	}
	if (in->has_modrm && in->mod != 3 && in->kind != K_LEA) return 1 << (in->seg >= 0 ? in->seg : in->dseg);
	return 0;
}

// The segment an instruction loads (jt_seg_load): after it, in the block, it isn't null (a null selector leaves the
// block before the instruction, jit_h_ldseg), so the entry check leaves out the segments a block loads before using
// them (16-bit protected-mode code: LES BX,[BP+6] / MOV AX,ES:[BX] with ES null on entry)
static unsigned jt_seg_loaded(const JIns *in)
{
	const int b = in->op;
	switch (in->kind) {
	case K_POPSEG:
		return 1u << (in->two ? (b == 0xa1 ? SEG_FS : SEG_GS) : b >> 3);
	case K_MOVSEG:
		return b == 0x8e ? 1u << in->reg : 0;
	case K_LDSEG:
		return 1u << (in->two ? (b == 0xb4 ? SEG_FS : SEG_GS) : b == 0xc4 ? SEG_ES : SEG_DS);
	}
	return 0;
}

// ---- emitting one instruction

// the r/m operand's value (bits wide, zero-extended) into d; rmw: keep its host address in t1 for jt_put_e
static bool jt_rmw_ins(const JIns *in)   // does it read-modify-write a memory operand (jt_get_e(..., true))?
{
	if (!in->has_modrm || in->mod == 3) return false;
	switch (in->kind) {
	case K_ALU: return (in->op < 0x40 ? (in->op & 7) < 2 : true) && (in->op < 0x40 ? in->op >> 3 : in->reg) != 7;
	case K_INCDEC: return in->op >= 0xfe;
	case K_NOTNEG: case K_SHIFT: case K_ROT: case K_SHIFTCL: case K_ROTCL: case K_RCX: case K_SHXD16: return true;
	case K_ADCSBB: return in->op < 0x40 ? (in->op & 7) < 2 : true;
	case K_XCHG: return in->op == 0x86 || in->op == 0x87;
	case K_BT: return in->op == 0xba ? in->reg != 4 : in->op != 0xa3;
	case K_SHXD: case K_CMPXCHG: case K_XADD: return true;
	}
	return false;
}

// does it only read memory (no write, which may find translated code there and leave the block: jit_h_write)?
static bool jt_reads_only(const JIns *in)
{
	u8 b = in->op;
	switch (in->kind) {
	case K_MOV: return !in->two && (b == 0x8a || b == 0x8b || b == 0xa0 || b == 0xa1);
	case K_MOVX: case K_TEST: case K_IMUL: case K_XLAT: case K_RET: case K_JMPI: return true;
	case K_BT: return in->op == 0xba ? in->reg == 4 : in->op == 0xa3;
	case K_BSCAN: return true;
	case K_POP: return in->op != 0x8f;   // (to a register)
	case K_ALU: return in->op < 0x40 ? (in->op & 7) == 2 || (in->op & 7) == 3 || in->op >> 3 == 7 : in->reg == 7;
	}
	return false;
}

// Can it be in a loop that only waits (JitBlock.idle): the same effect each time round, given the same memory? CMP,
// TEST, a MOV into a register (of memory, an immediate or a register), MOVZX/MOVSX, NOP. (No writes, no I/O: what
// it waits for can only change by an interrupt.)
static bool jt_waits_only(const JIns *in)
{
	const u8 b = in->op;
	switch (in->kind) {
	case K_NOP: case K_TEST: case K_MOVX: return true;
	case K_ALU: return in->op < 0x40 ? in->op >> 3 == 7 : in->reg == 7;   // (CMP)
	case K_MOV: return !in->two && (b == 0x8a || b == 0x8b || b == 0xa0 || b == 0xa1 || (b >= 0xb0 && b <= 0xbf) ||
				      ((b == 0x88 || b == 0x89 || b == 0xc6 || b == 0xc7) && in->mod == 3));
	}
	return false;
}
static uword jt_target(const JIns *in, u32 disp);
// A block that ends with a jump (conditional or not) back to its own start, the rest jt_waits_only: a program
// waiting for an interrupt to change something (a game's title screen: cmp cx, cs:[159d] / ja $)
static bool jt_idle_block(const JIns *ins, int n, uword start)
{
	const JIns *j = &ins[n - 1];
	if (n < 1 || (j->kind != K_JCC && j->kind != K_JMP) || j->op_dyn) return false;
	u32 disp = j->kind == K_JMP ? (j->op == 0xeb ? (u32) (s32) (s8) j->imm : j->opsz16 ? (u32) (s32) (s16) j->imm : j->imm)
				   : j->two ? (j->opsz16 ? (u32) (s32) (s16) j->imm : j->imm) : (u32) (s32) (s8) j->imm;
	if (jt_target(j, disp) != start) return false;
	for (int i = 0; i < n - 1; i++)
		if (!jt_waits_only(&ins[i]) || ins[i].imm_dyn || ins[i].disp_dyn) return false;
	return true;
}

// ---- shared TLB lookups (serial "jit grp")
// With paging, every memory access looks its page up in the fast path's TLB: a dozen instructions (jit_r_tlb). The
// accesses of a block whose addresses are the same registers' values plus constants (the stack's slots, [ebp+x],
// [esi+x], absolute addresses) lie beside each other, so they share one lookup: before the first instruction with
// one of them, the span of bytes they all lie in is looked up (jit_r_tlbg), and its host address stays in a
// register nothing else uses (R_GRP); each access is then a load or a store at an offset from it, one instruction,
// with nothing to check. A lookup that finds nothing goes to C (STUB_GRP, t386_jit_h_grp), which fills the TLB as
// an access's miss would; if it can't (a fault to come, or a span no group can have: across two pages, a device's,
// written and in a page with translated code), the block is left there for the interpreter, the accesses not
// done yet. A block left so again and again for what a group can't have is made again without groups
// (jit_grp_off).
// The host address holds as a lookup's would: blocks are straight lines, and what changes the TLB's entries happens
// between blocks (a flush is an interpreted instruction, with which the groups before it end; pages get translated
// code, and the frame buffer's entries are armed and disarmed, between blocks).
//
// Which addresses are the same is known by numbering the registers' values (jt_vn): each register holds the value of
// a version plus a constant. An instruction that writes a register gives it a new version, or (ADD, SUB, INC, DEC
// and LEA with constants, PUSH and POP for ESP, a register copied) another's with its constant; one of a kind not
// listed in jt_vn_step gives every register a new one. An access's address is then a key (the versions of its base
// and index, the scale) and an offset; the accesses with one key and offsets within JT_GRP_SPAN of each other are a
// group. jt_grp_plan picks the groups before the block's code is made (the largest first, then those of the
// instructions before and after it: one register, so one group at a time); as the code is made, an access is a
// member if the numbering, done again beside the code, puts it in the span of its instruction's group (jt_grp_try).
#define JT_GRP_SPAN 1024   // a group's bytes at most (a member's offset is a load's or store's: below 2048)
#define JT_MAX_GRPS 8
typedef struct { u16 ver; u32 off; } JVn;
static JVn jt_vn[8], jt_vn16[8];     // (jt_vn16: the registers' low halves, for 16-bit addresses)
static JVn *jt_vnp = jt_vn;         // the numbering jt_vn_new, jt_vn_add and jt_vn_copy write
static u8 jt_seg_ver[6];            // the segment registers' versions: a new one with every instruction not listed
static u16 jt_vn_abs, jt_vn_next;   // the version of "no register" (an absolute address), and the next one
static u8 jt_vn_wr;                 // the registers jt_vn_step's instruction writes
static bool jt_vn_on;               // the numbering is done beside the code
// (ks: the segment whose base is added as the code runs, + 1, and its version here, or 0; a16: a 16-bit address,
// its registers numbered by their low halves (jt_vn16) and its offsets counted within 64 KB)
typedef struct { u16 kb, kx, ks; u8 sc, a16; u32 off; } JSite;
typedef struct { JSite s; u8 bytes, write, ins, stack; s8 b, x, seg; u32 c; } JSiteRec;   // (b, x, c, seg: jt_site's)
// a group: its key, its bytes (span of them from offset lo), its instructions (first to last), and the span's start
// as the registers are before the first one: b + (x << sc) + c
typedef struct { u16 kb, kx, ks; u8 sc, a16, write, on, first, last; s8 b, x, seg; u16 span; u32 lo, c; } JGrp;
static JSiteRec jt_sites[JIT_MAX_INS * 2];
static JGrp jt_grps[JT_MAX_GRPS];
static int jt_nsites, jt_ngrps;
static int jt_grp_i = -1;      // the instruction whose code is being made, if its accesses may be members (else -1)

static inline bool jt_site_same(const JSite *a, const JSite *b)
{
	return a->kb == b->kb && a->kx == b->kx && a->ks == b->ks && a->sc == b->sc && a->a16 == b->a16;
}
static inline u32 jt_site_diff(const JSite *a, u32 lo) { return a->a16 ? (u16) (a->off - lo) : a->off - lo; }
static void jt_vn_reset(void)
{
	for (int r = 0; r < 8; r++) { jt_vn[r].ver = r + 1; jt_vn[r].off = 0; jt_vn16[r] = jt_vn[r]; }
	memset(jt_seg_ver, 0, sizeof jt_seg_ver);
	jt_vn_abs = 9;
	jt_vn_next = 10;
}
static void jt_vn_new(int r) { jt_vnp[r].ver = jt_vn_next++; jt_vnp[r].off = 0; jt_vn_wr |= 1 << r; }
static void jt_vn_add(int r, u32 v) { jt_vnp[r].off += v; jt_vn_wr |= 1 << r; }
static void jt_vn_copy(int d, int s, u32 v) { jt_vnp[d] = jt_vnp[s]; jt_vnp[d].off += v; jt_vn_wr |= 1 << d; }
static void jt_vn_all(void)
{
	for (int r = 0; r < 8; r++) jt_vn_new(r);
	jt_vn_abs = jt_vn_next++;
	for (int s = 0; s < 6; s++) jt_seg_ver[s]++;
}
// the registers' numbering after instruction in (8-bit registers: 4-7 are AH CH DH BH, of registers 0-3)
// (lo16: the low halves' numbering, in which a 16-bit instruction counts as the 32-bit one does in the other)
static void jt_vn_step1(const JIns *in, bool lo16)
{
	const u8 b = in->op;
	const bool o32 = lo16 || !in->opsz16, st16 = !lo16 && (jt_mode & JM_STACK16), reg_e = in->has_modrm && in->mod == 3;
	const int rm = in->rm, reg = in->reg, w = in->opsz16 ? 2 : 4;
	switch (in->kind) {
	case K_NOP: case K_TEST: case K_CLD: case K_STD: case K_SAHF: case K_FWAIT:
		return;
	case K_ALU: case K_ADCSBB:
		if (b < 0x40) {
			const int op = b >> 3, f = b & 7;
			if (op == 7) return;   // CMP
			if (f < 2) { if (reg_e) jt_vn_new(f ? rm : rm & 3); }
			else if (f < 4) jt_vn_new(f == 3 ? reg : reg & 3);
			else if (f == 5 && o32 && !in->imm_dyn && (op == 0 || op == 5)) jt_vn_add(0, op ? 0u - in->imm : in->imm);
			else jt_vn_new(0);
			return;
		}
		if (reg == 7 || !reg_e) return;
		if (!(b & 1)) jt_vn_new(rm & 3);   // 80, 82
		else if (o32 && !in->imm_dyn && (reg == 0 || reg == 5)) {   // ADD, SUB r32, imm
			const u32 v = b == 0x83 ? (u32) (s32) (s8) in->imm : in->imm;
			jt_vn_add(rm, reg ? 0u - v : v);
		}
		else jt_vn_new(rm);
		return;
	case K_MOV:
		if (b >= 0xb0 && b <= 0xb7) jt_vn_new(b & 3);
		else if (b >= 0xb8 && b <= 0xbf) jt_vn_new(b & 7);
		else if (b == 0xa0 || b == 0xa1) jt_vn_new(0);
		else if (b == 0xa2 || b == 0xa3) return;
		else if (b == 0xc6 || b == 0x88) { if (reg_e) jt_vn_new(rm & 3); }
		else if (b == 0xc7) { if (reg_e) jt_vn_new(rm); }
		else if (b == 0x89) {
			if (!reg_e) return;
			if (o32) jt_vn_copy(rm, reg, 0);
			else jt_vn_new(rm);
		}
		else if (b == 0x8a) jt_vn_new(reg & 3);
		else if (reg_e && o32) jt_vn_copy(reg, rm, 0);   // 8B
		else jt_vn_new(reg);
		return;
	case K_LEA:
		if (o32 && (lo16 || !in->adsz16) && in->index < 0 && in->base >= 0 && !in->disp_dyn) jt_vn_copy(reg, in->base, in->disp);
		else jt_vn_new(reg);
		return;
	case K_INCDEC:
		if (b >= 0x40 && b <= 0x4f) {
			if (o32) jt_vn_add(b & 7, b >= 0x48 ? -1 : 1);
			else jt_vn_new(b & 7);
		} else if (reg_e) {
			if (b == 0xff && o32) jt_vn_add(rm, reg == 1 ? -1 : 1);
			else jt_vn_new(b == 0xff ? rm : rm & 3);
		}
		return;
	case K_PUSH:
		if (st16) jt_vn_new(4);
		else jt_vn_add(4, -w);
		return;
	case K_POP:
		if (st16) jt_vn_new(4);
		else jt_vn_add(4, w);
		if (b == 0x8f && !reg_e) return;
		jt_vn_new(b == 0x8f ? rm : b & 7);
		return;
	case K_XCHG:
		if (b >= 0x91 && b <= 0x97) { jt_vn_new(0); jt_vn_new(b & 7); }
		else {
			jt_vn_new(b == 0x86 ? reg & 3 : reg);
			if (reg_e) jt_vn_new(b == 0x86 ? rm & 3 : rm);
		}
		return;
	case K_CBW: case K_LAHF: case K_FPU:   // (x87: FNSTSW AX)
		jt_vn_new(0);
		return;
	case K_CWD:
		jt_vn_new(2);
		return;
	case K_MOVX: case K_IMUL:
		jt_vn_new(reg);
		return;
	case K_SHIFT: case K_ROT: case K_SHIFTCL: case K_ROTCL: case K_NOTNEG:
		if (reg_e) jt_vn_new((b & 1) ? rm : rm & 3);
		return;
	case K_SHXD: case K_BT:
		if (reg_e) jt_vn_new(rm);
		return;
	case K_SETCC:
		if (reg_e) jt_vn_new(rm & 3);
		return;
	case K_LEAVE:
		if (st16) jt_vn_new(4);
		else jt_vn_copy(4, 5, w);
		jt_vn_new(5);
		return;
	case K_BSWAP:
		jt_vn_new(b & 7);
		return;
	case K_MULDIV:
		jt_vn_new(0);
		jt_vn_new(2);
		return;
	}
	jt_vn_all();
}
static void jt_vn_step(const JIns *in)
{
	jt_vn_wr = 0;
	jt_vnp = jt_vn;
	jt_vn_step1(in, false);
	if (!(jt_mode & JM_PAGED)) {   // (with paging no 16-bit address shares, jt_site: a twelfth of the plan's time)
		jt_vnp = jt_vn16;
		jt_vn_step1(in, true);
		jt_vnp = jt_vn;
	}
}

// An access's address, as a site: type 0 the instruction's memory operand, 1 the stack's slot at ESP + d, 2 a MOV's
// absolute address (A0-A3), 3 [EBP] (LEAVE). b, x: its base and index registers (-1: none); c: its constant, with
// the segment's base. False: not one that can share (16-bit addresses, which wrap; a displacement the program
// rewrites; a segment whose base isn't a constant here)
// Without paging (jit_grpu): 16-bit addresses too, counted within 64 KB by the registers' low halves, and
// segments whose base is read as the code runs (ks: the group's lookup adds it; *pseg).
static bool jt_site(JSite *s, const JIns *in, int type, int d, int *pb, int *px, u32 *pc, int *pseg)
{
	const bool paged = jt_mode & JM_PAGED;
	bool a16 = false;
	int seg, b = -1, x = -1, sc = 0;
	u32 c = 0;
	if (!paged && !jit_grpu) return false;
	switch (type) {
	case 0:
		if (in->disp_dyn) return false;
		a16 = in->adsz16;
		seg = in->seg >= 0 ? in->seg : in->dseg;
		b = in->base;
		x = in->index;
		if (x >= 0) sc = in->scale;
		c = in->disp;
		break;
	case 1:
		a16 = jt_mode & JM_STACK16;
		seg = SEG_SS;
		b = 4;
		c = (u32) d;
		break;
	case 2:
		if (in->imm_dyn) return false;
		a16 = in->adsz16;
		seg = in->seg >= 0 ? in->seg : SEG_DS;
		c = in->imm;
		break;
	default:
		a16 = jt_mode & JM_STACK16;
		seg = SEG_SS;
		b = 5;
		break;
	}
	if (a16 && (paged || jt_base_imm(seg))) return false;
	if (!a16 && !paged && jit_grpu < 2) return false;
	s->ks = 0;
	if (jt_base_imm(seg)) c += jt_cs_base;
	else if (jt_based(seg)) {
		if (paged) return false;
		s->ks = (u16) (jt_seg_ver[seg] << 3 | (seg + 1));
	}
	const JVn *const vn = a16 ? jt_vn16 : jt_vn;
	s->kb = b >= 0 ? vn[b].ver : jt_vn_abs;
	s->kx = x >= 0 ? vn[x].ver : 0;
	s->sc = sc;
	s->a16 = a16;
	s->off = c + (b >= 0 ? vn[b].off : 0) + (x >= 0 ? vn[x].off << sc : 0);
	if (a16) s->off &= 0xffff;
	*pb = b;
	*px = x;
	*pc = c;
	*pseg = seg;
	return true;
}

// the kinds whose accesses may be members: straight code, the operand taken through jt_get_e, jt_put_e, jt_push,
// jt_pop (or their own call of jt_grp_try) while the registers are as before the instruction
static bool jt_grp_kind(int kind)
{
	switch (kind) {
	case K_ALU: case K_TEST: case K_MOV: case K_INCDEC: case K_NOTNEG: case K_SHIFT: case K_IMUL: case K_PUSH:
	case K_POP: case K_XCHG: case K_MOVX: case K_SETCC: case K_ADCSBB: case K_MULDIV: case K_CALL: case K_RET:
	case K_JMPI: case K_CALLI: case K_LEAVE:
		return true;
	}
	return false;
}
static bool jt_rmw_ins(const JIns *in);
static void jt_grp_note(const JIns *in, int i, int type, int d, int bytes, bool write)
{
	JSiteRec *r = &jt_sites[jt_nsites];
	int b, x, seg;
	u32 c;
	if (jt_nsites == JIT_MAX_INS * 2 || !jt_site(&r->s, in, type, d, &b, &x, &c, &seg)) return;
	r->seg = seg;
	r->bytes = bytes;
	r->write = write;
	r->ins = i;
	r->stack = type == 1;
	r->b = b;
	r->x = x;
	r->c = c;
	jt_nsites++;
}
// instruction i's accesses that may be members, for the plan (a size may be more than the access's)
static void jt_grp_sites(const JIns *in, int i)
{
	const u8 b = in->op;
	const int w = in->opsz16 ? 2 : 4;
	if (!jt_grp_kind(in->kind)) return;
	if (in->kind == K_LEAVE) { jt_grp_note(in, i, 3, 0, w, false); return; }
	if (in->kind == K_MOV && b >= 0xa0 && b <= 0xa3) { jt_grp_note(in, i, 2, 0, (b & 1) ? w : 1, b >= 0xa2); return; }
	if (in->has_modrm && in->mod != 3 && in->kind != K_POP) {   // (POP to memory: its own code)
		int bytes = (b & 1) ? w : 1;
		if (in->kind == K_MOVX) bytes = (b & 1) ? 2 : 1;
		else if (in->kind == K_SETCC) bytes = 1;
		else if (in->kind == K_IMUL) bytes = w;
		jt_grp_note(in, i, 0, 0, bytes,
			    jt_rmw_ins(in) || in->kind == K_SETCC ||
			    (in->kind == K_MOV && (b == 0x88 || b == 0x89 || b == 0xc6 || b == 0xc7)));
	}
	switch (in->kind) {
	case K_PUSH: case K_CALL: case K_CALLI:
		jt_grp_note(in, i, 1, -w, w, true);
		break;
	case K_RET:
		jt_grp_note(in, i, 1, 0, w, false);
		break;
	case K_POP:   // (to memory: its own code; 16 bits into a register: jt_pop_call)
		if ((b != 0x8f || in->mod == 3) && (w == 4 || (b == 0x8f ? in->rm : b & 7) == 4 || !(jt_mode & JM_PAGED)))
			jt_grp_note(in, i, 1, 0, w, false);
		break;
	}
}
// Without paging: a group whose span, by the registers as they are now (the block's start: its key's versions the
// first ones), is not plain RAM to read, or to write (the VGA's window, a page with translated code) is not made:
// its lookup would leave the block every time
static bool jt_grp_sample_ok(const JGrp *g)
{
	const CPUI386 *cpu = jit_cpu;
	if (g->kb > 9 || g->kx > 8 || g->ks >> 3) return true;   // (registers or a segment written by then: not known here)
	u32 a = g->lo + (g->kb <= 8 ? cpu->gprx[g->kb - 1].r32 : 0) + (g->kx ? cpu->gprx[g->kx - 1].r32 << g->sc : 0);
	if (g->a16) {
		a &= 0xffff;
		if (a + g->span > 0x10000) return false;
	}
	if (g->ks) a += cpu->seg[g->seg].base;
	for (int k = 0; k < 2; k++) {
		const uword pg = (a + (k ? g->span - 1 : 0)) >> 12;
		if (pg >= (uword) cpu->phys_mem_size >> 12) return false;
		if (g->write ? t386_pagemap[pg] != 0 : (s8) t386_pagemap[pg] < 0) return false;
	}
	return true;
}
static inline bool jt_is_sti(const JIns *in);
static inline bool jt_is_movss(const JIns *in);
// The group with the most accesses among those of instructions from..to, then the ones before and after it. A
// group is worth its lookup with two accesses that would look up themselves, or three of any kind (a push or a pop
// is a call of its routine, two words: jit_r_push); "jit grp 2": with any two
static void jt_grp_pick(int from, int to)
{
	if (jt_ngrps == JT_MAX_GRPS || from >= to + 1) return;
	u8 in_range[JIT_MAX_INS * 2];   // the sites of instructions from..to
	int nr = 0;
	for (int a = 0; a < jt_nsites; a++)
		if (jt_sites[a].ins >= from && jt_sites[a].ins <= to) in_range[nr++] = a;
	if (nr < 2) return;
	int best = 1, at = -1;
	for (int i = 0; i < nr; i++) {
		const JSiteRec *A = &jt_sites[in_range[i]];
		int cnt = 0, own = 0;
		for (int k = 0; k < nr; k++) {
			const JSiteRec *K = &jt_sites[in_range[k]];
			if (jt_site_same(&K->s, &A->s) && jt_site_diff(&K->s, A->s.off) <= (u32) (JT_GRP_SPAN - K->bytes)) {
				cnt++;
				own += !K->stack;
			}
		}
		if (jt_mode & JM_PAGED ? cnt > best && (own >= 2 || cnt >= 3 || jit_grp > 1) : cnt > best && cnt >= 3) {
			best = cnt;
			at = in_range[i];
		}
	}
	if (at < 0) return;
	const JSiteRec *A = &jt_sites[at], *L = NULL;
	JGrp *g = &jt_grps[jt_ngrps++];
	g->kb = A->s.kb;
	g->kx = A->s.kx;
	g->ks = A->s.ks;
	g->sc = A->s.sc;
	g->a16 = A->s.a16;
	g->seg = A->seg;
	g->lo = A->s.off;
	g->span = 0;
	g->write = g->on = 0;
	g->first = 255;
	g->last = 0;
	for (int k = 0; k < jt_nsites; k++) {
		const JSiteRec *K = &jt_sites[k];
		if (K->ins < from || K->ins > to || !jt_site_same(&K->s, &A->s) ||
		    jt_site_diff(&K->s, g->lo) > (u32) (JT_GRP_SPAN - K->bytes))
			continue;
		const int end = (int) jt_site_diff(&K->s, g->lo) + K->bytes;
		if (end > g->span) g->span = end;
		g->write |= K->write;
		if (K->ins < g->first) { g->first = K->ins; L = K; }
		if (K->ins > g->last) g->last = K->ins;
	}
	g->b = L->b;   // (the span's start from the first instruction's access: its address less its offset in the span)
	g->x = L->x;
	g->c = L->c - jt_site_diff(&L->s, g->lo);
	const int first = g->first, last = g->last;
	// (not after STI or a load of SS: the instruction after one of those runs with it, and a lookup that finds
	// nothing leaves the block before its instruction; found by a test of such a pair)
	if ((first > 0 && (jt_is_sti(&jt_ins[first - 1]) || jt_is_movss(&jt_ins[first - 1]))) ||
	    (!(jt_mode & JM_PAGED) && !jt_grp_sample_ok(g)))
		jt_ngrps--;   // (not this one; those beside it still)
	else {
		jit_stat_grp[1]++;
		jit_stat_grp[2] += best;
	}
	jt_grp_pick(from, first - 1);
	jt_grp_pick(last + 1, to);
}
// before a block's code is made: its groups (none: not on, no paging, a block that checks its own bytes)
static void jt_grp_plan(int n, bool checked)
{
	jt_ngrps = jt_nsites = 0;
	jt_grp_i = -1;
	if ((jt_mode & JM_PAGED ? jit_grp : jit_grpu) && !checked && !jit_grp_hold &&
	    jit_grp_off[jit_grp_off_hash(jt_lin)] != jt_lin + 1) {
		// (first, the accesses counted, more than jt_grp_sites may note: too few for any group, and none is planned)
		int own = 0, all = 0;
		for (int i = 0; i < n; i++) {
			const JIns *in = &jt_ins[i];
			if (!jt_grp_kind(in->kind)) continue;
			const bool mem = in->kind == K_LEAVE || (in->kind == K_MOV && in->op >= 0xa0 && in->op <= 0xa3) ||
					 (in->has_modrm && in->mod != 3 && in->kind != K_POP);
			const bool stack = in->kind == K_PUSH || in->kind == K_CALL || in->kind == K_CALLI ||
					   in->kind == K_RET || in->kind == K_POP;
			own += mem;
			all += mem + stack;
		}
		if (jt_mode & JM_PAGED ? own >= 2 || all >= 3 || (jit_grp > 1 && all >= 2) : all >= 3) {
			jt_vn_reset();
			for (int i = 0; i < n; i++) {
				jt_grp_sites(&jt_ins[i], i);
				jt_vn_step(&jt_ins[i]);
			}
			jt_grp_pick(0, n - 1);
			if (jt_ngrps) jit_stat_grp[0]++;
		}
	}
	jt_vn_on = jt_ngrps > 0;
	if (jt_vn_on) jt_vn_reset();
}

// t0 = guest register b + (x << sc) + c (-1: no register), as jt_ea makes it (t1: for a constant an addi can't take)
static void jt_grp_ea(int b, int x, int sc, u32 c)
{
	int from = -1;
	jt_sample = (b >= 0 ? jit_cpu->gprx[b].r32 : 0) + (x >= 0 ? jit_cpu->gprx[x].r32 << sc : 0) + c;   // (jt_dir_slot)
	jt_sample_ok = true;
	if (x >= 0) {
		if (sc) { e_slli(T0, jg[x], sc); from = T0; }
		else from = jg[x];
	}
	if (b >= 0) {
		if (from >= 0) { e_add(T0, from, jg[b]); from = T0; }
		else from = jg[b];
	}
	if (from < 0) e_li(T0, c);
	else if (!c) e_mv(T0, from);
	else if ((s32) c >= -2048 && (s32) c < 2048) e_addi(T0, from, c);
	else { e_li(T1, c); e_add(T0, from, T1); }
}

// Before the code of instruction i, if a group starts with it: the lookup of the group's span, its host address
// left in R_GRP (t0, t1, t6 and a6 are free between instructions). Nothing found: STUB_GRP
static void jt_grp_lead(int i)
{
	for (int k = 0; k < jt_ngrps; k++) {
		JGrp *g = &jt_grps[k];
		if (g->first != i) continue;
		if (!(jt_mode & JM_PAGED)) {   // the span within 64 KB (16-bit addresses), its first and last page plain RAM
			jt_grp_ea(g->b, g->x, g->sc, g->a16 ? (u32) (s32) (s16) g->c : g->c);
			JStub *st = jt_stub(STUB_GRP);
			if (g->a16) {
				jt_zext(T0, T0, 16);
				e_addi(T1, T0, g->span - 1);
				e_srli(T1, T1, 16);
				st->at = e_branch(BNE, T1, X0);
			}
			if (g->ks) {
				e_lw(T6, R_CPU, SEG_BASE_OFF(g->seg));
				e_add(T0, T0, T6);
			}
			e_srli(T1, T0, 12);
			e_add(T1, T1, R_MAP);
			e_lb(T1, T1, 0);
			if (g->span > 1) {
				e_addi(T6, T0, g->span - 1);
				e_srli(T6, T6, 12);
				e_add(T6, T6, R_MAP);
				e_lb(T6, T6, 0);
				e_or(T1, T1, T6);
			}
			st->more[0] = e_branch(g->write ? BNE : BLT, T1, X0);
			e_add(R_GRP, T0, R_MEM);
			st->a1 = g->span - 1;
			st->a2 = g->write;
			st->resume = jp;
			g->on = 1;
			continue;
		}
		jt_grp_ea(g->b, g->x, g->sc, g->c);
		JStub *st = jt_stub(STUB_GRP);
		const int dir = jt_dir_slot(g->write, g->span);
		if (dir >= 0) {   // (as jt_ptlb: the span in its direct region, else its page looked up, in the stub)
			e_lw(T6, R_MAP, g->write ? FTLB_DIR_OFF(dir, wlo) : FTLB_DIR_OFF(dir, rlo));
			e_lw(A6, R_MAP, g->write ? FTLB_DIR_OFF(dir, wlim) : FTLB_DIR_OFF(dir, rlim));
			e_sub(T1, T0, T6);
			e_lw(T6, R_MAP, FTLB_DIR_OFF(dir, add));
			st->far = e_branch(BGEU, T1, A6);
			e_add(R_GRP, T0, T6);
			st->back = jp;
			st->far_w = g->write;
			st->far_k = 3;
		} else {
			e_addi(T1, T0, g->span - 1);
			e_call_near(jit_r_tlbg[g->write]);
			st->at = e_branch(BEQ, R_GRP, X0);
		}
		st->a1 = g->span - 1;
		st->a2 = g->write;
		st->resume = jp;
		g->on = 1;
	}
}

// An access of the instruction whose code is being made (type, d: jt_site), as a member of its group if it has one:
// true, and its code is here. acc 0: its bytes loaded into reg, zero-extended; 1: reg's stored; 2: t1 = its host
// address, for a read-modify-write (jt_rmw_addr's); 3: loaded into reg, sign-extended (MOVSX).
static bool jt_grp_try(const JIns *in, int type, int d, int bytes, int acc, int reg)
{
	JSite s;
	const JGrp *g = NULL;
	int b, x, seg;
	u32 c;
	const bool wr = acc == 1 || acc == 2;
	if (jt_grp_i < 0 || !jt_site(&s, in, type, d, &b, &x, &c, &seg)) return false;
	for (int k = 0; k < jt_ngrps && !g; k++)
		if (jt_grp_i >= jt_grps[k].first && jt_grp_i <= jt_grps[k].last) g = &jt_grps[k];
	if (!g || !g->on || g->kb != s.kb || g->kx != s.kx || g->ks != s.ks || g->sc != s.sc || g->a16 != s.a16 ||
	    bytes > g->span || jt_site_diff(&s, g->lo) > (u32) (g->span - bytes) || (wr && !g->write))
		return false;
	const int delta = (int) jt_site_diff(&s, g->lo);
	if (acc == 2) e_addi(T1, R_GRP, delta);
	else if (acc == 1) {
		if (bytes == 1) e_sb(reg, R_GRP, delta);
		else if (bytes == 2) e_sh(reg, R_GRP, delta);
		else e_sw(reg, R_GRP, delta);
	} else if (acc == 3) {
		if (bytes == 1) e_lb(reg, R_GRP, delta);
		else if (bytes == 2) e_lh(reg, R_GRP, delta);
		else e_lw(reg, R_GRP, delta);
	} else {
		if (bytes == 1) e_lbu(reg, R_GRP, delta);
		else if (bytes == 2) e_lhu(reg, R_GRP, delta);
		else e_lw(reg, R_GRP, delta);
	}
	jit_stat_grp[3]++;
	return true;
}

// after the code of instructions from..to (one, or an x87 run) is made: the numbering moved on past them
static void jt_grp_step(int from, int to, const u32 *code)
{
	jt_grp_i = -1;
	if (!jt_vn_on) return;
	for (int k = from; k <= to; k++) jt_vn_step(&jt_ins[k]);
	(void) code;
}

static void jt_get_e(const JIns *in, int d, int bits, bool rmw)
{
	if (in->mod == 3) { jt_get_r(d, in->rm, bits); return; }
	if (jt_grp_try(in, 0, 0, bits / 8, rmw ? 2 : 0, d)) {   // (a group's: jt_host_load as after jt_rmw_addr)
		if (rmw) jt_host_load(d, bits / 8);
		return;
	}
	jt_ea(in, 0);
	if (rmw) { jt_rmw_addr(in, bits / 8); jt_host_load(d, bits / 8); }
	else jt_load(d, bits / 8);
}
// the r/m operand = s (after jt_get_e(..., rmw) for memory, or a plain store)
static void jt_put_e(const JIns *in, int s, int bits, bool rmw, bool zext)
{
	if (in->mod == 3) { jt_set_r(in->rm, s, bits, zext); return; }
	if (rmw) { jt_host_store(s, bits / 8); return; }
	if (jt_grp_try(in, 0, 0, bits / 8, 1, s)) return;
	jt_ea(in, 0);
	jt_store(s, bits / 8);
}

// With paging, a push of s (a0 or a guest register) as a call to its routine (jit_r_push) and a word after it as a
// compact stub's (jt_stub_compact, with no resume nor flags: the pending flags written out first), if it can be
static bool jt_push_call(int s, int bytes, int store)
{
	if (!(jt_mode & JM_PAGED) || bytes != store || bytes == 1 || jt_no_redo) return false;
	int v = s == A0 ? 0 : -1;
	for (int i = 0; i < 8; i++)
		if (s == jg[i]) v = i + 1;
	uword off = jt_cs_base + jt_cur_eip - jt_lin;
	int refund = jt_refund;
#ifdef T386_JIT_VERIFY
	refund = 0;
#endif
	if (v < 0 || off > 0xfff || refund < 0 || refund > 63) return false;
	if (jt_pf > PF_DEAD && !jt_pf_stored) {
		if (!jt_fstore_of(jt_pf, jt_pf_bits)) return false;
		jt_flags_store();
	}
	e_call_near(jit_r_push[!!(jt_mode & JM_STACK16)][bytes == 4][v]);
	E((u32) refund << 13 | (u32) off << 19);
	jt_no_redo = true;
	return true;
}
// push s (bytes: the slot; store: what is written)
static void jt_push(int s, int bytes, int store)
{
	if (jt_grp_try(NULL, 1, -bytes, store, 1, s)) {   // (a group's)
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], -bytes); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], -bytes);
		jt_no_redo = true;
		return;
	}
	if (jt_push_call(s, bytes, store)) return;
	if (jt_mode & JM_STACK16) {   // (the new SP, zero-extended: t0, kept by the store, less SS's base)
		jt_stack_ea(-bytes);
		jt_store(s, store);
		e_lw(T6, R_CPU, SEG_BASE_OFF(SEG_SS));
		e_sub(A6, T0, T6);
		jt_set_r(4, A6, 16, true);
		jt_no_redo = true;
		return;
	}
	jt_stack_ea(-bytes);
	jt_store(s, store);
	e_addi(jg[4], jg[4], -bytes);
	jt_no_redo = true;   // (real mode's far CALL and INT push again)
}
// push a, then b (n bytes each): (E)SP moved once both are stored (with paging, a fault on the second leaves the
// instruction undone, for the interpreter to do again). The second, into translated code, is done in place: the
// first may have overwritten what the instruction read (a far CALL's pointer, just above the stack).
static void jt_push2(int a, int b, int n)
{
	jt_stack_ea(-n);
	jt_store(a, n);
	jt_no_redo = true;
	jt_stack_ea(-2 * n);
	jt_store(b, n);
	if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], -2 * n); jt_set_r(4, A6, 16, false); }
	else e_addi(jg[4], jg[4], -2 * n);
	jt_no_redo = true;
}
// With paging, a pop as a call to its routine (jit_r_pop[..][..][to]) and a word after it, as jt_push_call's
static bool jt_pop_call(int to, int bytes)
{
	if (!(jt_mode & JM_PAGED) || (bytes != 2 && bytes != 4) || to < 0 || !jit_r_pop[0][bytes == 4][to]) return false;
	uword off = jt_cs_base + jt_cur_eip - jt_lin;
	int refund = jt_refund;
#ifdef T386_JIT_VERIFY
	refund = 0;
#endif
	if (off > 0xfff || refund < 0 || refund > 63) return false;
	if (jt_pf > PF_DEAD && !jt_pf_stored) {
		if (!jt_fstore_of(jt_pf, jt_pf_bits)) return false;
		jt_flags_store();
	}
	e_call_near(jit_r_pop[!!(jt_mode & JM_STACK16)][bytes == 4][to]);
	E((u32) refund << 13 | (u32) off << 19);
	return true;
}
// pop into d, zero-extended (not ESP)
static void jt_pop(int d, int bytes)
{
	int to = d == A0 ? 0 : d == A1 ? 1 : -1;
	for (int i = 0; i < 8; i++)
		if (d == jg[i]) to = i + 2;
	if (jt_grp_try(NULL, 1, 0, bytes, 0, d)) {   // (a group's)
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], bytes); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], bytes);
		return;
	}
	if (jt_pop_call(to, bytes)) return;
	jt_stack_ea(0);
	jt_load(d, bytes);
	if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], bytes); jt_set_r(4, A6, 16, false); }
	else e_addi(jg[4], jg[4], bytes);
}
static int jit_h_ldseg(CPUI386 *cpu, int s, uword sel);
static void jt_seg_load_rm(int s, int v);

// Load segment register s (DS ES FS GS in protected mode; any in real mode) with the selector in v. Protected mode:
// tiny386's set_seg (jit_h_ldseg), and if the selector is null or it would fault, the block is left before the
// instruction (nothing of it done yet), for the interpreter.
static void jt_seg_load(int s, int v)
{
	if (jt_mode & JM_PROTECTED) {
		if (v != A2) e_mv(A2, v);
		u32 *hit = NULL;
		if (jit_segc_on && s != SEG_SS && s != SEG_CS) {
			// (where the block's mode depends on the base loaded, as jit_h_ldseg has it: 1 it must be 0, 2 CS's)
			const int must = s == SEG_DS || s == SEG_ES ? ((jt_mode & JM_FLAT) ? 1 : 0) | ((jt_mode & JM_BASED) ? 2 : 0) : 0;
			e_li(A1, SEG_SEL_OFF(s) | must);
			e_call_near(jit_r_ldseg);
			hit = e_branch(BEQ, A0, X0);
		}
		e_mv(A0, R_CPU);
		e_li(A1, s | (jt_mode & (JM_FLAT | JM_BASED)) << 8);
		e_call((const void *) jit_h_ldseg);
		JStub *st = jt_stub(STUB_EXIT);
		st->at = e_branch(BNE, A0, X0);
		j_bind(hit, jp);
		return;
	}
	jt_seg_load_rm(s, v);
}

static void jt_seg_load_rm(int s, int v)   // real mode
{
	e_sw(v, R_CPU, SEG_SEL_OFF(s));
	e_slli(T6, v, 4);
	e_sw(T6, R_CPU, SEG_BASE_OFF(s));
	e_li(T6, 0xffff);
	e_sw(T6, R_CPU, SEG_LIMIT_OFF(s));
	e_sw(X0, R_CPU, SEG_FLAGS_OFF(s));
	if (s == SEG_CS && !(jt_mode & JM_CODE16)) {   // 32-bit code just after protected mode was left: 16-bit now
		e_li(T6, 1);
		e_sb(T6, R_CPU, CPU_OFF(code16));
		e_sw(X0, R_CPU, CPU_OFF(cpl));
	}
}


static void jt_interp(const JIns *in)
{
	jt_flags_store();
	e_li(A1, in->eip);
	e_addi(A2, A1, in->len);
	e_call_near(jit_r_interp);
	JStub *st = jt_stub(STUB_STOP);
	st->at = e_branch(BNE, A0, X0);
	jt_pf = PF_NONE;
}

// Self-checking blocks: before each instruction, compare its bytes with those it was translated from; a change
// sends it to the interpreter (the first one's: noted, see jit_exec).

static void jt_check_bytes(const JIns *in, const u8 *code, bool first)
{
	int lo = jt_host_hi(T0, jt_cs_base + in->eip + jt_phys_off);
	if (lo + 15 > 2047) {   // (an instruction has 15 bytes at most: the loads' offsets must stay in 12 bits)
		e_addi(T0, T0, lo);
		lo = 0;
	}
	JStub *st = jt_stub(first ? STUB_CHECK0 : STUB_EXIT);
	st->eip = in->eip;
	int k = in->op_dyn, nb = 0, len = in->imm_dyn ? in->imm_at : in->len;   // (a rewritten immediate may change;
	                                                                        // a rewritten Jcc checks its opcode)
	while (k < len) {
		int c = len - k >= 4 ? 4 : len - k >= 2 ? 2 : 1;
		u32 v = code[k] | (c > 1 ? (u32) code[k + 1] << 8 : 0) | (c > 2 ? (u32) code[k + 2] << 16 | (u32) code[k + 3] << 24 : 0);
		if (c == 4) e_lw(T1, T0, lo + k); else if (c == 2) e_lhu(T1, T0, lo + k); else e_lbu(T1, T0, lo + k);
		e_li(T2, v);
		u32 *br = e_branch(BNE, T1, T2);
		if (nb == 0) st->at = br; else st->more[nb - 1] = br;
		nb++;
		k += c;
	}
}

// Leave for the x86 address in a1: through the indirect jump cache, else the dispatcher. The CS base is the block's
// (csreg -1), or in csreg after a far transfer. With paging, entries have the CS base xor the TLB in use (r_map: the
// privilege level's, as the page may be a supervisor one), and go when the TLB is flushed (jit_ijc_unmap).
static void e_jump_abs(const u32 *target)   // (through ra)
{
	u32 t = (u32) (uintptr_t) target;
	s32 lo = (s32) (t << 20) >> 20;
	e_lui(RA, t - (u32) lo);
	e_jalr(X0, RA, lo);
}

// on to the block at CS:a1 (CS based at csreg, or at the block's CS base if -1) through the indirect jump cache,
// or leave for the dispatcher: jit_r_ijc with t0 the linear address, t6 the entry's CS key, a3 the mode
static void jt_ijc_exit(int csreg)
{
	bool paged = jt_mode & JM_PAGED;
	if (csreg >= 0) {
		e_add(T0, A1, csreg);
		if (paged) e_xor(T6, csreg, R_MAP); else e_mv(T6, csreg);
	} else if (jt_cs_base) {
		e_li(T6, jt_cs_base);
		e_add(T0, A1, T6);
		if (paged) e_xor(T6, T6, R_MAP);
	} else {
		e_mv(T0, A1);
		e_mv(T6, paged ? R_MAP : X0);
	}
	e_li(A3, jt_mode);
	e_jump_abs(jit_r_ijc);
}

// d = the instruction's immediate (v, as translated), or, if the program rewrites it (in->imm_dyn), read where it is
static void jt_imm(const JIns *in, int d, u32 v)
{
	if (!in->imm_dyn) { e_li(d, v); return; }
	const int lo = jt_host_hi(d, jt_cs_base + in->eip + jt_phys_off + in->imm_at);
	if (in->imm_sz == 4) e_lw(d, d, lo);
	else if (in->imm_sz == 2) e_lhu(d, d, lo);
	else if (!in->two && in->op == 0x83) e_lb(d, d, lo);   // (sign-extended, as v)
	else e_lbu(d, d, lo);
}

static uword jt_target(const JIns *in, u32 disp)
{
	uword t = in->eip + in->len + disp;
	return (jt_mode & JM_CODE16) ? (t & 0xffff) : t;
}

// The x87 forms with quick inline code (the frequent ones, on registers kept as singles): their helper for the rest
static const void *jt_fpu_reg_fn(int esc, int g)
{
	if ((esc == 0 || esc == 4 || esc == 6) && jt_fpu_reg_helper[g]) return jt_fpu_reg_helper[g];
	return esc == 1 && g == 0 ? (const void *) t386_fpu_fld_reg : esc == 1 && g == 1 ? (const void *) t386_fpu_fxch_reg :
	       esc == 5 && g == 2 ? (const void *) t386_fpu_fst_reg : esc == 5 && g == 3 ? (const void *) t386_fpu_fstp_reg :
	       (const void *) t386_fpu_reg;
}
// What a translated x87 instruction needs of the registers and does to them (K_FPU's ways, in their order);
// known false: not followed (jit_h_fpu's instructions, and the register forms t386_fpu_reg does but for the compares)
static bool jt_fpu_reg_form(int esc, int g, int i);
static struct JtTagUse jt_fpu_tag_use(const JIns *in)
{
	struct JtTagUse u = { 0, 0, 0, 0, true };
	const int esc = in->op - 0xd8, g = in->reg, i = in->rm;
	if (in->mod != 3) {
		switch (jt_fpu_form(esc, g).how) {
		case FF_LD: u.empty = 0x80; u.d = -1; break;
		case FF_ARITH: u.full = 1; u.d = g == 3; break;   // (group 3: FCOMP, FICOMP)
		case FF_ARITHG: case FF_ST: u.full = 1; break;
		case FF_STP: u.full = 1; u.d = 1; break;
		case FF_LDCW: case FF_STCW: break;
		default: u.known = false;
		}
		return u;
	}
	if (jt_fpu_reg_form(esc, g, i)) {
		const void *fn = jt_fpu_reg_fn(esc, g);
		if (esc == 1 && g == 5 && (i == 0 || i == 6)) u.empty = 0x80, u.d = -1;   // FLD1, FLDZ
		else if (fn == (const void *) t386_fpu_fld_reg) u.full = 1u << i, u.empty = 0x80, u.d = -1;
		else if (fn == (const void *) t386_fpu_fst_reg || fn == (const void *) t386_fpu_fstp_reg)
			u.full = 1, u.fill = 1u << i, u.d = fn == (const void *) t386_fpu_fstp_reg;
		else if (fn != (const void *) t386_fpu_reg) u.full = 1 | 1u << i, u.d = esc == 6;   // arithmetic (DE: popped), FXCH
		// t386_fpu_reg's own: a compare takes an empty register as it comes (flags, and its pops all the same)
		else if ((esc == 0 && g == 2) || (esc == 5 && g == 4) || (esc == 1 && g == 4 && i >= 4)) ;   // FCOM FUCOM FTST FXAM
		else if ((esc == 0 && g == 3) || (esc == 5 && g == 5)) u.d = 1;   // FCOMP FUCOMP
		else if (esc == 6 && g == 3 && i == 1) u.d = 2;   // FCOMPP
		else if (esc == 1 && g == 4) u.fill = 1;   // FCHS FABS: ST(0) holds something after them, whatever it was
		else if (esc == 1 && g == 5) u.d = -1;   // the other constants: a push, checked by t386_fpu_reg itself
		else u.known = false;
		return u;
	}
	if (!(in->op == 0xdf && g == 4 && i == 0)) u.known = false;   // (FNSTSW AX: nothing)
	return u;
}
// FIST / FISTP's inexact flag. The source is a finite single below 2^30. If it had a fraction, the rounded
// integer fits exactly in a single. Otherwise converting back recovers the source.
// d = 20h if a fraction went, else 0: for after the store, as the helpers give it (a1)
static void jt_fist_inexact(int d, int src, int rounded)
{
	e_fcvt_s_w(1, rounded);
	e_feq_s(d, src, 1);
	e_xori(d, d, 1);
	e_slli(d, d, 5);
}
// the flag set here (a run's code, after its store)
static void jt_fist_precision(int src, int rounded)
{
	e_fcvt_s_w(1, rounded);
	e_feq_s(T6, src, 1);
	u32 *exact = e_branch(BNE, T6, X0);
	e_lhu(T6, A0, jt_fl.sw);
	e_ori(T6, T6, 0x20);
	e_sh(T6, A0, jt_fl.sw);
	j_bind(exact, jp);
}

// in's quick code (a memory operand in a1 already; a value to store left in a0), its helper's call after it for the
// rest (jt_fpu_slow); false, nothing made: in has none
static bool jt_fpu_core(const JIns *in, bool make)
{
	const u8 b = in->op;
	if (in->mod != 3) {
		const struct JitFpuForm ff = jt_fpu_form(b - 0xd8, in->reg);
		if (ff.how == FF_ARITHG && jt_fpu_single()) {   // FADD.. m32: ST(0) op= the operand
			if (!make) return true;
			jt_fpu_begin();
			jt_fpu_cw_as_translated();
			jt_fpu_kept(A3);
			jt_fpu_nz(A1);
			jt_fpu_sb(A2, A5, A3);
			jt_fpu_arith(in->reg, T2, A2, A1);   // (t2: a call's to change, nothing kept in it here)
			e_sw(T2, A5, jt_fl.sb);
			jt_fpu_dirty(A3);
			jt_fpu_slow(ff.fn, -1, -1);
			return true;
		}
		if (b == 0xda && jit_x87fi && jt_fpu_f32_helper[in->reg] && jt_fpu_single()) {   // FIADD.. m32: as FADD.. m32 with the
			if (!make) return true;                                          // integer as a single, if exactly one
			jt_fpu_begin();
			jt_fpu_cw_as_translated();
			jt_fpu_kept(A3);
			e_srai(T6, A1, 24);   // (-2^24 .. 2^24 - 1: fcvt.s.w exact, as FILD's)
			e_addi(T6, T6, 1);
			e_sltiu(T6, T6, 2);
			jt_fslow_if(BEQ, T6, X0);
			e_fcvt_s_w(1, A1);
			e_fmv_x_w(A6, 1);
			jt_fpu_sb(A2, A5, A3);
			jt_fpu_arith(in->reg, T2, A2, A6);
			e_sw(T2, A5, jt_fl.sb);
			jt_fpu_dirty(A3);
			jt_fpu_slow((const void *) t386_fpu_arith_i32v, -1, in->reg);
			return true;
		}
		if (ff.how == FF_LD && ff.bytes == 4 && b == 0xd9) {   // FLD m32: pushed
			if (!make) return true;
			jt_fpu_begin();
			jt_fpu_nz(A1);
			e_addi(A3, A3, -1);
			e_andi(A3, A3, 7);
			jt_fpu_sb(X0, A5, A3);
			e_sw(A1, A5, jt_fl.sb);
			jt_fpu_mark(A3);
			jt_fpu_set_top(A3);
			jt_fpu_tag_change(-1, 0);
			jt_fpu_slow(ff.fn, -1, -1);
			return true;
		}
		if (ff.how == FF_LD && ff.bytes == 4 && b == 0xdb) {   // FILD m32: pushed as a single, if exactly one
			if (!make) return true;
			jt_fpu_begin();
			e_srai(T6, A1, 24);   // (-2^24 .. 2^24 - 1: fcvt.s.w exact, as t386_fpu_ld_int's)
			e_addi(T6, T6, 1);
			e_sltiu(T6, T6, 2);
			jt_fslow_if(BEQ, T6, X0);
			e_fcvt_s_w(0, A1);
			e_fmv_x_w(A1, 0);
			e_addi(A3, A3, -1);
			e_andi(A3, A3, 7);
			jt_fpu_sb(X0, A5, A3);
			e_sw(A1, A5, jt_fl.sb);
			jt_fpu_mark(A3);
			jt_fpu_set_top(A3);
			jt_fpu_tag_change(-1, 0);
			jt_fpu_slow(ff.fn, -1, -1);
			return true;
		}
		if ((ff.how == FF_ST || ff.how == FF_STP) && ff.bytes == 4 && b == 0xd9) {   // FST(P) m32: ST(0) kept as a single
			if (!make) return true;
			jt_fpu_begin();
			jt_fpu_kept(A3);
			jt_fpu_sb(X0, A5, A3);
			e_lw(A0, A5, jt_fl.sb);
			jt_fpu_slow(ff.fn, -1, -1);   // (back here with the helper's a0)
			return true;
		}
		if ((ff.how == FF_ST || ff.how == FF_STP) && ff.bytes == 4 && b == 0xdb && jt_fpu_single()) {
			// FIST(P) m32: ST(0) kept as a single, below 2^30 (t386_hw_f32_to_i32's test), by fcvt.w.s in the
			// rounding mode of the translation
			if (!make) return true;
			jt_fpu_begin();
			jt_fpu_cw_as_translated();
			jt_fpu_kept(A3);
			jt_fpu_sb(A2, A5, A3);
			e_srli(T6, A2, 23);
			e_andi(T6, T6, 0xff);
			e_sltiu(T6, T6, 127 + 30);
			jt_fslow_if(BEQ, T6, X0);
			e_fmv_w_x(0, A2);
			e_fcvt_w_s(A0, 0, jt_x87_rm[(jt_x87_cw >> 10) & 3]);
			jt_fist_inexact(A1, 0, A0);
			jt_fpu_slow(ff.fn, -1, -1);
			return true;
		}
		return false;
	}
	const int esc = b - 0xd8, g = in->reg, i = in->rm;
	if (b == 0xd9 && g == 5 && (i == 0 || i == 6)) {   // FLD1, FLDZ: a single pushed
		if (!make) return true;
		jt_fpu_begin();
		e_addi(A3, A3, -1);
		e_andi(A3, A3, 7);
		jt_fpu_sb(X0, A5, A3);
		e_li(T0, i == 0 ? 0x3f800000 : 0);
		e_sw(T0, A5, jt_fl.sb);
		jt_fpu_mark(A3);
		jt_fpu_set_top(A3);
		jt_fpu_tag_change(-1, 0);
		return true;
	}
	const void *fn = jt_fpu_reg_fn(esc, g);
	const bool arith = (esc == 0 || esc == 4 || esc == 6) && jt_fpu_reg_helper[g];
	if (arith && jt_fpu_single()) {   // ST(0) or ST(i) = ST(0) op ST(i), DE's popped
		if (!make) return true;
		jt_fpu_begin();
		jt_fpu_cw_as_translated();
		jt_fpu_kept(A3);
		jt_fpu_sti(A6, i);
		jt_fpu_kept(A6);
		jt_fpu_sb(A2, A5, A3);
		jt_fpu_sb(T0, A1, A6);
		jt_fpu_arith(g, T2, A2, T0);
		e_sw(T2, esc ? A1 : A5, jt_fl.sb);
		jt_fpu_dirty(esc ? A6 : A3);
		if (esc == 6) {
			e_addi(A3, A3, 1);
			jt_fpu_set_top(A3);
			jt_fpu_tag_change(1, 0);
		}
	} else if (fn == (const void *) t386_fpu_fxch_reg) {   // both kept as singles, swapped
		if (!make) return true;
		jt_fpu_begin();
		jt_fpu_kept(A3);
		jt_fpu_sti(A6, i);
		jt_fpu_kept(A6);
		jt_fpu_sb(A2, A5, A3);
		jt_fpu_sb(T0, A1, A6);
		e_sw(T0, A5, jt_fl.sb);
		e_sw(A2, A1, jt_fl.sb);
		jt_fpu_dirty(A3);
		jt_fpu_dirty(A6);
	} else if (fn == (const void *) t386_fpu_fld_reg) {   // ST(i) kept as a single, pushed
		if (!make) return true;
		jt_fpu_begin();
		jt_fpu_sti(A6, i);
		jt_fpu_kept(A6);
		jt_fpu_sb(T0, A1, A6);
		e_addi(A3, A3, -1);
		e_andi(A3, A3, 7);
		jt_fpu_sb(X0, A5, A3);
		e_sw(T0, A5, jt_fl.sb);
		jt_fpu_mark(A3);
		jt_fpu_set_top(A3);
		jt_fpu_tag_change(-1, 0);
	} else if (fn == (const void *) t386_fpu_fst_reg || fn == (const void *) t386_fpu_fstp_reg) {
		// FST(P) ST(i): ST(0) kept as a single, copied
		if (!make) return true;
		jt_fpu_begin();
		jt_fpu_kept(A3);
		jt_fpu_sti(A6, i);
		jt_fpu_sb(A2, A5, A3);
		jt_fpu_sb(X0, A1, A6);
		e_sw(A2, A1, jt_fl.sb);
		jt_fpu_mark(A6);
		jt_fpu_tag_change(g == 3, 1u << i);
		if (g == 3) {
			e_addi(A3, A3, 1);
			jt_fpu_set_top(A3);
		}
	} else {
		return false;
	}
	jt_fpu_slow(fn, esc << 3 | g, i);
	return true;
}

// The quick code of each x87 form used is made once (per rounding mode), as a routine blocks call, in a pool after
// each copy of the routines (jit_make_routines: within a call's reach of the blocks that use it), the first time a
// block needs it there: a call instead of ~30 words in each block (the code cache's lines go further; in x87-heavy
// programs most translated code is x87 instructions). The helper's call in it for the rest, the return address kept.
static u32 *jit_x87_routine_of(const JIns *in)
{
	const u32 key = 1u << 31 | (u32) in->op << 16 | (in->mod == 3) << 15 | in->reg << 12 | (in->mod == 3 ? in->rm : 0) << 8 |
			((jt_x87_cw >> 8) & 0xf);   // (PC and RC: the translation's)
	unsigned h = (key ^ key >> 9 ^ key >> 17) & (JIT_X87_MEMO - 1);
	for (unsigned k = 0; k < JIT_X87_MEMO; k++, h = (h + 1) & (JIT_X87_MEMO - 1)) {
		if (jit_x87_memo[h].key == key) return jit_x87_memo[h].code;
		if (!jit_x87_memo[h].key) break;
	}
	if (jit_x87_memo[h].key || !jit_x87_free) return NULL;   // (full)
	u32 *const save_jp = jp, *const save_limit = jlimit;
	const bool save_over = joverflow;
	u32 *code = jp = jit_x87_free;
	jlimit = jit_x87_end;
	joverflow = false;
	jt_x87_routine = true;
	jt_fpu_core(in, true);
	if (jt_x87_routine) e_jalr(X0, RA, 0);   // (no helper: the return not made yet)
	jt_x87_routine = false;
	const bool ok = !joverflow;
	u32 *const end = jp;
	jp = save_jp, jlimit = save_limit, joverflow = save_over;
	if (!ok) {   // the pool is full
		jit_x87_free = NULL;
		return NULL;
	}
	jit_sync_later(code, (u8 *) end - (u8 *) code);   // (made while translating: the dispatcher's)
	jit_x87_free = end;
	jit_x87_memo[h].key = key;
	jit_x87_memo[h].code = code;
	return code;
}
// in's quick code: its routine r called, or in place (no room in the pool); false: in has none
static bool jt_fpu_call_core(const JIns *in, u32 *r)
{
	if (!jt_fpu_core(in, false)) return false;
	if (r) e_call_near(r);
	else jt_fpu_core(in, true);
	return true;
}

// 32-bit DIV / IDIV of a 64-bit dividend hi:lo (EDX:EAX) by d, from translated code (K_MULDIV): the quotient, and the
// remainder in jit_div_rem; jit_div_fault 1 if the CPU raises #DE instead (d 0, or a quotient that doesn't fit)
static u32 jit_div_rem, jit_div_fault;
static u32 jit_h_div64(u32 lo, u32 hi, u32 d, u32 sgn)
{
	const uint64_t n = (uint64_t) hi << 32 | lo;
	jit_div_fault = 1;
	if (!d) return 0;
	if (sgn) {
		const int64_t sn = (int64_t) n, sd = (s32) d;
		if (sn == INT64_MIN && sd == -1) return 0;
		const int64_t q = sn / sd;
		if (q != (s32) q) return 0;
		jit_div_rem = (u32) (sn % sd);
		jit_div_fault = 0;
		return (u32) q;
	}
	const uint64_t q = n / d;
	if (q >> 32) return 0;
	jit_div_rem = (u32) (n % d);
	jit_div_fault = 0;
	return (u32) q;
}

// REP MOVS / STOS from translated code (K_REPSTR), a page's part at a time (both sides plain RAM): bytes of elements
// of n (kind & 7) at host address d, from s (MOVS: element by element where they overlap with d after s, as the CPU
// does, else as memcpy) or of the value s (kind & 0x100: STOS); with DF set (kind & 0x400) d and s are the highest
// element's and the elements go down from there, one by one. Returns bytes.
static u32 jit_h_repstr(u8 *d, uintptr_t s, u32 bytes, u32 kind)
{
	const u32 n = kind & 7;
	if (kind & 0x400) {   // DF set: d (and s) the highest element's, the elements down from there
		if (kind & 0x100) d -= bytes - n;   // (STOS: the same bytes whichever way they go)
		else {
			const u8 *src = (const u8 *) s;
			for (u32 i = 0; i < bytes; i += n) { u32 v; memcpy(&v, src - i, n); memcpy(d - i, &v, n); }
			return bytes;
		}
	}
	if (kind & 0x100) {
		if (n == 1) { memset(d, (int) s, bytes); return bytes; }
		for (u32 i = 0; i < bytes; i += n) memcpy(d + i, &s, n);   // (little-endian: the low n bytes)
		return bytes;
	}
	const u8 *src = (const u8 *) s;
	if (d + bytes <= src || d >= src + bytes || d < src) { memmove(d, src, bytes); return bytes; }   // (d before s:
	for (u32 i = 0; i < bytes; i += n) { u32 v; memcpy(&v, src + i, n); memcpy(d + i, &v, n); }   // as forwards)
	return bytes;
}

// REP MOVS / STOS between plain RAM and the VGA window (A0000-BFFFF), what jt_repstr's fast way doesn't take (not
// RAM): tried before the interpreter, without paging and with DF clear. jit_repio_regs: ECX, ESI, EDI in and out;
// kind: the element's bytes | 0x100 MOVS | 0x200 16-bit addresses | the source segment << 12; v: STOS's value.
// Each element as the interpreter writes or reads it (fast_io_write / fast_io_read: t386_vga_ext.h's fast paths,
// else tiny386's callbacks), the text modes' bulk write for a MOVS into the window. 1 if done, 0 to the interpreter
// (RAM with translated code to write, the A20 gate's wrapping, a 64 KB wrap, ...)
bool t386_vga_text_write_string(uint32_t off, const uint8_t *buf, int len);   // (t386_vga_ext.h)
static bool repio_pages(uword a, u32 bytes, bool write)   // plain RAM (to write: without translated code)?
{
	for (uword p = a >> 12; p <= (a + bytes - 1) >> 12; p++)
		if (write ? t386_pagemap[p] != PM_RAM : (s8) t386_pagemap[p] < 0) return false;
	return true;
}
static u32 jit_repio_regs[3];
static int jit_h_repio(CPUI386 *cpu, u32 kind, u32 v)
{
	const u32 n = kind & 7, a16 = kind & 0x200;
	const bool movs = kind & 0x100;
	const u32 m = a16 ? 0xffff : 0xffffffff;
	const u32 cnt = jit_repio_regs[0] & m, si = jit_repio_regs[1] & m, di = jit_repio_regs[2] & m;
	if (!cnt || cnt > 0x40000 || (cpu->cr0 & 0x80000000) || (cpu->flags & DF)) return 0;   // (forwards only)
	const u32 bytes = cnt * n;
	if (a16 && (di + bytes > 0x10000 || (movs && si + bytes > 0x10000))) return 0;
	const uword d = cpu->seg[SEG_ES].base + di, sl = movs ? cpu->seg[(kind >> 12) & 7].base + si : 0;
	const bool pm = cpu->cr0 & 1;
	u8 *mem = (u8 *) cpu->phys_mem;
	// [a, a + bytes) within [lo, hi), not wrapping past 4 GB (a + bytes would: a source at FFFFFFF0 passed as low RAM)
#define REPIO_IN(a, lo, hi) ((a) >= (lo) && (a) < (hi) && bytes <= (hi) - (a))
#define REPIO_RAM(a, write) ((REPIO_IN(a, 0, 0xa0000) || (pm && REPIO_IN(a, 0x100000, (uword) cpu->phys_mem_size))) && \
	                     repio_pages(a, bytes, write))
	if (REPIO_IN(d, 0xa0000, 0xc0000) && (!movs || REPIO_RAM(sl, false))) {   // into the window
		extern uint32_t t386_screen_copies;
		if (t386_vga_fw.kind == T386_FW_LINEAR && REPIO_IN(d, 0xa0000, 0xb0000)) {
			// mode 13h, all four planes written: video memory's bytes are the window's, at once (a picture drawn
			// in the program's memory and copied to the screen, 64000 bytes a frame: a 3D game's "screen
			// buffered" mode, element by element 5% of its time)
			u8 *const to = t386_vga_fw.ram + (d - 0xa0000);
			if (d == 0xa0000) t386_screen_copies++;
			if (movs) memcpy(to, mem + sl, bytes);
			else if (n == 1) memset(to, (int) v, bytes);
			else for (u32 i = 0; i < bytes; i += n) memcpy(to + i, &v, n);
		} else if (!movs || !t386_vga_text_write_string(d - 0xa0000, mem + sl, bytes))
			for (u32 i = 0; i < bytes; i += n) {
				u32 x = v;
				if (movs) { x = 0; memcpy(&x, mem + sl + i, n); }
				fast_io_write(cpu, d + i, n, x);
			}
	} else if (movs && REPIO_IN(sl, 0xa0000, 0xc0000) && REPIO_RAM(d, true)) {   // out of it, into RAM
		for (u32 i = 0; i < bytes; i += n) {
			const u32 x = fast_io_read(cpu, sl + i, n);
			memcpy(mem + d + i, &x, n);
		}
	} else {
		return 0;
	}
#undef REPIO_RAM
#undef REPIO_IN
	jit_repio_regs[0] &= ~m;
	if (movs) jit_repio_regs[1] = (jit_repio_regs[1] & ~m) | ((si + bytes) & m);
	jit_repio_regs[2] = (jit_repio_regs[2] & ~m) | ((di + bytes) & m);
	return 1;
}

// REPE / REPNE CMPS, SCAS from translated code (K_REPCMP), the same way: compares the elements of n (kind & 7) at
// host address s (CMPS; SCAS, kind & 0x100: the value s) with those at d, at most bytes of them, until one pair is
// unequal (REPE, kind & 0x200) or equal (REPNE); with DF set (kind & 0x400) from the highest element down. Returns
// the bytes compared; the last pair in jit_cmp_l (s's side),
// jit_cmp_r, and jit_cmp_more 1 if the repeat goes on (no pair stopped it: the count decides)
static u32 jit_cmp_l, jit_cmp_r, jit_cmp_more;
static u32 jit_h_repcmp(const u8 *d, uintptr_t s, u32 bytes, u32 kind)
{
	const u32 n = kind & 7, mask = n == 4 ? 0xffffffff : n == 2 ? 0xffff : 0xff;
	const bool scas = kind & 0x100, repe = kind & 0x200;
	const int step = kind & 0x400 ? -(int) n : (int) n;   // (DF set: down from the highest element)
	const u8 *src = (const u8 *) s;
	u32 i = 0, l = (u32) s & mask, r;
	int at = 0;
	bool eq;
	do {
		r = 0;
		memcpy(&r, d + at, n);
		if (!scas) { l = 0; memcpy(&l, src + at, n); }
		i += n;
		at += step;
		eq = l == r;
	} while (eq == repe && i < bytes);
	jit_cmp_l = l;
	jit_cmp_r = r;
	jit_cmp_more = eq == repe;
	return i;
}

// a1 = min(a1, t0)
static void jt_min_a1(void)
{
	u32 *k = e_branch(BGEU, T0, A1);
	e_mv(A1, T0);
	j_bind(k, jp);
}

// the linear address of seg:(E)SI or (E)DI (reg 6 or 7) into d, the bytes in a1 cut to what is left of its page
// (and of its 64 KB with a 16-bit address: the next part starts at offset 0, as the CPU wraps; with DF set, a5, what
// is left below it down to its page's start, or offset 0: the next part starts at the top), and to slow (the
// K_REPSTR's) unless that page is plain RAM (write: without translated code), and in real mode below 1 MB
// (misaligned is fine: jit_h_repstr copies with memcpy; a1 may come out no whole element, see jt_rep_parts). With
// paging, d is then its host address through the fast path's TLB, a miss walking the page tables and filling it
// (jit_h_reptlb); a fault, not RAM, or a write to a page with translated code (ftlb_miss gives such pages no write
// entry) to slow
static void jt_repstr_side(const JIns *in, int d, int reg, int seg, int n, bool write, u32 **slow, int *ns)
{
	const bool paged = jt_mode & JM_PAGED;
	if (in->adsz16) {   // (a5: DF, jt_rep_count. Set: down to offset 0, the bytes to the element's end)
		jt_zext(d, jg[reg], 16);
		e_li(T0, 0x10000);
		e_sub(T0, T0, d);
		u32 *fw = e_branch(BEQ, A5, X0);
		if (n > 1) {   // (down: the element at d not across 64 KB's end)
			e_li(T1, 0x10000 - n);
			slow[(*ns)++] = e_branch(BLTU, T1, d);
		}
		e_addi(T0, d, n);
		j_bind(fw, jp);
		jt_min_a1();
	} else {
		e_mv(d, jg[reg]);
	}
	jt_add_base(d, seg, T6);
	e_slli(T6, d, 20);
	e_srli(T6, T6, 20);
	e_li(T0, 0x1000);
	e_sub(T0, T0, T6);
	u32 *fw = e_branch(BEQ, A5, X0);
	if (n > 1) {   // (DF set: the element at d not across its page's end)
		e_li(T1, 0x1000 - n);
		slow[(*ns)++] = e_branch(BLTU, T1, T6);
	}
	e_addi(T0, T6, n);   // (DF set: down to its page's start)
	j_bind(fw, jp);
	jt_min_a1();   // (to its page's end)
	if (!(jt_mode & JM_PROTECTED)) {   // (the A20 gate's wrapping: the interpreter's; paging needs protected mode)
		e_add(T6, d, A1);
		u32 *fw2 = e_branch(BEQ, A5, X0);
		e_addi(T6, d, n);   // (DF set: the part ends with the element at d)
		j_bind(fw2, jp);
		e_li(T0, 0x100000);
		slow[(*ns)++] = e_branch(BLTU, T0, T6);
	}
	if (paged) {   // (jit_r_tlb: t0 in, t1 out, t6 and a6 used)
		e_mv(T0, d);
		e_call_near(jit_r_tlb[write][0]);
		u32 *hit = e_branch(BNE, T1, X0);
		e_mv(A0, d);   // a miss: the page tables walked and the TLB filled (jit_h_reptlb), else to slow
		e_call(write ? (const void *) jit_h_reptlb_w : (const void *) jit_h_reptlb_r);
		slow[(*ns)++] = e_branch(BEQ, A0, X0);
		e_mv(T1, A0);
		j_bind(hit, jp);
		e_mv(d, T1);
		return;
	}
	e_srli(T6, d, 12);
	e_add(T6, T6, R_MAP);
	e_lb(T6, T6, 0);
	slow[(*ns)++] = write ? e_branch(BNE, T6, X0) : e_branch(BLT, T6, X0);
	e_add(d, d, R_MEM);   // (its host address)
}

// REP string instructions (K_REPSTR, K_REPCMP), a part at a time: the count into a0 (none: to *none, nothing
// done), DF into a5 (0 up, 1 down: kept to the end), a1 = its bytes, at most a page's worth (the sides cut it
// further: jt_repstr_side)
static void jt_rep_count(const JIns *in, int sh, u32 **none, u32 **slow, int *ns)
{
	if (in->adsz16) jt_zext(A0, jg[1], 16); else e_mv(A0, jg[1]);
	*none = e_branch(BEQ, A0, X0);
	e_lw(T6, R_CPU, CPU_OFF(flags));
	e_andi(T6, T6, DF);
	e_srli(A5, T6, 10);   // a5: DF (1: down)
	e_li(T0, 0x1000 >> sh);
	u32 *k = e_branch(BGEU, T0, A0);
	e_mv(A0, T0);
	j_bind(k, jp);
	e_slli(A1, A0, sh);
}

// ... after the sides: a1 whole elements, slow if not one (an element across a page's or 64 KB's end)
static void jt_rep_parts(int n, u32 **slow, int *ns)
{
	if (n > 1) e_andi(A1, A1, -n);
	slow[(*ns)++] = e_branch(BEQ, A1, X0);
}

// ... a0 bytes done: (E)DI and/or (E)SI on by them (back with DF set), the count down by their elements; t1 = the
// count left
static void jt_rep_done(const JIns *in, int sh, bool di, bool si)
{
	e_sub(A4, X0, A5);   // a4: the bytes, negated with DF set (a5 1; not t6: jt_set_r's)
	e_xor(A4, A0, A4);
	e_add(A4, A4, A5);
	for (int r = 7; r >= 6; r--) {
		if (r == 7 ? !di : !si) continue;
		e_add(T2, jg[r], A4);
		if (in->adsz16) jt_set_r(r, T2, 16, false); else e_mv(jg[r], T2);
	}
	e_srli(T1, A0, sh);
	e_sub(T2, jg[1], T1);
	if (in->adsz16) jt_set_r(1, T2, 16, false); else e_mv(jg[1], T2);
	if (in->adsz16) jt_zext(T1, jg[1], 16); else e_mv(T1, jg[1]);
}

// REP MOVS, STOS (jit_h_repstr), LODS (the last element into AL/AX/EAX), a page's part at a time while the count
// lasts, up or (DF set) down; the interpreter takes over (the rest) where a part isn't plain RAM, ...
static void jt_repstr(const JIns *in, int bits)
{
	const u8 b = in->op;
	const int n = (b & 1) ? bits / 8 : 1, sh = n == 1 ? 0 : n == 2 ? 1 : 2;
	const bool movs = b <= 0xa5, lods = b >= 0xac;
	jt_flags_store();   // (both ways: the interpreter's needs them, and after it the flags are in cpu->cc)
	u32 *slow[12], *none;
	int ns = 0;
	const u32 *top = jp;
	jt_rep_count(in, sh, &none, slow, &ns);
	if (!lods) jt_repstr_side(in, A2, 7, SEG_ES, n, true, slow, &ns);   // (host addresses: a2 the destination,
	if (movs || lods) jt_repstr_side(in, A3, 6, in->seg >= 0 ? in->seg : SEG_DS, n, false, slow, &ns);   // a3 the
	else jt_get_r(A3, 0, n * 8);                                                                         // source)
	jt_rep_parts(n, slow, &ns);
	if (lods) {   // (the last element: the part's highest, or with DF set its lowest)
		e_add(T0, A3, A1);
		e_addi(T0, T0, -n);
		u32 *fw = e_branch(BEQ, A5, X0);
		e_sub(T0, A3, A1);
		e_addi(T0, T0, n);
		j_bind(fw, jp);
		if (n == 4) e_lw(T2, T0, 0); else if (n == 2) e_lhu(T2, T0, 0); else e_lbu(T2, T0, 0);
		jt_set_r(0, T2, n * 8, true);
		e_mv(A0, A1);
	} else {
		e_mv(T1, A1);
		e_mv(A0, A2);
		e_mv(A2, T1);
		e_mv(A1, A3);
		e_li(A3, n | (movs ? 0 : 0x100));
		e_slli(T6, A5, 10);   // (DF set: 0x400)
		e_or(A3, A3, T6);
		e_call((const void *) jit_h_repstr);   // (a0: the bytes)
	}
	jt_rep_done(in, sh, !lods, movs || lods);
	e_branch_to(BNE, T1, X0, top);   // more: the next part
	u32 *done = e_jump();
	for (int k = 0; k < ns; k++) j_bind(slow[k], jp);
	u32 *done3 = NULL;
	if (!lods) {   // the VGA window and RAM (jit_h_repio), else the interpreter
		const uword regs = (uword) (uintptr_t) jit_repio_regs;
		e_li(T0, regs);
		e_sw(jg[1], T0, 0);
		e_sw(jg[6], T0, 4);
		e_sw(jg[7], T0, 8);
		if (!movs) jt_get_r(A2, 0, n * 8);
		e_li(A1, n | (movs ? 0x100 : 0) | (in->adsz16 ? 0x200 : 0) | (in->seg >= 0 ? in->seg : SEG_DS) << 12);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_repio);
		u32 *no = e_branch(BEQ, A0, X0);
		e_li(T0, regs);
		e_lw(jg[1], T0, 0);
		e_lw(jg[6], T0, 4);
		e_lw(jg[7], T0, 8);
		done3 = e_jump();
		j_bind(no, jp);
	}
	jt_interp(in);
	u32 *done2 = e_jump();
	j_bind(none, jp);
	j_bind(done, jp);
	j_bind(done2, jp);
	if (done3) j_bind(done3, jp);
}

// REPE / REPNE CMPS, SCAS (jit_h_repcmp), the same way: the flags those of the last pair compared (in cpu->cc
// after it, both ways)
static void jt_repcmp(const JIns *in, int bits)
{
	const u8 b = in->op;
	const int n = (b & 1) ? bits / 8 : 1, sh = n == 1 ? 0 : n == 2 ? 1 : 2;
	const bool cmps = b <= 0xa7;
	jt_flags_store();
	u32 *slow[12], *none;
	int ns = 0;
	const u32 *top = jp;
	jt_rep_count(in, sh, &none, slow, &ns);
	jt_repstr_side(in, A2, 7, SEG_ES, n, false, slow, &ns);
	if (cmps) jt_repstr_side(in, A3, 6, in->seg >= 0 ? in->seg : SEG_DS, n, false, slow, &ns);
	else jt_get_r(A3, 0, n * 8);
	jt_rep_parts(n, slow, &ns);
	e_mv(T1, A1);
	e_mv(A0, A2);
	e_mv(A2, T1);
	e_mv(A1, A3);
	e_li(A3, n | (cmps ? 0 : 0x100) | (in->rep == 1 ? 0x200 : 0));
	e_slli(T6, A5, 10);   // (DF set: 0x400)
	e_or(A3, A3, T6);
	e_call((const void *) jit_h_repcmp);   // (a0: the bytes)
	jt_rep_done(in, sh, true, cmps);
	e_lw_abs(T2, &jit_cmp_l);
	jt_sext(F_SRC1, T2, n * 8);
	e_lw_abs(T2, &jit_cmp_r);
	jt_sext(F_SRC2, T2, n * 8);
	e_sub(F_DST, F_SRC1, F_SRC2);
	jt_sext(F_DST, F_DST, n * 8);
	jt_set_pf(PF_SUB, n * 8);
	jt_flags_store();
	e_lw_abs(T2, &jit_cmp_more);
	u32 *stop = e_branch(BEQ, T2, X0);   // a pair ended it
	e_branch_to(BNE, T1, X0, top);       // else the count: the next part
	j_bind(stop, jp);
	u32 *done = e_jump();
	for (int k = 0; k < ns; k++) j_bind(slow[k], jp);
	jt_interp(in);
	u32 *done2 = e_jump();
	j_bind(none, jp);
	j_bind(done, jp);
	j_bind(done2, jp);
	jt_pf = PF_NONE;
}

static JIT_SMALL void jt_emit(const JIns *in)
{
	int bits = in->opsz16 ? 16 : 32;
	u8 b = in->op;
	bool live = in->fl_live;
	switch (in->kind) {
	case K_NOP:
		break;
	case K_ALU: {
		int op, form;   // form: 0 E,G  1 G,E  2 A,imm  3 E,imm
		if (b < 0x40) {
			op = b >> 3;
			form = (b & 7) < 2 ? 0 : (b & 7) < 4 ? 1 : 2;
			if (!(b & 1)) bits = 8;
		} else {
			op = in->reg;
			form = 3;
			if (b == 0x80 || b == 0x82) bits = 8;
		}
		bool cmp = op == 7;
		bool mem_dest = (form == 0 || form == 3) && in->mod != 3;
		if (bits == 32 && !mem_dest) {   // a register: worked on in place; the operands kept only if the flags are read
			const int d = jg[form == 1 ? in->reg : form == 2 ? 0 : in->rm];
			int s = form == 1 ? (in->mod == 3 ? jg[in->rm] : A0) : form == 0 ? jg[in->reg] : -1;
			const u32 v = form == 3 && b == 0x83 ? (u32) (s32) (s8) in->imm : in->imm;
			if (s == A0) jt_get_e(in, A0, 32, false);   // (first: it may leave for the slow path, the flags as they were)
			if (live && (op == 0 || op == 5 || op == 7)) {
				if (op != 0 && d == s) {
					if (!cmp) e_li(d, 0);
					e_li(F_SRC1, 0);
					e_li(F_SRC2, 0);
					e_li(F_DST, 0);
					jt_set_pf(PF_SUB, 32);
					break;
				}
				if (s < 0) jt_imm(in, F_SRC2, v);
				else e_mv(F_SRC2, s);
				e_mv(F_SRC1, d);
				if (op == 0) e_add(F_DST, F_SRC1, F_SRC2);
				else e_sub(F_DST, F_SRC1, F_SRC2);
				if (!cmp) e_mv(d, F_DST);
				jt_set_pf(op == 0 ? PF_ADD : PF_SUB, 32);
				break;
			}
			if (cmp) { jt_pf = PF_DEAD; break; }
			if (s < 0) {
				const u32 u = op == 5 ? 0u - v : v;   // (unsigned: SUB's 0x80000000 negated without overflow)
				if (!in->imm_dyn && u + 2048 < 4096) {   // -2048 .. 2047: an I-type immediate
					const int k = (int) (u + 2048) - 2048;
					if (op == 0 || op == 5) e_addi(d, d, k);
					else if (op == 1) e_ori(d, d, k);
					else if (op == 4) e_andi(d, d, k);
					else e_xori(d, d, k);
					s = X0;
				} else {
					jt_imm(in, A0, v);
					s = A0;
				}
			}
			bool zeroed = false;
			if (s != X0) {
				switch (op) {
				case 0: e_add(d, d, s); break;
				case 1: if (d != s) e_or(d, d, s); break;
				case 4: if (d != s) e_and(d, d, s); break;
				case 6: if (d == s) { e_li(d, 0); zeroed = true; } else e_xor(d, d, s); break;
				default: if (d == s) { e_li(d, 0); zeroed = true; } else e_sub(d, d, s); break;
				}
			}
			if (!live) { jt_pf = PF_DEAD; break; }
			if (zeroed) e_li(F_DST, 0); else e_mv(F_DST, d);
			jt_set_pf(PF_LOGIC, 32 | (op == 1 ? CC_OR : op == 4 ? CC_AND : CC_XOR) << 8);
			break;
		}
		if (bits < 32 && form <= 1 && in->mod == 3 && in->reg == in->rm && op != 0) {
			const int r = in->rm;
			if (op == 1 || op == 4) {   // OR / AND r, r: value unchanged
				if (!live) { jt_pf = PF_DEAD; break; }
				if (bits == 16) jt_sext(F_DST, jg[r], 16);
				else if (r < 4) { e_slli(F_DST, jg[r], 24); e_srai(F_DST, F_DST, 24); }
				else { e_slli(F_DST, jg[r - 4], 16); e_srai(F_DST, F_DST, 24); }
				jt_set_pf(PF_LOGIC, bits | (op == 1 ? CC_OR : CC_AND) << 8);
				break;
			}
			if (!cmp) jt_set_r(r, X0, bits, true);   // XOR / SUB r, r -> 0 (CMP: unchanged)
			if (!live) { jt_pf = PF_DEAD; break; }
			if (op == 6) {
				e_li(F_DST, 0);
				jt_set_pf(PF_LOGIC, bits | CC_XOR << 8);
			} else {
				e_li(F_SRC1, 0);
				e_li(F_SRC2, 0);
				e_li(F_DST, 0);
				jt_set_pf(PF_SUB, bits);
			}
			break;
		}
		// T2: the destination's value, A0 (sr): the source's (a 32-bit register's where it is)
		int sr = A0;
		if (form == 2) {
			jt_get_r(T2, 0, bits);
			jt_imm(in, A0, in->imm);
		} else if (form == 1) {
			jt_get_r(T2, in->reg, bits);
			jt_get_e(in, A0, bits, false);
		} else {
			jt_get_e(in, T2, bits, !cmp);
			if (form == 0 && bits == 32 && jit_short) sr = jg[in->reg];
			else if (form == 0) jt_get_r(A0, in->reg, bits);
			else jt_imm(in, A0, b == 0x83 ? (u32) (s32) (s8) in->imm : in->imm);
		}
		switch (op) {
		case 0: e_add(A1, T2, sr); break;
		case 1: e_or(A1, T2, sr); break;
		case 4: e_and(A1, T2, sr); break;
		case 6: e_xor(A1, T2, sr); break;
		default: e_sub(A1, T2, sr); break;   // SUB, CMP
		}
		if (!cmp) {
			if (form == 1) jt_set_r(in->reg, A1, bits, false);
			else if (form == 2) jt_set_r(0, A1, bits, false);
			else if (mem_dest) jt_host_store(A1, bits / 8);
			else jt_set_r(in->rm, A1, bits, false);
		}
		if (!live) { jt_pf = PF_DEAD; break; }
		if (op == 0 || op == 5 || op == 7) {
			jt_sext(F_SRC1, T2, bits);
			jt_sext(F_SRC2, sr, bits);
			jt_sext(F_DST, A1, bits);
			jt_set_pf(op == 0 ? PF_ADD : PF_SUB, bits);
		} else {
			jt_sext(F_DST, A1, bits);
			jt_set_pf(PF_LOGIC, bits | (op == 1 ? CC_OR : op == 4 ? CC_AND : CC_XOR) << 8);
		}
		break;
	}
	case K_SHXD: {   // SHLD / SHRD r/m32, r32, imm8 (1-31) or CL: tiny386's lazy state written out as it does (src1,
		         // dst, dst2); by CL & 31 = 0 nothing at all (the flags as they were: stored first)
		const bool left = b == 0xa4 || b == 0xa5, dyn = in->imm_dyn;   // (dyn: a count the program rewrites)
		const bool cl = b == 0xa5 || b == 0xad || dyn;
		u32 *none = NULL;
		if (dyn && !live) {   // nothing reads its flags: whatever the count (by 0: y's part shifted out whole)
			jt_get_e(in, T2, 32, true);
			jt_get_r(A0, in->reg, 32);
			jt_imm(in, A4, in->imm);
			e_xori(A5, A4, -1);   // (31 - c, in its low 5 bits)
			if (left) { e_sll(A1, T2, A4); e_srli(A2, A0, 1); e_srl(A2, A2, A5); }
			else { e_srl(A1, T2, A4); e_slli(A2, A0, 1); e_sll(A2, A2, A5); }
			e_or(A1, A1, A2);
			jt_put_e(in, A1, 32, true, false);
			break;
		}
		if (cl) {
			jt_flags_store();
			if (dyn) { jt_imm(in, A4, in->imm); e_andi(A4, A4, 31); }
			else e_andi(A4, jg[1], 31);
			none = e_branch(BEQ, A4, X0);
		}
		jt_get_e(in, T2, 32, true);   // x
		jt_get_r(A0, in->reg, 32);    // y
		if (!cl) {
			int c = in->imm & 31;
			if (left) { e_slli(A1, T2, c); e_srli(A2, A0, 32 - c); }
			else { e_srli(A1, T2, c); e_slli(A2, A0, 32 - c); }
			e_or(A1, A1, A2);            // the result
			if (live) {
				if (c == 1) e_mv(A3, T2);    // dst2: the result had the count been one less (CF, OF)
				else if (left) { e_slli(A3, T2, c - 1); e_srli(A2, A0, 33 - c); e_or(A3, A3, A2); }
				else { e_srli(A3, T2, c - 1); e_slli(A2, A0, 33 - c); e_or(A3, A3, A2); }
			}
		} else {
			e_li(A5, 32);
			e_sub(A5, A5, A4);   // 32 - c (1-31)
			if (left) { e_sll(A1, T2, A4); e_srl(A2, A0, A5); }
			else { e_srl(A1, T2, A4); e_sll(A2, A0, A5); }
			e_or(A1, A1, A2);
			if (live) {
				e_addi(A5, A4, -1);   // dst2: by c - 1, y's part shifted once more (none for c = 1)
				if (left) { e_sll(A3, T2, A5); e_srli(A2, A2, 1); }
				else { e_srl(A3, T2, A5); e_slli(A2, A2, 1); }
				e_or(A3, A3, A2);
			}
		}
		jt_put_e(in, A1, 32, true, false);
		if (!live) {   // (a span drawer's: four in a row, then AND)
			if (none) j_bind(none, jp);
			jt_pf = cl ? PF_NONE : PF_DEAD;
			break;
		}
		jt_flags_store();   // (the state before: tiny386 changes only these fields)
		e_sw(T2, R_CPU, CPU_OFF(cc.src1));
		e_sw(A1, R_CPU, CPU_OFF(cc.dst));
		e_sw(A3, R_CPU, CPU_OFF(cc.dst2));
		e_li(T6, left ? CC_SHLD : CC_SHRD);
		e_sw(T6, R_CPU, CPU_OFF(cc.op));
		e_li(T6, CF | PF | ZF | SF | OF);
		e_sw(T6, R_CPU, CPU_OFF(cc.mask));
		if (none) j_bind(none, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_BSCAN: {   // BSF, BSR r32, r/m32: tiny386 takes the flags from cpu->flags as they are (cc.mask 0), with ZF
		          // set if the source is 0 (the destination as it was), else cleared
		jt_flags_store();
		jt_get_e(in, T2, 32, false);
		u32 *zero = e_branch(BEQ, T2, X0);
		if (b == 0xbc) { e_sub(A0, X0, T2); e_and(A0, A0, T2); }   // BSF: the lowest bit set alone
		else e_mv(A0, T2);
		e_li(A1, 0);
		for (int k = 16; k; k >>= 1) {   // the highest bit set's number, by halves
			e_srli(A2, A0, k);
			u32 *low = e_branch(BEQ, A2, X0);
			e_mv(A0, A2);
			e_addi(A1, A1, k);
			j_bind(low, jp);
		}
		jt_set_r(in->reg, A1, 32, false);
		if (live) { e_lw(T6, R_CPU, CPU_OFF(flags)); e_andi(T6, T6, ~ZF); e_sw(T6, R_CPU, CPU_OFF(flags)); }
		u32 *done = e_jump();
		j_bind(zero, jp);
		if (live) { e_lw(T6, R_CPU, CPU_OFF(flags)); e_ori(T6, T6, ZF); e_sw(T6, R_CPU, CPU_OFF(flags)); }
		j_bind(done, jp);
		if (live) e_sw(X0, R_CPU, CPU_OFF(cc.mask));
		jt_pf = PF_NONE;
		break;
	}
	case K_BSWAP: {   // BSWAP r32
		const int r = b & 7;
		jt_get_r(T2, r, 32);
		e_slli(A0, T2, 24);
		e_srli(A1, T2, 24);
		e_or(A0, A0, A1);
		e_li(A2, 0xff00);
		e_and(A1, T2, A2);
		e_slli(A1, A1, 8);
		e_or(A0, A0, A1);
		e_srli(A1, T2, 8);
		e_and(A1, A1, A2);
		e_or(A0, A0, A1);
		jt_set_r(r, A0, 32, false);
		break;
	}
	case K_RDTSC:   // EDX:EAX = tiny386's time stamp (jit_h_rdtsc: a0 its low half, jit_tsc_hi the high)
		e_call((const void *) jit_h_rdtsc);
		jt_set_r(0, A0, 32, false);
		e_lw_abs(A1, &jit_tsc_hi);
		jt_set_r(2, A1, 32, false);
		break;
	case K_FWAIT: {   // (F)WAIT: #NM if CR0's MP and TS are both set (the interpreter raises it), else nothing
		e_lw(T6, R_CPU, CPU_OFF(cr0));
		e_andi(T6, T6, 0xa);
		e_xori(T6, T6, 0xa);
		JStub *nm = jt_stub(STUB_EXIT);
		nm->at = e_branch(BEQ, T6, X0);
		break;
	}
	case K_CMPXCHG: {   // CMPXCHG r/m, r: the flags of (E)AX - r/m (vendor/patches/0014); equal: r/m = r, else
		            // (E)AX = r/m (r/m not written)
		if (b == 0xb0) bits = 8;
		jt_get_e(in, T2, bits, true);
		jt_get_r(A0, 0, bits);
		e_sub(A1, A0, T2);
		jt_zext(A2, A1, bits);
		u32 *ne = e_branch(BNE, A2, X0);
		jt_get_r(A3, in->reg, bits);
		jt_put_e(in, A3, bits, true, false);
		u32 *done = e_jump();
		j_bind(ne, jp);
		jt_set_r(0, T2, bits, false);
		j_bind(done, jp);
		if (!live) { jt_pf = PF_DEAD; break; }
		jt_sext(F_SRC1, A0, bits);
		jt_sext(F_SRC2, T2, bits);
		jt_sext(F_DST, A1, bits);
		jt_set_pf(PF_SUB, bits);
		break;
	}
	case K_XADD: {   // XADD r/m, r: r = r/m, then r/m = the sum (in that order, as tiny386: XADD r, r leaves the sum)
		if (b == 0xc0) bits = 8;
		jt_get_e(in, T2, bits, true);
		jt_get_r(A0, in->reg, bits);
		e_add(A1, T2, A0);
		jt_set_r(in->reg, T2, bits, false);
		jt_put_e(in, A1, bits, true, false);
		if (!live) { jt_pf = PF_DEAD; break; }
		jt_sext(F_SRC1, T2, bits);
		jt_sext(F_SRC2, A0, bits);
		jt_sext(F_DST, A1, bits);
		jt_set_pf(PF_ADD, bits);
		break;
	}
	case K_BT: {   // BT BTS BTR BTC: tiny386 sets CF and takes it out of the lazy state's mask, the rest as it was
		int op = b == 0xba ? in->reg : b == 0xa3 ? 4 : b == 0xab ? 5 : b == 0xb3 ? 6 : 7;
		jt_flags_store();
		if (b != 0xba && in->mod != 3) {
			jt_ea_indexed(in, 0, true);
			if (op != 4) { jt_rmw_addr(in, 4); jt_host_load(T2, 4); }
			else jt_load(T2, 4);
		} else {
			jt_get_e(in, T2, bits, op != 4);
		}
		if (b == 0xba) {
			int n = in->imm & (bits - 1);
			e_srli(A1, T2, n);
			if (op != 4) e_li(A2, 1u << n);
		} else {
			jt_get_r(A0, in->reg, bits);
			e_andi(A0, A0, bits - 1);
			e_srl(A1, T2, A0);
			if (op != 4) { e_li(A2, 1); e_sll(A2, A2, A0); }
		}
		e_andi(A1, A1, 1);   // the bit: CF
		if (op == 5) e_or(T2, T2, A2);
		else if (op == 6) { e_xori(A2, A2, -1); e_and(T2, T2, A2); }
		else if (op == 7) e_xor(T2, T2, A2);
		if (op != 4) jt_put_e(in, T2, bits, true, false);
		if (live) {
			e_lw(T6, R_CPU, CPU_OFF(cc.mask));
			e_andi(T6, T6, ~CF);
			e_sw(T6, R_CPU, CPU_OFF(cc.mask));
			e_lw(T6, R_CPU, CPU_OFF(flags));
			e_andi(T6, T6, ~CF);
			e_or(T6, T6, A1);
			e_sw(T6, R_CPU, CPU_OFF(flags));
		}
		jt_pf = PF_NONE;
		break;
	}
	case K_TEST: {
		if (!(b & 1)) bits = 8;
		const bool is_acc = b == 0xa8 || b == 0xa9;
		const bool is_imm = is_acc || b == 0xf6 || b == 0xf7;
		if (!is_acc && in->mod != 3) {
			jt_get_e(in, T2, bits, false);
			if (!live) { jt_pf = PF_DEAD; break; }
			if (is_imm) {
				if (bits == 8 && !in->imm_dyn) {
					e_andi(F_DST, T2, in->imm & 0xff);
					if (in->imm & 0x80) jt_sext(F_DST, F_DST, 8);
				} else if (bits == 16 && !in->imm_dyn && (in->imm & 0xffff) < 2048) {
					e_andi(F_DST, T2, in->imm & 0xffff);
				} else if (bits == 32 && !in->imm_dyn && in->imm + 2048u < 4096u) {
					e_andi(F_DST, T2, (int) (in->imm + 2048u) - 2048);
				} else {
					jt_imm(in, A0, in->imm);
					if (bits == 32) e_and(F_DST, T2, A0);
					else { e_and(A1, T2, A0); jt_sext(F_DST, A1, bits); }
				}
			} else if (bits == 32) {
				e_and(F_DST, T2, jg[in->reg]);
			} else {
				jt_get_r(A0, in->reg, bits);
				e_and(A1, T2, A0);
				jt_sext(F_DST, A1, bits);
			}
			jt_set_pf(PF_LOGIC, bits | CC_AND << 8);
			break;
		}
		if (!live) { jt_pf = PF_DEAD; break; }
		const int lr = is_acc ? 0 : in->rm;
		if (bits == 32) {
			if (!is_imm) {
				if (lr == in->reg) e_mv(F_DST, jg[lr]);
				else e_and(F_DST, jg[lr], jg[in->reg]);
			} else if (!in->imm_dyn && in->imm + 2048u < 4096u) {
				e_andi(F_DST, jg[lr], (int) (in->imm + 2048u) - 2048);
			} else {
				jt_imm(in, A0, in->imm);
				e_and(F_DST, jg[lr], A0);
			}
		} else if (bits == 16) {
			if (!is_imm) {
				if (lr == in->reg) jt_sext(F_DST, jg[lr], 16);
				else { e_and(A1, jg[lr], jg[in->reg]); jt_sext(F_DST, A1, 16); }
			} else if (!in->imm_dyn && (in->imm & 0xffff) < 2048) {
				e_andi(F_DST, jg[lr], in->imm & 0xffff);
			} else {
				jt_imm(in, A0, in->imm);
				e_and(A1, jg[lr], A0);
				jt_sext(F_DST, A1, 16);
			}
		} else {   // 8-bit register
			if (!is_imm && lr == in->reg) {
				if (lr < 4) { e_slli(F_DST, jg[lr], 24); e_srai(F_DST, F_DST, 24); }
				else { e_slli(F_DST, jg[lr - 4], 16); e_srai(F_DST, F_DST, 24); }
			} else if (is_imm && !in->imm_dyn) {
				if (lr < 4) e_andi(F_DST, jg[lr], in->imm & 0xff);
				else { e_srli(T2, jg[lr - 4], 8); e_andi(F_DST, T2, in->imm & 0xff); }
				if (in->imm & 0x80) jt_sext(F_DST, F_DST, 8);
			} else if (!is_imm && lr < 4 && in->reg < 4) {
				e_and(A1, jg[lr], jg[in->reg]);
				jt_sext(F_DST, A1, 8);
			} else {
				jt_get_r(T2, lr, 8);
				if (is_imm) jt_imm(in, A0, in->imm);
				else jt_get_r(A0, in->reg, 8);
				e_and(A1, T2, A0);
				jt_sext(F_DST, A1, 8);
			}
		}
		jt_set_pf(PF_LOGIC, bits | CC_AND << 8);
		break;
	}
	case K_MOV:
		if (b >= 0xb0 && b <= 0xb7) {
			if (!in->imm_dyn && !(in->imm & 0xff)) jt_set_r(b & 7, X0, 8, true);
			else { jt_imm(in, T2, in->imm); jt_set_r(b & 7, T2, 8, true); }
			break;
		}
		if (b >= 0xb8 && b <= 0xbf) {   // (32 bits: into the register itself, as the loads and stores below)
			if (bits == 32) jt_imm(in, jg[b & 7], in->imm);
			else if (!in->imm_dyn && !(in->imm & 0xffff)) jt_set_r(b & 7, X0, 16, true);
			else { jt_imm(in, T2, in->imm); jt_set_r(b & 7, T2, bits, true); }
			break;
		}
		if (b >= 0xa0 && b <= 0xa3) {
			int sz = (b & 1) ? bits : 8;
			int seg = in->seg >= 0 ? in->seg : SEG_DS;
			const int r = (b >= 0xa2 || sz == 32) ? jg[0] : T2;
			if (!jt_grp_try(in, 2, 0, sz / 8, b >= 0xa2, r)) {
				e_li(T0, in->imm);
				jt_add_base(T0, seg, T1);
				if (b < 0xa2) jt_load(r, sz / 8);
				else jt_store(r, sz / 8);
			}
			if (b < 0xa2 && sz != 32) jt_set_r(0, T2, sz, true);
			break;
		}
		if (!(b & 1)) bits = 8;
		if (b == 0xc6 || b == 0xc7) {
			const u32 mask = bits == 8 ? 0xffu : bits == 16 ? 0xffffu : 0xffffffffu;
			if (in->mod == 3 && bits == 32) jt_imm(in, jg[in->rm], in->imm);
			else if (!in->imm_dyn && !(in->imm & mask)) jt_put_e(in, X0, bits, false, true);
			else { jt_imm(in, T2, in->imm); jt_put_e(in, T2, bits, false, true); }
		}
		else if ((b == 0x89 || b == 0x8b) && in->mod == 3 && bits == 32)   // register to register: one move
			e_mv(jg[b == 0x89 ? in->rm : in->reg], jg[b == 0x89 ? in->reg : in->rm]);
		else if (bits == 32) {   // with memory: loaded into the register, or stored from it, directly
			if (b == 0x89) jt_put_e(in, jg[in->reg], 32, false, true);
			else jt_get_e(in, jg[in->reg], 32, false);
		}
		else if (b == 0x88 || b == 0x89) {
			if (in->mod != 3) {   // memory store: sb/sh and slow write helpers ignore upper bits
				if (bits == 16 || in->reg < 4) jt_put_e(in, jg[in->reg], bits, false, false);
				else { e_srli(T2, jg[in->reg - 4], 8); jt_put_e(in, T2, 8, false, false); }
			} else if (in->reg != in->rm) {
				jt_get_r(T2, in->reg, bits);
				jt_put_e(in, T2, bits, false, true);
			}
		}
		else if (in->mod != 3 || in->reg != in->rm) {
			jt_get_e(in, T2, bits, false);
			jt_set_r(in->reg, T2, bits, true);
		}
		break;
	case K_LEA: {
		// the offset only: computed directly without adding/subtracting any segment base
		const int dst = bits == 32 ? jg[in->reg] : T0;
		if (in->adsz16) {
			int from = X0;
			if (in->base >= 0 && in->index >= 0) { e_add(dst, jg[in->base], jg[in->index]); from = dst; }
			else if (in->base >= 0) from = jg[in->base];
			if (from == X0) e_li(dst, in->disp & 0xffff);
			else if (!(in->disp & 0xffff)) jt_zext(dst, from, 16);
			else {
				if ((s32) in->disp >= -2048 && (s32) in->disp < 2048) e_addi(dst, from, in->disp);
				else { e_li(T1, in->disp); e_add(dst, from, T1); }
				jt_zext(dst, dst, 16);
			}
			if (bits != 32) jt_set_r(in->reg, T0, bits, true);
		} else {
			int from = -1;
			if (in->index >= 0) {
				if (in->scale) {
					const int t = (in->base >= 0 && dst == jg[in->base]) ? T0 : dst;
					e_slli(t, jg[in->index], in->scale);
					from = t;
				} else {
					from = jg[in->index];
				}
			}
			if (in->base >= 0) {
				if (from >= 0) { e_add(dst, from, jg[in->base]); from = dst; }
				else from = jg[in->base];
			}
			if (in->disp_dyn) {
				const int lo = jt_host_hi(T1, jt_cs_base + in->eip + jt_phys_off + in->disp_at);
				e_lw(T1, T1, lo);
				if (from < 0) e_mv(dst, T1);
				else e_add(dst, from, T1);
			} else if (from < 0) {
				e_li(dst, in->disp);
			} else if (!in->disp) {
				if (from != dst) e_mv(dst, from);
			} else if ((s32) in->disp >= -2048 && (s32) in->disp < 2048) {
				e_addi(dst, from, in->disp);
			} else {
				e_li(T1, in->disp);
				e_add(dst, from, T1);
			}
			if (bits != 32) jt_set_r(in->reg, T0, bits, false);
		}
		break;
	}
	case K_INCDEC: {
		bool dec;
		int r = -1;
		if (b >= 0x40 && b <= 0x4f) { dec = b >= 0x48; r = b & 7; }
		else { dec = in->reg == 1; if (b == 0xfe) bits = 8; }
		// (nothing reads the flags it sets, but CF after it: the flags left as they are, CF theirs)
		const bool keep = !live && in->fl_cf;
		// (jit_flcf 4) CF is cpu->cc's now (the flags there are the block's entry's, or an INC's or DEC's so far
		// in it, stored or not) and stays there: no call for it here, and the store looks (PF_INCC, PF_DECC)
		const bool cfcc = jit_flcf >= 4 && (jt_pf == PF_NONE || jt_pf == PF_INCC || jt_pf == PF_DECC);
		const int pf = dec ? (cfcc ? PF_DECC : PF_DEC) : (cfcc ? PF_INCC : PF_INC);
		if (r >= 0 && bits == 32) {   // a 32-bit register: in place, CF straight into F_CF (nothing can leave here)
			if (live && !cfcc) jt_cf(F_CF);
			e_addi(jg[r], jg[r], dec ? -1 : 1);
			if (keep) break;
			if (!live) { jt_pf = PF_DEAD; break; }
			e_mv(F_DST, jg[r]);
			jt_set_pf(pf, bits);
			break;
		}
		if (live && !cfcc) jt_cf(A3);   // INC and DEC keep CF (into F_CF below: the operand may still send the instruction
		                       // to the interpreter, which needs the flags as they were)
		if (r >= 0) jt_get_r(T2, r, bits);
		else jt_get_e(in, T2, bits, true);
		e_addi(A1, T2, dec ? -1 : 1);
		if (r >= 0) jt_set_r(r, A1, bits, false);
		else jt_put_e(in, A1, bits, true, false);
		if (keep) break;
		if (!live) { jt_pf = PF_DEAD; break; }
		if (!cfcc) e_mv(F_CF, A3);
		jt_sext(F_DST, A1, bits);
		jt_set_pf(pf, bits);
		break;
	}
	case K_NOTNEG:
		if (b == 0xf6) bits = 8;
		jt_get_e(in, T2, bits, true);
		if (in->reg == 2) e_xori(A1, T2, -1);
		else e_sub(A1, X0, T2);
		jt_put_e(in, A1, bits, true, false);
		if (in->reg == 2) break;
		if (!live) { jt_pf = PF_DEAD; break; }
		jt_sext(F_SRC1, T2, bits);
		jt_sext(F_DST, A1, bits);
		jt_set_pf(PF_NEG, bits);
		break;
	case K_SHIFT: {
		if (!(b & 1)) bits = 8;
		int n = (b < 0xd0 ? in->imm : 1) & 31;
		if (!live && bits == 32 && in->mod == 3) {   // a register, its flags not read: in place
			const int d = jg[in->rm];
			if (in->reg == 5) e_srli(d, d, n);
			else if (in->reg == 7) e_srai(d, d, n);
			else e_slli(d, d, n);
			jt_pf = PF_DEAD;
			break;
		}
		jt_get_e(in, T2, bits, true);
		if (in->reg == 5) e_srli(A1, T2, n);
		else if (in->reg == 7) { jt_sext(A2, T2, bits); e_srai(A1, A2, n); }
		else e_slli(A1, T2, n);
		jt_put_e(in, A1, bits, true, false);
		if (!live) { jt_pf = PF_DEAD; break; }
		if (in->reg == 5) {
			jt_sext(F_SRC1, T2, bits);
			jt_sext(F_DST, A1, bits);
			e_srli(F_CF, T2, n - 1);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SHR, bits);
		} else if (in->reg == 7) {
			e_mv(F_DST, A1);
			e_srai(F_CF, A2, n - 1);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SAR, bits);
		} else {
			jt_sext(F_DST, A1, bits);
			e_srli(F_CF, T2, bits - n);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SHL, bits);
		}
		break;
	}
	case K_IMUL:
		// T2 = sext(the first operand), A0 = sext(the second)
		if (in->two) {
			jt_get_r(T2, in->reg, bits);
			jt_get_e(in, A0, bits, false);
			jt_sext(T2, T2, bits);
			jt_sext(A0, A0, bits);
		} else {
			jt_get_e(in, T2, bits, false);
			jt_sext(T2, T2, bits);
			e_li(A0, b == 0x6b ? (u32) (s32) (s8) in->imm : bits == 16 ? (u32) (s32) (s16) in->imm : in->imm);
		}
		e_mul(A1, T2, A0);
		if (bits == 32 && live) e_mulh(F_CF, T2, A0);
		jt_set_r(in->reg, A1, bits, false);
		if (!live) { jt_pf = PF_DEAD; break; }
		e_mv(F_SRC1, T2);
		e_mv(F_SRC2, A0);
		e_mv(F_DST, A1);
		jt_set_pf(bits == 16 ? PF_IMUL16 : PF_IMUL32, bits);
		break;
	case K_PUSH:
		if (in->two || b == 0x06 || b == 0x0e || b == 0x16 || b == 0x1e) {
			int s = in->two ? (b == 0xa0 ? SEG_FS : SEG_GS) : b >> 3;
			e_lw(A0, R_CPU, SEG_SEL_OFF(s));
			jt_push(A0, bits / 8, 2);
		} else if (b == 0x68 || b == 0x6a) {
			e_li(A0, b == 0x6a ? (u32) (s32) (s8) in->imm : in->imm);
			jt_push(A0, bits / 8, bits / 8);
		} else if (b == 0xff) {
			jt_get_e(in, A0, bits, false);
			jt_push(A0, bits / 8, bits / 8);
		} else {   // (the register itself: the store writes its low bits)
			jt_push(jg[b & 7], bits / 8, bits / 8);
		}
		break;
	case K_POP:
		if (b == 0x8f && in->mod != 3) {   // to memory: stored before ESP moves (a fault or jit_h_write: undone)
			jt_stack_ea(0);
			jt_load(A0, bits / 8);
			jt_ea(in, 0);
			jt_store(A0, bits / 8);
			if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], bits / 8); jt_set_r(4, A6, 16, false); }
			else e_addi(jg[4], jg[4], bits / 8);
			break;
		}
		{
			const int r = b == 0x8f ? in->rm : b & 7;
			if (r != 4 && bits == 16 && jt_pop_call(10 + r, 2)) break;   // (into its low half)
			if (r != 4 && bits == 32) { jt_pop(jg[r], 4); break; }
			jt_pop(A0, bits / 8);
			jt_set_r(r, A0, bits, true);
		}
		break;
	case K_ENTER:   // (level 0) push (E)BP, (E)BP = (E)SP, (E)SP -= imm16
		jt_get_r(A0, 5, bits);
		jt_push(A0, bits / 8, bits / 8);
		if (jt_mode & JM_STACK16) jt_zext(A1, jg[4], 16);
		else e_mv(A1, jg[4]);
		jt_set_r(5, A1, bits, true);
		e_li(T6, in->imm & 0xffff);
		if (jt_mode & JM_STACK16) { e_sub(A6, jg[4], T6); jt_set_r(4, A6, 16, false); }
		else e_sub(jg[4], jg[4], T6);
		break;
	case K_POPSEG: {
		int s = in->two ? (b == 0xa1 ? SEG_FS : SEG_GS) : b >> 3;
		jt_stack_ea(0);
		jt_load(A0, 2);
		jt_seg_load(s, A0);   // (with protected mode, ESP moves on only once it is loaded)
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], bits / 8); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], bits / 8);
		break;
	}
	case K_XCHG:
		if (b >= 0x91) {
			int r = b & 7;
			jt_get_r(T2, r, bits);
			jt_get_r(A0, 0, bits);
			jt_set_r(r, A0, bits, true);
			jt_set_r(0, T2, bits, true);
		} else {
			if (b == 0x86) bits = 8;
			jt_get_e(in, T2, bits, true);
			jt_get_r(A0, in->reg, bits);
			jt_put_e(in, A0, bits, true, true);
			jt_set_r(in->reg, T2, bits, true);
		}
		break;
	case K_CBW:
		if (in->opsz16) { e_slli(T2, jg[0], 24); e_srai(T2, T2, 24); jt_set_r(0, T2, 16, false); }
		else { e_slli(jg[0], jg[0], 16); e_srai(jg[0], jg[0], 16); }
		break;
	case K_CWD:
		if (in->opsz16) { e_slli(T2, jg[0], 16); e_srai(T2, T2, 31); jt_set_r(2, T2, 16, false); }
		else e_srai(jg[2], jg[0], 31);
		break;
	case K_MOVX: {
		const int sb = (b & 1) ? 16 : 8;
		const int d = bits == 32 ? jg[in->reg] : T2;
		if (b >= 0xbe) {   // MOVSX: sign-extend directly without redundant zero-extension
			if (in->mod == 3) {
				if (sb == 8 && in->rm >= 4) { e_slli(d, jg[in->rm - 4], 16); e_srai(d, d, 24); }
				else jt_sext(d, jg[in->rm], sb);
			} else if (!jt_grp_try(in, 0, 0, sb / 8, 3, d)) {
				jt_ea(in, 0);
				if (!(jt_mode & JM_PAGED)) {
					jt_load_s(d, sb / 8, true);
				} else {
					jt_load(d, sb / 8);
					jt_sext(d, d, sb);
				}
			}
			if (bits != 32) jt_set_r(in->reg, T2, bits, false);
		} else {   // MOVZX
			jt_get_e(in, d, sb, false);
			if (bits != 32) jt_set_r(in->reg, T2, bits, true);
		}
		break;
	}
	case K_SETCC:
		jt_cond(b & 15, T2);
		jt_put_e(in, T2, 8, false, true);
		break;
	case K_MOVSEG:
		if (b == 0x8c) {
			e_lw(T2, R_CPU, SEG_SEL_OFF(in->reg));
			if (in->mod == 3) jt_set_r(in->rm, T2, bits, true);
			else jt_put_e(in, T2, 16, false, true);
		} else {
			jt_get_e(in, T2, 16, false);
			jt_seg_load(in->reg, T2);
		}
		break;
	case K_LDSEG: {   // LES LDS, LFS LGS
		int s = in->two ? (b == 0xb4 ? SEG_FS : SEG_GS) : b == 0xc4 ? SEG_ES : SEG_DS;
		jt_ea(in, 0);
		jt_load(T2, bits / 8);
		jt_ea(in, bits / 8);
		jt_load(A0, 2);
		jt_seg_load(s, A0);
		jt_set_r(in->reg, T2, bits, true);
		break;
	}
	case K_LEAVE:
		if (!jt_grp_try(in, 3, 0, bits / 8, 0, A0)) {
			if (jt_mode & JM_STACK16) jt_zext(T0, jg[5], 16);
			else e_mv(T0, jg[5]);
			jt_add_base(T0, SEG_SS, T1);
			jt_load(A0, bits / 8);
		}
		e_addi(A1, jg[5], bits / 8);
		if (jt_mode & JM_STACK16) jt_set_r(4, A1, 16, false);
		else e_mv(jg[4], A1);
		jt_set_r(5, A0, bits, true);
		break;
	case K_CLD: case K_STD:
		e_lw(T6, R_CPU, CPU_OFF(flags));
		if (in->kind == K_CLD) e_andi(T6, T6, ~DF);
		else e_ori(T6, T6, DF);
		e_sw(T6, R_CPU, CPU_OFF(flags));
		break;
	case K_ADCSBB: {
		int op, form;
		if (b < 0x40) {
			op = b >> 3;
			form = (b & 7) < 2 ? 0 : (b & 7) < 4 ? 1 : 2;
			if (!(b & 1)) bits = 8;
		} else {
			op = in->reg;
			form = 3;
			if (b == 0x80 || b == 0x82) bits = 8;
		}
		bool mem_dest = (form == 0 || form == 3) && in->mod != 3;
		jt_cf(A3);   // the carry in (before the operands: one may send the instruction to the interpreter)
		if (bits == 32 && !mem_dest) {   // a register, in place (as K_ALU)
			const int d = jg[form == 1 ? in->reg : form == 2 ? 0 : in->rm];
			int s = form == 1 ? (in->mod == 3 ? jg[in->rm] : A0) : form == 0 ? jg[in->reg] : A0;
			if (form == 1 && in->mod != 3) jt_get_e(in, A0, 32, false);
			else if (form >= 2) jt_imm(in, A0, form == 3 && b == 0x83 ? (u32) (s32) (s8) in->imm : in->imm);
			if (!live) {
				if (op == 2) { e_add(d, d, s); e_add(d, d, A3); }
				else { e_sub(d, d, s); e_sub(d, d, A3); }
				jt_pf = PF_DEAD;
				break;
			}
			e_mv(F_SRC2, s);
			e_mv(F_SRC1, d);
			if (op == 2) { e_add(F_DST, F_SRC1, F_SRC2); e_add(F_DST, F_DST, A3); }
			else { e_sub(F_DST, F_SRC1, F_SRC2); e_sub(F_DST, F_DST, A3); }
			e_mv(d, F_DST);
			e_mv(F_CF, A3);
			jt_set_pf(op == 2 ? PF_ADC : PF_SBB, 32);
			break;
		}
		if (form == 2) {
			jt_get_r(T2, 0, bits);
			jt_imm(in, A0, in->imm);
		} else if (form == 1) {
			jt_get_r(T2, in->reg, bits);
			jt_get_e(in, A0, bits, false);
		} else {
			jt_get_e(in, T2, bits, true);
			if (form == 0) jt_get_r(A0, in->reg, bits);
			else jt_imm(in, A0, b == 0x83 ? (u32) (s32) (s8) in->imm : in->imm);
		}
		if (op == 2) { e_add(A1, T2, A0); e_add(A1, A1, A3); }
		else { e_sub(A1, T2, A0); e_sub(A1, A1, A3); }
		if (form == 1) jt_set_r(in->reg, A1, bits, false);
		else if (form == 2) jt_set_r(0, A1, bits, false);
		else if (mem_dest) jt_host_store(A1, bits / 8);
		else jt_set_r(in->rm, A1, bits, false);
		if (!live) { jt_pf = PF_DEAD; break; }
		jt_sext(F_SRC1, T2, bits);
		jt_sext(F_SRC2, A0, bits);
		jt_sext(F_DST, A1, bits);
		e_mv(F_CF, A3);
		jt_set_pf(op == 2 ? PF_ADC : PF_SBB, bits);
		break;
	}
	case K_ROT: {   // ROL, ROR by 1..bits-1; RCL, RCR by 1: CF and OF go to cpu->flags (tiny386's way)
		if (!(b & 1)) bits = 8;
		int n = b < 0xd0 ? in->imm : 1, op = in->reg;
		if (op >= 2) jt_cf(A3);
		jt_flags_store();
		jt_get_e(in, T2, bits, true);
		if (op == 0) {        // ROL
			e_slli(A1, T2, n);
			e_srli(A0, T2, bits - n);
			e_or(A1, A1, A0);
		} else if (op == 1) { // ROR
			e_srli(A1, T2, n);
			e_slli(A0, T2, bits - n);
			e_or(A1, A1, A0);
		} else if (op == 2) { // RCL 1
			e_slli(A1, T2, 1);
			e_or(A1, A1, A3);
		} else {              // RCR 1
			e_srli(A1, T2, 1);
			e_slli(A0, A3, bits - 1);
			e_or(A1, A1, A0);
		}
		jt_put_e(in, A1, bits, true, false);
		jt_sext(A2, A1, bits);   // res, sign-extended
		// A4 = CF, A5 = OF
		if (op == 0) { e_andi(A4, A2, 1); e_srli(A5, A2, 31); e_xor(A5, A5, A4); }
		else if (op == 2) { e_srli(A4, T2, bits - 1); e_andi(A4, A4, 1); e_srli(A5, A2, 31); e_xor(A5, A5, A4); }
		else {
			if (op == 1) { e_srli(A4, A2, bits - 1); e_andi(A4, A4, 1); }
			else e_andi(A4, T2, 1);
			e_slli(A5, A2, 1);
			e_xor(A5, A5, A2);
			e_srli(A5, A5, bits - 1);
			e_andi(A5, A5, 1);
		}
		e_li(A6, ~(CF | OF));
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_and(T6, T6, A6);
		e_or(T6, T6, A4);
		e_slli(A5, A5, 11);
		e_or(T6, T6, A5);
		e_sw(T6, R_CPU, CPU_OFF(flags));
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));
		e_and(T6, T6, A6);
		e_sw(T6, R_CPU, CPU_OFF(cc.mask));
		jt_pf = PF_NONE;
		break;
	}
	case K_ROTCL: {   // ROL, ROR by CL: by CL & 31 (0: nothing at all, also by 32, 64...; else CF and OF set); by CL &
		if (!(b & 1)) bits = 8;   // (bits - 1), and if that is 0 the result is the value as it was, not sign-extended
		const int op = in->reg;   // (the operand is got first, even for 0: a fault on it is taken all the same)
		jt_flags_store();
		jt_get_e(in, T2, bits, true);
		if (b < 0xd0) { jt_imm(in, A4, in->imm); e_andi(A4, A4, 31); }   // (an immediate the program rewrites)
		else e_andi(A4, jg[1], 31);
		u32 *none = e_branch(BEQ, A4, X0);
		e_andi(A5, A4, bits - 1);
		u32 *same = e_branch(BEQ, A5, X0);
		e_li(A0, bits);
		e_sub(A0, A0, A5);
		if (op == 0) { e_sll(A1, T2, A5); e_srl(A0, T2, A0); }
		else { e_srl(A1, T2, A5); e_sll(A0, T2, A0); }
		e_or(A1, A1, A0);
		jt_put_e(in, A1, bits, true, false);
		jt_sext(A2, A1, bits);
		u32 *done = e_jump();
		j_bind(same, jp);
		e_mv(A2, T2);
		j_bind(done, jp);
		// A4 = CF, A5 = OF
		if (op == 0) { e_andi(A4, A2, 1); e_srli(A5, A2, 31); e_xor(A5, A5, A4); }
		else {
			e_srli(A4, A2, bits - 1);
			e_andi(A4, A4, 1);
			e_slli(A5, A2, 1);
			e_xor(A5, A5, A2);
			e_srli(A5, A5, bits - 1);
			e_andi(A5, A5, 1);
		}
		e_li(A6, ~(CF | OF));
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_and(T6, T6, A6);
		e_or(T6, T6, A4);
		e_slli(A5, A5, 11);
		e_or(T6, T6, A5);
		e_sw(T6, R_CPU, CPU_OFF(flags));
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));
		e_and(T6, T6, A6);
		e_sw(T6, R_CPU, CPU_OFF(cc.mask));
		j_bind(none, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_SHIFTCL: {   // SHL, SHR, SAR by CL: if CL & 31 is 0, the operand read (for a write: a memory operand's
		// page fault comes as on a 486, which writes the operand back) and nothing else
		if (!(b & 1)) bits = 8;
		const bool dyn = b < 0xd0;   // by an immediate the program rewrites (jt_imm_live)
		if (dyn && !live && bits == 32 && in->mod == 3) {   // a register, its flags not read: in place, whatever
			const int d = jg[in->rm];                   // the count (its low 5 bits, as the host's shifts take)
			jt_imm(in, A4, in->imm);
			if (in->reg == 5) e_srl(d, d, A4);
			else if (in->reg == 7) e_sra(d, d, A4);
			else e_sll(d, d, A4);
			break;
		}
		jt_flags_store();
		if (dyn) { jt_imm(in, A4, in->imm); e_andi(A4, A4, 31); }
		else e_andi(A4, jg[1], 31);
		jt_get_e(in, T2, bits, true);
		u32 *none = e_branch(BEQ, A4, X0);
		if (in->reg == 5) e_srl(A1, T2, A4);
		else if (in->reg == 7) { jt_sext(A2, T2, bits); e_sra(A1, A2, A4); }
		else e_sll(A1, T2, A4);
		jt_put_e(in, A1, bits, true, false);
		e_addi(A5, A4, -1);
		if (in->reg == 5) {
			jt_sext(F_SRC1, T2, bits);
			jt_sext(F_DST, A1, bits);
			e_srl(F_CF, T2, A5);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SHR, bits);
		} else if (in->reg == 7) {
			e_mv(F_DST, A1);
			e_sra(F_CF, A2, A5);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SAR, bits);
		} else {   // CF: x >> (bits - n), as tiny386 computes it (the hardware takes the low 5 bits of the count)
			jt_sext(F_DST, A1, bits);
			e_li(A5, bits);
			e_sub(A5, A5, A4);
			e_srl(F_CF, T2, A5);
			e_andi(F_CF, F_CF, 1);
			jt_set_pf(PF_SHL, bits);
		}
		jt_flags_store();
		j_bind(none, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_MULDIV: {
		if (b == 0xf6) bits = 8;
		int op = in->reg;
		jt_get_e(in, A0, bits, false);
		if (op < 6) {   // MUL, IMUL: the flags as tiny386's MULb/w/d, IMULb/w/d leave them
			int cc = (op == 4 ? CC_MUL8 : CC_IMUL8) + (bits == 8 ? 0 : bits == 16 ? 1 : 2);
			if (op == 5) jt_sext(A0, A0, bits);
			if (bits == 8) {
				jt_get_r(T2, 0, 8);
				if (op == 5) jt_sext(T2, T2, 8);
				e_mul(A1, T2, A0);
				jt_set_r(0, A1, 16, false);
				if (op == 4) jt_sext(A1, A1, 16);
			} else if (bits == 16) {
				jt_get_r(T2, 0, 16);
				if (op == 5) jt_sext(T2, T2, 16);
				e_mul(A1, T2, A0);
				jt_set_r(0, A1, 16, false);
				e_srli(A2, A1, 16);
				jt_set_r(2, A2, 16, false);
			} else {
				e_mv(T2, jg[0]);
				e_mul(A1, T2, A0);
				if (op == 4) e_mulhu(A2, T2, A0); else e_mulh(A2, T2, A0);
				e_mv(jg[0], A1);
				e_mv(jg[2], A2);
			}
			if (!live) { jt_pf = PF_DEAD; break; }
			e_sw(T2, R_CPU, CPU_OFF(cc.src1));
			e_sw(A0, R_CPU, CPU_OFF(cc.src2));
			e_sw(A1, R_CPU, CPU_OFF(cc.dst));
			if (bits == 32) e_sw(A2, R_CPU, CPU_OFF(cc.dst2));
			e_li(T6, cc);
			e_sw(T6, R_CPU, CPU_OFF(cc.op));
			e_li(T6, CF | PF | AF | ZF | SF | OF);
			e_sw(T6, R_CPU, CPU_OFF(cc.mask));
			jt_pf = PF_NONE;
			break;
		}
		// DIV, IDIV: whatever would fault (and tiny386's CPU-detection quirks) goes to the interpreter, before
		// anything changes
		JStub *st = jt_stub(STUB_EXIT);
		u32 *big = NULL;
		st->eip = in->eip;
		bool sgn = op == 7;
		if (bits == 8) { jt_get_r(T2, 0, 16); if (sgn) { jt_sext(T2, T2, 16); jt_sext(A0, A0, 8); } }
		else if (bits == 16) {
			jt_get_r(T2, 0, 16);
			e_slli(A1, jg[2], 16);
			e_or(T2, T2, A1);
			if (sgn) jt_sext(A0, A0, 16);
		} else {
			e_mv(T2, jg[0]);
			u32 *small = sgn ? (e_srai(A1, jg[0], 31), e_branch(BEQ, A1, jg[2])) : e_branch(BEQ, jg[2], X0);
			// a 64-bit dividend (a 16.16 fixed-point divide: EDX:EAX = a << 16): jit_h_div64; a zero divisor or a quotient
			// too big: the interpreter (#DE), before anything changes
			e_mv(A2, A0);
			e_mv(A0, jg[0]);
			e_mv(A1, jg[2]);
			e_li(A3, sgn);
			e_call((const void *) jit_h_div64);
			e_lw_abs(T6, &jit_div_fault);
			st->at = e_branch(BNE, T6, X0);
			e_mv(jg[0], A0);
			e_lw_abs(jg[2], &jit_div_rem);
			big = e_jump();
			j_bind(small, jp);
		}
		JStub *z = jt_stub(STUB_EXIT);
		z->eip = in->eip;
		z->at = e_branch(BEQ, A0, X0);
		if (sgn && bits == 32) {   // INT_MIN / -1 overflows (RISC-V's div doesn't trap)
			JStub *v = jt_stub(STUB_EXIT);
			v->eip = in->eip;
			e_li(A1, -1);
			u32 *no = e_branch(BNE, A0, A1);
			e_li(A1, 0x80000000);
			v->at = e_branch(BEQ, T2, A1);
			j_bind(no, jp);
		}
		if (!sgn && bits < 32) {   // the quirks: 5 / 2 (Cyrix test), 0x5555 / 2 (NexGen test)
			JStub *q = jt_stub(STUB_EXIT);
			q->eip = in->eip;
			e_li(A1, bits == 8 ? 5 : 0x5555);
			u32 *no = e_branch(BNE, T2, A1);
			e_li(A1, 2);
			q->at = e_branch(BEQ, A0, A1);
			j_bind(no, jp);
		}
		if (sgn) { E(RV_R(1, A0, T2, 4, A1, 0x33)); E(RV_R(1, A0, T2, 6, A2, 0x33)); }   // div, rem
		else { E(RV_R(1, A0, T2, 5, A1, 0x33)); E(RV_R(1, A0, T2, 7, A2, 0x33)); }      // divu, remu
		if (bits < 32 || sgn) {   // does the quotient fit?
			JStub *o = jt_stub(STUB_EXIT);
			o->eip = in->eip;
			if (sgn) { jt_sext(A3, A1, bits); o->at = e_branch(BNE, A3, A1); }
			else { e_srli(A3, A1, bits); o->at = e_branch(BNE, A3, X0); }
		}
		if (bits == 8) { jt_set_r(0, A1, 8, false); jt_set_r(4, A2, 8, false); }
		else if (bits == 16) { jt_set_r(0, A1, 16, false); jt_set_r(2, A2, 16, false); }
		else { e_mv(jg[0], A1); e_mv(jg[2], A2); }
		if (big) j_bind(big, jp);
		break;
	}
	case K_IN: case K_OUT: {
		int sz = (b & 1) ? bits / 8 : 1;
		if (b < 0xe8) e_li(A0, in->imm & 0xff);
		else jt_zext(A0, jg[2], 16);
		e_li(A1, sz);
		if (in->kind == K_IN) {
			e_call((const void *) jit_h_in);
			jt_set_r(0, A0, sz * 8, sz == 4);
		} else {
			jt_get_r(A2, 0, sz * 8);
			e_call((const void *) jit_h_out);
		}
		break;
	}
	case K_STR: {   // MOVS, CMPS, STOS, LODS, SCAS without REP; (E)SI and (E)DI move by A4 (DF)
		int n = (b & 1) ? bits / 8 : 1;
		int seg = in->seg >= 0 ? in->seg : SEG_DS;
		e_lw(A4, R_CPU, CPU_OFF(flags));
		e_srli(A4, A4, 10);
		e_andi(A4, A4, 1);
		e_slli(A4, A4, n == 1 ? 1 : n == 2 ? 2 : 3);
		e_li(A5, n);
		e_sub(A4, A5, A4);
		bool si = b == 0xa4 || b == 0xa5 || b == 0xa6 || b == 0xa7 || b == 0xac || b == 0xad;
		bool di = b != 0xac && b != 0xad;
		if (si) {   // T2 = [seg:SI]
			if (in->adsz16) jt_zext(T0, jg[6], 16); else e_mv(T0, jg[6]);
			jt_add_base(T0, seg, T1);
			jt_load(T2, n);
		}
		if (di) {
			if (in->adsz16) jt_zext(T0, jg[7], 16); else e_mv(T0, jg[7]);
			jt_add_base(T0, SEG_ES, T1);
			if (b == 0xa4 || b == 0xa5) jt_store(T2, n);
			else if (b == 0xaa || b == 0xab) { jt_get_r(A0, 0, n * 8); jt_store(A0, n); }
			else jt_load(A0, n);   // CMPS, SCAS: A0 = [ES:DI]
		}
		if (b == 0xac || b == 0xad) jt_set_r(0, T2, n * 8, true);
		if (b == 0xae || b == 0xaf) jt_get_r(T2, 0, n * 8);   // SCAS: AL/AX/EAX - [ES:DI]
		if (si) {
			e_add(A6, jg[6], A4);
			if (in->adsz16) jt_set_r(6, A6, 16, false); else e_mv(jg[6], A6);
		}
		if (di) {
			e_add(A6, jg[7], A4);
			if (in->adsz16) jt_set_r(7, A6, 16, false); else e_mv(jg[7], A6);
		}
		if (b == 0xa6 || b == 0xa7 || b == 0xae || b == 0xaf) {
			if (!live) { jt_pf = PF_DEAD; break; }
			jt_sext(F_SRC1, T2, n * 8);
			jt_sext(F_SRC2, A0, n * 8);
			e_sub(F_DST, F_SRC1, F_SRC2);
			jt_sext(F_DST, F_DST, n * 8);
			jt_set_pf(PF_SUB, n * 8);
		}
		break;
	}
	case K_FLAGOP:
		if (b == 0xfa) {   // CLI
			e_lw(T6, R_CPU, CPU_OFF(flags));
			e_andi(T6, T6, ~IF);
			e_sw(T6, R_CPU, CPU_OFF(flags));
			break;
		}
		if (b == 0xfb) {   // STI (an interrupt waiting is taken after the next instruction: jit_translate)
			e_lw(T6, R_CPU, CPU_OFF(flags));
			e_ori(T6, T6, IF);
			e_sw(T6, R_CPU, CPU_OFF(flags));
			break;
		}
		if (b == 0xf5) jt_cf(A3);   // CMC
		jt_flags_store();
		e_lw(T6, R_CPU, CPU_OFF(cc.mask));
		e_andi(T6, T6, ~CF);
		e_sw(T6, R_CPU, CPU_OFF(cc.mask));
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, ~CF);
		if (b == 0xf9) e_ori(T6, T6, CF);
		else if (b == 0xf5) { e_xori(A3, A3, 1); e_or(T6, T6, A3); }
		e_sw(T6, R_CPU, CPU_OFF(flags));
		jt_pf = PF_NONE;
		break;
	case K_PUSHA: {   // AX CX DX BX SP BP SI DI, each slot at its own (wrapping) stack address
		int n = bits / 8;
		for (int i = 0; i < 8; i++) {
			jt_stack_ea(-n * (i + 1));
			jt_store(jg[i], n);
		}
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], -8 * n); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], -8 * n);
		break;
	}
	case K_POPA: {   // DI SI BP (SP skipped) BX DX CX AX
		int n = bits / 8;
		static const u8 tmp[8] = { T2, A0, A1, A2, A3, A4, A5, 0 };
		static const u8 reg[7] = { 7, 6, 5, 3, 2, 1, 0 };
		for (int i = 0, k = 0; i < 8; i++) {
			if (i == 3) continue;
			jt_stack_ea(n * i);
			jt_load(tmp[k], n);
			k++;
		}
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], 8 * n); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], 8 * n);
		for (int k = 0; k < 7; k++) jt_set_r(reg[k], tmp[k], bits, true);
		break;
	}
	case K_XLAT: {
		int seg = in->seg >= 0 ? in->seg : SEG_DS;
		jt_get_r(T0, 0, 8);
		e_add(T0, T0, jg[3]);
		if (in->adsz16) jt_zext(T0, T0, 16);
		jt_add_base(T0, seg, T1);
		jt_load(T2, 1);
		jt_set_r(0, T2, 8, true);
		break;
	}
	case K_RCX: {   // RCL, RCR by CL or an immediate (jit_h_rcx: the operand stored unless the count comes to 0)
		if (!(b & 1)) bits = 8;
		const bool mem = in->mod != 3;
		jt_flags_store();
		jt_get_e(in, T2, bits, true);
		if (mem) { e_addi(SP, SP, -16); e_sw(T1, SP, 0); }   // (the operand's host address, for jt_put_e)
		e_mv(A1, T2);
		if (b >= 0xd0) e_andi(A2, jg[1], 255); else jt_imm(in, A2, in->imm & 0xff);
		e_li(A3, bits | (in->reg == 3 ? 0x100 : 0));
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_rcx);
		if (mem) { e_lw(T1, SP, 0); e_addi(SP, SP, 16); }
		e_lw_abs(T2, &jit_rcx_by);
		u32 *none = e_branch(BEQ, T2, X0);
		jt_put_e(in, A0, bits, true, false);
		j_bind(none, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_SHXD16: {   // 16-bit SHLD, SHRD (jit_h_shxd16: the operand stored unless the count is 0)
		const bool mem = in->mod != 3;
		jt_flags_store();
		jt_get_e(in, T2, 16, true);
		if (mem) { e_addi(SP, SP, -16); e_sw(T1, SP, 0); }   // (the operand's host address, for jt_put_e)
		e_mv(A1, T2);
		jt_get_r(A2, in->reg, 16);
		if (b & 1) e_andi(A3, jg[1], 255); else jt_imm(in, A3, in->imm & 0xff);
		if (b >= 0xac) e_ori(A3, A3, 0x100);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_shxd16);
		if (mem) { e_lw(T1, SP, 0); e_addi(SP, SP, 16); }
		e_lw_abs(T2, &jit_shxd_by);
		u32 *none = e_branch(BEQ, T2, X0);
		jt_put_e(in, A0, 16, true, false);
		j_bind(none, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_LARLSL: {   // LAR, LSL (jit_h_larlsl): the register written only with ZF set; an exception: the interpreter
		jt_flags_store();
		jt_get_e(in, A1, 16, false);
		e_mv(A0, R_CPU);
		e_li(A2, b);
		e_call((const void *) jit_h_larlsl);
		u32 *exc = e_branch(BEQ, A0, X0);
		e_addi(A0, A0, -1);
		u32 *nz = e_branch(BEQ, A0, X0);   // (ZF clear: the register as it was)
		e_lw_abs(T2, &jit_larlsl_v);
		jt_set_r(in->reg, T2, bits, false);
		j_bind(nz, jp);
		u32 *done = e_jump();
		j_bind(exc, jp);
		jt_interp(in);
		j_bind(done, jp);
		jt_pf = PF_NONE;
		break;
	}
	case K_BCD:
		jt_flags_store();
		jt_get_r(A1, 0, 16);
		e_li(A2, b);
		e_li(A3, in->imm & 0xff);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_bcd);
		jt_set_r(0, A0, 16, true);
		jt_pf = PF_NONE;
		break;
	case K_LAHF:
		jt_flags_store();
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_lahf);
		jt_set_r(4, A0, 8, true);
		jt_pf = PF_NONE;
		break;
	case K_SAHF:
		jt_flags_store();
		jt_get_r(A1, 4, 8);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_sahf);
		jt_pf = PF_NONE;
		break;
	case K_PUSHF:
		jt_flags_store();
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_pushf);
		jt_push(A0, bits / 8, bits / 8);
		jt_pf = PF_NONE;
		break;
	case K_POPF: {   // the block is left after it if an interrupt is now due, or IOPL changed (jit_h_popf)
		jt_flags_store();
		jt_stack_ea(0);
		jt_load(A1, bits / 8);
		e_mv(A0, R_CPU);
		e_li(A2, bits / 8);
		e_call((const void *) jit_h_popf);
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], bits / 8); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], bits / 8);
		jt_pf = PF_NONE;
		JStub *st = jt_stub(STUB_IRQ);
		st->eip = in->eip + in->len;
		st->at = e_branch(BNE, A0, X0);
		break;
	}
	// ---- the instructions that end a block
	case K_JCC: {
		u32 disp = in->two ? (in->opsz16 ? (u32) (s32) (s16) in->imm : in->imm) : (u32) (s32) (s8) in->imm;
		if (in->op_dyn || !jt_pf_late()) jt_flags_store();   // (else at each exit: jt_link_exit_fl)
		u32 *other = NULL;
		if (in->op_dyn) {   // the opcode as it is now: this Jcc (below), another one (after), else the interpreter
			const int lo = jt_host_hi(T0, jt_cs_base + in->eip + jt_phys_off);
			e_lbu(T1, T0, lo);
			e_addi(T1, T1, -0x70);
			e_li(T2, 16);
			JStub *st = jt_stub(STUB_EXIT);
			st->eip = in->eip;
			st->at = e_branch(BGEU, T1, T2);
			e_li(T2, b - 0x70);
			other = e_branch(BNE, T1, T2);
		}
		u32 *taken = jt_branch_cond(b & 15);
		jt_link_exit_fl(in->eip + in->len);
		j_bind(taken, jp);
		jt_link_exit_fl(jt_target(in, disp));
		if (other) {
			j_bind(other, jp);
			e_mv(A1, T1);
			e_call_near(jit_r_cond);
			u32 *taken2 = e_branch(BNE, A0, X0);
			jt_link_exit(in->eip + in->len);
			j_bind(taken2, jp);
			jt_link_exit(jt_target(in, disp));
		}
		break;
	}
	case K_JMP: {
		u32 disp = b == 0xeb ? (u32) (s32) (s8) in->imm : in->opsz16 ? (u32) (s32) (s16) in->imm : in->imm;
		jt_link_exit_fl(jt_target(in, disp));
		break;
	}
	case K_CALL: {
		u32 disp = in->opsz16 ? (u32) (s32) (s16) in->imm : in->imm;
		e_li(A0, in->eip + in->len);
		jt_push(A0, bits / 8, bits / 8);
		jt_link_exit_fl(jt_target(in, disp));
		break;
	}
	case K_RET:
		jt_pop(A1, bits / 8);
		if (b == 0xc2 && in->imm) {
			if (in->imm < 2048) {
				if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], in->imm); jt_set_r(4, A6, 16, false); }
				else e_addi(jg[4], jg[4], in->imm);
			} else {
				e_li(T6, in->imm);   // (2048-65535: more than an addi takes)
				if (jt_mode & JM_STACK16) { e_add(A6, jg[4], T6); jt_set_r(4, A6, 16, false); }
				else e_add(jg[4], jg[4], T6);
			}
		}
		jt_flags_store();
		jt_ijc_exit(-1);
		break;
	case K_FPU: {   // x87: the frequent memory forms by their helpers, the rest by jit_h_fpu (the block goes on)
		jt_flags_store();   // (the calls below may change any register a call may)
		u32 *const routine = jt_fpu_core(in, false) ? jit_x87_routine_of(in) : NULL;
#ifdef T386_FPU_STATS
		e_li(A0, (u32) (uintptr_t) &jit_fpu_form[(b - 0xd8) * 16 + (in->mod == 3) * 8 + in->reg]);
		e_lw(T6, A0, 0);
		e_addi(T6, T6, 1);
		e_sw(T6, A0, 0);
#endif
		const struct JitFpuForm ff = in->mod != 3 ? jt_fpu_form(b - 0xd8, in->reg) : (struct JitFpuForm) { FF_NONE, 0, NULL };
		const struct JtTagUse tu = jt_fpu_tag_use(in);
		if (ff.how != FF_NONE) {
			jt_fpu_nm();
			jt_fpu_guard_use(&tu);
			// (m80: 4 + 4 + 2 bytes)
			const int words = ff.bytes == 10 ? 3 : ff.bytes == 8 ? 2 : 1, wbytes = ff.bytes >= 8 ? 4 : ff.bytes;
			// the operand: into a1 (a2 a3), FF_ARITH's into a2 (a3) unless its inline code does it (a1)
			if (ff.how == FF_ARITH || ff.how == FF_ARITHG || ff.how == FF_LD || ff.how == FF_LDCW) {
				const int r0 = ff.how == FF_ARITH && !routine ? A2 : A1;
				for (int w = 0; w < words; w++) {
					jt_ea(in, 4 * w);
					jt_load(r0 + w, w == 2 ? 2 : wbytes);
				}
				if (ff.how == FF_LDCW) {   // FLDCW: the control word set (t386_fpu_set_cw's), here
					if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
					e_lw(A0, R_CPU, CPU_OFF(fpu));
					e_sh(A1, A0, jt_fl.cw);
					const int cw = jt_predict_cw(in);   // (the rest of the block made for it: checked as it runs)
					if (cw >= 0) jt_x87_cw = (u32) cw;
				} else if (!jt_fpu_call_core(in, routine)) {
					e_lw(A0, R_CPU, CPU_OFF(fpu));
					if (ff.how == FF_ARITH) e_li(A1, in->reg);
					e_call_abs(ff.fn);
				}
			} else {   // the value (a0, a1) stored, then FSTP's pop
				if (ff.how == FF_STCW) {   // FNSTCW: the control word (t386_fpu_get_cw's), here
					if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
					e_lw(A0, R_CPU, CPU_OFF(fpu));
					e_lhu(A0, A0, jt_fl.cw);
				} else if (!jt_fpu_call_core(in, routine)) {
					e_lw(A0, R_CPU, CPU_OFF(fpu));
					e_call_abs(ff.fn);
				}
				e_mv(A2, A0);
				if (words >= 2) e_mv(A3, A1);
				if (words == 3) {   // (m80: the sign and exponent from t386_fpu_st80_hi)
					e_li(T6, (u32) (uintptr_t) &t386_fpu_st80_hi);
					e_lhu(A4, T6, 0);
				}
				for (int w = 0; w < words; w++) {
					jt_ea(in, 4 * w);
					jt_store(A2 + w, w == 2 ? 2 : wbytes);
				}
				// FIST / FISTP: the flags (a1: invalid, inexact) now that the value is written. Before the store
				// they would be set at a page fault's handler too, where the x87 is as before the instruction.
				const bool ist = ff.fn == (const void *) t386_fpu_st_i32 || ff.fn == (const void *) t386_fpu_st_i16;
				if (ist) {
					if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
					e_lw(A0, R_CPU, CPU_OFF(fpu));
					e_lhu(T6, A0, jt_fl.sw);
					e_or(T6, T6, A1);
					e_sh(T6, A0, jt_fl.sw);
				}
				if (ff.how == FF_STP) {   // (t386_fpu_pop's: TOP + 1)
					if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
					const int top = jt_fl.top;
					if (!ist) e_lw(A0, R_CPU, CPU_OFF(fpu));
					e_lw(T6, A0, top);
					e_addi(T6, T6, 1);
					e_andi(T6, T6, 7);
					e_sw(T6, A0, top);
					jt_fpu_tag_change(1, 0);
				}
			}
			jt_pf = PF_NONE;
			break;
		}
		if (in->mod == 3 && jt_fpu_reg_form(b - 0xd8, in->reg, in->rm)) {   // register forms: t386_fpu_reg
			jt_fpu_nm();
			const int esc = b - 0xd8, g = in->reg;
			const void *fn = jt_fpu_reg_fn(esc, g);
			jt_fpu_guard_use(&tu);
			if (!jt_fpu_call_core(in, routine)) {   // (the arithmetic and the stack moves by their own helpers)
				e_lw(A0, R_CPU, CPU_OFF(fpu));
				e_li(A1, esc << 3 | g);
				e_li(A2, in->rm);
				e_call_abs(fn);
			}
			jt_pf = PF_NONE;
			break;
		}
		if (b == 0xdf && in->mod == 3 && in->reg == 4 && in->rm == 0) {   // FNSTSW AX: (sw & 0xc7ff) | TOP << 11 (getsw)
			jt_fpu_nm();
			if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
			e_lw(A0, R_CPU, CPU_OFF(fpu));
			e_lhu(T6, A0, jt_fl.sw);
			e_li(T1, 0xc7ff);   // (TOP's bits 11-13 out)
			e_and(T6, T6, T1);
			e_lw(T1, A0, jt_fl.top);
			e_slli(T1, T1, 11);
			e_or(A0, T6, T1);
			jt_set_r(0, A0, 16, false);
			jt_pf = PF_NONE;
			break;
		}
		jt_tk_apply(&tu);   // (jit_h_fpu: not followed)
		if (in->mod != 3) {
			JIns t = *in;
			t.seg = SEG_DS;
			jt_ea(&t, 0);
			jt_ea_linear();
			e_lw(T1, R_CPU, SEG_BASE_OFF(SEG_DS));
			e_sub(A3, T0, T1);
		} else {
			e_li(A3, 0);
		}
		e_li(A1, b | (in->mod << 14 | in->reg << 11 | in->rm << 8) | (in->opsz16 ? 0x10000 : 0));
		e_li(A2, in->seg >= 0 ? in->seg : in->dseg >= 0 ? in->dseg : SEG_DS);
		e_li(A4, in->eip);
		e_li(A5, in->eip + in->len);
		// a plain call (no thunk): the flags are stored, nothing else lives in the registers a call may change, and
		// the guest's are in the ones it keeps (s1-s8); FNSTSW AX (DF E0) is the one that changes a guest register
		const bool fnstsw_ax = b == 0xdf && in->mod == 3 && in->reg == 4;
		if (fnstsw_ax) e_sw(jg[0], R_CPU, 0);
		e_mv(A0, R_CPU);
		e_call_abs((const void *) jit_h_fpu);
		if (fnstsw_ax) e_lw(jg[0], R_CPU, 0);
		jt_pf = PF_NONE;
		JStub *st = jt_stub(STUB_STOP);
		st->at = e_branch(BNE, A0, X0);
		break;
	}
	case K_PMFAR: {   // protected mode: jit_h_pmfar, then on through jit_r_stop (the block ends here)
		u32 op = b;
		jt_flags_store();
		if (b == 0xff) {   // CALL or JMP FAR [m]: the pointer read here (a fault leaves before anything is done)
			jt_ea(in, 0);
			jt_load(A2, bits / 8);
			jt_ea(in, bits / 8);
			jt_load(A3, 2);
			op = in->reg == 3 ? 0x9a : 0xea;
		} else {
			e_li(A2, b == 0x9a || b == 0xea ? in->imm : b == 0xca || b == 0xcd ? in->imm & 0xffff : 0);
			e_li(A3, b == 0x9a || b == 0xea ? in->imm2 & 0xffff : 0);
		}
		e_li(A1, op | (in->opsz16 ? 0x100 : 0));
		e_li(A4, in->eip);
		e_li(A5, in->eip + in->len);
		{
			u32 f = (u32) (uintptr_t) jit_h_pmfar;
			s32 lo = (s32) (f << 20) >> 20;
			e_lui(T6, f - (u32) lo);
			e_addi(T6, T6, lo);
		}
		e_call_near(jit_r_callc);
		jt_pf = PF_NONE;
		JStub *st = jt_stub(STUB_STOP);
		st->at = e_branch(BNE, A0, X0);
		jt_link_exit(in->eip + in->len);   // (0: on at the next instruction after all)
		break;
	}
	// ---- real mode far transfers: CS is a selector times 16 (tiny386's set_seg)
	case K_JMPF: case K_CALLF:
		if (in->kind == K_CALLF) {
			e_lw(A0, R_CPU, SEG_SEL_OFF(SEG_CS));
			e_li(A4, in->eip + in->len);
			jt_push2(A0, A4, bits / 8);
		}
		jt_flags_store();
		e_li(A0, in->imm2 & 0xffff);
		jt_seg_load(SEG_CS, A0);
		jt_link_exit_cs(in->imm, (in->imm2 & 0xffff) << 4);   // (real and virtual-8086 mode: CS is a selector times 16)
		break;
	case K_RETF: {
		int n = bits / 8;
		jt_stack_ea(0);
		jt_load(A1, n);
		jt_stack_ea(n);
		jt_load(A3, 2);
		u32 add = 2 * n + (b == 0xca ? in->imm : 0);
		if (jt_mode & JM_STACK16) { e_li(T6, add); e_add(A6, jg[4], T6); jt_set_r(4, A6, 16, false); }
		else { e_li(T6, add); e_add(jg[4], jg[4], T6); }
		jt_flags_store();
		jt_seg_load(SEG_CS, A3);
		e_slli(A2, A3, 4);
		jt_ijc_exit(A2);
		break;
	}
	case K_FARIND: {
		int n = bits / 8;
		jt_ea(in, 0);
		jt_load(A1, n);
		jt_ea(in, n);
		jt_load(A3, 2);
		if (in->reg == 3) {   // CALL: the return address
			e_lw(A0, R_CPU, SEG_SEL_OFF(SEG_CS));
			e_li(A4, in->eip + in->len);
			jt_push2(A0, A4, n);
		}
		jt_flags_store();
		jt_seg_load(SEG_CS, A3);
		e_slli(A2, A3, 4);
		jt_ijc_exit(A2);
		break;
	}
	case K_INT: {   // as tiny386's call_isr in real mode: FLAGS, CS, IP pushed; IF and TF cleared
		jt_flags_store();
		e_lw_abs(T6, &t386_int_vec[in->imm & 0xff]);   // (counted: serial "cpu")
		e_addi(T6, T6, 1);
		e_sw_abs(T6, T0, &t386_int_vec[in->imm & 0xff]);
		e_mv(A0, R_CPU);
		e_call((const void *) jit_h_pushf);   // (the flags made whole: cc.mask = 0)
		jt_push(A0, 2, 2);
		e_lw(A0, R_CPU, SEG_SEL_OFF(SEG_CS));
		jt_push(A0, 2, 2);
		e_li(A0, in->eip + in->len);
		jt_push(A0, 2, 2);
		e_lw(T0, R_CPU, CPU_OFF(idt.base));
		e_addi(T0, T0, (in->imm & 0xff) * 4);
		jt_load(A1, 2);
		e_addi(T0, T0, 2);
		jt_load(A3, 2);
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, ~(IF | TF));
		e_sw(T6, R_CPU, CPU_OFF(flags));
		jt_pf = PF_NONE;
		jt_seg_load(SEG_CS, A3);
		e_slli(A2, A3, 4);
		jt_ijc_exit(A2);
		break;
	}
	case K_IRET: {   // real mode, 16 bits: IP, CS, FLAGS popped; an interrupt now enabled and pending: the dispatcher
		jt_stack_ea(0);
		jt_load(A1, 2);
		jt_stack_ea(2);
		jt_load(A3, 2);
		jt_stack_ea(4);
		jt_load(A4, 2);
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_srli(T6, T6, 16);
		e_slli(T6, T6, 16);
		e_or(T6, T6, A4);
		e_lw(A5, R_CPU, CPU_OFF(flags_mask));
		e_and(T6, T6, A5);
		e_ori(T6, T6, 2);
		e_sw(T6, R_CPU, CPU_OFF(flags));
		e_sw(X0, R_CPU, CPU_OFF(cc.mask));
		jt_pf = PF_NONE;
		if (jt_mode & JM_STACK16) { e_addi(A6, jg[4], 6); jt_set_r(4, A6, 16, false); }
		else e_addi(jg[4], jg[4], 6);
		jt_seg_load(SEG_CS, A3);
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, TF);
		u32 *tf = e_branch(BNE, T6, X0);   // (the trap flag: single steps, from the dispatcher)
		e_lw(T6, R_CPU, CPU_OFF(flags));
		e_andi(T6, T6, IF);
		u32 *no = e_branch(BEQ, T6, X0);
		e_lbu(T6, R_CPU, CPU_OFF(intr));
		u32 *none = e_branch(BEQ, T6, X0);
		j_bind(tf, jp);
		e_li(A0, EXIT_STOP);   // (a1: the next eip)
		{
			u32 t = (u32) (uintptr_t) t386_jit_exit;
			s32 lo = (s32) (t << 20) >> 20;
			e_lui(T6, t - (u32) lo);
			e_jalr(X0, T6, lo);
		}
		j_bind(no, jp);
		j_bind(none, jp);
		e_slli(A2, A3, 4);
		jt_ijc_exit(A2);
		break;
	}
	case K_JMPI: case K_CALLI:
		jt_get_e(in, A1, bits, false);
		if (in->kind == K_CALLI) {
			e_li(A0, in->eip + in->len);
			jt_push(A0, bits / 8, bits / 8);
		}
		jt_flags_store();
		jt_ijc_exit(-1);
		break;
	case K_LOOP: {
		u32 disp = (u32) (s32) (s8) in->imm;
		if (!jt_pf_late()) jt_flags_store();   // (else at each exit: jt_link_exit_fl)
		u32 *taken;
		if (b == 0xe3) {   // JCXZ / JECXZ
			if (in->adsz16) { jt_zext(T2, jg[1], 16); taken = e_branch(BEQ, T2, X0); }
			else taken = e_branch(BEQ, jg[1], X0);
		} else if (b == 0xe2) {   // LOOP
			if (in->adsz16) {
				e_addi(T2, jg[1], -1);
				jt_zext(T2, T2, 16);
				jt_set_r(1, T2, 16, true);
				taken = e_branch(BNE, T2, X0);
			} else {
				e_addi(jg[1], jg[1], -1);
				taken = e_branch(BNE, jg[1], X0);
			}
		} else {   // LOOPE, LOOPNE: (E)CX != 0 and ZF
			if (in->adsz16) {
				e_addi(T2, jg[1], -1);
				jt_zext(T2, T2, 16);
				jt_set_r(1, T2, 16, true);
				e_sltu(T2, X0, T2);
			} else {
				e_addi(jg[1], jg[1], -1);
				e_sltu(T2, X0, jg[1]);
			}
			jt_cond(b == 0xe1 ? 4 : 5, A0);
			e_and(T2, T2, A0);
			taken = e_branch(BNE, T2, X0);
		}
		jt_link_exit_fl(in->eip + in->len);
		j_bind(taken, jp);
		jt_link_exit_fl(jt_target(in, disp));
		break;
	}
	case K_REPSTR:
		jt_repstr(in, bits);
		break;
	case K_REPCMP:
		jt_repcmp(in, bits);
		break;
	default:
		jt_interp(in);
		break;
	}
}

// ---- a block

// leave for the interpreter at st->eip, with the flags as they were then: through t386_jit_leave(_f), the x86
// address (and the flags' routine) after the call
static void jt_stub_leave(JStub *st)
{
	if (st->refund) e_addi(R_BUDGET, R_BUDGET, st->refund);   // it and the rest weren't done here
	jt_pf = st->pf;
	jt_pf_bits = st->pf_bits;
	jt_pf_stored = st->pf_stored;
	u32 *f = NULL;
	if (jt_pf > PF_DEAD && !jt_pf_stored) {
		f = jt_fstore_of(jt_pf, jt_pf_bits);
		if (!f) {   // (none made for these: inline)
			jt_flags_store();
			jt_exit(EXIT_INTERP, st->eip);
			return;
		}
	}
	e_call_near(f ? jit_t_leave_f : jit_t_leave);
	E(st->eip);
	if (f) E((u32) (uintptr_t) f);
}

#ifdef T386_JIT_SIZES   // (a measurement: where the code's words go, printed at exit)
static long jsz_kind[64][2], jsz_stub[32][2], jsz_pro[2];
// (serial "jit sizes": since the last time) the words of each kind's
// translations, of each kind's stubs (+8: with paging) and of the blocks in all
void t386_jit_sizes_report(void (*out)(const char *))
{
	char line[80];
	for (int k = 0; k < 64; k++)
		if (jsz_kind[k][1]) {
			snprintf(line, sizeof line, "kind %2d: %8ld ins %6.1f words, %8ld in all", k, jsz_kind[k][1],
				 (double) jsz_kind[k][0] / jsz_kind[k][1], jsz_kind[k][0]);
			out(line);
		}
	for (int k = 0; k < 32; k++)
		if (jsz_stub[k][1]) {
			snprintf(line, sizeof line, "stub %2d: %8ld      %6.1f words, %8ld in all", k, jsz_stub[k][1],
				 (double) jsz_stub[k][0] / jsz_stub[k][1], jsz_stub[k][0]);
			out(line);
		}
	snprintf(line, sizeof line, "inline, all: %ld blocks %.1f words each", jsz_pro[1], (double) jsz_pro[0] / (jsz_pro[1] + !jsz_pro[1]));
	out(line);
	memset(jsz_kind, 0, sizeof jsz_kind);
	memset(jsz_stub, 0, sizeof jsz_stub);
	memset(jsz_pro, 0, sizeof jsz_pro);
}
#ifndef ESP_PLATFORM
static void jsz_line(const char *l) { fprintf(stderr, "%s\n", l); }
__attribute__((destructor)) static void jsz_report(void) { t386_jit_sizes_report(jsz_line); }
#endif
#define JSZ(a, k, from) (a[k][0] += jp - (from), a[k][1]++)
#else
#define JSZ(a, k, from)
#endif
// With paging, a read's or a write's slow path in two words (three with pending flags), if it can be: a call to the
// routine for its size and register (jit_t_cprd, jit_t_cpwr), then a word for its slow path (t386_jit_cprd*,
// t386_jit_cpwr*) to go on at st->resume, back from that word by its bits 0-12 in words, or to leave as
// jt_stub_leave would, with bits 13-18 the instructions to refund, bits 19-30 st->eip from the block's and bit 31
// the routine that writes out the pending flags in the word after it (t386_jit_h_cfault)
static bool jt_stub_compact(const JStub *st, int k)
{
	u32 *const *to = st->kind == STUB_READ ? jit_t_cprd[k] : jit_t_cpwr[st->redo][k];
	if (st->reg >= 32 || !to[st->reg]) return false;
	u32 *f = NULL;
	if (st->pf > PF_DEAD && !st->pf_stored && !(f = jt_fstore_of(st->pf, st->pf_bits))) return false;
	uword off = jt_cs_base + st->eip - jt_lin;
	int refund = st->refund;
#ifdef T386_JIT_VERIFY
	refund = 0;
#endif
	if (off > 0xfff || refund < 0 || refund > 63) return false;
	e_call_near(to[st->reg]);
	long back = jp - st->resume;
	if (back <= 0 || back >= 1 << 13) abort();   // (blocks are far smaller)
	E((u32) back | (u32) refund << 13 | (u32) off << 19 | (f ? 1u << 31 : 0));
	if (f) E((u32) (uintptr_t) f);
	return true;
}

// a stub made in an x87 run (jx_run): its registers written back to the x87's, as they were at the stub's instruction
static void jt_stub_x87wb(const JStub *st)
{
	if (!st->x87) return;
	e_call_near(jit_r_x87wb);
	E(st->x87d0);
	E(st->x87d1);
}

static void jt_emit_stubs(void)
{
#ifdef T386_JIT_SIZES
	u32 *jsz_from = jp;
#endif
	for (int i = 0; i < jt_nstubs; i++) {
		JStub *st = &jt_stubs[i];
#ifdef T386_JIT_SIZES
		if (i) JSZ(jsz_stub, jt_stubs[i - 1].kind + ((jt_mode & JM_PAGED) ? 8 : 0), jsz_from);
		jsz_from = jp;
#endif
		if (st->far) {   // an address outside the direct region: the TLB's lookup, and back if the page is there
			j_bind(st->far, jp);
			if (st->far_k == 3) {
				e_addi(T1, T0, st->a1);
				e_call_near(jit_r_tlbg[st->far_w]);
				u32 *miss = e_branch(BEQ, R_GRP, X0);
				j_bind(e_jump(), st->back);
				j_bind(miss, jp);
			} else {
				e_call_near(jit_r_tlb[st->far_w][st->far_k]);
				u32 *miss = e_branch(BEQ, T1, X0);
				j_bind(e_jump(), st->back);
				j_bind(miss, jp);
			}
		}
		j_bind(st->at, jp);
		for (int k = 0; k < 5; k++) j_bind(st->more[k], jp);
		if (st->x87ff) {   // (jx_run, jit x87ff) results not checked yet: one the FPU flagged, the run again in the usual code
			const int t = st->reg == T6 ? T2 : T6;
			e_csrr(t, CSR_FFLAGS);
			e_andi(t, t, 0x1e);
			u32 *ok = e_branch(BEQ, t, X0);
			j_bind(e_jump(), jx_restart[st->x87run]);
			j_bind(ok, jp);
		}
		if (st->kind == STUB_GRP) {   // a group's lookup found nothing (t0 its span's start still): the TLB
			e_addi(T1, T0, st->a1);   // filled by t386_jit_h_grp and back, or the interpreter from this instruction
			e_call_near(jit_t_grp[st->a2 + ((jt_mode & JM_PAGED) ? 2 : 0)]);
			e_branch_to(BNE, R_GRP, X0, st->resume);
			jt_stub_leave(st);
			continue;
		}
		if ((jt_mode & JM_PAGED) && (st->kind == STUB_READ || st->kind == STUB_WRITE)) {   // with paging
			int k = st->size == 1 ? 0 : st->size == 2 ? 1 : 2;
			if (!st->x87 && jt_stub_compact(st, k)) continue;
			if (st->kind == STUB_WRITE) e_mv(T6, st->reg);
			e_call_near(st->kind == STUB_READ ? jit_t_prd[k] : jit_t_pwr[st->redo][k]);
			if (st->kind == STUB_READ) e_addi(st->reg, T6, 0);   // (one instruction even for t6: the helper skips it)
			j_bind(e_jump(), st->resume);
			jt_stub_x87wb(st);   // (a fault: the helper returns here)
			jt_stub_leave(st);
			continue;
		}
		if ((jt_mode & JM_PAGED) && st->kind == STUB_RMW) {   // plain RAM after all: its host address in t1
			int k = st->size == 1 ? 0 : st->size == 2 ? 1 : 2;
			e_call_near(jit_t_prmw[k]);
			u32 *no = e_branch(BEQ, T6, X0);
			e_mv(T1, T6);
			j_bind(e_jump(), st->resume);
			j_bind(no, jp);
			jt_stub_leave(st);
			continue;
		}
		switch (st->kind) {
		case STUB_FCALL:   // an x87 instruction's helper, when its inline code can't (jt_fpu_slow)
			e_lw(A0, R_CPU, CPU_OFF(fpu));
			if (st->a1 >= 0) e_li(A1, st->a1);
			if (st->a2 >= 0) e_li(A2, st->a2);
			e_call_abs(st->fn);
			j_bind(e_jump(), st->resume);
			break;
		case STUB_READ:
			e_call_abs(st->size == 1 ? (void *) t386_jit_rd1 : st->size == 2 ? (void *) t386_jit_rd2 : (void *) t386_jit_rd4);
			if (st->sext) jt_sext(st->reg, T6, st->size * 8);
			else e_mv(st->reg, T6);
			j_bind(e_jump(), st->resume);
			break;
		case STUB_WRITE: {   // t6 nonzero after: the write would overwrite translated code (jit_h_write)
			if (st->vga) {   // (jt_store) not the VGA's one plane after all: plain RAM as any store, else on
				e_srli(T1, T0, 12);
				e_add(T1, T1, R_MAP);
				e_lb(T1, T1, 0);
				u32 *no = e_branch(BNE, T1, X0);
				e_add(T1, T0, R_MEM);
				e_sb(st->reg, T1, 0);
				j_bind(e_jump(), st->resume);
				j_bind(no, jp);
			}
			e_mv(T6, st->reg);
			e_call_near(jit_vga_wr[st->redo][st->size == 1 ? 0 : st->size == 2 ? 1 : 2]);
			u32 *code = st->redo ? e_branch(BNE, T6, X0) : NULL;
			j_bind(e_jump(), st->resume);
			if (code) {   // not written: the interpreter does the instruction, then the new code runs
				j_bind(code, jp);
				jt_stub_x87wb(st);
				jt_stub_leave(st);
			}
			break;
		}
		case STUB_X87:   // an x87 run's check failed: its registers written back, on in the usual code (jx_run)
			jt_stub_x87wb(st);
			j_bind(e_jump(), st->resume);
			break;
		case STUB_RMW: {   // plain RAM after all? back with its host address in t1; else as STUB_EXIT
			e_call_near(jit_rmw_chk[st->size == 1 ? 0 : st->size == 2 ? 1 : 2]);
			u32 *no = e_branch(BEQ, T6, X0);
			e_add(T1, T0, R_MEM);
			j_bind(e_jump(), st->resume);
			j_bind(no, jp);
			jt_stub_leave(st);
			break;
		}
		case STUB_CHECK0:   // a self-checking block's first instruction changed: noted, then as STUB_EXIT
			e_li(T6, st->eip + jt_cs_base);
			e_sw_abs(T6, T0, &jit_check_fail_lin);
			// fall through
		case STUB_EXIT:   // the instruction at eip goes to the interpreter, with the flags as they were
			jt_stub_leave(st);
			break;
		case STUB_IRQ:   // STI with an interrupt waiting: leave after the next instruction, to have it taken
			if (st->refund > 1) e_addi(R_BUDGET, R_BUDGET, st->refund - 1);   // the rest wasn't done
			jt_pf = st->pf;
			jt_pf_bits = st->pf_bits;
			jt_pf_stored = st->pf_stored;
			jt_flags_store();
			jt_exit(EXIT_STOP, st->eip);
			break;
		case STUB_BUDGET:   // (the block's entry: one word, jit_t_bexit)
			e_call_near(jit_t_bexit);
			break;
		case STUB_STOP: {   // jit_h_interp stopped the block: its reason, at cpu->next_ip
			if (st->refund > 1) e_addi(R_BUDGET, R_BUDGET, st->refund - 1);   // the rest wasn't done
			e_li(A3, jt_mode);
			e_jump_abs(jit_r_stop);
			break;
		}
		}
	}
#ifdef T386_JIT_SIZES
	if (jt_nstubs) JSZ(jsz_stub, jt_stubs[jt_nstubs - 1].kind + ((jt_mode & JM_PAGED) ? 8 : 0), jsz_from);
#endif
}

static inline bool jt_is_sti(const JIns *in) { return in->kind == K_FLAGOP && in->op == 0xfb && !in->two; }
static inline bool jt_is_movss(const JIns *in)   // MOV SS or POP SS
{
	return (in->kind == K_MOVSEG && in->op == 0x8e && in->reg == SEG_SS) || (in->kind == K_POPSEG && in->op == 0x17);
}

// ---- x87 runs: consecutive x87 instructions with inline code (jt_fpu_core) translated with the x87's registers in
// host ones. A 3D game's demo runs 1.9 million x87 instructions a second (a fifth of its instructions), ~10 in a row
// between those that go to C; each was a call of its routine, ~40 instructions for the x87's TOP, the registers kept
// as singles (sv), each value's sb[] and the bits saying so (21.5% of the time, 46 cycles each). Here
// the run's stack slots are tracked while translating: relative to TOP at its start (TOP0), in host registers of a
// pool kept across calls (fs0-fs9, saved by t386_jit_enter), loaded at the start (those read before written, once
// sv says they are singles) and written back at the end (those written: sb, sv, rawtagw; TOP). FXCH and the stack
// copies (FLD/FST ST(i)) are no code at all. A result goes to a register of its own (values are never changed in
// place), so the slots' registers as they were before an instruction still hold when its check fails (an operand or
// a result not a normal single, as the inline code's checks): then the registers are written back as they were (a
// STUB_X87: jit_r_x87wb, from two words saying which slot is in which register and TOP's change) and the rest of the
// run goes on in the usual code, made after the run (the control word not the translation's, or a slot not a single
// at the start: all of it). The run's memory accesses' stubs write back the same way before they leave (a fault).
int t386_jit_x87fast = 1;   // (serial "jit x87fast 0|1": made again with the routines)
static int jit_x87fast_on = 1;
// jit x87ff 1: a run's results up to its first store to memory or FNSTSW (or its end) are not each tested for a
// range in which a single's result is the x87's (exponent 2-253, as jx_arith does it): the FPU's accrued flags are
// cleared at the run's start and looked at once there (NV DZ OF UF: an invalid operation, a division by zero, an
// overflow, a result tiny and rounded), with the slots holding such results tested for a subnormal (an exact tiny
// result raises nothing; registers kept as singles must be normal or zero: t386_single). Raised: the run from its
// start in the usual code (nothing has left the run before that point). Its stubs before it look at the flags first.
int t386_jit_x87ff = 1;   // (serial "jit x87ff 0|1": the blocks made again)
static int jit_x87ff = 1;
static u32 jit_stat_x87ffre;   // runs sent back to their start by the flags (counted on that way)
// The FPU's flags as jit x87ff needs them (made with the routines; else it is off): an overflow raises OF, a tiny
// rounded result UF, an exact subnormal result nothing, a division by zero DZ, 0 / 0 NV
static bool jit_ff_ok;
static unsigned jit_ff_one(u32 a, u32 b, int op)
{
	float fa, fb, r;
	unsigned fl;
	memcpy(&fa, &a, 4);
	memcpy(&fb, &b, 4);
	asm volatile("csrw fflags, zero" ::: "memory");
	if (op == 0) asm volatile("fmul.s %0, %1, %2, rne" : "=f"(r) : "f"(fa), "f"(fb));
	else if (op == 1) asm volatile("fsub.s %0, %1, %2, rne" : "=f"(r) : "f"(fa), "f"(fb));
	else asm volatile("fdiv.s %0, %1, %2, rne" : "=f"(r) : "f"(fa), "f"(fb));
	asm volatile("csrr %0, fflags" : "=r"(fl) : "f"(r) : "memory");
	return fl & 0x1f;
}
static void jit_ff_test(void)
{
	jit_ff_ok = jit_ff_one(0x72177617, 0x60ad78ec, 0) == 0x05 &&   // 3e30 * 1e20: OF NX
		    jit_ff_one(0x0d8ccccd, 0x2ba66666, 0) == 0x03 &&   // 1.1 * 2^-100 * 1.3 * 2^-40: UF NX
		    jit_ff_one(0x00c00000, 0x00800000, 1) == 0x00 &&   // 1.5 * 2^-126 - 2^-126: exact
		    jit_ff_one(0x3f800000, 0x00000000, 2) == 0x08 &&   // 1 / 0: DZ
		    jit_ff_one(0x00000000, 0x00000000, 2) == 0x10;     // 0 / 0: NV
}
static long jit_stat_x87runs;
u32 t386_jit_x87_wbs;   // write-backs outside the runs' ends (a check failed, a fault): serial "jit"


void t386_fpu_put_f32(void *fpu, unsigned idx, uint32_t bits);   // (t386_fpu_jit.h: st[idx] = the single, any encoding)
void t386_jit_x87_wb(u32 d0, u32 d1)   // (jit_r_x87wb, the pool's registers in t386_jit_x87_spill)
{
	u8 *const f = (u8 *) jit_cpu->fpu;
	const unsigned top0 = *(const u32 *) (f + jt_fl.top) & 7;   // (TOP0: the run hasn't written TOP yet)
	u8 sv = f[jt_fl.sv], rw = f[jt_fl.rawtagw];
	for (int r = 0; r < 8; r++) {
		if (!(d1 >> r & 1)) continue;
		const unsigned phys = (top0 + r) & 7;
		const u32 v = t386_jit_x87_spill[(d0 >> 4 * r) & 15];
		rw |= 1 << phys;
		if (!(v >> 23 & 0xff) && (v << 1)) {   // (jit x87ff: an exact tiny result) a subnormal: st[] as a double, not sv
			t386_fpu_put_f32(f, phys, v);
			sv &= ~(1 << phys);
			continue;
		}
		*(u32 *) (f + jt_fl.sb + 4 * phys) = v;
		sv |= 1 << phys;
	}
	f[jt_fl.sv] = sv;
	f[jt_fl.rawtagw] = rw;
	unsigned d = (d1 >> 8) & 7;
	u8 empty = (f[jt_fl.empty] | (u8)(d1 >> 11)) & ~(u8)(d1 >> 19);
	f[jt_fl.empty] = (empty >> d) | (empty << (8 - d));
	*(u32 *) (f + jt_fl.top) = (top0 + d) & 7;
	t386_jit_x87_wbs++;

}

enum { XO_ARITHM, XO_FLDM, XO_FILDM, XO_FSTM, XO_FISTM, XO_FLDC, XO_ARITHR, XO_FXCH, XO_FLDR, XO_FSTR,
       XO_FCOMM, XO_FCOMR, XO_FNSTSW, XO_ARITHI };
struct JxOp { u8 kind, esc, g, i, pop; u32 cnst; };
// in's form if jx_run translates it (exactly the forms jt_fpu_core makes inline code for, as K_FPU uses it)
static bool jx_classify(const JIns *in, struct JxOp *o)
{
	if (in->kind != K_FPU) return false;
	const u8 b = in->op;
	const int esc = b - 0xd8, g = in->reg, i = in->rm;
	*o = (struct JxOp) { 0, (u8) esc, (u8) g, (u8) i, 0, 0 };
	// the compares (C3 C2 C0 as fparith sets them: exact, any control word) and FNSTSW AX, which the runs do
	// themselves (out of them: the helpers, inline FNSTSW)
	if (b == 0xd8 && (g == 2 || g == 3)) {   // FCOM(P) m32 / ST(i)
		o->kind = in->mod != 3 ? XO_FCOMM : XO_FCOMR;
		o->pop = g == 3;
		return true;
	}
	if (in->mod == 3 && ((b == 0xdd && (g == 4 || g == 5)) ||                   // FUCOM(P) ST(i)
			     (b == 0xde && g == 3 && i == 1) || (b == 0xda && g == 5 && i == 1))) {   // F(U)COMPP
		o->kind = XO_FCOMR;
		o->pop = b == 0xdd ? g == 5 : 2;
		if (b != 0xdd) o->i = 1;
		return true;
	}
	if (b == 0xdf && in->mod == 3 && g == 4 && i == 0) { o->kind = XO_FNSTSW; return true; }
	if (!jt_fpu_core(in, false)) return false;
	if (in->mod != 3) {
		const struct JitFpuForm ff = jt_fpu_form(esc, g);
		if (ff.how == FF_ARITHG && jt_fpu_single()) o->kind = XO_ARITHM;
		else if (b == 0xda && jit_x87fi && jt_fpu_f32_helper[g] && jt_fpu_single()) o->kind = XO_ARITHI;   // FIADD.. m32
		else if (ff.how == FF_LD && ff.bytes == 4 && b == 0xd9) o->kind = XO_FLDM;
		else if (ff.how == FF_LD && ff.bytes == 4 && b == 0xdb) o->kind = XO_FILDM;
		else if ((ff.how == FF_ST || ff.how == FF_STP) && ff.bytes == 4 && b == 0xd9) o->kind = XO_FSTM, o->pop = ff.how == FF_STP;
		else if ((ff.how == FF_ST || ff.how == FF_STP) && ff.bytes == 4 && b == 0xdb && jt_fpu_single())
			o->kind = XO_FISTM, o->pop = ff.how == FF_STP;
		else return false;
		return true;
	}
	if (!jt_fpu_reg_form(esc, g, i)) return false;
	if (b == 0xd9 && g == 5 && (i == 0 || i == 6)) {
		o->kind = XO_FLDC;
		o->cnst = i == 0 ? 0x3f800000 : 0;
		return true;
	}
	const void *fn = jt_fpu_reg_fn(esc, g);
	if ((esc == 0 || esc == 4 || esc == 6) && jt_fpu_reg_helper[g] && jt_fpu_single()) o->kind = XO_ARITHR, o->pop = esc == 6;
	else if (fn == (const void *) t386_fpu_fxch_reg) o->kind = XO_FXCH;
	else if (fn == (const void *) t386_fpu_fld_reg) o->kind = XO_FLDR;
	else if (fn == (const void *) t386_fpu_fst_reg || fn == (const void *) t386_fpu_fstp_reg) o->kind = XO_FSTR, o->pop = g == 3;
	else return false;
	return true;
}

// the last instruction of an x87 run starting at jt_ins[i] (two or more), or -1
static int jx_run_end(int i, int n, bool checked)
{
	struct JxOp o;
	if (!jit_x87fast_on || checked || (i && jt_is_sti(&jt_ins[i - 1])) || !jx_classify(&jt_ins[i], &o)) return -1;
	int e = i;
	while (e + 1 < n && jx_classify(&jt_ins[e + 1], &o)) e++;
	return e > i ? e : -1;
}

static int jx_alloc(void)   // a pool register no slot is in
{
	for (int p = 0; p < JX_POOL; p++)
		if (!jx_refc[p]) return p;
	joverflow = true;   // (can't be: 8 slots and a result)
	return 0;
}
static void jx_set(int r, int p)   // slot r in pool register p
{
	jx_refc[p]++;
	if (jx_reg[r] >= 0) jx_refc[(int) jx_reg[r]]--;
	jx_reg[r] = (s8) p;
	jx_dirty |= 1 << r;
}
static inline int jx_slot(int i) { return (jx_d + i) & 7; }
static inline int jx_f(int i) { return jx_pool[(int) jx_reg[jx_slot(i)]]; }   // ST(i)'s host register

#define JX_MAX_DEOPT 160
static struct { int stub, k; } jx_deopt[JX_MAX_DEOPT];
static int jx_ndeopt;
static void jx_fail(u32 *br, int k)   // br (a branch) taken: the check of instruction k failed (STUB_X87)
{
	JStub *st = jt_stub(STUB_X87);   // (its x87d0/x87d1: the state before instruction k)
	st->at = br;
	if (jx_ndeopt < JX_MAX_DEOPT && !jt_stubs_full) {
		jx_deopt[jx_ndeopt].stub = (int) (st - jt_stubs);
		jx_deopt[jx_ndeopt++].k = k;
	} else {
		joverflow = true;   // (the block is made again, shorter)
	}
}

static void jx_nz(int f, int k)   // instruction k's check: host register f a normal single or a zero (fclass)
{
	e_fclass_s(T6, f);
	e_andi(T6, T6, 0x5a);   // (-normal, -0, +0, +normal)
	jx_fail(e_branch(BEQ, T6, X0), k);
}

// A run's memory operands of the same form (segment, base, index, scale: registers the run doesn't change) close to
// each other share one TLB lookup (paged code: a game's x87 code reads its globals, a page of them, a lookup each):
// the group's first access looks its page up and checks that the group's bytes are all in it, its host address kept
// in a register of the group's; the others are a load or a store at an offset from it (two instructions: the register
// is checked). Else (a miss, or the bytes run on into the next page: a stack frame's or a structure's that a page
// boundary cuts, each time it runs) the register is 0 and each access takes its slow way (jx_cold): sending the run to
// the usual code there instead (jx_fail) did that ~7 thousand times a second in a 3D game. Reads and writes in
// groups of their own (a page's writes may go elsewhere: code).
#define JX_GREGS 6
static const u8 jx_greg[JX_GREGS] = { A4, A5, A7, T3, T4, T5 };   // (free in a run: the flags stored before it)
static struct { s8 grp; s8 first; s32 off; } jx_mem[JIT_MAX_INS];   // per instruction of the run (grp -1: none)
static struct { u8 seg, w; s8 base, index; u8 scale; u32 d1; s32 lo, hi; int n; } jx_grp[JIT_MAX_INS];
static void jx_group(int i0, int e, const struct JxOp *ops)
{
	int ng = 0;
	bool eax = false;   // (FNSTSW AX in the run: EAX changes)
	for (int k = i0; k <= e; k++) eax |= ops[k - i0].kind == XO_FNSTSW;
	for (int k = i0; k <= e; k++) {
		const JIns *in = &jt_ins[k];
		jx_mem[k - i0].grp = -1;
		const u8 kind = ops[k - i0].kind;
		if (in->mod == 3 || !(jt_mode & JM_PAGED) || in->adsz16 || in->disp_dyn) continue;
		if (eax && (in->base == 0 || in->index == 0)) continue;
		const bool w = kind == XO_FSTM || kind == XO_FISTM;
		const u8 seg = in->seg >= 0 ? in->seg : in->dseg;
		int g = 0;
		for (; g < ng; g++) {
			const s32 o = (s32) (in->disp - jx_grp[g].d1);
			if (jx_grp[g].seg == seg && jx_grp[g].w == w && jx_grp[g].base == in->base && jx_grp[g].index == in->index &&
			    jx_grp[g].scale == in->scale && o >= -2048 && o <= 2044 &&
			    (o < jx_grp[g].lo ? jx_grp[g].hi - o : o - jx_grp[g].lo) <= 2044)
				break;
		}
		if (g == ng) {
			jx_grp[ng].seg = seg; jx_grp[ng].w = w; jx_grp[ng].base = in->base; jx_grp[ng].index = in->index;
			jx_grp[ng].scale = in->scale; jx_grp[ng].d1 = in->disp; jx_grp[ng].lo = jx_grp[ng].hi = 0; jx_grp[ng].n = 0;
			ng++;
		}
		const s32 o = (s32) (in->disp - jx_grp[g].d1);
		if (o < jx_grp[g].lo) jx_grp[g].lo = o;
		if (o > jx_grp[g].hi) jx_grp[g].hi = o;
		jx_grp[g].n++;
		jx_mem[k - i0].grp = (s8) g;
		jx_mem[k - i0].off = o;
	}
	// registers for the groups of two or more, in order (the rest: their own lookups)
	int nr = 0;
	s8 reg_of[JIT_MAX_INS];
	for (int g = 0; g < ng; g++) reg_of[g] = jx_grp[g].n >= 2 && nr < JX_GREGS ? (s8) jx_greg[nr++] : -1;
	bool seen[JIT_MAX_INS] = { false };
	for (int k = i0; k <= e; k++) {
		const int g = jx_mem[k - i0].grp;
		if (g < 0) continue;
		if (reg_of[g] < 0) { jx_mem[k - i0].grp = -1; continue; }
		jx_mem[k - i0].first = !seen[g];
		seen[g] = true;
		jx_mem[k - i0].grp = (s8) g;
	}
	for (int g = 0; g < ng; g++) jx_grp[g].n = reg_of[g];   // (n: now the group's register)
}
// (jit x87ff) in a run's part before its first store or FNSTSW: results not tested one by one, jx_unck the pool's
// registers holding such results; jx_ff_check tests them all, its branches (jx_ffbr) to the run's start
static bool jx_ff;
static u16 jx_unck;
#define JX_MAX_FFBR 4
static u32 *jx_ffbr[JX_MAX_FFBR];
static int jx_nffbr;
static void jx_ff_check(void)
{
	jx_ff = false;
	if (!jx_ff_open) return;
	jx_ff_open = false;
	e_csrr(T6, CSR_FFLAGS);
	e_andi(T6, T6, 0x1e);   // (NV DZ OF UF)
	u16 seen = 0;
	for (int r = 0; r < 8; r++) {   // the slots holding results not tested: not a subnormal (fclass 04h, 20h)
		const int p = jx_reg[r];
		if (p < 0 || !(jx_unck >> p & 1) || (seen >> p & 1)) continue;
		e_fclass_s(seen ? T2 : T1, jx_pool[p]);
		if (seen) e_or(T1, T1, T2);
		seen |= 1 << p;
	}
	if (seen) {
		e_andi(T1, T1, 0x24);
		e_or(T6, T6, T1);
	}
	jx_unck = 0;
	if (jx_nffbr < JX_MAX_FFBR) jx_ffbr[jx_nffbr++] = e_branch(BNE, T6, X0);
	else joverflow = true;   // (can't be: one part a run)
}

// slot dst = ST(0) op b (b a host register; 5, 7: b op ST(0)) as jt_fpu_arith does it, its checks instruction k's
static void jx_arith(int g, int k, int fb, int dst)
{
	static const u8 f7[8] = { 0x00, 0x08, 0, 0, 0x04, 0x04, 0x0c, 0x0c };
	const bool rev = g == 5 || g == 7;
	const int fa = jx_f(0), p = jx_alloc(), fd = jx_pool[p];
	e_fop_s(f7[g], jt_x87_rm[(jt_x87_cw >> 10) & 3], fd, rev ? fb : fa, rev ? fa : fb);
	if (jx_ff) {   // (jit x87ff) checked later, by the FPU's flags (jx_ff_check)
		jx_ff_open = true;
		jx_unck |= 1 << p;
		jx_set(dst, p);
		return;
	}
	e_fmv_x_w(T2, fd);
	e_srli(T6, T2, 23);
	e_andi(T6, T6, 0xff);
	e_addi(T6, T6, -2);
	e_sltiu(T6, T6, 252);
	u32 *ok = e_branch(BNE, T6, X0), *ok2 = NULL;
	e_slli(T6, T2, 1);
	jx_fail(e_branch(BNE, T6, X0), k);
	if (g == 1 || g >= 6) {   // FMUL FDIV(R): a zero operand
		e_fmv_x_w(T6, fa);
		e_slli(T6, T6, 1);
		ok2 = e_branch(BEQ, T6, X0);
		e_fmv_x_w(T6, fb);
		e_slli(T6, T6, 1);
		jx_fail(e_branch(BNE, T6, X0), k);
	}
	j_bind(ok, jp);
	j_bind(ok2, jp);
	jx_set(dst, p);
}

// The slots in mask loaded into their registers (the run's start) or stored from them with sv's and rawtagw's bits
// (its end): a0 the FPU, a3 TOP0. x87 register (TOP0 + r) & 7: when TOP0 + the highest slot is below 8 (always with
// the stack empty at the start, TOP0 0) it is sb[TOP0 + r], a load or a store each; else the sum wrapped for each.
static void jx_slots_io(u8 mask, bool store)
{
	int hi = 7;
	while (!(mask >> hi & 1)) hi--;
	e_slli(T6, A3, 2);
	e_add(T6, T6, A0);   // (&sb[TOP0] - jt_fl.sb)
	u32 *wrap = NULL;
	if (hi) {
		e_addi(T1, A3, hi - 8);
		wrap = e_branch(BGE, T1, X0);
	}
	for (int r = 0; r <= hi; r++) {
		if (!(mask >> r & 1)) continue;
		if (store) e_fsw(jx_pool[(int) jx_reg[r]], T6, jt_fl.sb + 4 * r);
		else e_flw(jx_pool[(int) jx_reg[r]], T6, jt_fl.sb + 4 * r);
	}
	if (store) {
		e_li(T6, mask);
		e_sll(T6, T6, A3);
		e_lbu(T1, A0, jt_fl.sv);
		e_or(T1, T1, T6);
		e_sb(T1, A0, jt_fl.sv);
		e_lbu(T1, A0, jt_fl.rawtagw);
		e_or(T1, T1, T6);
		e_sb(T1, A0, jt_fl.rawtagw);
	}
	if (!wrap) return;
	u32 *done = e_jump();
	j_bind(wrap, jp);
	for (int r = 0; r <= hi; r++) {
		if (!(mask >> r & 1)) continue;
		if (r) {
			e_addi(T6, A3, r);
			e_andi(T6, T6, 7);
			e_slli(T6, T6, 2);
		} else {
			e_slli(T6, A3, 2);
		}
		e_add(T6, T6, A0);
		if (store) e_fsw(jx_pool[(int) jx_reg[r]], T6, jt_fl.sb);
		else e_flw(jx_pool[(int) jx_reg[r]], T6, jt_fl.sb);
	}
	if (store) {   // (the mask rotated by TOP0)
		e_li(T6, mask);
		e_sll(T6, T6, A3);
		e_srli(T1, T6, 8);
		e_or(T6, T6, T1);
		e_lbu(T1, A0, jt_fl.sv);
		e_or(T1, T1, T6);
		e_sb(T1, A0, jt_fl.sv);
		e_lbu(T1, A0, jt_fl.rawtagw);
		e_or(T1, T1, T6);
		e_sb(T1, A0, jt_fl.rawtagw);
	}
	j_bind(done, jp);
}

// A group access's slow way, after the run's code (jx_run: its "cold" part): the operand looked up as usual (its own
// stubs, made with the run's state as it was at the access: jx_cold_state); for the group's first access the
// group's register zeroed first (no page for the group: the others take their slow ways too). Then back after it.
#define JX_MAX_COLD 48
static int jx_i0;   // (the run's first instruction)
static struct JxCold {
	int k; bool first, write;
	u32 *br[3], *resume;
	s8 reg[8]; u8 dirty; int d; struct JxTags tags; bool ff_open;
} jx_cold[JX_MAX_COLD];
static int jx_ncold;
static bool jx_cold_add(int k, bool first, bool write, u32 *b0, u32 *b1, u32 *b2)
{
	if (jx_ncold == JX_MAX_COLD) { joverflow = true; return false; }   // (the block is made again, shorter)
	struct JxCold *c = &jx_cold[jx_ncold++];
	c->k = k; c->first = first; c->write = write;
	c->br[0] = b0; c->br[1] = b1; c->br[2] = b2;
	memcpy(c->reg, jx_reg, sizeof jx_reg);
	c->tags = jx_tags;
	c->dirty = jx_dirty;
	c->d = jx_d;
	c->ff_open = jx_ff_open;
	return true;
}
// instruction k's memory operand in its group's register (+ *off), or -1: its own lookup (not in a group)
static int jx_addr(const JIns *in, int k, int i0, bool write, s32 *off)
{
	const int m = k - i0, g = jx_mem[m].grp;
	*off = 0;
	if (g < 0) return -1;
	const int r = jx_grp[g].n;
	if (!jx_mem[m].first) {   // (the group's register 0: the slow way)
		*off = jx_mem[m].off;
		jx_cold_add(k, false, write, e_branch(BEQ, r, X0), NULL, NULL);
		return r;
	}
	jt_ea(in, 0);
	const int seg = jt_seg_pending;
	jt_seg_pending = -1;
	const int dir = seg < 0 ? jt_dir_slot(write, 4) : -1;
	u32 *miss, *below = NULL;
	if (dir >= 0) {   // (as jt_ptlb: its direct region, else the slow way)
		e_lw(T6, R_MAP, write ? FTLB_DIR_OFF(dir, wlo) : FTLB_DIR_OFF(dir, rlo));
		e_lw(A6, R_MAP, write ? FTLB_DIR_OFF(dir, wlim) : FTLB_DIR_OFF(dir, rlim));
		e_sub(T1, T0, T6);
		miss = e_branch(BGEU, T1, A6);
		e_lw(T6, R_MAP, FTLB_DIR_OFF(dir, add));
		e_add(T1, T0, T6);
	} else {
		e_call_near(seg >= 0 ? jit_r_tlbs[seg][write][2] : jit_r_tlb[write][2]);   // (t0: the linear address after it)
		miss = e_branch(BEQ, T1, X0);
	}
	e_slli(T6, T0, 20);   // the page offset: the group's bytes in this page
	e_srli(T6, T6, 20);
	if (jx_grp[g].lo < 0) {
		e_addi(A6, T6, jx_grp[g].lo);
		below = e_branch(BLT, A6, X0);
	}
	e_addi(A6, T6, jx_grp[g].hi + 3);
	e_srli(A6, A6, 12);
	u32 *beyond = e_branch(BNE, A6, X0);
	e_mv(r, T1);
	jx_cold_add(k, true, write, miss, below, beyond);
	return r;
}
// the compare of ST(0) (host register fa) with fb, both normal singles or zeros: sw's C3 C2 C0 (equal: C3, less: C0)
static void jx_fcom(int fa, int fb)
{
	e_feq_s(T6, fa, fb);
	e_flt_s(T2, fa, fb);
	e_slli(T6, T6, 14);
	e_slli(T2, T2, 8);
	e_or(T6, T6, T2);
	e_lhu(T2, A0, jt_fl.sw);
	e_li(T1, 0xbaff);   // (~(C0 | C2 | C3))
	e_and(T2, T2, T1);
	e_or(T2, T2, T6);
	e_sh(T2, A0, jt_fl.sw);
}

static void jx_load(const JIns *in, int k, int i0)   // a1 = the run's instruction k's 4-byte operand
{
	s32 off;
	const int r = jx_addr(in, k, i0, false, &off);
	if (r < 0) {
		jt_ea(in, 0);
		jt_load(A1, 4);
	} else {
		e_lw(A1, r, off);
		if (jx_ncold) jx_cold[jx_ncold - 1].resume = jp;
	}
}
static void jx_store(const JIns *in, int k, int i0)   // a2 stored at instruction k's operand
{
	s32 off;
	const int r = jx_addr(in, k, i0, true, &off);
	if (r < 0) {
		jt_ea(in, 0);
		jt_store(A2, 4);
	} else {
		e_sw(A2, r, off);
		if (jx_ncold) jx_cold[jx_ncold - 1].resume = jp;
	}
}
// the slow ways (jx_cold), with the run's state at each for the stubs they make
static void jx_emit_cold(int n)
{
	for (int c = 0; c < jx_ncold; c++) {
		const struct JxCold *x = &jx_cold[c];
		const JIns *in = &jt_ins[x->k];
		for (int b = 0; b < 3; b++) j_bind(x->br[b], jp);
		memcpy(jx_reg, x->reg, sizeof jx_reg);
		jx_tags = x->tags;
		jx_dirty = x->dirty;
		jx_d = x->d;
		jx_ff_open = x->ff_open;
		jx_on = true;
		jt_refund = n - x->k;
		jt_cur_eip = in->eip;
		jt_no_redo = false;
		if (x->first) e_mv(jx_grp[jx_mem[x->k - jx_i0].grp].n, X0);
		jt_ea(in, 0);
		if (x->write) jt_store(A2, 4);
		else jt_load(A1, 4);
		j_bind(e_jump(), x->resume);
		jx_on = false;
		jx_ff_open = false;
	}
}

// Write the run's net effect once. Bits proved unchanged by the entry guard have already been removed.
static void jx_store_tags(int d, struct JxTags tags)
{
	d &= 7;
	if (!d && !tags.full && !tags.empty) return;
	// (n pushes and no more, or n pops: a shift)
	if (d && !tags.empty && tags.full == (u8) (0xff << d)) {
		e_lbu(T6, A0, jt_fl.empty);
		e_slli(T6, T6, 8 - d);
		e_sb(T6, A0, jt_fl.empty);
		return;
	}
	if (d && !tags.full && tags.empty == (1u << d) - 1) {
		e_lbu(T6, A0, jt_fl.empty);
		e_srli(T6, T6, d);
		e_ori(T6, T6, (u8) (0xff << (8 - d)));
		e_sb(T6, A0, jt_fl.empty);
		return;
	}
	e_lbu(T6, A0, jt_fl.empty);
	if (tags.full) e_andi(T6, T6, ~tags.full);
	if (tags.empty) e_ori(T6, T6, tags.empty);
	if (d) {
		e_slli(T1, T6, 8 - d);
		e_srli(T6, T6, d);
		e_or(T6, T6, T1);
	}
	e_sb(T6, A0, jt_fl.empty);
}

// Translate jt_ins[i0..e] (jx_run_end) as an x87 run, then the same instructions' usual code for when it can't
static void jx_run(int i0, int e, int n)
{
	if (!jt_fl.sb) t386_fpu_layout(&jt_fl);
	struct JxOp ops[JIT_MAX_INS];
	// the slots read before they are written (loaded at the start), and whether the control word matters
	u8 needin = 0, written = 0;
	struct JxTags need = {0}, changed = {0}, after[JIT_MAX_INS];
	bool possible = true;
	bool cw = false;
	int d = 0;
	for (int k = i0; k <= e; k++) {
		struct JxOp *o = &ops[k - i0];
		jx_classify(&jt_ins[k], o);
		const int s0 = d & 7, si = (d + o->i) & 7;
		u8 rd = 0, wr = 0, push = 0;
		switch (o->kind) {
		case XO_ARITHM: case XO_ARITHI: rd = 1 << s0; wr = 1 << s0; cw = true; break;
		case XO_FLDM: case XO_FILDM: case XO_FLDC: d--; push = wr = 1 << (d & 7); break;
		case XO_FSTM: rd = 1 << s0; break;
		case XO_FISTM: rd = 1 << s0; cw = true; break;
		case XO_ARITHR: rd = 1 << s0 | 1 << si; wr = 1 << (o->esc ? si : s0); cw = true; break;
		case XO_FXCH: rd = wr = 1 << s0 | 1 << si; break;
		case XO_FLDR: rd = 1 << si; d--; push = wr = 1 << (d & 7); break;
		case XO_FSTR: rd = 1 << s0; wr = 1 << si; break;
		case XO_FCOMM: rd = 1 << s0; break;
		case XO_FCOMR: rd = 1 << s0 | 1 << si; break;
		case XO_FNSTSW: break;
		}
		needin |= rd & ~written;
		written |= wr;
		// Check initial slots only until their first fill or free. Stack slots can contain holes.
		u8 popped = o->pop ? 1u << s0 : 0;
		if (o->pop == 2) popped |= 1u << ((s0 + 1) & 7);
		if ((rd & changed.empty) || (push & changed.full)) possible = false;
		need.full |= rd & ~changed.full;
		need.empty |= push & ~changed.empty;
		changed.full = (changed.full | wr) & ~popped;
		changed.empty = (changed.empty & ~wr) | popped;
		after[k - i0] = changed;
		d += o->pop;
	}
	jt_flags_store();   // (the old code's calls may change the registers the pending flags are in)
	u32 *whole[3] = {0}, *done = NULL, *entry[JIT_MAX_INS], *ff_tramp = NULL;
	int ff_run = -1;
	jx_ndeopt = 0;
	// (what the block has established already is not checked again; the run's instructions' usual code, made
	// below from the same start, leaves what is known after the run: no more than this code establishes)
	if (!possible || (need.full & need.empty) || (need.full & jt_tk_empty) || (need.empty & jt_tk_full))
		goto ordinary;
	jx_group(i0, e, ops);
	jx_i0 = i0;
	jx_ncold = 0;
	jt_refund = n - i0;
	jt_cur_eip = jt_ins[i0].eip;
	jt_no_redo = false;
	jt_fpu_nm();
	e_lw(A0, R_CPU, CPU_OFF(fpu));
	if ((need.full & ~jt_tk_full) || (need.empty & ~jt_tk_empty))
		whole[2] = jt_fpu_tag_guard(need.full & ~jt_tk_full, need.empty & ~jt_tk_empty);
	if (cw) {   // the control word's precision and rounding as translated (single: jt_fpu_single)
		e_lhu(T6, A0, jt_fl.cw);
		e_srli(T6, T6, 8);
		e_andi(T6, T6, 0xf);
		if (jt_x87_cw & 0xc00) e_xori(T6, T6, (jt_x87_cw >> 8) & 0xc);
#ifdef T386_FPU_STATS
		u32 *const cw_ok = e_branch(BEQ, T6, X0);   // (counted: jx_cwmiss)
		e_lhu(T6, A0, jt_fl.cw);
		e_srli(T6, T6, 4);
		e_andi(T6, T6, 0xf0);
		e_ori(T6, T6, (jt_x87_cw >> 8) & 15);
		e_slli(T6, T6, 2);
		e_li(A6, (u32) (uintptr_t) jx_cwmiss);
		e_add(T6, T6, A6);
		e_lw(A6, T6, 0);
		e_addi(A6, A6, 1);
		e_sw(A6, T6, 0);
		e_lhu(A3, A0, jt_fl.cw);   // (the usual code after it keeps nothing in the registers a call changes)
		e_li(A0, jt_lin);
		e_li(A1, jt_cs_base + jt_ins[i0].eip);
		e_li(A2, jt_x87_cw);
		e_call_abs((const void *) t386_jit_cwmiss);
		whole[0] = e_jump();
		j_bind(cw_ok, jp);
#else
		whole[0] = e_branch(BNE, T6, X0);
#endif
	}
	e_lw(A3, A0, jt_fl.top);
	if (needin) {   // those slots kept as singles: sv rotated by TOP0, bit r for slot r
		e_lbu(A4, A0, jt_fl.sv);
		e_slli(T6, A4, 8);
		e_or(T6, T6, A4);
		e_srl(T6, T6, A3);
		e_andi(T6, T6, needin);
		e_xori(T6, T6, needin);
		whole[1] = e_branch(BNE, T6, X0);
	}
	memset(jx_reg, -1, sizeof jx_reg);
	memset(jx_refc, 0, sizeof jx_refc);
	jx_d = 0;
	for (int r = 0; r < 8; r++)
		if (needin >> r & 1) jx_set(r, jx_alloc());
	if (needin) jx_slots_io(needin, false);
	jx_dirty = 0;
	jx_tags = (struct JxTags){0};
	jx_on = true;
	// (jit x87ff) the part before the first store or FNSTSW, if it has arithmetic: its results checked once
	jx_ff = jx_ff_open = false;
	jx_unck = 0;
	jx_nffbr = 0;
	if (jit_x87ff && jit_ff_ok && jx_nruns < JX_MAX_RUNS) {
		for (int k = i0; k <= e; k++) {
			const u8 kd = ops[k - i0].kind;
			if (kd == XO_FSTM || kd == XO_FISTM || kd == XO_FNSTSW) break;
			if (kd == XO_ARITHM || kd == XO_ARITHR || kd == XO_ARITHI) { jx_ff = true; break; }
		}
		if (jx_ff) {
			ff_run = jx_ff_run = jx_nruns++;
			e_csrwi(CSR_FFLAGS, 0);
		}
	}
	for (int k = i0; k <= e; k++) {
		const JIns *in = &jt_ins[k];
		const struct JxOp *o = &ops[k - i0];
		jt_refund = n - k;
		jt_cur_eip = in->eip;
		jt_no_redo = false;
		if (jx_ff && (o->kind == XO_FSTM || o->kind == XO_FISTM || o->kind == XO_FNSTSW)) jx_ff_check();   // (a value leaves)
		switch (o->kind) {
		case XO_ARITHM:
			jx_load(in, k, i0);
			e_fmv_w_x(0, A1);
			jx_nz(0, k);
			jx_arith(o->g, k, 0, jx_slot(0));
			break;
		case XO_ARITHI:   // the integer as a single, if exactly one (-2^24 .. 2^24 - 1, as FILD's)
			jx_load(in, k, i0);
			e_srai(T6, A1, 24);
			e_addi(T6, T6, 1);
			e_sltiu(T6, T6, 2);
			jx_fail(e_branch(BEQ, T6, X0), k);
			e_fcvt_s_w(0, A1);
			jx_arith(o->g, k, 0, jx_slot(0));
			break;
		case XO_FLDM: case XO_FILDM: {
			jx_load(in, k, i0);
			const int p = jx_alloc();
			if (o->kind == XO_FLDM) {
				e_fmv_w_x(jx_pool[p], A1);
				jx_nz(jx_pool[p], k);
			} else {   // (-2^24 .. 2^24 - 1: exact)
				e_srai(T6, A1, 24);
				e_addi(T6, T6, 1);
				e_sltiu(T6, T6, 2);
				jx_fail(e_branch(BEQ, T6, X0), k);
				e_fcvt_s_w(jx_pool[p], A1);
			}
			jx_d--;
			jx_set(jx_slot(0), p);
			break;
		}
		case XO_FLDC: {
			const int p = jx_alloc();
			if (o->cnst) {
				e_li(T6, o->cnst);
				e_fmv_w_x(jx_pool[p], T6);
			} else {
				e_fmv_w_x(jx_pool[p], X0);
			}
			jx_d--;
			jx_set(jx_slot(0), p);
			break;
		}
		case XO_FSTM:
			e_fmv_x_w(A2, jx_f(0));
			jx_store(in, k, i0);
			if (o->pop) jx_d++;
			break;
		case XO_FISTM:   // below 2^30 (t386_hw_f32_to_i32's test), by fcvt.w.s in the translation's rounding
			e_fmv_x_w(T2, jx_f(0));
			e_srli(T6, T2, 23);
			e_andi(T6, T6, 0xff);
			e_sltiu(T6, T6, 127 + 30);
			jx_fail(e_branch(BEQ, T6, X0), k);
			e_fcvt_w_s(A2, jx_f(0), jt_x87_rm[(jt_x87_cw >> 10) & 3]);
			jx_store(in, k, i0);
			jt_fist_precision(jx_f(0), A2);
			if (o->pop) jx_d++;
			break;
		case XO_ARITHR:
			jx_arith(o->g, k, jx_f(o->i), jx_slot(o->esc ? o->i : 0));
			if (o->pop) jx_d++;
			break;
		case XO_FXCH: {
			const int a = jx_slot(0), b = jx_slot(o->i);
			const s8 t = jx_reg[a];
			jx_reg[a] = jx_reg[b];
			jx_reg[b] = t;
			jx_dirty |= 1 << a | 1 << b;
			break;
		}
		case XO_FLDR: {
			const int p = jx_reg[jx_slot(o->i)];
			jx_d--;
			jx_set(jx_slot(0), p);
			break;
		}
		case XO_FSTR:
			jx_set(jx_slot(o->i), jx_reg[jx_slot(0)]);
			if (o->pop) jx_d++;
			break;
		case XO_FCOMM:
			jx_load(in, k, i0);
			e_fmv_w_x(0, A1);
			jx_nz(0, k);
			jx_fcom(jx_f(0), 0);
			jx_d += o->pop;
			break;
		case XO_FCOMR:
			jx_fcom(jx_f(0), jx_f(o->i));
			jx_d += o->pop;
			break;
		case XO_FNSTSW:   // (sw & 0xc7ff) | TOP << 11, TOP the run's now
			e_lhu(T6, A0, jt_fl.sw);
			e_li(T1, 0xc7ff);
			e_and(T6, T6, T1);
			if (jx_d & 7) {
				e_addi(T1, A3, jx_d & 7);
				e_andi(T1, T1, 7);
				e_slli(T1, T1, 11);
			} else {
				e_slli(T1, A3, 11);
			}
			e_or(T2, T6, T1);
			jt_set_r(0, T2, 16, false);   // (it uses t6 and a6)
			break;
		}
		jx_tags = after[k - i0];
		jx_tags.full &= ~need.full;
		jx_tags.empty &= ~need.empty;
	}
	jx_on = false;
	if (jx_ff) jx_ff_check();
	// the end: the slots written back, sv and rawtagw for them, TOP
	if (jx_dirty) jx_slots_io(jx_dirty, true);
	if (jx_d & 7) {
		e_addi(T6, A3, jx_d & 7);
		e_andi(T6, T6, 7);
		e_sw(T6, A0, jt_fl.top);
	}
	jx_store_tags(jx_d, jx_tags);
	done = e_jump();
	if (jx_nffbr) {   // (jit x87ff) a result flagged: counted, the run from its start in the usual code
		for (int m = 0; m < jx_nffbr; m++) j_bind(jx_ffbr[m], jp);
		e_li(T6, (u32) (uintptr_t) &jit_stat_x87ffre);
		e_lw(T1, T6, 0);
		e_addi(T1, T1, 1);
		e_sw(T1, T6, 0);
		ff_tramp = e_jump();
	}
	jx_emit_cold(n);
ordinary:
	// The usual code from the start, or from the instruction whose check failed.
	for (int k = i0; k <= e; k++) {
		entry[k - i0] = jp;
		if (k == i0) { j_bind(whole[0], jp); j_bind(whole[1], jp); j_bind(whole[2], jp); }
		jt_refund = n - k;
		jt_cur_eip = jt_ins[k].eip;
		jt_no_redo = false;
		jt_emit(&jt_ins[k]);
	}
	j_bind(done, jp);
	for (int m = 0; m < jx_ndeopt; m++) jt_stubs[jx_deopt[m].stub].resume = entry[jx_deopt[m].k - i0];
	j_bind(ff_tramp, entry[0]);
	if (ff_run >= 0) jx_restart[ff_run] = entry[0];
	jit_stat_x87runs++;
}

// Decode and translate the block at CS:eip (linear lin); NULL if not even its first instruction can be.
#include "t386_jit_known.h"

// (phys: the physical address of lin; with paging, JM_PAGED, the block stays within that page)
static JitBlock *jit_translate_n(CPUI386 *cpu, uword eip, uword lin, u8 mode, int max_ins, uword phys);
// A block too long for its branches to reach the x87 helpers' calls after it (STUB_FCALL) is made again with the
// calls in place (jt_fpu_slow); one too long even so: the callers make a shorter one.
// A dead block translated from the bytes at phys as they are now, for the same address, CS base and mode, back in
// place (see jit_grave), or NULL. (Its exits' links went when the blocks they led to died, or still lead to live ones;
// the links into it were kept, its entry guarded: jit_invalidate.)
// Are the bytes b was translated from in RAM again? (Its rewritten operands may hold anything: it reads them there.)
static bool jit_src_same(const JitBlock *b, const u8 *now)
{
	if (!b->ndyn) return !memcmp(b->src, now, b->nbytes);
	for (unsigned i = 0; i < b->nbytes; i++) {
		if (b->src[i] == now[i]) continue;
		int k = 0;
		while (k < b->ndyn && !(i >= (unsigned) (b->dyn[k] >> 3) && i < (unsigned) (b->dyn[k] >> 3) + (b->dyn[k] & 7))) k++;
		if (k == b->ndyn) return false;
	}
	return true;
}

static JitBlock *jit_revive(CPUI386 *cpu, uword lin, u8 mode, uword phys)
{
	if (!jit_grave || (mode & JM_PAGED)) return NULL;
	const uword cs_base = cpu->seg[SEG_CS].base;
	const bool checked = jit_volatile(phys);
	for (jbx *g = &jit_grave[jit_grave_hash(phys)]; *g; g = &jit_blk(*g)->gnext) {
		JitBlock *b = jit_blk(*g);
		if (b->phys != phys || b->lin != lin || b->cs_base != cs_base || b->mode != mode || b->checked != checked ||
		    phys + b->nbytes > (uword) cpu->phys_mem_size || !jit_src_same(b, cpu->phys_mem + phys))
			continue;
		*g = b->gnext;
		b->gnext = 0;
		b->dead = 0;
		b->fails = 0;
		b->born = cpu->cycle;
		if (b->guarded) {   // (the links into it lead here again)
			b->code[0] = b->entry[0];
			b->code[1] = b->entry[1];
			t386_jit_sync(b->code, 8);
			JIT_SUM_OF(b->code);
			b->guarded = 0;
			for (JitLink *l = b->links; b->dead_in && l; l = l->next)   // (as before jit_invalidate)
				if (l->store) jit_link_skip(l, b->code, false);
		}
		if (checked) {   // (as jit_translate_n: in the table only)
			unsigned h = jit_hash_of(b->lin);
			b->hnext = jit_hash[h];
			jit_hash[h] = jit_bx(b);
		} else {
			jit_add_block(b);
		}
		JIT_SUM_SET(b);
		jit_stat_revived++;
		return b;
	}
	return NULL;
}

// (the translator timed, serial "jit xbench": in builds with -DT386_JIT_XBENCH only; the counting is in the
// dispatcher's and the translator's way otherwise)
#ifndef T386_JIT_XBENCH
#define XB_PH0() ((void) 0)
#define XB_PH(k) ((void) 0)
#else
#ifdef ESP_PLATFORM
#define XB_CYC() ({ u32 _v; asm volatile("csrr %0, mcycle" : "=r"(_v)); _v; })
#define XB_INS() ({ u32 _v; asm volatile("csrr %0, minstret" : "=r"(_v)); _v; })
#else
#define XB_CYC() ((u32) clock())
#define XB_INS() 0u
#endif
// (the translator's time by part, since the last report: jit_translate_n's phases, XB_PH(k) ending part k)
#define XB_NPH 9
static unsigned long long xb_phc[XB_NPH], xb_phi[XB_NPH];
static u32 xb_tc, xb_ti;
#define XB_PH0() (xb_tc = XB_CYC(), xb_ti = XB_INS())
#define XB_PH(k) do { const u32 _c = XB_CYC(), _i = XB_INS(); xb_phc[k] += _c - xb_tc, xb_phi[k] += _i - xb_ti; xb_tc = _c, xb_ti = _i; } while (0)
#endif
static JitBlock *jit_translate(CPUI386 *cpu, uword eip, uword lin, u8 mode, int max_ins, uword phys)
{
	if (d32_maybe(cpu, eip)) return NULL;   // (a loader's start stays the dispatcher's to see: t386_d32.h)
	JitBlock *r = jit_revive(cpu, lin, mode, phys);
	if (r) return r;
	JitBlock *b = jit_translate_n(cpu, eip, lin, mode, max_ins, phys);
	if (!b && joverflow && !jt_fcall_here) {
		jt_fcall_here = true;
		b = jit_translate_n(cpu, eip, lin, mode, max_ins, phys);
		jt_fcall_here = false;
	}
	return b;
}
static uword jit_code_phys(CPUI386 *cpu, uword lin);

// A block whose last instruction runs on into the next page (jit_translate_n): it holds while that page still lies
// after the block's own in RAM. (Translated so like code without paging, its bytes in one stretch of RAM, written
// there as such; the dispatcher checks this before it enters the block, and other blocks jump into it through its
// xentry, which leaves for the dispatcher after a TLB flush. Linux's memmove has an instruction across a page, run
// for every 16 bytes it moves: before, each time by the interpreter, from the dispatcher.)
static bool jit_crossing_ok(CPUI386 *cpu, JitBlock *b)
{
	const uword next = (b->lin | 0xfff) + 1;
	return jit_code_phys(cpu, next) == (b->phys | 0xfff) + 1;
}

static JIT_SMALL JitBlock *jit_translate_n(CPUI386 *cpu, uword eip, uword lin, u8 mode, int max_ins, uword phys)
{
	const bool paged = mode & JM_PAGED;
	bool crossing = false;
	// Code that keeps being rewritten soon after it was translated (jit_volatile) is translated to check itself
	// instead (a program that writes a RETF into its compiled scalers and restores it, for every column drawn).
	bool checked = jit_volatile(phys);
	XB_PH0();
	// pass 1: decode
	int n = 0, ndyn = 0;
	static u16 dyn[JIT_MAX_DYN];
	uword cur = eip, bytes = 0;
	while (n < max_ins && bytes < 1024) {
		uword l = lin + bytes, pl = phys + bytes;
		int avail = 15;
		if (paged) {   // the page's end ends the block (an instruction across it too, but the last: jit_crossing_ok)
			if ((l >> 12) != (lin >> 12)) break;
			if (0x1000 - (l & 0xfff) < 15) {
				const uword next = (pl | 0xfff) + 1;
				if ((t386_jit_xlink & 2) && next < (uword) cpu->phys_mem_size && !pm_io(next >> 12) &&
				    jit_code_phys(cpu, (l | 0xfff) + 1) == next)
					avail = 15;
				else
					avail = 0x1000 - (l & 0xfff);
			}
		} else {   // up to the next page that isn't RAM
			if (l >= (uword) cpu->phys_mem_size || pm_io(l >> 12)) break;
			uword next_page = (l | 0xfff) + 1;
			if (next_page - l < 15 && (next_page >= (uword) cpu->phys_mem_size || pm_io(next_page >> 12)))
				avail = next_page - l;
		}
		JIns *in = &jt_ins[n];
		if (!jit_decode(cpu->phys_mem + pl, avail, mode & JM_CODE16, in)) break;
		if (n && jit_volatile(pl)) break;   // a self-modifying block starts here: the interpreter
		if ((mode & JM_CODE16) && cur + in->len > 0x10000) break;   // wrapping at 64 KB: the interpreter
		in->eip = cur;
		bool ends;
		jt_classify(in, mode, &ends);
		// (no room for its rewritten operands: the block ends before it, and the next one has its own)
		if (n && ndyn > JIT_MAX_DYN - 2 &&
		    ((in->imm_sz && jit_imm_dynamic(pl + in->imm_at, in->imm_sz)) ||
		     (in->disp_at && in->mod != 3 && jit_imm_dynamic(pl + in->disp_at, 4)) || jit_imm_dynamic(pl, 1)))
			break;
		// a rewritten immediate: read where it is (jt_imm_live), or the interpreter reads it (not one of a jump
		// that ends the block: its target is translated in, and a write to it invalidates the block)
		if (in->imm_sz && ndyn < JIT_MAX_DYN && (in->kind == K_INTERP || !ends) && jit_imm_dynamic(pl + in->imm_at, in->imm_sz)) {
			in->imm_dyn = 1;
			dyn[ndyn++] = (bytes + in->imm_at) << 3 | in->imm_sz;
			if (!jt_imm_live(in)) { in->kind = K_INTERP; in->fl = FL_READ; }
		}
		// a short Jcc whose condition is rewritten (a game's ray caster turns JGE into JLE and back for
		// every ray): its opcode is read where it runs (jt_emit), and writes to it don't invalidate the block
		if (in->kind == K_JCC && !in->two && in->len == 2 && ndyn < JIT_MAX_DYN && jit_imm_dynamic(pl, 1)) {
			in->op_dyn = 1;
			dyn[ndyn++] = bytes << 3 | 1;
		}
		// a rewritten displacement: read where it is (jt_ea; the interpreter reads it anyway)
		if (in->disp_at && in->mod != 3 && !checked && ndyn < JIT_MAX_DYN && jit_imm_dynamic(pl + in->disp_at, 4)) {
			in->disp_dyn = 1;
			dyn[ndyn++] = (bytes + in->disp_at) << 3 | 4;
		}
		// MOV SS and STI: the instruction after them comes before any interrupt (after MOV SS, MOV SP as a rule;
		// after STI, the HLT of STI; HLT): in the same block. A block ending with one would leave before it, and
		// an interrupt could come in between, at the end of a step.
		if ((jt_is_movss(in) || jt_is_sti(in)) && (n + 1 >= max_ins || ends)) break;
		in->ends = ends;
		// (with paging, any access may fault; without, a write may find translated code there: jit_h_write; and
		// without memory, DIV may fault, and MOV to a segment register in protected mode)
		// (jit_flrelax: with paging, a read as without it; 2: nor a plain store; 3: nor one without paging)
		const bool wr = jt_segs_used(in) && !jt_reads_only(in);
		const bool plain = in->kind == K_MOV || in->kind == K_PUSH || in->kind == K_POP;
		const bool rmw = jt_rmw_ins(in);
		const bool redone = plain || (rmw && jit_flrelax >= 5);   // (5: a read-modify-write as a plain store)
		in->may_exit = (rmw && !redone) || checked || (paged && !jit_flrelax) || in->op_dyn ||
			       (wr && !(redone && (paged ? jit_flrelax >= 2 : jit_flrelax >= 3))) ||
			       (in->kind == K_MULDIV && in->reg >= 6) || in->kind == K_FPU || in->kind == K_FWAIT ||
			       (in->kind == K_MOVSEG && in->op == 0x8e && (mode & JM_PROTECTED));
		// two after an STI: the block may leave before it, for an interrupt (the flags must be there)
		if (n >= 2 && jt_is_sti(&jt_ins[n - 2])) in->may_exit = true;
		n++;
		cur += in->len;
		bytes += in->len;
		if (paged && ((l & 0xfff) + in->len > 0x1000)) {   // (a jump too: before the break for one that ends)
			crossing = true;
			break;
		}
		if (ends) break;
	}
	if (n && (jt_is_movss(&jt_ins[n - 1]) || jt_is_sti(&jt_ins[n - 1]))) {
		n--;   // MOV SS and STI can't end a block (see above): they go with the next instruction, in another (or the
		       // interpreter, which runs both in one step)
		cur -= jt_ins[n].len;
		bytes -= jt_ins[n].len;
	}
	if (!n) return NULL;
	XB_PH(0);
	// pass 2: whose flags are read. At the end of the block they are, always: the instructions after it may change
	// (looking ahead into them made the block depend on code it isn't invalidated with), and an interrupt between
	// blocks pushes them.
	jt_cs_base = cpu->seg[SEG_CS].base;
	// CF apart from the other flags (jit_flcf): INC and DEC set those and keep CF, so the flags before one are read
	// for CF alone, and not at all if what follows overwrites all of them first.
	bool live = true, cf = true;   // the flags but CF are read after instruction i; CF is
	unsigned segs = 0;
	for (int i = n - 1; i >= 0; i--) {
		const bool incdec = jt_ins[i].kind == K_INCDEC && jit_flcf;
		jt_ins[i].fl_live = incdec ? live : live || cf;
		jt_ins[i].fl_cf = cf;
		if (jt_ins[i].fl == FL_WRITE) live = cf = false;
		else if (incdec) live = false;
		else if (jt_ins[i].fl == FL_READ) live = cf = true;
		if (jt_ins[i].may_exit) live = cf = true;
		segs = (segs & ~jt_seg_loaded(&jt_ins[i])) | jt_segs_used(&jt_ins[i]);
	}
	// (a self-checking block's first instructions may be others when it is entered: it leaves for the interpreter)
	const bool dead_in = !live && !cf && !checked && jit_flrelax >= 4;
	// pass 3: emit
	if (!jt_stubs && !(jt_stubs = (JStub *) t386_jit_alloc(sizeof(JStub) * JIT_MAX_STUBS))) return NULL;
	const bool nolink = jit_nolink > JIT_NOLINK_MAX && jit_lshare < 32 && !jit_lent && !t386_jit_lshare;
	XB_PH(1);
	if (jit_nblocks == jit_max_blocks || jit_cache_end - jit_cache_free < 4096 + (JIT_RT_MAX + JIT_X87_POOL) / 4 || nolink) {
		// full: emptied, and the memory shared out for what a block took this time (a little over; left as it is
		// within a sixteenth), and for the links the blocks took (jit_lshare)
		size_t per = jit_per_block;
		unsigned ls = jit_lshare;
		if (!t386_jit_lshare && jit_nblocks >= 512 && !jit_lent) {
			ls = (unsigned) ((unsigned long long) jit_nlinks * 20 / jit_nblocks) + 2;
			if (jit_nolink && ls < jit_lshare + jit_lshare / 2) ls = jit_lshare + jit_lshare / 2;
			if (ls < 12) ls = 12;
			if (ls > 32) ls = 32;
		} else if (t386_jit_lshare) {
			ls = t386_jit_lshare < 8 ? 8 : t386_jit_lshare > 32 ? 32 : t386_jit_lshare;
		}
		if (!t386_jit_per_block && jit_nblocks >= 512) {
			const size_t took = (size_t) ((u8 *) jit_cache_free - (u8 *) jit_cache_base) / jit_nblocks;
			per = took + took / 16 + 4;
			if (per < 96) per = 96;   // (jit_split's limits: no new shares for a number beyond them)
			if (per > 512) per = 512;
		}
		jit_stat_why[jit_nblocks == jit_max_blocks || nolink ? 0 : 1]++;
		jit_flush();
		const bool lent_now = jit_borrow(), links = !jit_lent && (ls > jit_lshare + 1 || ls + 1 < jit_lshare);
		if (lent_now || links || per + per / 16 < jit_per_block || per > jit_per_block + jit_per_block / 16) {
			if (links) jit_lshare = ls;
			jit_split(per);
			jit_stat_splits++;
#ifdef JIT_SPLIT_LOG
			fprintf(stderr, "jit split %ld: %d blocks, one per %u bytes, %d links (%u per 16 blocks), cache %u KB\n", jit_stat_splits, jit_max_blocks, (unsigned) jit_per_block, jit_max_links, jit_lshare, (unsigned) (jit_cache_size >> 10));
#endif
		}
	}
	XB_PH(2);
	jp = jit_cache_free;
	jlimit = jit_cache_end;
	joverflow = false;
	if ((u8 *) jp - (u8 *) jit_rt_at > JIT_RT_REACH) {   // the routines out of a jal's reach: a copy here
		u32 *at = jp;
		jit_make_routines();
		jit_sync_later(at, (u8 *) jp - (u8 *) at);
		jit_cache_free = jp;
	}
	jt_nstubs = 0;
	jx_nruns = 0;
	jt_stubs_full = false;
	jt_refund = 0;
	jt_pf = PF_NONE;
	jt_pf_stored = false;
	jt_x87_nm_ok = false;
	jt_tk_full = jt_tk_empty = 0;
	jt_seg_pending = -1;
	jt_mode = mode;
	jt_x87_cw = cpu->fpu ? t386_fpu_get_cw(cpu->fpu) : 0x37f;
	jt_cs_base = cpu->seg[SEG_CS].base;
	jt_lin = lin;
	jt_phys_off = phys - lin;
	jt_cur_eip = eip;
	jt_dir_k = cpu->cpl == 3;
	XB_PH(3);
	jt_grp_plan(n, checked);
	XB_PH(4);
	u32 *code = jp;
	jc_raw = !jit_rvc;   // (pairs of 16-bit instructions: in the block's own code)
	JStub *st = jt_stub(STUB_BUDGET);   // instructions left for this step? (a block may run on past its end:
	st->size = 0;                       // interrupts come a few instructions later, and no instructions are left
	st->eip = eip;                      // for the interpreter)
	st->at = e_branch(BGE, X0, R_BUDGET);
	// null selectors fault: the interpreter. The same exit as for the budget, and the dispatcher sends a block
	// whose segments are null to the interpreter (SS is never null in protected mode: loading a null one faults).
	// JM_FLAT / JM_BASED with jit_nsflat: DS and ES aren't null (jit_mode_of), so they aren't checked
	unsigned nsegs = (mode & JM_PROTECTED) ? segs & ~(1u << SEG_SS) : 0;
	if (jit_nsflat && (mode & (JM_FLAT | JM_BASED))) nsegs &= ~(1u << SEG_DS | 1u << SEG_ES);
	if (nsegs) {
		e_lbu(T0, R_CPU, JIT_NS_OFF);
		e_andi(T0, T0, nsegs);
		st->more[0] = e_branch(BNE, T0, X0);
	}
	// a known loop (t386_jit_known.h): its routine does every pass but the last, where one plane of the VGA is
	// written and three passes or more are left (a0: the instructions that made); then the block's own code
	// (the SHA-1 function's blocks with paging too: its program runs under a paged system)
	const JKnown *kn = (mode & JM_FLAT) && !(mode & JM_CODE16) && !checked && (!paged || (phys & 0xfff) + bytes <= 0x1000) ?
			   jk_find((const u8 *) cpu->phys_mem + phys, phys, bytes, n, !paged) : NULL;
	// (the counter's address is used as it is now: a block whose address operands are rewritten gets no call)
	for (int i = 0; kn && i < n; i++)
		if (jt_ins[i].op_dyn || (jt_ins[i].disp_dyn && kn->pre == JK_PRE_COUNT) || jt_ins[i].kind == K_INTERP) kn = NULL;
	// (nor one with a rewritten operand where the loop's pattern has fixed bytes: a write there no longer ends the
	// block, and the routine takes those bytes for what the pattern says: SHL ECX,16 made SHL ECX,8)
	for (int i = 0; kn && i < ndyn; i++)
		for (int k = 0; kn && k < (dyn[i] & 7); k++)
			if (!kn->mask || kn->mask[(dyn[i] >> 3) + k]) kn = NULL;
	if (kn) {
		const u32 ca = kn->pre == JK_PRE_COUNT ? jk_r32((const u8 *) cpu->phys_mem + phys + kn->cnt_at) : 0;
		const u32 pa = (u32) (uintptr_t) &t386_vga_fw.in_plane1, fn = (u32) (uintptr_t) kn->run;
		const s32 plo = (s32) (pa << 20) >> 20, flo = (s32) (fn << 20) >> 20;
		if (!(ca & 3) && ca <= (u32) cpu->phys_mem_size - 4) {
			u32 *no1 = NULL, *no2;
			if (kn->pre == JK_PRE_COUNT) {
				e_lui(T6, pa - (u32) plo);
				e_lw(T6, T6, plo);
				no1 = e_branch(BEQ, T6, X0);
				e_li(T0, ca);
				e_add(T0, T0, R_MEM);
				e_lw(T0, T0, 0);
				e_sltiu(T0, T0, 3);
				no2 = e_branch(BNE, T0, X0);
			} else if (kn->pre == JK_PRE_EDI320) {   // not with EDI in the last 640 below 0 (one or two passes left)
				e_sltiu(T0, jg[7], -2 * 320);
				no2 = e_branch(BEQ, T0, X0);
			} else {   // JK_PRE_EBX
				e_sltiu(T0, jg[3], kn->below);
				no2 = e_branch(BEQ, T0, X0);
			}
			e_li(A1, phys);
			e_lui(T6, fn - (u32) flo);
			e_addi(T6, T6, flo);
			e_call_near(jit_r_callc);
			e_sub(R_BUDGET, R_BUDGET, A0);
			j_bind(no1, jp);
			j_bind(no2, jp);
		}
	}
	e_addi(R_BUDGET, R_BUDGET, -n);
	jt_refund = n;   // (none of it done, if it leaves at once)
	XB_PH(5);
	for (int i = 0; i < n; i++) {
		jt_refund = n - i;
		jt_cur_eip = jt_ins[i].eip;
		jt_no_redo = false;
		jt_sample_ok = false;
		if (checked) jt_check_bytes(&jt_ins[i], cpu->phys_mem + phys + (jt_ins[i].eip - eip), i == 0);
		const int xe = jx_run_end(i, n, checked);
		const int vn_from = i;
		const u32 *const vn_code = jp_;
		jt_grp_i = jt_ngrps && xe <= i && jt_grp_kind(jt_ins[i].kind) ? i : -1;   // (its accesses: jt_grp_try)
		if (jt_grp_i >= 0) jt_grp_lead(i);
		if (xe > i) {   // an x87 run (jx_run): on after its last instruction
			jx_run(i, xe, n);
			i = xe;
		} else {
#ifdef T386_JIT_SIZES
			u32 *jsz_from = jp;
			jt_emit(&jt_ins[i]);
			JSZ(jsz_kind, jt_ins[i].kind, jsz_from);
#else
			jt_emit(&jt_ins[i]);
#endif
		}
		jt_grp_step(vn_from, i, vn_code);
		if (jt_seg_pending >= 0) {   // (an address not used: a mistake here; the block is not made)
			jt_seg_pending = -1;
			joverflow = true;
		}
		switch (jt_ins[i].kind) {   // (those that may change CR0: jt_fpu_nm)
		case K_INTERP: case K_PMFAR: case K_JMPF: case K_CALLF: case K_RETF: case K_FARIND: case K_INT: case K_IRET:
			jt_x87_nm_ok = false;
			jt_tk_full = jt_tk_empty = 0;   // (the interpreter's instruction may be anything)
		}
		if (i && jt_is_sti(&jt_ins[i - 1]) && !jt_ins[i].ends) {   // an interrupt waiting since STI: now
			e_lbu(T6, R_CPU, CPU_OFF(intr));
			JStub *st = jt_stub(STUB_IRQ);
			st->eip = jt_ins[i].eip + jt_ins[i].len;
			st->at = e_branch(BNE, T6, X0);
		}
	}
	// on to the next instructions, unless the last one left the block itself (an interpreted one may not)
	if (!jt_ins[n - 1].ends || jt_ins[n - 1].kind == K_INTERP) jt_link_exit_fl(cur);
	jt_refund = 0;
	XB_PH(6);
#ifdef T386_JIT_SIZES
	jsz_pro[0] += 0;   // (prologue and the fall-through exit: the rest of the block's words, below)
	u32 *jsz_st = jp;
#endif
	jc_raw = true;   // (the stubs: whole words)
	jc_first = NULL;
	jt_emit_stubs();
	const u32 *const dyn_at = jp;   // the operands it reads where they are (JitBlock.dyn)
	for (int k = 0; k < ndyn; k += 2) E(dyn[k] | (k + 1 < ndyn ? (u32) dyn[k + 1] << 16 : 0));
#ifdef T386_JIT_SIZES
	if (!jt_stubs_full && !joverflow) { jsz_pro[0] += jsz_st - code; jsz_pro[1]++; }
#endif
	XB_PH(7);
	if (jt_stubs_full) return n > 1 ? jit_translate(cpu, eip, lin, mode, n / 2, phys) : NULL;   // (jp: back at the start)
	if (joverflow) return NULL;
	JitBlock *b = &jit_blocks[jit_nblocks++];
	memset(b, 0, sizeof(*b));
	b->lin = lin;
	b->phys = phys;
	b->cs_base = cpu->seg[SEG_CS].base;
	b->mode = mode;
	b->nsegs = nsegs;
	b->nbytes = bytes;
	b->born = cpu->cycle;
	b->dyn = (const u16 *) dyn_at;
	b->ndyn = ndyn;
	jit_stat_dyn += ndyn;
	if (jit_src && !paged && jit_src_free + bytes <= jit_src + JIT_SRC_BYTES) {   // (jit_revive)
		memcpy(jit_src_free, cpu->phys_mem + phys, bytes);
		b->src = jit_src_free;
		jit_src_free += bytes;
	}
	b->checked = checked;
	jit_grp_hold = false;
	b->crossing = crossing && (bytes + (lin & 0xfff) > 0x1000);
	b->idle = !checked && jt_idle_block(jt_ins, n, eip);
	b->dead_in = dead_in;
	b->code = code;
#if defined(T386_JIT_SIZES) && !defined(ESP_PLATFORM)   // (some blocks' code, to look at: riscv32 objdump -b binary -m riscv:rv32 -D)
	{
		static int dumped;
		if (jit_stat_ins > 150000 && dumped < 40) {
			char name[64];
			snprintf(name, sizeof name, "blk_%02d_%08x_m%02x.bin", dumped++, lin, mode);
			FILE *f = fopen(name, "wb");
			if (f) { fwrite(code, 1, (u8 *) jp - (u8 *) code, f); fclose(f); }
		}
	}
#endif
	jit_cache_free = jp;
	if (jit_chunk) {   // (jit_block_of's index)
		const int k = (int) (b - jit_blocks);
		const uword cs = (uword) ((u8 *) code - (u8 *) jit_cache + (1 << JIT_CHUNK_SHIFT) - 1) >> JIT_CHUNK_SHIFT,
			    ce = (uword) ((u8 *) jp - (u8 *) jit_cache + (1 << JIT_CHUNK_SHIFT) - 1) >> JIT_CHUNK_SHIFT;
		for (; jit_chunk_next < cs; jit_chunk_next++) jit_chunk[jit_chunk_next] = k ? k - 1 : 0xffff;
		for (; jit_chunk_next < ce; jit_chunk_next++) jit_chunk[jit_chunk_next] = k;
	}
	jit_stat_ins += n;
	jit_stat_bytes += (u8 *) jp - (u8 *) code;
	jit_sync_later(code, (u8 *) jp - (u8 *) code);
	JIT_SUM_SET(b);
	if (b > jit_blocks) JIT_SUM_SET(b - 1);   // (its end: this block's start; routines copied between them, maybe)
	if (checked) {   // in the table only: writes there don't concern it
		unsigned h = jit_hash_of(b->lin);
		b->hnext = jit_hash[h];
		jit_hash[h] = jit_bx(b);
	} else {
		jit_add_block(b);
	}
	XB_PH(8);
	return b;
}

// ---- running

static inline u8 jit_mode_of(CPUI386 *cpu)
{
	if (cpu->flags & VM)
		return JM_VM | (cpu->code16 ? JM_CODE16 : 0) | (cpu->sp_mask == 0xffff ? JM_STACK16 : 0) |
		       ((cpu->cr0 & CR0_PG) ? JM_PAGED : 0);
	return (cpu->code16 ? JM_CODE16 : 0) | ((cpu->cr0 & 1) ? JM_PROTECTED : 0) | (cpu->sp_mask == 0xffff ? JM_STACK16 : 0) |
	       ((cpu->cr0 & CR0_PG) ? JM_PAGED : 0) |
	       (!(cpu->cr0 & 1) || cpu->cpl <= get_IOPL(cpu) ? JM_IO : 0) |
	       ((cpu->cr0 & 1) && jit_nsflat && jit_dses_null(cpu) ? 0 :   // (JM_FLAT / JM_BASED: not null, jit_nsflat)
	       (cpu->cr0 & 1) && !(cpu->seg[SEG_DS].base | cpu->seg[SEG_ES].base | cpu->seg[SEG_SS].base) ? JM_FLAT :
		(cpu->cr0 & 1) && !cpu->code16 && cpu->seg[SEG_CS].base && cpu->seg[SEG_DS].base == cpu->seg[SEG_CS].base &&
		cpu->seg[SEG_ES].base == cpu->seg[SEG_CS].base && cpu->seg[SEG_SS].base == cpu->seg[SEG_CS].base ? JM_BASED : 0);
}

static long jit_stat_blocks, jit_stat_translated, jit_stat_interp, jit_stat_links;
// (measurement, serial "hot" bit 16: of the blocks translated, how many are of code that was translated before, by a
// bit per hashed physical address and mode in 512 KB)
int t386_jit_seen;
static u8 *jit_seen;
static long jit_stat_again;
static void jit_seen_note(uword phys, int mode)
{
	if (!t386_jit_seen) return;
	if (!jit_seen && !(jit_seen = (u8 *) t386_jit_alloc(1 << 19))) { t386_jit_seen = 0; return; }
	const u32 h = (u32) ((phys + (u32) mode * 0x01000193u) * 0x9e3779b1u) >> 10;
	if (jit_seen[h >> 3] & 1 << (h & 7)) jit_stat_again++;
	else jit_seen[h >> 3] |= 1 << (h & 7);
}
// (which = 0: the blocks translated since the last reset, 1: those of them of code translated before since then,
// 2: jit_per_block, 3: the times it changed, 4: the blocks the table holds, 5 and 6: where the cache and its tables
// are, and their bytes, 7: the links in lent memory, 8: jit_lshare, 9: the links the table holds, 10: those in use)
static long jit_seen_base;
long t386_jit_again(int which)
{
	return which == 1 ? jit_stat_again : which == 2 ? (long) jit_per_block : which == 3 ? jit_stat_splits :
	       which == 4 ? jit_max_blocks : which == 5 ? (long) (uintptr_t) jit_cache : which == 6 ? (long) jit_arena_size : which == 7 ? (long) (jit_lent != NULL) : which == 8 ? (long) jit_lshare : which == 9 ? (long) jit_max_links : which == 10 ? (long) jit_nlinks :
	       jit_stat_translated - jit_seen_base;
}
void t386_jit_seen_reset(void)
{
	if (jit_seen) memset(jit_seen, 0, 1 << 19);
	jit_stat_again = 0;
	jit_seen_base = jit_stat_translated;
}

void t386_jit_ops_report(char *buf, int len)   // the opcodes run in place most
{
	static const char *const modes[4] = { "real", "v86", "pm16", "pm32" };
	int n = 0;
	buf[0] = 0;
	if (!jit_count_ops) {   // (counting costs every instruction run in place a little: from now on only)
		jit_count_ops = true;
		snprintf(buf, len, "counting the instructions run in place from now on: ask again\n");
		return;
	}
	if (!jit_interp_ops) return;
	for (int k = 0; k < 20 && n < len - 40; k++) {
		int best = -1;
		for (int i = 0; i < 4 * 540; i++)
			if (jit_interp_ops[i] && (best < 0 || jit_interp_ops[i] > jit_interp_ops[best])) best = i;
		if (best < 0) break;
		int op = best % 540;
		n += snprintf(buf + n, len - n, "%-4s ", modes[best / 540]);
		if (op >= 528)
			n += snprintf(buf + n, len - n, "rep %02x: %u\n", op - 528 + 0xa4, jit_interp_ops[best]);
		else if (op >= 512)
			n += snprintf(buf + n, len - n, "%02x /%d: %u\n", 0xfe + ((op - 512) >> 3), op & 7, jit_interp_ops[best]);
		else
			n += snprintf(buf + n, len - n, "%s%02x: %u\n", op >= 256 ? "0f " : "", op & 255, jit_interp_ops[best]);
		jit_interp_ops[best] = 0;
	}
}

// The block whose translated code holds host address pc (where time in translated code goes):
// 1 and its address, size and kind; 2 for the routines blocks call (any copy), *lin which (t386_jit_rt_names) and
// *nbytes the instruction in them; 0 if pc isn't in the cache.
const char *const t386_jit_rt_names[] = { "flags stores", "VGA writes", "indirect jumps (jit_r_ijc)", "jit_r_stop",
	"TLB lookups (jit_r_tlb)", "to paging's slow paths", "to the exits", "flags not in the block (jit_r_cf, jit_r_cond)",
	"jit_r_callc", "jit_r_interp",
	"x87 (jit_x87_routine_of)" };
int t386_jit_block_at(uint32_t pc, uword *lin, int *nbytes, int *checked, int *dead)
{
	if (!jit_ready || pc < (uint32_t) (uintptr_t) jit_cache || pc >= (uint32_t) (uintptr_t) jit_cache_free) return 0;
	for (int i = 0; i < jit_rt_copies; i++) {
		const u32 off = pc - (u32) (uintptr_t) jit_rt_copy[i];
		if (off >= jit_rt_bytes) continue;
		const u32 *const first = jit_rt_first.jit_rt_at, *const at = first + off / 4;   // (the copies are alike)
		const u32 *const starts[] = { first, jit_rt_first.jit_vga_wr[0][0], jit_rt_first.jit_r_ijc,
			jit_rt_first.jit_r_stop, jit_rt_first.jit_r_tlb[0][0], jit_rt_first.jit_t_prd[0],
			jit_rt_first.jit_t_leave, jit_rt_first.jit_r_cf, jit_rt_first.jit_r_callc, jit_rt_first.jit_r_interp,
			jit_rt_first.jit_x87_free };   // (that one: where the pool begins, the copies' saved before any)
		*lin = 0;
		for (unsigned k = 1; k < sizeof starts / sizeof *starts; k++)
			if (at >= starts[k]) *lin = k;
		*nbytes = at - starts[*lin];   // (its instruction)
		return 2;
	}
	int lo = 0, hi = jit_nblocks - 1;   // blocks are made in the order of their code: the last one at or before pc
	if (hi < 0) return 0;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if ((uint32_t) (uintptr_t) jit_blocks[mid].code <= pc) lo = mid; else hi = mid - 1;
	}
	JitBlock *b = &jit_blocks[lo];
	*lin = b->lin;
	*nbytes = b->nbytes;
	*checked = b->checked;
	*dead = b->dead;
	return 1;
}

// serial "jit code <hex lin>": the newest block at linear address lin, its x86 bytes (from its first page) and its
// translated code, as hex lines for objdump (-b binary -m i386, and riscv32's)
void t386_jit_code_report(uword lin, void (*out)(const char *))
{
	char line[120];
	JitBlock *b = NULL;
	for (int i = jit_ready ? jit_nblocks - 1 : -1; i >= 0 && !b; i--)
		if (jit_blocks[i].lin == lin && !jit_blocks[i].dead) b = &jit_blocks[i];
	if (!b) { out("no block there"); return; }
	snprintf(line, sizeof line, "block %08x +%u, mode %02x, code at %p", (unsigned) b->lin, b->nbytes, b->mode, (void *) b->code);
	out(line);
	int n = snprintf(line, sizeof line, "x86");
	for (unsigned k = 0; k < b->nbytes && ((b->phys + k) & 4095) >= (b->phys & 4095); k++) {
		n += snprintf(line + n, sizeof line - n, " %02x", jit_cpu->phys_mem[b->phys + k]);
		if (n > 100) { out(line); n = snprintf(line, sizeof line, "x86"); }
	}
	if (n > 3) out(line);
	const u32 *end = b + 1 < jit_blocks + jit_nblocks ? b[1].code : jit_cache_free;
	for (const u32 *p = b->code; p < end && p < b->code + 600; p += 8) {
		n = snprintf(line, sizeof line, "rv");
		for (int k = 0; k < 8 && p + k < end; k++) n += snprintf(line + n, sizeof line - n, " %08x", (unsigned) p[k]);
		out(line);
	}
}

// the host address of the code of the block that holds host address pc (t386_jit_block_at's)
uint32_t t386_jit_block_code(uint32_t pc)
{
	int lo = 0, hi = jit_nblocks - 1;
	if (!jit_ready || hi < 0) return 0;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if ((uint32_t) (uintptr_t) jit_blocks[mid].code <= pc) lo = mid; else hi = mid - 1;
	}
	return (uint32_t) (uintptr_t) jit_blocks[lo].code;
}

#ifdef JIT_CALLCOUNT
static u32 jit_cc_in_rt(u32 pc)
{
	for (int i = 0; i < jit_rt_copies; i++) {
		const u32 off = pc - (u32) (uintptr_t) jit_rt_copy[i];
		if (off < jit_rt_bytes) return 1 + off;
	}
	return 0;
}
// serial "jit calls": the first time, counting starts; then the most frequent since the last time
void t386_jit_cc_report(void (*out)(const char *))
{
	char line[200];
	if (!jit_cc) jit_cc = (struct JitCc *) t386_jit_alloc(sizeof(struct JitCc) * JIT_CC_N);
	if (!jit_cc) { out("no memory"); return; }
	if (!jit_cc_on && !jit_cc_calls) {
		jit_cc_cycle0 = (u32) jit_cpu->cycle;
		jit_cc_on = true;
		out("counting the calls into C from translated code from now on: ask again");
		return;
	}
	jit_cc_on = false;
	snprintf(line, sizeof line, "CC %u calls in %u instructions; %u not counted (table full), table emptied %u times",
		 (unsigned) jit_cc_calls, (unsigned) ((u32) jit_cpu->cycle - jit_cc_cycle0), (unsigned) jit_cc_lost,
		 (unsigned) jit_cc_cleared);
	out(line);
	for (int k = 0; k < 120; k++) {
		int best = -1;
		for (int i = 0; i < JIT_CC_N; i++)
			if (jit_cc[i].n && (best < 0 || jit_cc[i].n > jit_cc[best].n)) best = i;
		if (best < 0) break;
		const struct JitCc *e = &jit_cc[best];
		uword lin = 0;
		int nbytes = 0, checked = 0, dead = 0;
		int n = snprintf(line, sizeof line, "CC %8u fn %08x", (unsigned) e->n, (unsigned) e->fn);
		if (e->via) {
			uword which = 0;
			int at = 0;
			t386_jit_block_at((u32) (uintptr_t) jit_rt_copy[0] + e->via - 1, &which, &at, &checked, &dead);
			n += snprintf(line + n, sizeof line - n, " via %s +%d", t386_jit_rt_names[which], at);
		}
		const int r = t386_jit_block_at(e->site, &lin, &nbytes, &checked, &dead);
		if (r == 1)
			snprintf(line + n, sizeof line - n, " from block %08x +%d word %d%s", (unsigned) lin, nbytes,
				 (int) ((e->site - t386_jit_block_code(e->site)) / 4), dead ? " dead" : "");
		else if (r == 2)
			snprintf(line + n, sizeof line - n, " from %s +%d", t386_jit_rt_names[lin], nbytes);
		else
			snprintf(line + n, sizeof line - n, " from %08x", (unsigned) e->site);
		out(line);
		jit_cc[best].n = 0;
	}
	memset(jit_cc, 0, sizeof(struct JitCc) * JIT_CC_N);
	jit_cc_calls = jit_cc_lost = jit_cc_cleared = 0;
	jit_cc_cycle0 = (u32) jit_cpu->cycle;
	jit_cc_on = true;
}
#endif

static int jit_code_pages(void)
{
	int n = 0;
	for (uword p = 0; p < jit_pages; p++) n += jit_page_blocks[p] != 0;
	return n;
}

void t386_jit_watch_report(char *buf, int len)
{
	CPUI386 *cpu = jit_cpu;
	const uword pd = cpu->cr3 & ~0xfff;
	int n = snprintf(buf, len, "emptyings: %u table full, %u cache full, %u for a new region, %u all; %u rewatches; cr3 %08x, cycle %u; "
			 "%d pages watched, %d kept page tables (%u forgotten when written, keep %d)\nTLB misses %u, %u of them writes to pages with code, %u found another page in the slot; %u entries taken back (vic %d); %d pages hold blocks\n", (unsigned) jit_stat_why[0], (unsigned) jit_stat_why[1],
			 (unsigned) jit_stat_why[2], jit_generation, (unsigned) jit_stat_rewatch, (unsigned) cpu->cr3, (unsigned) cpu->cycle,
			 jit_nwatch, keep_npt, (unsigned) ftlb_keep_forgot, t386_ftlb_keep, (unsigned) ftlb_stat_miss[0],
			 (unsigned) ftlb_stat_miss[1], (unsigned) ftlb_stat_miss[2], (unsigned) ftlb_stat_vic, t386_ftlb_vic, jit_code_pages());
	for (int t = 0; t < JIT_WSTAT + JIT_WATCH && n < len - 200; t++) {
		uword p; u32 writes = 0, first = 0;
		if (t < JIT_WSTAT) {
			if (!jit_wstat[t].writes) continue;
			p = jit_wstat[t].pg; writes = jit_wstat[t].writes; first = jit_wstat[t].first_cycle;
		} else {   // watched pages nothing was written to
			if (t - JIT_WSTAT >= jit_nwatch) break;
			p = jit_watch_list[t - JIT_WSTAT];
			bool seen = false;
			for (int i = 0; i < JIT_WSTAT && !seen; i++) seen = jit_wstat[i].writes && jit_wstat[i].pg == p;
			if (seen) continue;
		}
		int kp = keep_pt_find(p), pdi = -1, region = 0, ptes = 0, blocks = 0;
		for (int i = 0; i < 1024 && pdi < 0 && keep_pd_in_ram(cpu); i++) {
			const u32 e = pload32(cpu, pd + i * 4);
			if ((e & 1) && !(e & 0x80) && e >> 12 == p) pdi = i;
		}
		for (int k = 0; k < 2 * FTLB_DIRS; k++) {
			const struct ftlb_run *const u = &ftlb_dirs[k / FTLB_DIRS][k % FTLB_DIRS];
			for (int c = 0; u->n && c < u->npde; c++) if (u->pde[c] >> 12 == p) region = 1;
		}
		const u32 *w = (const u32 *) (cpu->phys_mem + ((size_t) p << 12));
		for (int i = 0; i < 1024; i++)   // words that look like page table entries: present, a frame inside RAM, or zero
			if (!w[i] || ((w[i] & 1) && (w[i] >> 12) < jit_pages && !(w[i] & 0xe00))) ptes++;
		for (JitBlock *b = jit_blk(jit_page_blocks[p]); b; b = jit_blk(b->pnext[b->phys >> 12 == p ? 0 : 1])) blocks++;
		n += snprintf(buf + n, len - n, "page %05x: %u writes (first at cycle %u)%s%s%s%s, %d of 1024 words like entries, %d blocks, words %08x %08x %08x %08x .. %08x %08x\n",
			      (unsigned) p, (unsigned) writes, (unsigned) first, jit_watched(p) ? ", watched" : ", not watched now",
			      kp >= 0 ? (keep_pt[kp].needed ? ", kept (in use)" : ", kept (not in use)") : "", region ? ", a region's" : "",
			      pdi >= 0 ? ", in this page directory" : ", NOT in this page directory", ptes, blocks,
			      (unsigned) w[0], (unsigned) w[1], (unsigned) w[2], (unsigned) w[3], (unsigned) w[512], (unsigned) w[1023]);
	}
	if (n < len) buf[n] = 0;
}

void t386_jit_inv_report(char *buf, int len)
{
	int n = 0;
	for (unsigned k = 0; k < 32 && k < jit_inv_n && n < len - 80; k++) {
		unsigned i = (jit_inv_n - 1 - k) & 31;
		n += snprintf(buf + n, len - n, "block %08x+%u: write %08x/%u by %04x:%08x, %u instructions after it was made%s\n",
			      jit_inv_log[i].lin, jit_inv_log[i].nbytes, jit_inv_log[i].waddr, jit_inv_log[i].wlen, jit_inv_log[i].cs,
			      jit_inv_log[i].eip, (unsigned) jit_inv_log[i].age,
			      jit_inv_log[i].how == 1 ? " (an operand: read where it is from now on)" :
			      jit_inv_log[i].how == 2 ? " (an operand, one too many)" : "");
	}
}

#ifdef T386_FPU_STATS
// serial "fpu" (T386_FPU_STATS builds): the x87 instructions translated code ran since the last time, the most
// first, and the helpers' quick ways taken and why not (t386_fpu_jit.h); then the counts start again
void t386_fpu_report(char *buf, int len)
{
	static const char *const why[] = { "m32 arith: quick", "operand", "ST(0)", "PC", "result",
		"reg arith: quick", "ST(0)", "ST(i)", "PC", "result", "FLD m32: quick", "other", "FST m32: quick",
		"other", "FIST: quick", "other", "FLD/FXCH/FST ST(i): quick", "other", "fparith: calls", "by its hook",
		"arith after the inline code: not kept", "a zero operand", "a zero result", "the control word" };
	u32 total = 0;
	for (int i = 0; i < 128; i++) total += jit_fpu_form[i];
	int n = snprintf(buf, len, "x87 in translated code: %u\n", (unsigned) total);
	for (int k = 0; k < 24 && n < len; k++) {
		int best = -1;
		for (int i = 0; i < 128; i++)
			if (jit_fpu_form[i] && (best < 0 || jit_fpu_form[i] > jit_fpu_form[best])) best = i;
		if (best < 0) break;
		n += snprintf(buf + n, len - n, "  %02X /%d %s: %u (%.1f%%)\n", 0xd8 + best / 16, best % 8,
			      best & 8 ? "reg" : "mem", (unsigned) jit_fpu_form[best], 100.0 * jit_fpu_form[best] / total);
		jit_fpu_form[best] = 0;
	}
	for (int i = 0; i < (int) (sizeof(why) / sizeof(why[0])) && n < len; i++)
		n += snprintf(buf + n, len - n, "%s%s %u", strchr(why[i], ':') ? "\n" : ", ", why[i],
			      (unsigned) t386_fpu_stat[i]);
	{   // the control words of FS_IN_CW and of the runs sent to their usual code by the control word (PC RC as cw >> 8)
		extern uint32_t t386_fpu_cwhist[16];
		n += snprintf(buf + n, len - n, "\nhelpers for the control word, by cw >> 8:");
		for (int i = 0; i < 16 && n < len; i++)
			if (t386_fpu_cwhist[i]) n += snprintf(buf + n, len - n, " %x: %u", i, (unsigned) t386_fpu_cwhist[i]);
		n += snprintf(buf + n, len - n, "\nruns by the control word, now / translated:");
		for (int i = 0; i < 256 && n < len; i++)
			if (jx_cwmiss[i]) n += snprintf(buf + n, len - n, " %x/%x: %u", i >> 4, i & 15, (unsigned) jx_cwmiss[i]);
		for (int t = 0; t < 10 && n < len; t++) {   // the runs most often
			int best = -1;
			for (int k = 0; k < 64; k++) if (jx_cwrun[k].n && (best < 0 || jx_cwrun[k].n > jx_cwrun[best].n)) best = k;
			if (best < 0) break;
			n += snprintf(buf + n, len - n, "\n  run %08x (block %08x): %u times, translated cw %04x, now %04x",
				      (unsigned) jx_cwrun[best].run, (unsigned) jx_cwrun[best].blk, (unsigned) jx_cwrun[best].n,
				      (unsigned) jx_cwrun[best].cwt, (unsigned) jx_cwrun[best].cwnow);
			jx_cwrun[best].n = 0;
		}
		memset(jx_cwrun, 0, sizeof jx_cwrun);
		memset(t386_fpu_cwhist, 0, sizeof(uint32_t) * 16);
		memset(jx_cwmiss, 0, sizeof jx_cwmiss);
	}
	if (n < len) snprintf(buf + n, len - n, "\n");
	memset(jit_fpu_form, 0, sizeof(jit_fpu_form));
	memset(t386_fpu_stat, 0, sizeof(why) / sizeof(why[0]) * sizeof(u32));
}
#endif

// serial "jit": what the translator has been doing
void t386_jit_report(char *buf, int len)
{
	const long made = jit_stat_translated - jit_stat_revived;
	snprintf(buf, len, "jit %s: %ld blocks entered, %ld translated (%ld of them revived; %d now, %u KB of code; room for "
		 "%d, %u KB), %ld "
		 "invalidated, %u cache "
		 "emptyings, %ld links (%ld of them past the flags' store), %ld stores made for the VGA's one plane, %ld instructions to the interpreter between blocks, %.1f instructions per block, "
		 "%.0f bytes of code per instruction (%.1f%% saved by 16-bit pairs); exits: %ld jump, %ld link, %ld interp, %ld budget, %ld stop; "
		 "%ld runs of self-modifying code (the last at %08x); %u TLB flushes (%u of them with only the written entries' slots looked at; %u entries kept over the others, %u of those without a walk, %u not), %u INVLPGs (%u took everything), after them %ld jump cache entries kept and %ld not, %ld entries from other pages kept and %ld not; interpreted instructions left blocks "
		 "%ld times for another mode, %ld for SS or a null segment, %ld by jumps; %ld blocks used a null segment (interpreted); protected mode: %ld segment loads (%ld from the descriptor cache, %ld entries filled), far %ld "
		 "CALL %ld JMP %ld RETF %ld IRET %ld INT (%ld far CALLs and RETFs done in place, %ld not); %ld x87 instructions; %ld block lookups (%ld found), %.1f blocks looked at each; "
		 "x87 runs made %ld, their registers written back before their ends %u times, sent back to their start by the FPU's flags %u times (flags self-test %s)",
		 t386_jit_enabled ? "on" : "off",
		 jit_stat_blocks, jit_stat_translated, jit_stat_revived, jit_nblocks,
		 jit_cache ? (unsigned) ((jit_cache_free - jit_cache) * 4 / 1024) : 0, jit_max_blocks,
		 (unsigned) (jit_cache_size / 1024), jit_stat_invalidated,
		 jit_generation, jit_stat_links, jit_stat_skips, jit_stat_vgain, jit_stat_interp, made ? (double) jit_stat_ins / made : 0.0,
		 jit_stat_ins ? (double) jit_stat_bytes / jit_stat_ins : 0.0,
		 jit_stat_bytes ? 400.0 * jit_stat_pairs / (jit_stat_bytes + 4.0 * jit_stat_pairs) : 0.0, jit_stat_exit[0], jit_stat_exit[1] + jit_stat_exit[EXIT_LINKF],
		 jit_stat_exit[2], jit_stat_exit[3], jit_stat_exit[4], jit_stat_volatile, jit_last_volatile, ftlb_flushes, ftlb_keep_quicks, ftlb_kept + ftlb_kept_fast, ftlb_kept_fast, ftlb_dropped, ftlb_invlpgs, ftlb_invlpg_all,
		 jit_stat_reval[0], jit_stat_reval[1], jit_stat_reval[2], jit_stat_reval[3],
		 jit_stat_ileave[0], jit_stat_ileave[1], jit_stat_ileave[2], jit_stat_nulled, jit_stat_pm[0] + jit_stat_segc[1], jit_stat_segc[1], jit_stat_segc[0], jit_stat_pm[1], jit_stat_pm[2],
		 jit_stat_pm[3], jit_stat_pm[4], jit_stat_pm[5], jit_stat_farfast[0], jit_stat_farfast[1], jit_stat_fpu, jit_stat_finds, jit_stat_found,
		 jit_stat_finds ? (double) jit_stat_probes / jit_stat_finds : 0.0, jit_stat_x87runs, (unsigned) t386_jit_x87_wbs, (unsigned) jit_stat_x87ffre, jit_ff_ok ? "ok" : "FAILED: jit x87ff off");
	const int at = (int) strlen(buf);
	if (at < len)
		snprintf(buf + at, len - at, "; shared lookups %d: %ld blocks with %ld groups of %ld accesses (%ld made), "
			 "%ld lookups in C, %ld left there, %ld blocks made again without; rewritten operands: %ld learnt, "
			 "%ld translated to be read where they are; writes into code lines %ld, %ld of them known safe (safew %d)",
			 jit_grp, jit_stat_grp[0], jit_stat_grp[1], jit_stat_grp[2], jit_stat_grp[3], jit_stat_grp[4],
			 jit_stat_grp[5], jit_stat_grp[6], jit_stat_learnt, jit_stat_dyn, jit_stat_cw[0], jit_stat_cw[1], t386_jit_safew);
	const int at2 = (int) strlen(buf);
	if (at2 < len)
{
		int n = snprintf(buf + at2, len - at2, "; direct regions %d (%u searches, %u checks after flushes, %u times a region's pages read again, %u dropped, %d page tables watched, %ld accesses translated with a region's check):",
				 t386_dir, (unsigned) ftlb_dir_stat[0], (unsigned) ftlb_dir_stat[1], (unsigned) ftlb_dir_reads,
				 (unsigned) ftlb_dir_stat[3], jit_nwatch, jit_stat_dirsites);
		n += snprintf(buf + at2 + n, len - at2 - n, "; read-modify-writes in C %ld (%ld in pages with translated code)",
			      jit_stat_prmw[0], jit_stat_prmw[1]);
		for (int k = 0; k < 2; k++)
			for (int i = 0; i < FTLB_DIRS && at2 + n < len - 90; i++)
				if (ftlb_dirs[k][i].n)
					n += snprintf(buf + at2 + n, len - at2 - n, " level %s %08x + %u KB (writes %08x + %u KB)", k ? "3" : "0-2",
						      (unsigned) ftlb_dirs[k][i].pg << 12, (unsigned) ftlb_dirs[k][i].n * 4,
						      (unsigned) ftlb_dirs[k][i].wpg << 12, (unsigned) ftlb_dirs[k][i].wn * 4);
	}
}


// With paging: the physical address of code at lin (through the fast path's TLB), or -1 (not mapped for this
// privilege level, or not RAM: the interpreter, which faults or fetches it its way; the TLB maps the linear frame
// buffer too)
static uword jit_code_phys(CPUI386 *cpu, uword lin)
{
	struct ftlb_entry *e = &ftlb[(lin >> 12) & (FTLB_N - 1)];
	uintptr_t host;
	if (e->rtag == lin >> 12) {
		host = lin + e->delta;
	} else {
		u8 *h = ftlb_miss(cpu, lin, 1, 0);
		if (!h) return (uword) -1;
		host = (uintptr_t) h;
	}
	const uword pa = (uword) (host - (uintptr_t) cpu->phys_mem);
	return pa < (uword) cpu->phys_mem_size ? pa : (uword) -1;
}

// From jit_r_ijc, which found an entry for linear address lin and CS key but not the mode (eip: not used, a1 as the
// routine has it). If it is the one for the mode, marked at a TLB flush (jit_ijc_unmap), and lin is still where its
// code was translated from (looked up as the dispatcher does: the TLB the block runs with is the current one, and
// the privilege level, jit_after), the mark comes off and its code is returned. Else NULL: the dispatcher.
u32 *t386_jit_h_ijc(uword lin, uword eip, uword key, uword mode)
{
	(void) eip;
	const unsigned set = 2 * jit_ijc_hash(lin);
	for (int k = 0; k < 2; k++) {
		struct JitIjc *e = &jit_ijc[set + k];
		if (e->lin != lin || e->cs_base != key || e->mode != (mode | JIT_IJC_STALE)) continue;
		const uword was = jit_ijc_phys[set + k];
		if (was == (uword) -1 || jit_code_phys(jit_cpu, lin) != was) {   // (other code there now, or none)
			memset(e, 0xff, sizeof(*e));
			jit_stat_reval[1]++;
			return NULL;
		}
		e->mode = mode;
		jit_ijc_paged = true;
		jit_ijc_note(set);
		jit_lin_code_set(lin, lin);
		jit_stat_reval[0]++;
		return e->code;
	}
	return NULL;
}

// From a block's entry for jumps from other pages (jit_xentry; xe: its xepoch), a TLB flush since it was last found
// good, or the other privilege level's TLB in use: 1, on into the block, if its address is still where it was
// translated from (and, its last instruction across a page's end, the next page too), the two words brought up to
// date as the dispatcher does; else 0, the dispatcher.
u32 t386_jit_h_xval(u32 *xe)
{
	JitBlock *b = (JitBlock *) (void *) ((u8 *) xe - offsetof(JitBlock, xepoch));
	if (b->dead || jit_code_phys(jit_cpu, b->lin) != b->phys || (b->crossing && !jit_crossing_ok(jit_cpu, b))) {
		jit_stat_reval[3]++;
		return 0;
	}
	b->xepoch = ftlb_flushes;
	b->xmap = (u32) (uintptr_t) ftlb;
	jit_lin_code_set(b->lin, b->lin + b->nbytes - 1);
	jit_stat_reval[2]++;
	return 1;
}

// the block whose code holds host address pc (blocks are made in the order of their code), or NULL
static JitBlock *jit_block_of(const u32 *pc)
{
	if (jit_chunk && pc >= jit_cache) {
		uword c = (uword) ((const u8 *) pc - (const u8 *) jit_cache) >> JIT_CHUNK_SHIFT;
		if (c < jit_chunk_next) {
			int k = jit_chunk[c];
			if (k < jit_nblocks && jit_blocks[k].code <= pc) {
				while (k + 1 < jit_nblocks && jit_blocks[k + 1].code <= pc) k++;
				return &jit_blocks[k];
			}
		}
	}
	int lo = 0, hi = jit_nblocks - 1;
	if (hi < 0 || pc < jit_blocks[0].code) return NULL;
	while (lo < hi) {
		int mid = (lo + hi + 1) / 2;
		if (jit_blocks[mid].code <= pc) lo = mid; else hi = mid - 1;
	}
	return &jit_blocks[lo];
}

#ifdef T386_TRACE
static const u32 *jit_block_end(const JitBlock *b)
{
	return b + 1 < jit_blocks + jit_nblocks ? b[1].code : jit_cache_free;
}
static u32 jit_code_sum(const JitBlock *b)
{
	u32 h = 0x811c9dc5u;
	for (const u32 *p = b->code; p < jit_block_end(b); p++) h = (h ^ *p) * 16777619u;
	return h;
}
static void jit_sum_set(JitBlock *b)
{
	if (!jit_sums) jit_sums = (u32 *) t386_jit_alloc(sizeof(u32) * 65000);   // (jit_split's most)
	if (jit_sums && b) jit_sums[b - jit_blocks] = jit_code_sum(b);
}
static void jit_sum_of(const u32 *p) { jit_sum_set(jit_block_of(p)); }   // (a jump patched at p)
static void jit_sums_check(void)
{
	if (!jit_sums || jit_bad_block) return;
	for (int i = 0; i < jit_nblocks; i++) {
		JitBlock *b = &jit_blocks[i];
		const u32 h = jit_code_sum(b);
		if (h == jit_sums[i]) continue;
		jit_bad_block = b;
		jit_bad_sum = jit_sums[i];
		jit_bad_now = h;
		for (int k = 0; k < 48; k++) jit_bad_words[k] = b->code + k < jit_block_end(b) ? b->code[k] : 0;
		JIT_TR(TR_CORRUPT, b->lin, (u32) (uintptr_t) b->code, i);
		jit_trace_frozen = true;
#ifndef ESP_PLATFORM
		fprintf(stderr, "code sums: block %08x (%d of %d) changed after it was made\n", (unsigned) b->lin, i, jit_nblocks);
#endif
		return;
	}
}
#endif

#ifndef T386_JIT_XBENCH
volatile int t386_jit_xbench;
void t386_jit_xbench_report(char *buf, int len) { snprintf(buf, len, "xbench: not in this build (-DT386_JIT_XBENCH)\n"); }
#else
// The translator timed (serial "jit xbench [rounds]"): the blocks in the cache now (up to XB_MAX, spread over the
// table) are translated again, rounds times, the cache emptied before each round and after the last; the cycles and
// host instructions of jit_translate_n alone. Beside it, the same for the translations made while the guest ran
// (jit_translate from the dispatcher), since the last report: the translator with its code and data cold.
#define XB_MAX 4096
volatile int t386_jit_xbench;   // rounds asked for (core 0 sets it; core 1 runs them between steps and clears it)
static unsigned long long xb_cyc[2], xb_ins[2], xb_first[2];   // [0] the rounds, [1] in place; xb_first: round 1
static long xb_blocks[2], xb_x86[2], xb_words[2], xb_firstn, xb_sync;
static int xb_rounds, xb_picked;
static void jit_xbench_run(CPUI386 *cpu, int rounds)
{
	struct XB { uword lin, phys, cs_base; u8 mode; } *xb = (struct XB *) malloc(sizeof(struct XB) * XB_MAX);
	if (!xb) return;
	int n = 0;
	const int step = jit_nblocks / XB_MAX + 1;
	for (int i = 0; i < jit_nblocks && n < XB_MAX; i += step) {
		const JitBlock *b = &jit_blocks[i];
		if (!b->code || b->checked || b->crossing) continue;
		xb[n].lin = b->lin, xb[n].phys = b->phys, xb[n].cs_base = b->cs_base, xb[n].mode = b->mode;
		n++;
	}
	const uword cs_was = cpu->seg[SEG_CS].base;
	xb_cyc[0] = xb_ins[0] = xb_first[0] = xb_first[1] = 0;
	for (int k = 0; k < XB_NPH; k++) xb_phc[k] = xb_phi[k] = 0;
	xb_blocks[0] = xb_x86[0] = xb_words[0] = xb_firstn = xb_sync = 0;
	for (int r = 0; r < rounds; r++) {
		jit_flush();
		jit_sync_flush();
		for (int k = 0; k < n; k++) {
			cpu->seg[SEG_CS].base = xb[k].cs_base;
			const long ins0 = jit_stat_ins, w0 = jit_stat_bytes;
			const u32 c0 = XB_CYC(), i0 = XB_INS();
			JitBlock *b = jit_translate_n(cpu, xb[k].lin - xb[k].cs_base, xb[k].lin, xb[k].mode, JIT_MAX_INS, xb[k].phys);
			if (!b && joverflow) b = jit_translate_n(cpu, xb[k].lin - xb[k].cs_base, xb[k].lin, xb[k].mode, 8, xb[k].phys);
			const u32 dc = XB_CYC() - c0, di = XB_INS() - i0;
			xb_cyc[0] += dc, xb_ins[0] += di;
			if (r == 0) xb_first[0] += dc, xb_first[1] += di;
			if (b) xb_blocks[0]++, xb_x86[0] += jit_stat_ins - ins0, xb_words[0] += (jit_stat_bytes - w0) / 4;
			if (b && r == 0) xb_firstn++;
		}
		const u32 c0 = XB_CYC();
		jit_sync_flush();
		xb_sync += XB_CYC() - c0;
	}
	cpu->seg[SEG_CS].base = cs_was;
	jit_flush();
	jit_sync_flush();
	free(xb);
	xb_rounds = rounds, xb_picked = n;
}
void t386_jit_xbench_report(char *buf, int len)
{
	const double b0 = xb_blocks[0] ? (double) xb_blocks[0] : 1, b1 = xb_blocks[1] ? (double) xb_blocks[1] : 1,
		     f = xb_firstn ? (double) xb_firstn : 1;
	snprintf(buf, len,
		 "xbench: %d rounds of %d blocks: %ld made, %.2f x86 instructions, %.1f words a block; %.0f cycles, %.0f host "
		 "instructions a block (IPC %.2f); round 1 %.0f cycles, %.0f instructions; code syncs %.0f cycles a block\n"
		 "in place since the last report: %ld translations, %.2f x86 instructions, %.1f words; %.0f cycles, %.0f "
		 "instructions a block (IPC %.2f)\n",
		 xb_rounds, xb_picked, xb_blocks[0], xb_x86[0] / b0, xb_words[0] / b0, xb_cyc[0] / b0, xb_ins[0] / b0,
		 xb_cyc[0] ? (double) xb_ins[0] / xb_cyc[0] : 0, xb_first[0] / f, xb_first[1] / f, xb_sync / b0,
		 xb_blocks[1], xb_x86[1] / b1, xb_words[1] / b1, xb_cyc[1] / b1, xb_ins[1] / b1,
		 xb_cyc[1] ? (double) xb_ins[1] / xb_cyc[1] : 0);
	{   // the parts, cycles / instructions a block made (all blocks since the last report: the rounds and in place)
		static const char *const nm[XB_NPH] = { "decode", "flags", "full", "setup", "groups", "prologue", "emit", "stubs", "record" };
		const double nb = (double) (xb_blocks[0] + xb_blocks[1] ? xb_blocks[0] + xb_blocks[1] : 1);
		int at = (int) strlen(buf);
		for (int k = 0; k < XB_NPH && at < len - 40; k++) {
			at += snprintf(buf + at, len - at, "%s %.0f/%.0f%s", nm[k], xb_phc[k] / nb, xb_phi[k] / nb, k + 1 < XB_NPH ? ", " : "\n");
			xb_phc[k] = xb_phi[k] = 0;
		}
	}
	xb_cyc[1] = xb_ins[1] = 0;
	xb_blocks[1] = xb_x86[1] = xb_words[1] = 0;
}
#endif

// Run up to stepcount instructions, as fast_exec.
#if T386_JIT_HOLD
static bool jit_exec_in(CPUI386 *cpu, int stepcount);

// (builds with T386_JIT_HOLD: tab5_386.ino) Translated code runs from PSRAM; these builds keep core 0's cache
// maintenance on PSRAM (esp_cache_msync: the screen's buffers, the PPA's) apart from it. Core 0 holds translated code
// first (t386_jit_hold_on: until the step running it is done, a few microseconds), and core 1 meanwhile runs the fast
// path (from flash). inside: core 1 is in translated code; hold: core 0 asks it not to be.
volatile u8 t386_jit_hold, t386_jit_inside;
void t386_jit_hold_on(void)
{
	t386_jit_hold = 1;
	__sync_synchronize();
	while (t386_jit_inside) {}
}
void t386_jit_hold_off(void)
{
	__sync_synchronize();
	t386_jit_hold = 0;
}

static bool jit_exec(CPUI386 *cpu, int stepcount)
{
	t386_jit_inside = 1;
	__sync_synchronize();
	if (t386_jit_hold) {
		t386_jit_inside = 0;
		return fast_exec(cpu, stepcount);
	}
	const bool r = jit_exec_in(cpu, stepcount);
	__sync_synchronize();
	t386_jit_inside = 0;
	return r;
}
#else
#define jit_exec_in jit_exec
#endif

// A step's budget ran out at the start of a loop that only waits (JitBlock.idle): if it did the last time too, with
// the registers the same, no interrupt taken in between and interrupts on, the program waits for one: the CPU
// halts there (as HLT; t386_halt_wait lets core 1 rest) and the interrupt finds it at the loop. Serial "jit idle".
static bool jit_idle_check(CPUI386 *cpu, const JitBlock *e)
{
	static const JitBlock *was;
	static u32 sig, irqs;
	if (!t386_jit_idle || !(cpu->flags & IF) || cpu->intr) { was = NULL; return false; }
	u32 s = cpu->next_ip * 0x9e3779b1u ^ e->cs_base;
	for (int i = 0; i < 8; i++) s = (s ^ REGi(i)) * 0x01000193u;
	for (int i = 0; i < 6; i++) s = (s ^ cpu->seg[i].sel) * 0x01000193u;
	if (e == was && s == sig && irqs == t386_irq_seq) {
		was = NULL;
		cpu->halt = true;
		t386_jit_idle_halts++;
		return true;
	}
	was = e, sig = s, irqs = t386_irq_seq;
	return false;
}

static bool jit_exec_in(CPUI386 *cpu, int stepcount)
{
#ifdef T386_FAST_PD
	// While the translator is off, its code cache holds the fast path's pre-decoded blocks (t386_fast_pd.h); it's
	// emptied when the translator is on again. (Both here: core 1, between steps.)
	static bool lent;
	if (jit_ready && lent == t386_jit_enabled) {
		if (lent) {
			pd_lend(NULL, 0);
			jit_flush();
		} else {   // (emptied first: its invalidations would write into its blocks there, now the fast path's)
			jit_flush();
			pd_lend((u8 *) jit_cache_base, (u8 *) jit_cache_end - (u8 *) jit_cache_base);
		}
		lent = !lent;
	}
#endif
#ifdef T386_JIT_BORROW
	if (jit_lent && T386_JIT_BORROW_WANTED()) {   // the links' lent memory back: emptied, shared out without it
#ifdef T386_FAST_PD
		if (lent) pd_lend(NULL, 0);
#endif
		jit_flush();
		jit_lent = NULL;
		jit_split(jit_per_block);
		jit_stat_splits++;
#ifdef JIT_SPLIT_LOG
		fprintf(stderr, "jit split %ld: lent memory back, %d blocks, cache %u KB\n", jit_stat_splits, jit_max_blocks, (unsigned) (jit_cache_size >> 10));
#endif
#ifdef T386_FAST_PD
		if (lent) pd_lend((u8 *) jit_cache_base, (u8 *) jit_cache_end - (u8 *) jit_cache_base);
#endif
		T386_JIT_BORROW_BACK();
	}
#endif
	if (!t386_jit_enabled || (!jit_ready && !jit_init(cpu))) return fast_exec(cpu, stepcount);
	if (jit_tlb_inline != t386_jit_tlb_inline || jit_ctagw != t386_jit_ctagw || jit_ctagrmw != t386_jit_ctagrmw || jit_x87fast_on != t386_jit_x87fast || jit_x87ff != t386_jit_x87ff || jit_x87fi != t386_jit_x87fi ||
	    jit_flrelax != t386_jit_flrelax || jit_grp != t386_jit_grp || jit_grpu != t386_jit_grpu || jit_segc_on != t386_jit_segc || jit_rvc != t386_jit_rvc ||
	    jit_live != t386_jit_live || jit_mem_at != (u8 *) cpu->phys_mem || jit_vgain != t386_jit_vgain ||
	    jit_known != t386_jit_known || jit_ijc_bits != t386_jit_ijc_bits || jit_nsflat != t386_jit_nsflat || jit_flcf != t386_jit_flcf || jit_short != t386_jit_short ||
	    jit_reval != (t386_jit_reval && jit_ijc_phys) || jit_dir_was != t386_dir || jit_d32_was != t386_d32_mode || jit_ijc_moved) {
		jit_ijc_moved = false;
		if (jit_dir_was != t386_dir) {   // (serial "jit dir": the regions dropped or looked for, the blocks made again)
			jit_dir_was = t386_dir;
			ftlb_dir_check(cpu);
			ftlb_dir_wait = FTLB_DIR_EVERY;
			ftlb_dir_at = cpu->cycle - FTLB_DIR_EVERY;
		}
		jit_d32_was = t386_d32_mode;   // (serial "d32": a loader's start translated while it was off goes)
		jit_reval = t386_jit_reval && jit_ijc_phys;
		jit_flrelax = t386_jit_flrelax;
		jit_grp = t386_jit_grp;
		jit_grpu = t386_jit_grpu;
		jit_segc_on = t386_jit_segc;
		jit_rvc = t386_jit_rvc;
		jit_live = t386_jit_live;
		jit_vgain = t386_jit_vgain;
		jit_known = t386_jit_known;
		jit_nsflat = t386_jit_nsflat;
		jit_flcf = t386_jit_flcf;
		jit_short = t386_jit_short;
		if (t386_jit_ijc_bits < 9 || t386_jit_ijc_bits > JIT_IJC_BITS) t386_jit_ijc_bits = JIT_IJC_BITS;
		if (jit_ijc_bits != t386_jit_ijc_bits) {
			jit_ijc_bits = t386_jit_ijc_bits;
			memset(jit_ijc, 0xff, sizeof(*jit_ijc) * 2 * JIT_IJC);
			jit_ijc_nlive = 0;
		}
		jit_mem_at = (u8 *) cpu->phys_mem;
		jit_tlb_inline = t386_jit_tlb_inline;   // (serial "jit tlbinline", "jit ctagw", "jit x87fast": made again)
		jit_ctagw = t386_jit_ctagw;
		jit_ctagrmw = t386_jit_ctagrmw;
		jit_x87fast_on = t386_jit_x87fast;
		jit_x87ff = t386_jit_x87ff;
		jit_x87fi = t386_jit_x87fi;
		jit_remake_routines();
	}
#ifdef T386_JIT_XBENCH
	if (t386_jit_xbench) {   // (serial "jit xbench": the translator timed, here between steps)
		jit_xbench_run(cpu, t386_jit_xbench);
		t386_jit_xbench = 0;
	}
#endif
	int budget = stepcount;
	ftlb_check(cpu);
	ftlb_lfb_poll();
	while (budget > 0) {
		uword eip = cpu->next_ip, cs_base = cpu->seg[SEG_CS].base, lin = cs_base + eip;
		u8 mode = jit_mode_of(cpu);
		uword phys = lin;
		if (mode & JM_PAGED) {   // (the TLB as the interpreter left it: CR3 or the privilege level may be new)
			ftlb_check(cpu);
			if ((u32) cpu->cycle - ftlb_dir_at >= ftlb_dir_wait) {
				ftlb_dir_poll(cpu);
				if (ftlb_dir_new) {   // a large region where there was none: the blocks made without its check go
					ftlb_dir_new = false;
					if (!jit_dir_flushed || (u32) cpu->cycle - jit_dir_flushed >= (u32) FTLB_DIR_AGAIN * 4) {
						jit_dir_flushed = cpu->cycle | 1;
						jit_stat_why[2]++;
						jit_flush();
					}
				}
			}
			phys = jit_code_phys(cpu, lin);
		}
		int interp = 0;   // instructions for the interpreter
		JitBlock *b = NULL;
		bool cold = false;
#ifdef T386_TRACE
		{
			static u32 every;
			if (!(++every & 0x3ffff)) jit_sums_check();   // (~every 50 M instructions)
		}
		if (!(mode & JM_PROTECTED) && lin == 0xffff0)
			jit_trace_frozen = true;   // (the reset vector: a reboot)
		if (!(mode & JM_PROTECTED) && lin >= 0x110000)
			jit_trace_frozen = true;   // (real mode can't reach there: CS's base is wrong)
#endif
		if (phys != (uword) -1) {
			b = jit_find(lin, cs_base, mode, phys);
			if (b && b->crossing && !jit_crossing_ok(cpu, b)) {   // (the next page is elsewhere now)
				jit_invalidate(b);
				b = NULL;
			}
			if (!b && d32_maybe(cpu, eip) && d32_swap(cpu, eip)) continue;   // (a program's start: t386_d32.h)
			if (!b && !jit_warm(phys, true)) cold = true;
			else if (!b) {
#ifdef T386_JIT_XBENCH
				const long xi0 = jit_stat_ins, xw0 = jit_stat_bytes;
				const u32 xc0 = XB_CYC(), xn0 = XB_INS();
#endif
				b = jit_translate(cpu, eip, lin, mode, JIT_MAX_INS, phys);
				if (!b && joverflow) b = jit_translate(cpu, eip, lin, mode, 8, phys);   // too long: smaller
#ifdef T386_JIT_XBENCH
				xb_cyc[1] += XB_CYC() - xc0, xb_ins[1] += XB_INS() - xn0;
				if (b) xb_blocks[1]++, xb_x86[1] += jit_stat_ins - xi0, xb_words[1] += (jit_stat_bytes - xw0) / 4;
#endif
				if (b) jit_stat_translated++, jit_seen_note(phys, mode);
			}
		}
		// (with paging, the entry holds while the TLB does, for the privilege level's TLB: jt_ijc_exit)
		if (b) {   // (the newer entry of its set; the one there goes second, unless it's this one's)
			const unsigned set = 2 * jit_ijc_hash(lin);
			struct JitIjc *ij = &jit_ijc[set];
			// (a marked or empty first entry beside a live one for another address: the live one stays)
			if (ij[0].lin != lin &&
			    !((ij[0].mode & JIT_IJC_STALE) && !(ij[1].mode & JIT_IJC_STALE) && ij[1].lin != lin)) {
				ij[1] = ij[0];
				if (jit_ijc_phys) jit_ijc_phys[set + 1] = jit_ijc_phys[set];
			}
			if (jit_ijc_phys) jit_ijc_phys[set] = b->crossing ? (uword) -1 : phys;
			if (mode & JM_PAGED) jit_ijc_paged = true, jit_ijc_note(set);
			ij[0].lin = lin;
			ij[0].cs_base = mode & JM_PAGED ? cs_base ^ (uword) (uintptr_t) ftlb : cs_base;
			ij[0].mode = mode;
			ij[0].code = b->code;
			if (mode & JM_PAGED) jit_lin_code_set(lin, lin + b->nbytes - 1);
		}
		JIT_TR(b ? TR_BLOCK : cold ? TR_COLD : TR_INTERP, lin, cpu->seg[SEG_CS].sel << 16 | (eip & 0xffff),
		       b ? (u32) (uintptr_t) b->code : cpu->gprx[4].r32);
		const bool nulled = b && (b->nsegs & fast_nullsegs(cpu));   // a segment it uses is null: the interpreter,
		if (nulled) b = NULL, jit_stat_nulled++;                   // which faults
		if (b) {
			if (b->xentry && (mode & JM_PAGED)) {   // (found for its linear address with this TLB: jit_xentry)
				b->xepoch = ftlb_flushes;
				b->xmap = (u32) (uintptr_t) ftlb;
			}
			JIT_NULLSEGS(cpu) = fast_nullsegs(cpu);
			jit_run_mode = mode;
			jit_exception = false;
			jit_stat_blocks++;
			// (R_MAP: with paging, the TLB for this privilege level, which holds while blocks run on: those of
			// a mode only reach each other, and an interpreted instruction that changes it leaves, jit_h_interp)
			jit_sync_flush();
			int reason = t386_jit_enter(cpu, b->code, budget, cpu->phys_mem,
						    mode & JM_PAGED ? (u8 *) ftlb : t386_pagemap);
			const JitBlock *idle = NULL;   // (EXIT_BUDGET at a loop that only waits)
			if (reason == EXIT_BUDGET) {   // at the start of the block whose entry left (jit_t_bexit: maybe one
				const JitBlock *e = jit_block_of(jit_link_slot);   // linked to from b)
				cpu->next_ip = e->lin - e->cs_base;
				if (e->idle) idle = e;
			}
			cpu->cycle += budget - jit_budget_left;
			budget = jit_budget_left;
			jit_stat_exit[reason]++;
			switch (reason) {
			case EXIT_JUMP:
				break;
			case EXIT_DEAD: {   // into a dead block (jit_invalidate): on at its address; it lives again, or the
				JitBlock *d = jit_block_of(jit_link_slot);   // links into it go (another block is there now)
				cpu->next_ip = d->lin - d->cs_base;
				if (d->dead && d->guarded) {
					const u8 m = jit_mode_of(cpu);
					if (m == d->mode && d->cs_base == cpu->seg[SEG_CS].base && !jit_find(d->lin, d->cs_base, m, d->phys) &&
					    jit_revive(cpu, d->lin, m, d->phys))
						jit_stat_translated++;
					if (d->dead) jit_unlink_into(d);
				}
				break;
			}
			case EXIT_LINK: case EXIT_LINKF: {   // (a far JMP or CALL leaves with another CS)
				unsigned gen = jit_generation;
				cs_base = cpu->seg[SEG_CS].base;
				mode = jit_mode_of(cpu);
				uword tlin = cs_base + cpu->next_ip, tphys = tlin;
				// (not to a block of the other JM_FLAT: a translated segment load may have changed it)
				JitBlock *from = jit_block_of(jit_link_slot);
				bool linkable = from && !((from->mode ^ mode) & (JM_FLAT | JM_BASED)), other_page = false;
				if (mode & JM_PAGED) {   // within a page the mapping is the same for both blocks; else jit_xentry
					tphys = jit_code_phys(cpu, tlin);
					linkable = linkable && from->mode == mode;
					other_page = (from->lin >> 12) != (tlin >> 12);
					if (tphys == (uword) -1) break;
				}
				JitBlock *t = jit_find(tlin, cs_base, mode, tphys);
				if (!t && jit_warm(tphys, false)) {
					t = jit_translate(cpu, cpu->next_ip, tlin, mode, JIT_MAX_INS, tphys);
					if (t) jit_stat_translated++, jit_seen_note(tphys, mode);
				}
				// (if translating emptied the cache, the exit is gone)
				if (t && t->crossing && !jit_crossing_ok(cpu, t)) t = NULL;
				u32 *dest = t && (other_page || t->crossing) && linkable && gen == jit_generation
					    ? jit_xentry(t) : t ? t->code : NULL;
				if (dest && linkable && gen == jit_generation && !jit_link_free && jit_nlinks >= jit_max_links)
					jit_nolink++;
				if (dest && linkable && gen == jit_generation && (jit_link_free || jit_nlinks < jit_max_links)) {
					JitLink *l = jit_link_free ? jit_link_free : &jit_links[jit_nlinks++];
					if (l == jit_link_free) jit_link_free = l->next;
					l->slot = jit_link_slot;
					l->rt = jit_link_slot + rv_jal_off(jit_link_slot[0]) / 4;
					l->store = reason == EXIT_LINKF ? jit_link_slot[-1] : 0;
					l->next = t->links;
					t->links = l;
					if (l->store && t->dead_in && dest == t->code) {   // (not by its other entry, which may leave)
						jit_link_skip(l, dest, true);
						jit_stat_skips++;
					} else {
						jit_patch_jump(jit_link_slot, dest);
					}
					jit_stat_links++;
				}
				break;
			}
			case EXIT_INTERP:
				interp = 1;
				if (jit_check_fail_lin != (uword) -1) {   // a self-checking block that keeps failing at once: a new one
					u8 m = jit_mode_of(cpu);
					uword cl = jit_check_fail_lin, cp = m & JM_PAGED ? jit_code_phys(cpu, cl) : cl;
					JitBlock *c = jit_find(cl, cpu->seg[SEG_CS].base, m, cp);
					if (c && c->checked && ++c->fails > 8) jit_invalidate(c);
					jit_check_fail_lin = -1;
				}
				break;
			case EXIT_BUDGET:   // none left for this step (or some left: its segments are null, see above)
				if (idle && jit_idle_check(cpu, idle)) return true;   // (waiting for an interrupt: halted)
				if (budget > 0) break;
				return true;
			case EXIT_STOP:
				return !jit_exception;
			}
		} else if (nulled) {
			interp = 1;
		} else if (cold) {   // not reached often enough yet: the interpreter, for a few instructions
			interp = JIT_COLD_RUN;
		} else {   // nothing to translate here: the interpreter; a stretch of self-modifying code at once
			interp = phys < (uword) cpu->phys_mem_size && jit_volatile(phys) ? 64 : 1;
			if (interp > 1) { jit_stat_volatile++; jit_last_volatile = lin; }
		}
		if (interp && budget > 0) {
			if (interp > budget) interp = budget;
			jit_stat_interp += interp;
			bool ok = fast_exec(cpu, interp);
			budget -= interp;
			if (!ok) return false;
			if (cpu->halt || FAST_STOP_DUE(cpu)) return true;
		}
	}
	return true;
}
