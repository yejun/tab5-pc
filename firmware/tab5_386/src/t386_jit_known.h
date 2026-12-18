// Known loops: a few loops of programs that will never change again, done by a routine written for them
// (serial "jit known 0|1"). Two 3D games' loops: game1's two below; game2's four-column wall drawer further down
// (6% of its demo's time and more, 57 passes a time on average).
//
// Why: game1 draws every wall column and every floor span with two small loops, two pixels a pass: 15 and 16
// instructions, which the translator turns into about a hundred each (the checks of six memory accesses, the
// flags of four or five instructions, operands the game rewrites, the pass counter in memory). Before this the
// two were 20% and 8% of all time in game1's demo. What a pass does fits in about fifteen host instructions, once
// it is known that this is that loop: its accesses can be checked once for all passes, and no flags are needed
// between passes.
//
// How: the loop's block is translated as ever. When its bytes are those of a known loop (jk_find: the opcodes
// and fixed operands, not the operands the program rewrites nor the counter's address), its code starts with a
// call to the loop's routine here, which does all the passes BUT THE LAST and leaves the registers and the
// counter as they are before that one. The block's own code then does the last pass: so the flags, the way out
// of the loop and everything after it are the translator's, not written a second time here. The routine checks
// what it relies on and does nothing if a check fails (the block then does every pass, as before). game1's: one
// plane of the VGA written the plain way, every store inside the window at A0000, the bytes read in plain RAM,
// the counter in a page without translated code and in none of the tables. game2's: the tables in plain
// RAM, every store in a page of plain RAM without translated code. The block is a flat one without paging
// (jk_find's caller), and its
// fixed bytes are as they were found for as long as the block lives: a write to one of them is the block's end
// (the operands a program rewrites are read by the routine where they are, each time; a rewritten jump, or with
// JK_PRE_COUNT a rewritten address, and the block gets no call).
//
// Time: the passes done here are taken from the step's instruction budget as if they had been run one by one.

int t386_jit_known = 1;
static int jit_known = 1;
uint32_t t386_jit_known_calls, t386_jit_known_passes, t386_jit_known_left;   // (serial "jit": calls that did passes,
									      // the passes, calls that did none)
// Before the call, in the block (cheap, so that a loop the routine would leave alone costs little):
enum { JK_PRE_COUNT /* one plane of the VGA written, and 3 or more in the pass counter in memory */,
       JK_PRE_EDI320 /* 3 passes or more before EDI, going up by 320, passes 0 */,
       JK_PRE_EBX /* EBX, the loop's counter going up, below a number (JKnown's below) */ };

typedef struct {
	const char *name;
	const u8 *bytes, *mask;   // (mask: 0 where the byte is anyone's; none: all fixed)
	u8 len, nins;
	u8 pre;                   // what the block tests before the call: JK_PRE_*
	u8 cnt_at;                // JK_PRE_COUNT: where the pass counter's address is
	int (*run)(CPUI386 *cpu, uword at);   // the passes done, times nins
	u16 below;                // JK_PRE_EBX
	u16 fn_off;               // a block of the SHA-1 function below: where in it (the whole function is compared,
				  // and the block may be one with paging: jk_sha_whole)
} JKnown;

// plain RAM to read: n bytes at a (n <= 4096)
static inline bool jk_ram(const CPUI386 *cpu, u32 a, u32 n)
{
	if (a > (u32) cpu->phys_mem_size - n || (u32) cpu->phys_mem_size < n) return false;
	return !((t386_pagemap[a >> 12] | t386_pagemap[(a + n - 1) >> 12]) & ~(PM_CODE | PM_CODE_NEXT));
}
static inline u32 jk_r32(const u8 *p) { return p[0] | p[1] << 8 | p[2] << 16 | (u32) p[3] << 24; }
#define JK_MOST 1024
// the counter's four bytes at ca are none of the n at a (the loop counts down between its reads: a table that
// held the counter would read differently pass by pass)
static inline bool jk_apart(u32 ca, u32 a, u32 n) { return ca - a + 3 >= n + 3; }

// the pass counter: its host address if there are passes for the routine to do (3 or more left: the last is the
// block's), in *n how many are left. JK_MOST: the passes one call does at most (an interrupt waits that long;
// the block's code comes back for the rest)
static inline u8 *jk_count(const CPUI386 *cpu, u32 ca, u32 *n)
{
	*n = 0;
	if (ca > (u32) cpu->phys_mem_size - 4 || (ca & 0xfff) > 0xffc || t386_pagemap[ca >> 12]) return NULL;
	u8 *const p = (u8 *) cpu->phys_mem + ca;
	*n = jk_r32(p);
	return *n >= 3 && *n <= 0x8000 ? p : NULL;
}

