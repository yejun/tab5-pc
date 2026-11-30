// A program that starts under DOS/4GW is started under DOS/32A instead ([pc] dos32a in the machine's ini file,
// serial "d32", vendor/dos32a).
//
// Why: DOS/4GW's paths for a hardware interrupt and for a call down to DOS load segment registers and make far
// transfers about four times as often as DOS/32A's, and every one of those is slow here. Measured on the Tab5 with
// two 3D games: 25% more frames a second in one's demo, the other's time demo 8.6% faster.
//
// How: a DOS/4GW program is an MZ program, DOS/4GW's loader, with the extender's other parts and the program's LE
// module behind it in the file. DOS loads only the loader and jumps to it. At that moment, before its first
// instruction, DOS/32A's image is put where the loader's is, relocated, CS:IP and SS:SP set from its header, and
// the program's own name is put in front of the PSP's command tail: DOS/32A then finds itself started as
// "DOS32A <program> <arguments>", opens the file, walks past DOS/4GW's parts and loads the LE module. The file on
// the disk is untouched.
//
// When: at a far transfer in real mode (how DOS starts a program) whose target has the loader's first bytes, with
// ES = DS = the PSP and the loader's own segment words where they belong. The fast path's far JMP, CALL, RETF and
// IRET look (D32_ARRIVE), and the translator's dispatcher where it has no block (translated far transfers end
// there: such a target is never translated, jit_translate). Not in virtual-8086 mode (a memory manager is loaded:
// the addresses would have to go through its page tables).
//
// Which: t386_d32_mode 1, every program with the loader; 0, none. The machine's ini file sets it (dos32a = 0|1
// under [pc]; 1 without the line), the serial command until the next start.
#include "t386_dos32a_exe.h"

int t386_d32_mode = 1;
uint32_t t386_d32_seen, t386_d32_swaps;   // loaders met at their start; of them swapped
char t386_d32_last[80] = "none yet";      // the last one met: its name and what was done

void t386_ram_written(uword addr, int len);

// A line of the machine's ini file, from the firmware's ini handler: 1, it was "dos32a" under [pc] and is taken;
// -1, it was, with a value that is neither 0 nor 1 (the setting stays as it was); 0, another line.
int t386_d32_ini(const char *section, const char *name, const char *value)
{
	if (strcmp(section, "pc") || strcmp(name, "dos32a")) return 0;
	if (value[0] < '0' || value[0] > '1' || value[1]) return -1;
	t386_d32_mode = value[0] - '0';
	return 1;
}

// The loader's first instructions, the same in the builds seen (DOS/4GW Professional's, in the programs tried):
//   mov di, <its data segment>  mov ss, di  add sp, <n>  mov si, <its code segment>  sub si, di  mov ax, si
//   mov cl, 4  shl ax, cl  dec ax  mov ss:[..], ax
static inline bool d32_maybe(const CPUI386 *cpu, uword eip)
{
	if (!t386_d32_mode || (cpu->cr0 & 1)) return false;
	const uword lin = cpu->seg[SEG_CS].base + (eip & 0xffff);
	if (lin >= 0xa0000 - 32) return false;
	const u8 *p = (const u8 *) cpu->phys_mem + lin;
	return p[0] == 0xbf && p[3] == 0x8e && p[4] == 0xd7 && p[5] == 0x81 && p[6] == 0xc4;
}

static u16 d32_w(const u8 *p) { return p[0] | p[1] << 8; }