// game1's wall column drawer: two pixels of a wall column a pass, 80 bytes apart in the
// plane. EBP the place in the texture (25 fraction bits), ESI the texture's column, EAX and EBX the light table
// with the pixel last read in the low byte, EDI the screen.
//   mov ecx,ebp / add ebp,STEP / mov [edi],al / shr ecx,25 / mov edx,ebp / add ebp,STEP / mov [edi+80],bl /
//   shr edx,25 / mov al,[esi+ecx] / add edi,160 / mov bl,[esi+edx] / dec dword [COUNT] / mov al,[eax] /
//   mov bl,[ebx] / jnz
static const u8 jk_col_bytes[51] = {
	0x8b, 0xcd, 0x81, 0xc5, 0, 0, 0, 0, 0x88, 0x07, 0xc1, 0xe9, 0x19, 0x8b, 0xd5, 0x81, 0xc5, 0, 0, 0, 0,
	0x88, 0x5f, 0x50, 0xc1, 0xea, 0x19, 0x8a, 0x04, 0x0e, 0x81, 0xc7, 0xa0, 0x00, 0x00, 0x00, 0x8a, 0x1c, 0x16,
	0xff, 0x0d, 0, 0, 0, 0, 0x8a, 0x00, 0x8a, 0x1b, 0x75, 0xcd,
};
static const u8 jk_col_mask[51] = {
	1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1,
};
static int jk_game1_col(CPUI386 *cpu, uword at)
{
	u8 *const m = (u8 *) cpu->phys_mem;
	const u8 *const c = m + at;
	const u32 step1 = jk_r32(c + 4), step2 = jk_r32(c + 17);
	const u32 ca = jk_r32(c + 41);
	u32 n;
	u8 *const cnt = jk_count(cpu, ca, &n);
	u8 *const plane = t386_vga_fw.in_plane1;
	u32 eax = cpu->gprx[0].r32, ebx = cpu->gprx[3].r32, ebp = cpu->gprx[5].r32, ecx = 0, edx = 0;
	const u32 esi = cpu->gprx[6].r32, edi = cpu->gprx[7].r32, off = edi - 0xa0000;
	const u32 k = n - 1 < JK_MOST ? n - 1 : JK_MOST;
	if (!cnt || !plane || off >= 0x10000 || off + (k - 1) * 160 + 80 >= 0x10000 || !jk_ram(cpu, esi, 128) ||
	    !jk_ram(cpu, eax & ~0xffu, 256) || !jk_ram(cpu, ebx & ~0xffu, 256) || !jk_apart(ca, esi, 128) ||
	    !jk_apart(ca, eax & ~0xffu, 256) || !jk_apart(ca, ebx & ~0xffu, 256)) {
		t386_jit_known_left++;
		return 0;
	}
	const u8 *const tex = m + esi, *const la = m + (eax & ~0xffu), *const lb = m + (ebx & ~0xffu);
	u8 al = eax, bl = ebx, *d = plane + (off << 2);
	for (u32 i = 0; i < k; i++) {
		ecx = ebp >> 25;
		ebp += step1;
		d[0] = al;
		edx = ebp >> 25;
		ebp += step2;
		d[80 * 4] = bl;
		d += 160 * 4;
		al = la[tex[ecx]];
		bl = lb[tex[edx]];
	}
	cpu->gprx[0].r32 = (eax & ~0xffu) | al;
	cpu->gprx[1].r32 = ecx;
	cpu->gprx[2].r32 = edx;
	cpu->gprx[3].r32 = (ebx & ~0xffu) | bl;
	cpu->gprx[5].r32 = ebp;
	cpu->gprx[7].r32 = edi + k * 160;
	n -= k;
	cnt[0] = n, cnt[1] = n >> 8, cnt[2] = cnt[3] = 0;
	t386_jit_known_calls++;
	t386_jit_known_passes += k;
	return k * 15;
}

// game1's floor span drawer: two pixels of a floor span a pass, side by side in the plane, written as a
// word. EBP the place in the 64 x 64 texture (x in the top six bits, y in the six from bit 10 up), ESI the
// texture, EAX and EBX the light table with a pixel read in the low byte, DL the first pixel of the pair (from
// the pass before), EDI the screen.
//   shld ecx,ebp,22 / mov dh,[ebx] / shld ecx,ebp,6 / add ebp,STEP / and ecx,0fffh / mov [edi],dx /
//   shld edx,ebp,22 / add edi,2 / shld edx,ebp,6 / add ebp,STEP / and edx,0fffh / mov al,[esi+ecx] /
//   mov bl,[esi+edx] / dec dword [COUNT] / mov dl,[eax] / jnz
static const u8 jk_span_bytes[64] = {
	0x0f, 0xa4, 0xe9, 0x16, 0x8a, 0x33, 0x0f, 0xa4, 0xe9, 0x06, 0x81, 0xc5, 0, 0, 0, 0,
	0x81, 0xe1, 0xff, 0x0f, 0x00, 0x00, 0x66, 0x89, 0x17, 0x0f, 0xa4, 0xea, 0x16, 0x83, 0xc7, 0x02,
	0x0f, 0xa4, 0xea, 0x06, 0x81, 0xc5, 0, 0, 0, 0, 0x81, 0xe2, 0xff, 0x0f, 0x00, 0x00,
	0x8a, 0x04, 0x0e, 0x8a, 0x1c, 0x16, 0xff, 0x0d, 0, 0, 0, 0, 0x8a, 0x10, 0x75, 0xc0,
};
static const u8 jk_span_mask[64] = {
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0,
	1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1,
	1, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1,
};
static inline u32 jk_spot(u32 ebp) { return ((ebp >> 4) & 0xfc0) | ebp >> 26; }
static int jk_game1_span(CPUI386 *cpu, uword at)
{
	u8 *const m = (u8 *) cpu->phys_mem;
	const u8 *const c = m + at;
	const u32 step1 = jk_r32(c + 12), step2 = jk_r32(c + 38);
	const u32 ca = jk_r32(c + 56);
	u32 n;
	u8 *const cnt = jk_count(cpu, ca, &n);
	u8 *const plane = t386_vga_fw.in_plane1;
	u32 eax = cpu->gprx[0].r32, ebx = cpu->gprx[3].r32, ebp = cpu->gprx[5].r32, ecx = 0, edx = cpu->gprx[2].r32;
	const u32 esi = cpu->gprx[6].r32, edi = cpu->gprx[7].r32, off = edi - 0xa0000;
	const u32 k = n - 1 < JK_MOST ? n - 1 : JK_MOST;
	if (!cnt || !plane || off >= 0x10000 || off + 2 * k > 0x10000 || !jk_ram(cpu, esi, 4096) ||
	    !jk_ram(cpu, eax & ~0xffu, 256) || !jk_ram(cpu, ebx & ~0xffu, 256) || !jk_apart(ca, esi, 4096) ||
	    !jk_apart(ca, eax & ~0xffu, 256) || !jk_apart(ca, ebx & ~0xffu, 256)) {
		t386_jit_known_left++;
		return 0;
	}
	const u8 *const tex = m + esi, *const la = m + (eax & ~0xffu), *const lb = m + (ebx & ~0xffu);
	u8 al = eax, bl = ebx, dl = edx, *d = plane + (off << 2);
	for (u32 i = 0; i < k; i++) {
		ecx = jk_spot(ebp);
		const u8 dh = lb[bl];
		ebp += step1;
		d[0] = dl;
		d[4] = dh;
		d += 8;
		edx = jk_spot(ebp);
		ebp += step2;
		al = tex[ecx];
		bl = tex[edx];
		dl = la[al];
	}
	cpu->gprx[0].r32 = (eax & ~0xffu) | al;
	cpu->gprx[1].r32 = ecx;
	cpu->gprx[2].r32 = (edx & ~0xffu) | dl;
	cpu->gprx[3].r32 = (ebx & ~0xffu) | bl;
	cpu->gprx[5].r32 = ebp;
	cpu->gprx[7].r32 = edi + 2 * k;
	n -= k;
	cnt[0] = n, cnt[1] = n >> 8, cnt[2] = cnt[3] = 0;
	t386_jit_known_calls++;
	t386_jit_known_passes += k;
	return k * 16;
}

// game2's four-column wall drawer: a pixel of each of four wall columns
// a pass, stored as a dword into the frame buffer in RAM, 320 bytes on each pass until EDI (negative) passes 0.
// ESI and EBP each hold two columns' places in their textures (the top nine bits one, the low nine the other),
// EDX and the immediates the fractions and steps, carried from one into the next by ADC. Every table address and
// step is rewritten by the game before the loop runs, and so are the two shift counts and the two masks (they go
// with the textures' heights: 24 and FFh for 256 rows, 27 and 1Fh for 32); all read here where they are, as the
// block's own code does. (The first version had 23 and 1FFh as fixed bytes, from one listing: the game's loop was
// never recognised. Bytes are fixed only if they are the same in listings taken at different moments.)
//   shr ecx,S1 / mov ebx,esi / and ebx,M1 / add edx,A / adc esi,B / mov cl,[ecx+T1] / mov bl,[ebx+T2] /
//   mov eax,ebp / shr eax,S2 / mov cl,[ecx+P1] / mov ch,[ebx+P2] / mov ebx,ebp / shl ecx,16 / and ebx,M2 /
//   add dl,C / mov al,[eax+T3] / adc dh,D / mov bl,[ebx+T4] / adc ebp,E / mov cl,[eax+P3] / mov ch,[ebx+P4] /
//   mov [edi+FB],ecx / add edi,320 / mov ecx,esi / jae
static const u8 jk_cols4_bytes[115] = {
	0xc1, 0xe9, 0x17, 0x8b, 0xde, 0x81, 0xe3, 0xff, 0x01, 0x00, 0x00, 0x81, 0xc2, 0, 0, 0, 0,
	0x81, 0xd6, 0, 0, 0, 0, 0x8a, 0x89, 0, 0, 0, 0, 0x8a, 0x9b, 0, 0, 0, 0, 0x8b, 0xc5, 0xc1, 0xe8, 0x17,
	0x8a, 0x89, 0, 0, 0, 0, 0x8a, 0xab, 0, 0, 0, 0, 0x8b, 0xdd, 0xc1, 0xe1, 0x10,
	0x81, 0xe3, 0xff, 0x01, 0x00, 0x00, 0x80, 0xc2, 0, 0x8a, 0x80, 0, 0, 0, 0, 0x80, 0xd6, 0,
	0x8a, 0x9b, 0, 0, 0, 0, 0x81, 0xd5, 0, 0, 0, 0, 0x8a, 0x88, 0, 0, 0, 0, 0x8a, 0xab, 0, 0, 0, 0,
	0x89, 0x8f, 0, 0, 0, 0, 0x81, 0xc7, 0x40, 0x01, 0x00, 0x00, 0x8b, 0xce, 0x73, 0x8d,
};
static const u8 jk_cols4_mask[115] = {
	1, 1, 0, 1, 1, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0,
	1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 0,
	1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1,
	1, 1, 0, 0, 0, 0, 1, 1, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0,
	1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0, 1, 1, 0, 0, 0, 0,
	1, 1, 0, 0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};