static __attribute__((__noinline__, __cold__)) bool d32_swap(CPUI386 *cpu, uword eip)
{
	u8 *const m = (u8 *) cpu->phys_mem;
	const u8 *const x = t386_dos32a_exe;
	const u16 cs = cpu->seg[SEG_CS].sel, psp = cpu->seg[SEG_ES].sel;
	const u8 *p = m + ((uword) cs << 4) + (eip & 0xffff);
	static const u8 rest[] = { 0x2b, 0xf7, 0x8b, 0xc6, 0xb1, 0x04, 0xd3, 0xe0, 0x48, 0x36, 0xa3 };
	if (p[9] != 0xbe || memcmp(p + 12, rest, sizeof(rest))) return false;
	const u16 load = d32_w(p + 1);   // (its data segment is the image's first: the segment DOS loaded it at)
	// the loader at its start: its code segment's word is CS, DOS's registers for a new program
	if (d32_w(p + 10) != cs || cs < load || cs - load > 0x1000 || load != (u16) (psp + 0x10) ||
	    cpu->seg[SEG_DS].sel != psp || (uword) (eip & 0xffff) > 0xfff0)
		return false;
	u8 *const P = m + ((uword) psp << 4);
	const u16 top = d32_w(P + 2), envseg = d32_w(P + 0x2c);
	if (P[0] != 0xcd || P[1] != 0x20 || !envseg || top > 0xa000 || top < load) return false;
	t386_d32_seen++;
	// the program's name: behind the environment's strings and a word
	const u8 *e = m + ((uword) envseg << 4);
	int k = 0;
	while (k < 0x7ff0 && (e[k] || e[k + 1])) k++;
	const char *name = (const char *) e + k + 4;
	const int nlen = strnlen(name, 80);
	const char *why = NULL;
	char base[12] = "";
	if (e[k] || e[k + 1] || d32_w(e + k + 2) < 1 || !nlen || nlen >= 80) why = "no name";
	else {   // (its file name without the path and extension, for the serial command's report)
		const char *b = name + nlen;
		while (b > name && b[-1] != '\\' && b[-1] != '/' && b[-1] != ':') b--;
		for (int i = 0; i < 11 && b[i] && b[i] != '.'; i++) base[i] = b[i] >= 'a' && b[i] <= 'z' ? b[i] - 32 : b[i];
	}
	// room: for DOS/32A's image and stack, and what it takes below 640 KB before the program's own (it reports too
	// little itself, but then the program does not run at all: 128 KB asked for here)
	const u16 hdr = d32_w(x + 8) * 16, nrel = d32_w(x + 6), minp = d32_w(x + 10);
	const uword img = sizeof(t386_dos32a_exe) - hdr;
	const int tail = P[0x80];
	// (a tail may begin without a blank, "PROG/X": one goes between the name and it. A name with a blank in it
	// would be read as two words: left)
	const int sep = tail > 0 && tail <= 126 && P[0x81] != ' ' && P[0x81] != '\t';
	if (!why && memchr(name, ' ', nlen)) why = "a blank in its name";
	if (!why && (uword) (top - load) < (img + 15) / 16 + minp + 0x2000) why = "too little memory";
	if (!why && (tail > 126 || tail + 1 + nlen + sep > 126)) why = "command line too long";
	if (why) {
		snprintf(t386_d32_last, sizeof(t386_d32_last), "%s: left (%s)", base[0] ? base : "?", why);
		return false;
	}
	char nm[80];
	memcpy(nm, name, nlen);   // (the environment may lie in the image's way)
	// the command tail: " <name><tail>"
	memmove(P + 0x82 + nlen + sep, P + 0x81, tail);
	P[0x81] = ' ';
	memcpy(P + 0x82, nm, nlen);
	if (sep) P[0x82 + nlen] = ' ';
	P[0x80] = tail + 1 + nlen + sep;
	P[0x81 + P[0x80]] = 0x0d;
	// the image, its segment words moved to where it is
	u8 *const at = m + ((uword) load << 4);
	memcpy(at, x + hdr, img);
	const u8 *r = x + d32_w(x + 0x18);
	for (int i = 0; i < nrel; i++, r += 4) {
		u8 *w = at + ((uword) d32_w(r + 2) << 4) + d32_w(r);
		const u16 v = d32_w(w) + load;
		w[0] = v, w[1] = v >> 8;
	}
	t386_ram_written((uword) load << 4, img);
	const u16 ncs = load + d32_w(x + 0x16), nss = load + d32_w(x + 0x0e);
	cpu->seg[SEG_CS].sel = ncs;
	cpu->seg[SEG_CS].base = (uword) ncs << 4;
	cpu->seg[SEG_SS].sel = nss;
	cpu->seg[SEG_SS].base = (uword) nss << 4;
	cpu->gprx[4].r32 = d32_w(x + 0x10);
	cpu->next_ip = d32_w(x + 0x14);
	t386_d32_swaps++;
	snprintf(t386_d32_last, sizeof(t386_d32_last), "%s: started under DOS/32A", base);
	return true;
}