static int jk_game2_cols4(CPUI386 *cpu, uword at)
{
	u8 *const m = (u8 *) cpu->phys_mem;
	const u8 *const c = m + at;
	const u32 A = jk_r32(c + 13), B = jk_r32(c + 19), C = c[65], D = c[74], E = jk_r32(c + 83);
	const u32 s1 = c[2] & 31, s2 = c[39] & 31, m1 = jk_r32(c + 7), m2 = jk_r32(c + 59);
	const u32 i1 = 0xffffffffu >> s1, i2 = 0xffffffffu >> s2;   // the most a place in a column can be
	// the tables read: four textures' columns (as long as the places go) and the light table (four addresses,
	// read at a texture's byte; a place's bits above the low eight stay in)
	const u32 len[8] = { i1 + 1, m1 + 1, i2 + 1, m2 + 1, (i1 | 255) + 1, (m1 | 255) + 1, (i2 | 255) + 1, (m2 | 255) + 1 };
	const u32 tab[8] = { jk_r32(c + 25), jk_r32(c + 31), jk_r32(c + 68), jk_r32(c + 77),
			     jk_r32(c + 42), jk_r32(c + 48), jk_r32(c + 89), jk_r32(c + 95) };
	u32 eax = cpu->gprx[0].r32, ecx = cpu->gprx[1].r32, edx = cpu->gprx[2].r32, ebx = cpu->gprx[3].r32;
	u32 ebp = cpu->gprx[5].r32, esi = cpu->gprx[6].r32, edi = cpu->gprx[7].r32;
	const u32 all = (0u - edi + 319) / 320;   // the passes left (EDI 0: none of the routine's business)
	const u32 k = all - 1 < JK_MOST ? all - 1 : JK_MOST;
	// the stores: dwords 320 bytes apart from FB + EDI on, in plain RAM without code (PM_CODE_NEXT says a later
	// page's code starts in its first bytes: every page a store touches is looked at here, so that mark is no
	// matter). A table may lie where the stores go: each pass reads and stores in the loop's own order.
	const u32 first = jk_r32(c + 101) + edi, span = (k - 1) * 320 + 4;
	bool ok = edi && all >= 3 && span <= (u32) cpu->phys_mem_size && first <= (u32) cpu->phys_mem_size - span &&
		  (i1 | i2 | m1 | m2) < 4096;
	for (int i = 0; ok && i < 8; i++) ok = jk_ram(cpu, tab[i], len[i]);
	for (u32 p = first >> 12; ok && p <= (first + span - 1) >> 12; p++) ok = !(t386_pagemap[p] & ~PM_CODE_NEXT);
	if (!ok) {
		t386_jit_known_left++;
		return 0;
	}
	const u8 *const t1 = m + tab[0], *const t2 = m + tab[1], *const t3 = m + tab[2], *const t4 = m + tab[3];
	const u8 *const p1 = m + tab[4], *const p2 = m + tab[5], *const p3 = m + tab[6], *const p4 = m + tab[7];
	for (u32 i = 0; i < k; i++) {
		ecx >>= s1;
		ebx = esi & m1;
		u32 t = edx + A, cf = t < edx;
		edx = t;
		esi += B + cf;
		ecx = (ecx & ~0xffu) | t1[ecx];
		ebx = (ebx & ~0xffu) | t2[ebx];
		eax = ebp >> s2;
		ecx = (ecx & ~0xffu) | p1[ecx];
		ecx = (ecx & ~0xff00u) | (u32) p2[ebx] << 8;
		ebx = ebp & m2;
		ecx <<= 16;
		t = (edx & 0xff) + C;
		edx = (edx & ~0xffu) | (t & 0xff);
		eax = (eax & ~0xffu) | t3[eax];
		t = ((edx >> 8) & 0xff) + D + (t >> 8);
		edx = (edx & ~0xff00u) | (t & 0xff) << 8;
		ebx = (ebx & ~0xffu) | t4[ebx];
		ebp += E + (t >> 8);
		ecx = (ecx & ~0xffu) | p3[eax];
		ecx = (ecx & ~0xff00u) | (u32) p4[ebx] << 8;
		u8 *const d = m + first + i * 320;
		d[0] = ecx, d[1] = ecx >> 8, d[2] = ecx >> 16, d[3] = ecx >> 24;
		ecx = esi;
	}
	cpu->gprx[0].r32 = eax;
	cpu->gprx[1].r32 = ecx;
	cpu->gprx[2].r32 = edx;
	cpu->gprx[3].r32 = ebx;
	cpu->gprx[5].r32 = ebp;
	cpu->gprx[6].r32 = esi;
	cpu->gprx[7].r32 = edi + k * 320;
	t386_jit_known_calls++;
	t386_jit_known_passes += k;
	return k * 25;
}

// ---- game3, SHA-1 of one 64-byte block
// The game checks its data files' SHA-1 digests at every start: about 13 MB, and its routine for one 64-byte block
// (EDX the bytes, EBX the five state words; Watcom's code, the rotations a CALL each) takes 7900 instructions:
// 43 of the 99 seconds from the program's start to its menu on the Tab5 (a Pentium needed a good ten).
// The routine has three loops, each over several blocks, with a block that every pass enters:
//   the 16 words of the block made big-endian on the stack (W[i] at EBP - 164h + 4 i), EBX counting 0-15, EAX the
//     bytes: one block, a loop to itself (jk_sha_swap)
//   W[16..79] made from them, EBX = 4 t: the block that ends in the CALL of the rotation (jk_sha_expand)
//   the 80 rounds, EBX = t, ESI = 4 t, the five working words at EBP - 24h .. - 14h: the block that tests the round's
//     number (jk_sha_rounds)
// Those three blocks call routines here that do the passes left BUT THE LAST, as the loops above: the routine's own
// last pass, its flags, its way out and its epilogue stay the translator's (and what the CALLs leave below the
// stack pointer is the last pass's, as ever). Each routine looks at the bytes of the code it stands for (the
// block's own are the known ones for as long as it lives; the rest of the function was compared when the block
// was made, jk_sha_whole, and is compared again here, in case it was written since) and at the memory it uses:
// stack words aligned, their pages plain RAM that translated code would read and write straight (jk_page), else
// it does nothing and the block does the pass.
static const u8 jk_sha_fn[0x1e1] = {
	0x55, 0x89, 0xe5, 0x51, 0x56, 0x57, 0x81, 0xec, 0x58, 0x01, 0x00, 0x00, 0x89, 0xd0, 0x89, 0x5d, 0xf0, 0x31, 0xdb, 0x8b,
	0x08, 0x8b, 0x30, 0xc1, 0xf9, 0x18, 0xc1, 0xfe, 0x08, 0x81, 0xe1, 0xff, 0x00, 0x00, 0x00, 0x81, 0xe6, 0x00, 0xff, 0x00,
	0x00, 0x09, 0xce, 0x8b, 0x08, 0xc1, 0xe1, 0x08, 0x81, 0xe1, 0x00, 0x00, 0xff, 0x00, 0x09, 0xce, 0x8b, 0x08, 0xc1, 0xe1,
	0x18, 0x81, 0xe1, 0x00, 0x00, 0x00, 0xff, 0x43, 0x09, 0xf1, 0x83, 0xc0, 0x04, 0x89, 0x8c, 0x9d, 0x98, 0xfe, 0xff, 0xff,
	0x83, 0xfb, 0x10, 0x72, 0xbe, 0xbb, 0x40, 0x00, 0x00, 0x00, 0xb9, 0x01, 0x00, 0x00, 0x00, 0x8b, 0x84, 0x2b, 0x90, 0xfe,
	0xff, 0xff, 0x8b, 0x94, 0x2b, 0x7c, 0xfe, 0xff, 0xff, 0x8b, 0xb4, 0x2b, 0x64, 0xfe, 0xff, 0xff, 0x31, 0xd0, 0x8b, 0xbc,
	0x2b, 0x5c, 0xfe, 0xff, 0xff, 0x31, 0xf0, 0x89, 0xca, 0x31, 0xf8, 0x83, 0xc3, 0x04, 0xe8, 0x39, 0x01, 0x00, 0x00, 0x89,
	0x84, 0x2b, 0x98, 0xfe, 0xff, 0xff, 0x81, 0xfb, 0x40, 0x01, 0x00, 0x00, 0x75, 0xc5, 0x8d, 0x7d, 0xdc, 0x8b, 0x75, 0xf0,
	0xa5, 0xa5, 0xa5, 0xa5, 0xa5, 0x31, 0xdb, 0x31, 0xf6, 0xe9, 0xa0, 0x00, 0x00, 0x00, 0x8b, 0x4d, 0xe0, 0x8b, 0x45, 0xe4,
	0x8b, 0x55, 0xe8, 0x31, 0xc1, 0x31, 0xd1, 0x83, 0xfb, 0x28, 0x7c, 0x15, 0x83, 0xfb, 0x3c, 0x7d, 0x10, 0x8b, 0x45, 0xe0,
	0x0b, 0x45, 0xe4, 0x8b, 0x4d, 0xe0, 0x21, 0xd0, 0x23, 0x4d, 0xe4, 0x09, 0xc1, 0xba, 0x05, 0x00, 0x00, 0x00, 0x8b, 0x45,
	0xdc, 0xe8, 0xc2, 0x00, 0x00, 0x00, 0x8b, 0x55, 0xec, 0x01, 0xc8, 0x8b, 0x8c, 0x2e, 0x9c, 0xfe, 0xff, 0xff, 0x01, 0xd0,
	0x01, 0xc1, 0x83, 0xfb, 0x14, 0x7d, 0x07, 0xb8, 0x99, 0x79, 0x82, 0x5a, 0xeb, 0x1d, 0x83, 0xfb, 0x28, 0x7d, 0x07, 0xb8,
	0xa1, 0xeb, 0xd9, 0x6e, 0xeb, 0x11, 0x83, 0xfb, 0x3c, 0x7d, 0x07, 0xb8, 0xdc, 0xbc, 0x1b, 0x8f, 0xeb, 0x05, 0xb8, 0xd6,
	0xc1, 0x62, 0xca, 0x8d, 0x3c, 0x01, 0x8b, 0x45, 0xe8, 0x89, 0x45, 0xec, 0x8b, 0x45, 0xe4, 0xba, 0x1e, 0x00, 0x00, 0x00,
	0x89, 0x45, 0xe8, 0x8b, 0x45, 0xe0, 0x83, 0xc6, 0x04, 0xe8, 0x6a, 0x00, 0x00, 0x00, 0x89, 0xc1, 0x89, 0x45, 0xe4, 0x8b,
	0x45, 0xdc, 0x43, 0x89, 0x45, 0xe0, 0x89, 0x7d, 0xdc, 0x83, 0xfb, 0x50, 0x73, 0x1d, 0x83, 0xfb, 0x14, 0x0f, 0x8d, 0x57,
	0xff, 0xff, 0xff, 0x8b, 0x45, 0xe4, 0x8b, 0x4d, 0xe8, 0x8b, 0x7d, 0xe0, 0x31, 0xc8, 0x21, 0xf8, 0x31, 0xc1, 0xe9, 0x6a,
	0xff, 0xff, 0xff, 0x8b, 0x45, 0xf0, 0x01, 0x38, 0x8b, 0x5d, 0xf0, 0x8b, 0x45, 0xe0, 0x8b, 0x73, 0x04, 0x8b, 0x7b, 0x08,
	0x8b, 0x53, 0x0c, 0x01, 0xc6, 0x01, 0xcf, 0x89, 0x73, 0x04, 0x8b, 0x45, 0xe8, 0x8b, 0x4b, 0x10, 0x89, 0x7b, 0x08, 0x01,
	0xc2, 0x8b, 0x45, 0xec, 0x89, 0x53, 0x0c, 0x01, 0xc1, 0x89, 0x4b, 0x10, 0x8d, 0x65, 0xf4, 0x5f, 0x5e, 0x59, 0x5d, 0xc3,
	0x55, 0x89, 0xe5, 0x53, 0x51, 0xb9, 0x20, 0x00, 0x00, 0x00, 0x89, 0xc3, 0x29, 0xd1, 0xd3, 0xeb, 0x88, 0xd1, 0xd3, 0xe0,
	0x09, 0xd8, 0x8d, 0x65, 0xf8, 0x59, 0x5b, 0x5d, 0xc3, 0x90, 0x90, 0x90, 0x55, 0x89, 0xe5, 0x53, 0x51, 0xb9, 0x20, 0x00,
	0x00, 0x00, 0x89, 0xc3, 0x29, 0xd1, 0xd3, 0xeb, 0x88, 0xd1, 0xd3, 0xe0, 0x09, 0xd8, 0x8d, 0x65, 0xf8, 0x59, 0x5b, 0x5d,
	0xc3,
};
enum { JK_SHA_SWAP = 0x13, JK_SHA_EXPAND = 0x5f, JK_SHA_ROUNDS = 0x14e,   // the three blocks, from the function's start
       JK_SHA_HOLE = 0x1c1, JK_SHA_HOLE_END = 0x1c4 };                      // (filler between two routines: anyone's)

// the function's bytes from..to are the known ones (c: a block of it, at off)
static inline bool jk_sha_same(const u8 *c, unsigned off, unsigned from, unsigned to)
{
	return !memcmp(c - off + from, jk_sha_fn + from, to - from);
}
// ... all of them, for a block of nbytes at physical address phys (the function in one page: its bytes are in a
// row in RAM)
static bool jk_sha_whole(const u8 *c, uword phys, unsigned off)
{
	if ((phys & 0xfff) < off || (phys & 0xfff) - off + sizeof(jk_sha_fn) > 0x1000) return false;
	return jk_sha_same(c, off, 0, JK_SHA_HOLE) && jk_sha_same(c, off, JK_SHA_HOLE_END, sizeof(jk_sha_fn));
}

// A page's distance from its linear addresses in host memory, if it is plain RAM that translated code reads (or
// writes) straight: with paging the TLB's entry, or what a load's or a store's miss there would make of the page
// tables (jit_h_reptlb: nothing for a page that isn't mapped so, or holds translated code and is to be written: no
// fault from here; the game's own pass reads or writes the same page next, so the tables' accessed and dirty bits
// are the ones it would set); without paging the page map (no translated code in it for a write).
static bool jk_page(CPUI386 *cpu, uword lin, bool write, uintptr_t *delta)
{
	const uintptr_t m = (uintptr_t) cpu->phys_mem;
	if (cpu->cr0 & CR0_PG) {
		const struct ftlb_entry *const e = &ftlb[(lin >> 12) & (FTLB_N - 1)];
		uintptr_t h = lin + e->delta;
		if ((write ? e->wtag : e->rtag) != lin >> 12 && !(h = jit_h_reptlb(lin, write))) return false;
		if ((h & ~(uintptr_t) 0xfff) - m >= (uintptr_t) cpu->phys_mem_size) return false;
		*delta = h - lin;
		return true;
	}
	if (lin >= (uword) cpu->phys_mem_size) return false;
	if (t386_pagemap[lin >> 12] & ~(write ? PM_CODE_NEXT : PM_CODE | PM_CODE_NEXT)) return false;
	*delta = m;
	return true;
}
// lo..hi - 1 (at most two pages)
typedef struct { uword pg; uintptr_t d0, d1; } JkSpan;
static inline bool jk_span(CPUI386 *cpu, uword lo, uword hi, bool write, JkSpan *s)
{
	s->pg = lo >> 12;
	return hi > lo && jk_page(cpu, lo, write, &s->d0) && jk_page(cpu, hi - 1, write, &s->d1);
}
static inline u8 *jk_at(const JkSpan *s, uword lin) { return (u8 *) (lin + (lin >> 12 == s->pg ? s->d0 : s->d1)); }
static inline u32 jk_ld(const JkSpan *s, uword lin) { return *(const u32a *) jk_at(s, lin); }
static inline void jk_st(const JkSpan *s, uword lin, u32 v) { *(u32a *) jk_at(s, lin) = v; }
static inline u32 jk_rol(u32 x, int n) { return x << n | x >> (32 - n); }

// mov ecx,[eax] / mov esi,[eax] / sar ecx,24 / sar esi,8 / and ecx,0ffh / and esi,0ff00h / or esi,ecx /
// mov ecx,[eax] / shl ecx,8 / and ecx,0ff0000h / or esi,ecx / mov ecx,[eax] / shl ecx,24 / and ecx,0ff000000h /
// inc ebx / or ecx,esi / add eax,4 / mov [ebp+ebx*4-168h],ecx / cmp ebx,16 / jb
static int jk_sha_swap(CPUI386 *cpu, uword at)
{
	(void) at;
	const u32 i0 = cpu->gprx[3].r32, src = cpu->gprx[0].r32, ebp = cpu->gprx[5].r32;
	const u32 n = 15 - i0, w = ebp - 0x164 + 4 * i0;
	JkSpan s, d;
	// (the words read may lie among the words written: each pass reads, then stores, in the loop's own order)
	if (i0 > 13 || (ebp & 3) || !jk_span(cpu, src, src + 4 * n, false, &s) || !jk_span(cpu, w, w + 4 * n, true, &d)) {
		t386_jit_known_left++;
		return 0;
	}
	u32 x = 0;
	for (u32 i = 0; i < n; i++) {
		const uword a = src + 4 * i;
		x = (a & 0xfff) <= 0xffc ? jk_r32(jk_at(&s, a)) :
		    jk_at(&s, a)[0] | jk_at(&s, a + 1)[0] << 8 | jk_at(&s, a + 2)[0] << 16 | (u32) jk_at(&s, a + 3)[0] << 24;
		jk_st(&d, w + 4 * i, x >> 24 | (x >> 8 & 0xff00) | (x << 8 & 0xff0000) | x << 24);
	}
	cpu->gprx[0].r32 = src + 4 * n;
	cpu->gprx[1].r32 = x >> 24 | (x >> 8 & 0xff00) | (x << 8 & 0xff0000) | x << 24;
	cpu->gprx[3].r32 = 15;
	cpu->gprx[6].r32 = ((u32) ((s32) x >> 8) & 0xff00) | x >> 24 | (x << 8 & 0xff0000);
	t386_jit_known_calls++;
	t386_jit_known_passes += n;
	return n * 20;
}

// mov eax,[ebx+ebp-170h] / mov edx,[ebx+ebp-184h] / mov esi,[ebx+ebp-19ch] / xor eax,edx / mov edi,[ebx+ebp-1a4h] /
// xor eax,esi / mov edx,ecx / xor eax,edi / add ebx,4 / call rol(eax, edx) / mov [ebx+ebp-168h],eax /
// cmp ebx,140h / jne
static int jk_sha_expand(CPUI386 *cpu, uword at)
{
	const u8 *const c = (const u8 *) cpu->phys_mem + at;
	const u32 ebx = cpu->gprx[3].r32, ebp = cpu->gprx[5].r32, t0 = ebx >> 2, wa = ebp - 0x164;
	JkSpan s;
	if ((ebx & 3) || t0 < 16 || t0 > 77 || cpu->gprx[1].r32 != 1 || (ebp & 3) ||
	    !jk_sha_same(c, JK_SHA_EXPAND, JK_SHA_EXPAND, 0x9a) || !jk_sha_same(c, JK_SHA_EXPAND, 0x1c4, 0x1e1) ||
	    !jk_span(cpu, wa + 4 * (t0 - 16), wa + 4 * 79, true, &s)) {
		t386_jit_known_left++;
		return 0;
	}
	u32 w[79];
	for (u32 t = t0 - 16; t < t0; t++) w[t] = jk_ld(&s, wa + 4 * t);
	for (u32 t = t0; t < 79; t++) {
		w[t] = jk_rol(w[t - 3] ^ w[t - 8] ^ w[t - 14] ^ w[t - 16], 1);
		jk_st(&s, wa + 4 * t, w[t]);
	}
	cpu->gprx[0].r32 = w[78];
	cpu->gprx[2].r32 = 1;
	cpu->gprx[3].r32 = 4 * 79;
	cpu->gprx[6].r32 = w[78 - 14];
	cpu->gprx[7].r32 = w[78 - 16];
	t386_jit_known_calls++;
	t386_jit_known_passes += 79 - t0;
	return (79 - t0) * 29;
}

// cmp ebx,20 / jge: round EBX of 80, the working words a..e at [ebp-24h], -20h, -1ch, -18h, -14h:
//   a' = rol(a, 5) + f(b, c, d) + e + W[t] + K, e' = d, d' = c, c' = rol(b, 30), b' = a
static int jk_sha_rounds(CPUI386 *cpu, uword at)
{
	const u8 *const c = (const u8 *) cpu->phys_mem + at;
	const u32 t0 = cpu->gprx[3].r32, ebp = cpu->gprx[5].r32, wa = ebp - 0x164;
	JkSpan s;
	if (t0 > 77 || cpu->gprx[6].r32 != 4 * t0 || (ebp & 3) || !jk_sha_same(c, JK_SHA_ROUNDS, 0xae, 0x16b) ||
	    !jk_sha_same(c, JK_SHA_ROUNDS, 0x1a4, JK_SHA_HOLE) || !jk_span(cpu, wa + 4 * t0, ebp - 0x10, true, &s)) {
		t386_jit_known_left++;
		return 0;
	}
	u32 w[79], a = jk_ld(&s, ebp - 0x24), b = jk_ld(&s, ebp - 0x20), cc = jk_ld(&s, ebp - 0x1c);
	u32 d = jk_ld(&s, ebp - 0x18), e = jk_ld(&s, ebp - 0x14), ins = 0;
	for (u32 t = t0; t < 79; t++) w[t] = jk_ld(&s, wa + 4 * t);
	for (u32 t = t0; t < 79; t++) {
		u32 f, k;
		if (t < 20) f = d ^ (b & (cc ^ d)), k = 0x5a827999, ins += 70;
		else if (t < 40) f = b ^ cc ^ d, k = 0x6ed9eba1, ins += 72;
		else if (t < 60) f = (b & cc) | ((b | cc) & d), k = 0x8f1bbcdc, ins += 82;
		else f = b ^ cc ^ d, k = 0xca62c1d6, ins += 75;
		const u32 x = jk_rol(a, 5) + f + e + w[t] + k;
		e = d, d = cc, cc = jk_rol(b, 30), b = a, a = x;
	}
	jk_st(&s, ebp - 0x24, a), jk_st(&s, ebp - 0x20, b), jk_st(&s, ebp - 0x1c, cc);
	jk_st(&s, ebp - 0x18, d), jk_st(&s, ebp - 0x14, e);
	cpu->gprx[0].r32 = b;
	cpu->gprx[1].r32 = cc;
	cpu->gprx[2].r32 = 30;
	cpu->gprx[3].r32 = 79;
	cpu->gprx[6].r32 = 4 * 79;
	cpu->gprx[7].r32 = a;
	t386_jit_known_calls++;
	t386_jit_known_passes += 79 - t0;
	return ins;
}

static const JKnown jk_list[] = {
	{ "game1 column", jk_col_bytes, jk_col_mask, 51, 15, JK_PRE_COUNT, 41, jk_game1_col },
	{ "game1 span", jk_span_bytes, jk_span_mask, 64, 16, JK_PRE_COUNT, 56, jk_game1_span },
	{ "game2 four columns", jk_cols4_bytes, jk_cols4_mask, 115, 25, JK_PRE_EDI320, 0, jk_game2_cols4 },
	{ "game3 SHA-1 byte order", jk_sha_fn + JK_SHA_SWAP, NULL, 66, 20, JK_PRE_EBX, 0, jk_sha_swap, 14, JK_SHA_SWAP },
	{ "game3 SHA-1 expansion", jk_sha_fn + JK_SHA_EXPAND, NULL, 44, 10, JK_PRE_EBX, 0, jk_sha_expand, 4 * 78, JK_SHA_EXPAND },
	{ "game3 SHA-1 rounds", jk_sha_fn + JK_SHA_ROUNDS, NULL, 9, 2, JK_PRE_EBX, 0, jk_sha_rounds, 78, JK_SHA_ROUNDS },
};

// the known loop that the n instructions (nbytes bytes at p, physical address phys) of a block are, or NULL.
// flat: a flat block without paging (the loops that need one: all but the SHA-1 function's, whose block lies in
// one page, flat with or without paging).
static const JKnown *jk_find(const u8 *p, uword phys, int nbytes, int n, bool flat)
{
	if (!jit_known) return NULL;
	for (unsigned k = 0; k < sizeof(jk_list) / sizeof(jk_list[0]); k++) {
		const JKnown *const kn = &jk_list[k];
		if (kn->len != nbytes || kn->nins != n || (!flat && !kn->fn_off)) continue;
		int i = 0;
		while (i < nbytes && ((kn->mask && !kn->mask[i]) || p[i] == kn->bytes[i])) i++;
		if (i == nbytes && (!kn->fn_off || jk_sha_whole(p, phys, kn->fn_off))) return kn;
	}
	return NULL;
}
