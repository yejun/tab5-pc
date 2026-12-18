/*
 * QEMU Cirrus CLGD 54xx VGA Emulator.
 *
 * Copyright (c) 2004 Fabrice Bellard
 * Copyright (c) 2004 Makoto Suzuki (suzu)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
 * THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
 * THE SOFTWARE.
 */
/* Ported from QEMU's hw/display/cirrus_vga.c, whose notice is above; the changes and the rest of this file are
   under the same licence. */
// A Cirrus Logic GD5446 (PCI 1013:00B8), ini [pc] vga = cirrus: tiny386's VGA with the Cirrus extensions, ported
// from QEMU's hw/display/cirrus_vga.c (MIT licence: copyright 2004 Fabrice Bellard and Makoto Suzuki; the raster
// operations unchanged in t386_cirrus_rop.h and t386_cirrus_rop2.h). What it gives: systems with a driver for it
// draw with the card's blitter (fills, text, patterns) and show the mouse pointer as the card's hardware cursor,
// where with tiny386's own card (a VBE frame buffer) everything is drawn with the CPU and the pointer in software
// around every drawing call.
//
// Included at the end of t386_vga_ext.h (vga.c's internals in reach). The standard VGA stays vga.c's: registers
// SR0-4 and GR0-8 live in its arrays, and its video memory (vga_ram) is the card's, planar in the VGA's modes and
// packed in the Cirrus ones (SR07 bit 0), as in QEMU. The rest is here:
// - the extension registers (SR05-1F, GR09-39, CR19-27), the hidden DAC register and palette (the cursor's colours);
// - the A0000 window in the Cirrus modes: two banks (GR09/0A, 4 or 16 KB steps), the blitter's registers at B8000
//   (SR17 bit 2) and the blitter's data;
// - BAR 0 (32 MB): video memory (aliased over 16 MB) and, at 16 MB, the blitter's data; BAR 1 (4 KB): the
//   registers memory-mapped (ports 3C0-3DF and the blitter's);
// - the blitter: video to video, CPU to video (the data written to the window or BAR 0), fills, colour expansion,
//   patterns, transparency, the 16 raster operations; done at once when started (QEMU's way);
// - the hardware cursor (32 x 32 or 64 x 64, the last 16 KB of video memory), drawn by the native renderer over the
//   picture (t386_vga_ext.h, nat_linear).
// BAR 0's video memory is mapped straight to the fast path's TLB (t386_vga_fw.h: t386_lfb_*) while plain bytes are
// all it takes; while the blitter waits for data from the CPU its writes come here instead (t386_lfb_wblock), and
// in the modes that change what a byte written means (GR0B's address shift, write modes 4 and 5) all of BAR 0 does.
#include <stdint.h>
#include <stdbool.h>

#ifndef glue
#define xglue(x, y) x##y
#define glue(x, y) xglue(x, y)
#endif

#define CIRRUS_ID_CLGD5446 (0x2E << 2)

// sequencer 0x07
#define CIRRUS_SR7_BPP_VGA 0x00
#define CIRRUS_SR7_BPP_SVGA 0x01
#define CIRRUS_SR7_BPP_MASK 0x0e
#define CIRRUS_SR7_BPP_8 0x00
#define CIRRUS_SR7_BPP_16_DOUBLEVCLK 0x02
#define CIRRUS_SR7_BPP_24 0x04
#define CIRRUS_SR7_BPP_16 0x06
#define CIRRUS_SR7_BPP_32 0x08
// sequencer 0x12
#define CIRRUS_CURSOR_SHOW 0x01
#define CIRRUS_CURSOR_HIDDENPEL 0x02
#define CIRRUS_CURSOR_LARGE 0x04   // 64x64 if set, 32x32 if clear
// control 0x30
#define CIRRUS_BLTMODE_BACKWARDS 0x01
#define CIRRUS_BLTMODE_MEMSYSDEST 0x02
#define CIRRUS_BLTMODE_MEMSYSSRC 0x04
#define CIRRUS_BLTMODE_TRANSPARENTCOMP 0x08
#define CIRRUS_BLTMODE_PATTERNCOPY 0x40
#define CIRRUS_BLTMODE_COLOREXPAND 0x80
#define CIRRUS_BLTMODE_PIXELWIDTHMASK 0x30
#define CIRRUS_BLTMODE_PIXELWIDTH8 0x00
#define CIRRUS_BLTMODE_PIXELWIDTH16 0x10
#define CIRRUS_BLTMODE_PIXELWIDTH24 0x20
#define CIRRUS_BLTMODE_PIXELWIDTH32 0x30
// control 0x31
#define CIRRUS_BLT_BUSY 0x01
#define CIRRUS_BLT_START 0x02
#define CIRRUS_BLT_RESET 0x04
#define CIRRUS_BLT_FIFOUSED 0x10
#define CIRRUS_BLT_AUTOSTART 0x80
// control 0x32
#define CIRRUS_ROP_0 0x00
#define CIRRUS_ROP_SRC_AND_DST 0x05
#define CIRRUS_ROP_NOP 0x06
#define CIRRUS_ROP_SRC_AND_NOTDST 0x09
#define CIRRUS_ROP_NOTDST 0x0b
#define CIRRUS_ROP_SRC 0x0d
#define CIRRUS_ROP_1 0x0e
#define CIRRUS_ROP_NOTSRC_AND_DST 0x50
#define CIRRUS_ROP_SRC_XOR_DST 0x59
#define CIRRUS_ROP_SRC_OR_DST 0x6d
#define CIRRUS_ROP_NOTSRC_OR_NOTDST 0x90
#define CIRRUS_ROP_SRC_NOTXOR_DST 0x95
#define CIRRUS_ROP_SRC_OR_NOTDST 0xad
#define CIRRUS_ROP_NOTSRC 0xd0
#define CIRRUS_ROP_NOTSRC_OR_DST 0xd6
#define CIRRUS_ROP_NOTSRC_AND_NOTDST 0xda
#define CIRRUS_ROP_NOP_INDEX 2
// control 0x33
#define CIRRUS_BLTMODEEXT_SOLIDFILL 0x04
#define CIRRUS_BLTMODEEXT_COLOREXPINV 0x02
#define CIRRUS_BLTMODEEXT_DWORDGRANULARITY 0x01
// memory-mapped I/O
#define CIRRUS_MMIO_BLTBGCOLOR 0x00
#define CIRRUS_MMIO_BLTFGCOLOR 0x04
#define CIRRUS_MMIO_BLTWIDTH 0x08
#define CIRRUS_MMIO_BLTHEIGHT 0x0a
#define CIRRUS_MMIO_BLTDESTPITCH 0x0c
#define CIRRUS_MMIO_BLTSRCPITCH 0x0e
#define CIRRUS_MMIO_BLTDESTADDR 0x10
#define CIRRUS_MMIO_BLTSRCADDR 0x14
#define CIRRUS_MMIO_BLTWRITEMASK 0x17
#define CIRRUS_MMIO_BLTMODE 0x18
#define CIRRUS_MMIO_BLTROP 0x1a
#define CIRRUS_MMIO_BLTMODEEXT 0x1b
#define CIRRUS_MMIO_BLTTRANSPARENTCOLOR 0x1c
#define CIRRUS_MMIO_BLTTRANSPARENTCOLORMASK 0x20
#define CIRRUS_MMIO_BLTSTATUS 0x40

struct CirrusVGAState;
typedef struct CirrusVGAState CirrusVGAState;
typedef void (*cirrus_bitblt_rop_t)(CirrusVGAState* s, uint32_t dstaddr, uint32_t srcaddr, int dstpitch, int srcpitch,
                                    int bltwidth, int bltheight);
typedef void (*cirrus_fill_t)(CirrusVGAState* s, uint32_t dstaddr, int dst_pitch, int width, int height);

#define CIRRUS_BLTBUFSIZE (2048 * 4)   // one line width
struct CirrusVGAState {
    struct {
        uint8_t* vram_ptr;   // vga.c's vga_ram
        uint32_t vram_size;
        uint8_t sr[256];     // the sequencer's registers (0-4: vga.c's, mirrored)
        uint8_t gr[256];     // the graphics controller's (0-8: vga.c's, mirrored; 5 unmasked: write modes 4, 5)
    } vga;
    VGAState* s;
    uint8_t sr_index, gr_index;   // (vga.c's keep 3 and 4 bits)
    uint32_t cirrus_addr_mask, linear_mmio_mask, real_vram_size;
    uint8_t cirrus_shadow_gr0, cirrus_shadow_gr1;
    uint8_t cirrus_hidden_dac_lockindex, cirrus_hidden_dac_data;
    uint32_t cirrus_bank_base[2], cirrus_bank_limit[2];
    uint8_t cirrus_hidden_palette[48];
    int cirrus_blt_pixelwidth, cirrus_blt_width, cirrus_blt_height, cirrus_blt_dstpitch, cirrus_blt_srcpitch;
    uint32_t cirrus_blt_fgcol, cirrus_blt_bgcol, cirrus_blt_dstaddr, cirrus_blt_srcaddr;
    uint8_t cirrus_blt_mode, cirrus_blt_modeext;
    cirrus_bitblt_rop_t cirrus_rop;
    uint8_t cirrus_bltbuf[CIRRUS_BLTBUFSIZE];
    uint8_t *cirrus_srcptr, *cirrus_srcptr_end;
    int32_t cirrus_srccounter;
    int hw_cursor_x, hw_cursor_y;
    uint32_t bar0, bar1;   // BARs' addresses (0: off)
    uint32_t blits;        // blits started (serial "S")
};

// The card (NULL: tiny386's own VGA); asked for by the ini before the PC is made (t386_cirrus_wanted)
CirrusVGAState* t386_cl;
int t386_cirrus_wanted;
// [pc] vga = cirrus | std (tiny386's own, as without the line): 0, or -1 for another value (tab5_386.ino's ini
// handler; before pc_new)
int t386_cirrus_ini(const char* section, const char* name, const char* value) {
    if (strcmp(section, "pc") || strcmp(name, "vga")) return 0;
    if (!strcmp(value, "cirrus")) t386_cirrus_wanted = 1;
    else if (!strcmp(value, "std")) t386_cirrus_wanted = 0;
    else return -1;
    return 0;
}
// While the blitter waits for the CPU's data, BAR 0's video memory takes no writes through the fast path's TLB
// (t386_fast.h, ftlb_miss): they come to t386_cirrus_iomem_write as the blitter's data.
int t386_lfb_wblock;
void t386_lfb_block_writes(void);   // (t386_fast.h: the write entries the TLB has for it dropped)
void t386_tlb_forget(void);

static uint8_t rop_to_index[256];
static void cirrus_bitblt_reset(CirrusVGAState* s);
static void cirrus_update_memory_access(CirrusVGAState* s);

/* raster operations (QEMU's) */

static bool blit_region_is_unsafe(struct CirrusVGAState* s, int32_t pitch, int32_t addr) {
    if (!pitch) return true;
    if (pitch < 0) {
        int64_t min = addr + ((int64_t)s->cirrus_blt_height - 1) * pitch - s->cirrus_blt_width;
        if (min < -1 || addr >= (int32_t)s->vga.vram_size) return true;
    } else {
        int64_t max = addr + ((int64_t)s->cirrus_blt_height - 1) * pitch + s->cirrus_blt_width;
        if (max > s->vga.vram_size) return true;
    }
    return false;
}

static bool blit_is_unsafe(struct CirrusVGAState* s, bool dst_only) {
    if (s->cirrus_blt_width > CIRRUS_BLTBUFSIZE) return true;
    if (blit_region_is_unsafe(s, s->cirrus_blt_dstpitch, s->cirrus_blt_dstaddr)) return true;
    if (dst_only) return false;
    return blit_region_is_unsafe(s, s->cirrus_blt_srcpitch, s->cirrus_blt_srcaddr);
}

static void cirrus_bitblt_rop_nop(CirrusVGAState* s, uint32_t dstaddr, uint32_t srcaddr, int dstpitch, int srcpitch,
                                  int bltwidth, int bltheight) {}
static void cirrus_bitblt_fill_nop(CirrusVGAState* s, uint32_t dstaddr, int dstpitch, int bltwidth, int bltheight) {}

static inline uint8_t cirrus_src(CirrusVGAState* s, uint32_t srcaddr) {
    if (s->cirrus_srccounter) return s->cirrus_bltbuf[srcaddr & (CIRRUS_BLTBUFSIZE - 1)];   // CPU to video
    return s->vga.vram_ptr[srcaddr & s->cirrus_addr_mask];                                 // video to video
}
static inline uint16_t cirrus_src16(CirrusVGAState* s, uint32_t srcaddr) {
    uint16_t v;
    if (s->cirrus_srccounter) memcpy(&v, &s->cirrus_bltbuf[srcaddr & (CIRRUS_BLTBUFSIZE - 1) & ~1], 2);
    else memcpy(&v, &s->vga.vram_ptr[srcaddr & s->cirrus_addr_mask & ~1], 2);
    return v;
}
static inline uint32_t cirrus_src32(CirrusVGAState* s, uint32_t srcaddr) {
    uint32_t v;
    if (s->cirrus_srccounter) memcpy(&v, &s->cirrus_bltbuf[srcaddr & (CIRRUS_BLTBUFSIZE - 1) & ~3], 4);
    else memcpy(&v, &s->vga.vram_ptr[srcaddr & s->cirrus_addr_mask & ~3], 4);
    return v;
}

#define ROP_NAME 0
#define ROP_FN(d, s) 0
#include "t386_cirrus_rop.h"
#define ROP_NAME src_and_dst
#define ROP_FN(d, s) (s) & (d)
#include "t386_cirrus_rop.h"
#define ROP_NAME src_and_notdst
#define ROP_FN(d, s) (s) & (~(d))
#include "t386_cirrus_rop.h"
#define ROP_NAME notdst
#define ROP_FN(d, s) ~(d)
#include "t386_cirrus_rop.h"
#define ROP_NAME src
#define ROP_FN(d, s) s
#include "t386_cirrus_rop.h"
#define ROP_NAME 1
#define ROP_FN(d, s) ~0
#include "t386_cirrus_rop.h"
#define ROP_NAME notsrc_and_dst
#define ROP_FN(d, s) (~(s)) & (d)
#include "t386_cirrus_rop.h"
#define ROP_NAME src_xor_dst
#define ROP_FN(d, s) (s) ^ (d)
#include "t386_cirrus_rop.h"
#define ROP_NAME src_or_dst
#define ROP_FN(d, s) (s) | (d)
#include "t386_cirrus_rop.h"
#define ROP_NAME notsrc_or_notdst
#define ROP_FN(d, s) (~(s)) | (~(d))
#include "t386_cirrus_rop.h"
#define ROP_NAME src_notxor_dst
#define ROP_FN(d, s) ~((s) ^ (d))
#include "t386_cirrus_rop.h"
#define ROP_NAME src_or_notdst
#define ROP_FN(d, s) (s) | (~(d))
#include "t386_cirrus_rop.h"
#define ROP_NAME notsrc
#define ROP_FN(d, s) (~(s))
#include "t386_cirrus_rop.h"
#define ROP_NAME notsrc_or_dst
#define ROP_FN(d, s) (~(s)) | (d)
#include "t386_cirrus_rop.h"
#define ROP_NAME notsrc_and_notdst
#define ROP_FN(d, s) (~(s)) & (~(d))
#include "t386_cirrus_rop.h"

#define ROPS(p) \
    { p##0, p##src_and_dst, cirrus_bitblt_rop_nop, p##src_and_notdst, p##notdst, p##src, p##1, p##notsrc_and_dst, p##src_xor_dst, \
      p##src_or_dst, p##notsrc_or_notdst, p##src_notxor_dst, p##src_or_notdst, p##notsrc, p##notsrc_or_dst, \
      p##notsrc_and_notdst }
static const cirrus_bitblt_rop_t cirrus_fwd_rop[16] = ROPS(cirrus_bitblt_rop_fwd_);
static const cirrus_bitblt_rop_t cirrus_bkwd_rop[16] = ROPS(cirrus_bitblt_rop_bkwd_);
#undef ROPS

// The plain forward copy (ROP SRCCOPY, cirrus_fwd_rop[5]) a row at a time: QEMU's loop takes each byte through
// cirrus_src and two address masks, 14% of core 1 in a game that copies its frames to the screen with the
// blitter. Same result as that loop: a row that wraps at the end of video memory or of cirrus_bltbuf, or whose
// destination starts inside its source (a byte loop then repeats bytes, memmove would not), goes byte by byte.
// Serial "cirrus fastcopy 0|1".
int t386_cirrus_fastcopy = 1;
static uint32_t cirrus_fast_rows;   // (rows copied with memmove: "S")
static void cirrus_bitblt_copy_fwd(CirrusVGAState* s, uint32_t dstaddr, uint32_t srcaddr, int dstpitch, int srcpitch,
                                   int bltwidth, int bltheight) {
    if (bltheight > 1 && (dstpitch < bltwidth || srcpitch < bltwidth)) return;   // (as cirrus_bitblt_rop_fwd_src)
    const uint32_t m = s->cirrus_addr_mask;
    uint8_t* const vram = s->vga.vram_ptr;
    const bool cpu = s->cirrus_srccounter != 0;   // CPU to video: the source is cirrus_bltbuf (as cirrus_src)
    const uint32_t smask = cpu ? CIRRUS_BLTBUFSIZE - 1 : m;
    const uint8_t* const sbase = cpu ? s->cirrus_bltbuf : vram;
    const uint32_t w = bltwidth;
    for (int y = 0; y < bltheight; y++) {
        const uint32_t d = dstaddr & m, sa = srcaddr & smask;
        if (d + w <= m + 1 && sa + w <= smask + 1 && (cpu || d <= sa || d >= sa + w)) {
            memmove(vram + d, sbase + sa, w);
            cirrus_fast_rows++;
        } else {
            for (uint32_t x = 0; x < w; x++) vram[(dstaddr + x) & m] = cirrus_src(s, srcaddr + x);
        }
        dstaddr += dstpitch;
        srcaddr += srcpitch;
    }
}

#define TRANSP_ROP(name) { name##_8, name##_16 }
#define TRANSP_NOP(func) { func, func }
#define TRANSP_ROPS(p) \
    { TRANSP_ROP(p##0), TRANSP_ROP(p##src_and_dst), TRANSP_NOP(cirrus_bitblt_rop_nop), \
      TRANSP_ROP(p##src_and_notdst), TRANSP_ROP(p##notdst), TRANSP_ROP(p##src), TRANSP_ROP(p##1), \
      TRANSP_ROP(p##notsrc_and_dst), TRANSP_ROP(p##src_xor_dst), TRANSP_ROP(p##src_or_dst), \
      TRANSP_ROP(p##notsrc_or_notdst), TRANSP_ROP(p##src_notxor_dst), TRANSP_ROP(p##src_or_notdst), \
      TRANSP_ROP(p##notsrc), TRANSP_ROP(p##notsrc_or_dst), TRANSP_ROP(p##notsrc_and_notdst) }
static const cirrus_bitblt_rop_t cirrus_fwd_transp_rop[16][2] = TRANSP_ROPS(cirrus_bitblt_rop_fwd_transp_);
static const cirrus_bitblt_rop_t cirrus_bkwd_transp_rop[16][2] = TRANSP_ROPS(cirrus_bitblt_rop_bkwd_transp_);

#define ROP2(name) { name##_8, name##_16, name##_24, name##_32 }
#define ROP_NOP2(func) { func, func, func, func }
#define ROP2S(p, nop) \
    { ROP2(p##0), ROP2(p##src_and_dst), ROP_NOP2(nop), ROP2(p##src_and_notdst), ROP2(p##notdst), ROP2(p##src), \
      ROP2(p##1), ROP2(p##notsrc_and_dst), ROP2(p##src_xor_dst), ROP2(p##src_or_dst), ROP2(p##notsrc_or_notdst), \
      ROP2(p##src_notxor_dst), ROP2(p##src_or_notdst), ROP2(p##notsrc), ROP2(p##notsrc_or_dst), \
      ROP2(p##notsrc_and_notdst) }
static const cirrus_bitblt_rop_t cirrus_patternfill[16][4] = ROP2S(cirrus_patternfill_, cirrus_bitblt_rop_nop);
static const cirrus_bitblt_rop_t cirrus_colorexpand_transp[16][4] =
    ROP2S(cirrus_colorexpand_transp_, cirrus_bitblt_rop_nop);
static const cirrus_bitblt_rop_t cirrus_colorexpand[16][4] = ROP2S(cirrus_colorexpand_, cirrus_bitblt_rop_nop);
static const cirrus_bitblt_rop_t cirrus_colorexpand_pattern_transp[16][4] =
    ROP2S(cirrus_colorexpand_pattern_transp_, cirrus_bitblt_rop_nop);
static const cirrus_bitblt_rop_t cirrus_colorexpand_pattern[16][4] =
    ROP2S(cirrus_colorexpand_pattern_, cirrus_bitblt_rop_nop);
static const cirrus_fill_t cirrus_fill[16][4] = ROP2S(cirrus_fill_, cirrus_bitblt_fill_nop);

static inline void cirrus_bitblt_fgcol(CirrusVGAState* s) {
    switch (s->cirrus_blt_pixelwidth) {
    case 1: s->cirrus_blt_fgcol = s->cirrus_shadow_gr1; break;
    case 2: s->cirrus_blt_fgcol = s->cirrus_shadow_gr1 | (s->vga.gr[0x11] << 8); break;
    case 3: s->cirrus_blt_fgcol = s->cirrus_shadow_gr1 | (s->vga.gr[0x11] << 8) | (s->vga.gr[0x13] << 16); break;
    default:
        s->cirrus_blt_fgcol = s->cirrus_shadow_gr1 | (s->vga.gr[0x11] << 8) | (s->vga.gr[0x13] << 16) |
                              ((uint32_t)s->vga.gr[0x15] << 24);
        break;
    }
}

static inline void cirrus_bitblt_bgcol(CirrusVGAState* s) {
    switch (s->cirrus_blt_pixelwidth) {
    case 1: s->cirrus_blt_bgcol = s->cirrus_shadow_gr0; break;
    case 2: s->cirrus_blt_bgcol = s->cirrus_shadow_gr0 | (s->vga.gr[0x10] << 8); break;
    case 3: s->cirrus_blt_bgcol = s->cirrus_shadow_gr0 | (s->vga.gr[0x10] << 8) | (s->vga.gr[0x12] << 16); break;
    default:
        s->cirrus_blt_bgcol = s->cirrus_shadow_gr0 | (s->vga.gr[0x10] << 8) | (s->vga.gr[0x12] << 16) |
                              ((uint32_t)s->vga.gr[0x14] << 24);
        break;
    }
}

// The lines a blit wrote, marked for the native renderer (QEMU: dirty memory)
static void cirrus_invalidate_region(CirrusVGAState* s, int off_begin, int off_pitch, int bytesperline, int lines) {
    if (off_pitch < 0) off_begin -= bytesperline - 1;
    int64_t first = off_begin, last = off_begin + (int64_t)off_pitch * (lines - 1);
    if (first > last) {
        const int64_t t = first;
        first = last;
        last = t;
    }
    last += bytesperline;
    if (first < 0 || last > (int64_t)s->real_vram_size) t386_vram_mark(0, s->real_vram_size);   // (wrapping)
    else t386_vram_mark((uint32_t)first, (uint32_t)(last - first));
}

static int cirrus_get_bpp16_depth(CirrusVGAState* s) {
    return (s->cirrus_hidden_dac_data & 0xf) == 1 ? 16 : 15;   // XGA HiColor, else Sierra
}

// Bits a pixel of a Cirrus mode, 0 in the VGA's
static int cirrus_get_bpp(CirrusVGAState* s) {
    if (!(s->vga.sr[0x07] & 0x01)) return 0;
    switch (s->vga.sr[0x07] & CIRRUS_SR7_BPP_MASK) {
    case CIRRUS_SR7_BPP_16_DOUBLEVCLK:
    case CIRRUS_SR7_BPP_16: return cirrus_get_bpp16_depth(s);
    case CIRRUS_SR7_BPP_24: return 24;
    case CIRRUS_SR7_BPP_32: return 32;
    default: return 8;
    }
}

static int cirrus_bitblt_common_patterncopy(CirrusVGAState* s) {
    uint32_t patternsize;
    const bool videosrc = !s->cirrus_srccounter;
    if (videosrc) {
        switch (cirrus_get_bpp(s)) {
        case 8: patternsize = 64; break;
        case 15:
        case 16: patternsize = 128; break;
        default: patternsize = 256; break;
        }
        s->cirrus_blt_srcaddr &= ~(patternsize - 1);
        if (s->cirrus_blt_srcaddr + patternsize > s->vga.vram_size) return 0;
    }
    if (blit_is_unsafe(s, true)) return 0;
    (*s->cirrus_rop)(s, s->cirrus_blt_dstaddr, videosrc ? s->cirrus_blt_srcaddr : 0, s->cirrus_blt_dstpitch, 0,
                     s->cirrus_blt_width, s->cirrus_blt_height);
    cirrus_invalidate_region(s, s->cirrus_blt_dstaddr, s->cirrus_blt_dstpitch, s->cirrus_blt_width,
                             s->cirrus_blt_height);
    return 1;
}

static int cirrus_bitblt_solidfill(CirrusVGAState* s, int blt_rop) {
    if (blit_is_unsafe(s, true)) return 0;
    const cirrus_fill_t rop_func = cirrus_fill[rop_to_index[blt_rop]][s->cirrus_blt_pixelwidth - 1];
    rop_func(s, s->cirrus_blt_dstaddr, s->cirrus_blt_dstpitch, s->cirrus_blt_width, s->cirrus_blt_height);
    cirrus_invalidate_region(s, s->cirrus_blt_dstaddr, s->cirrus_blt_dstpitch, s->cirrus_blt_width,
                             s->cirrus_blt_height);
    cirrus_bitblt_reset(s);
    return 1;
}

// The plain copy of a large region that is one piece of video memory (a game's whole frame onto the
// screen: 256 KB, 5% of core 1 by memmove) in the background, by the platform's DMA: t386_cl_dma_start starts it (or
// says no), t386_cl_dma_done says it has ended, t386_cl_dma_end then drops the CPU's cache lines of the destination.
// Until it has ended the blitter stays busy (GR31), as a card's does: the guest's driver waits for that before it
// reads the destination, writes the source or starts the next blit (a read of GR31 looks; a blit started or reset,
// or video memory reached through the card, waits for the end; the PC's loop looks after every step,
// t386_cirrus_dma_poll). The other blitter registers take writes meanwhile, and GR31 too when it neither starts nor
// resets (one system's driver turns auto start on right after each start: waiting there waited for every copy). The destination's rows are marked
// changed for the picture at the end. The guest's own
// reads and writes of video memory through its TLB entries don't wait: a driver that doesn't wait for the blitter
// would see the copy unfinished, as on a card. Serial "cirrus dma 0|1".
int t386_cirrus_dma = 1;
uint32_t t386_cl_dma_why[7];   // copies by what was done: 0 in the background, 1 too small, 2 not one piece,
                               // 3 not aligned, 4 wraps or overlaps, 5 switched off, 6 the DMA said no ("cirrus")
uint32_t t386_cl_dma_kb, t386_cl_dma_waits, t386_cl_dma_open;   // (waited for its end; polls that found it running)
uint32_t t386_cl_dma_wait_by[6];   // waits by what came: 0 GR31 written, 1 a blit started (auto start), 2 the A0000
                                   // window, 3 BAR 0 or 1 written, 4 read, 5 a string written ("cirrus")
__attribute__((weak)) bool t386_cl_dma_start(void* dst, const void* src, size_t n) { (void)dst, (void)src, (void)n; return false; }
__attribute__((weak)) int t386_cl_dma_done(void) { return 1; }
__attribute__((weak)) void t386_cl_dma_end(void* dst, size_t n) { (void)dst, (void)n; }
__attribute__((weak)) uint32_t t386_cl_dma_align(void) { return 128; }
#define CL_DMA_MIN (16u << 10)
static struct { bool on; uint32_t dst, w, h; } cl_dma;
static bool cl_dma_try(CirrusVGAState* s) {
    const uint32_t w = s->cirrus_blt_width, h = s->cirrus_blt_height, m = s->cirrus_addr_mask;
    const uint32_t d = s->cirrus_blt_dstaddr, sa = s->cirrus_blt_srcaddr, n = w * h, a = t386_cl_dma_align() - 1;
    int why;
    if (!t386_cirrus_dma) why = 5;
    else if (h > 1 && (s->cirrus_blt_dstpitch != (int)w || s->cirrus_blt_srcpitch != (int)w)) why = 2;
    else if (n < CL_DMA_MIN) why = 1;
    else if (((d | sa | n) & a) || ((uintptr_t)s->vga.vram_ptr & a)) why = 3;
    else if (d + n > m + 1 || sa + n > m + 1 || (d < sa + n && sa < d + n)) why = 4;
    else why = t386_cl_dma_start(s->vga.vram_ptr + d, s->vga.vram_ptr + sa, n) ? 0 : 6;
    t386_cl_dma_why[why]++;
    if (why) return false;
    cl_dma.on = true, cl_dma.dst = d, cl_dma.w = w, cl_dma.h = h;
    t386_cl_dma_kb += n >> 10;
    return true;
}
// The background copy's end, if it has ended (or waited for: wait); the blitter idle then. On core 1, the PC's.
void t386_cirrus_dma_poll(int wait) {   // (wait: 1 + what came, t386_cl_dma_wait_by)
    if (!cl_dma.on) return;
    if (wait) t386_cl_dma_wait_by[wait - 1]++;
    if (!t386_cl_dma_done()) {
        if (!wait) {
            t386_cl_dma_open++;
            return;
        }
        t386_cl_dma_waits++;
        while (!t386_cl_dma_done()) {}
    }
    CirrusVGAState* s = t386_cl;
    t386_cl_dma_end(s->vga.vram_ptr + cl_dma.dst, cl_dma.w * cl_dma.h);
    cl_dma.on = false;
    cirrus_invalidate_region(s, cl_dma.dst, cl_dma.w, cl_dma.w, cl_dma.h);
    cirrus_bitblt_reset(s);
}
#define CL_DMA_WAIT(by) do { if (cl_dma.on) t386_cirrus_dma_poll((by) + 1); } while (0)

static int cirrus_bitblt_videotovideo_copy(CirrusVGAState* s) {
    if (blit_is_unsafe(s, false)) return 0;
    if (s->cirrus_rop == cirrus_bitblt_copy_fwd && cl_dma_try(s)) return 2;   // (in the background: still busy)
    (*s->cirrus_rop)(s, s->cirrus_blt_dstaddr, s->cirrus_blt_srcaddr, s->cirrus_blt_dstpitch, s->cirrus_blt_srcpitch,
                     s->cirrus_blt_width, s->cirrus_blt_height);
    cirrus_invalidate_region(s, s->cirrus_blt_dstaddr, s->cirrus_blt_dstpitch, s->cirrus_blt_width,
                             s->cirrus_blt_height);
    return 1;
}

// CPU to video: a line's data has come (to cirrus_bltbuf)
static void cirrus_bitblt_cputovideo_next(CirrusVGAState* s) {
    if (s->cirrus_srccounter <= 0) return;
    if (s->cirrus_blt_mode & CIRRUS_BLTMODE_PATTERNCOPY) {
        cirrus_bitblt_common_patterncopy(s);
        s->cirrus_srccounter = 0;
        cirrus_bitblt_reset(s);
        return;
    }
    do {   // at least one scan line
        (*s->cirrus_rop)(s, s->cirrus_blt_dstaddr, 0, 0, 0, s->cirrus_blt_width, 1);
        cirrus_invalidate_region(s, s->cirrus_blt_dstaddr, 0, s->cirrus_blt_width, 1);
        s->cirrus_blt_dstaddr += s->cirrus_blt_dstpitch;
        s->cirrus_srccounter -= s->cirrus_blt_srcpitch;
        if (s->cirrus_srccounter <= 0) {
            s->cirrus_srccounter = 0;
            cirrus_bitblt_reset(s);
            return;
        }
        // more bytes than needed can be transferred because of word alignment: kept for the next line
        uint8_t* end_ptr = s->cirrus_bltbuf + s->cirrus_blt_srcpitch;
        int copy_count = s->cirrus_srcptr_end - end_ptr;
        if (copy_count > CIRRUS_BLTBUFSIZE) copy_count = CIRRUS_BLTBUFSIZE;
        memmove(s->cirrus_bltbuf, end_ptr, copy_count);
        s->cirrus_srcptr = s->cirrus_bltbuf + copy_count;
        s->cirrus_srcptr_end = s->cirrus_bltbuf + s->cirrus_blt_srcpitch;
    } while (s->cirrus_srcptr >= s->cirrus_srcptr_end);
}

static void cirrus_bitblt_reset(CirrusVGAState* s) {
    s->vga.gr[0x31] &= ~(CIRRUS_BLT_START | CIRRUS_BLT_BUSY | CIRRUS_BLT_FIFOUSED);
    const bool need_update = s->cirrus_srcptr != &s->cirrus_bltbuf[0] || s->cirrus_srcptr_end != &s->cirrus_bltbuf[0];
    s->cirrus_srcptr = &s->cirrus_bltbuf[0];
    s->cirrus_srcptr_end = &s->cirrus_bltbuf[0];
    s->cirrus_srccounter = 0;
    if (need_update) cirrus_update_memory_access(s);
}

static int cirrus_bitblt_cputovideo(CirrusVGAState* s) {
    if (blit_is_unsafe(s, true)) return 0;
    s->cirrus_blt_mode &= ~CIRRUS_BLTMODE_MEMSYSSRC;
    if (s->cirrus_blt_mode & CIRRUS_BLTMODE_PATTERNCOPY) {
        if (s->cirrus_blt_mode & CIRRUS_BLTMODE_COLOREXPAND) s->cirrus_blt_srcpitch = 8;
        else s->cirrus_blt_srcpitch = 8 * 8 * s->cirrus_blt_pixelwidth;   // (QEMU: XXX 24 bpp)
        s->cirrus_srccounter = s->cirrus_blt_srcpitch;
    } else {
        if (s->cirrus_blt_mode & CIRRUS_BLTMODE_COLOREXPAND) {
            const int w = s->cirrus_blt_width / s->cirrus_blt_pixelwidth;
            if (s->cirrus_blt_modeext & CIRRUS_BLTMODEEXT_DWORDGRANULARITY) s->cirrus_blt_srcpitch = (w + 31) >> 5;
            else s->cirrus_blt_srcpitch = (w + 7) >> 3;
        } else {
            s->cirrus_blt_srcpitch = (s->cirrus_blt_width + 3) & ~3;   // always align input size to 32 bits
        }
        s->cirrus_srccounter = s->cirrus_blt_srcpitch * s->cirrus_blt_height;
    }
    s->cirrus_srcptr = s->cirrus_bltbuf;
    s->cirrus_srcptr_end = s->cirrus_bltbuf + s->cirrus_blt_srcpitch;
    cirrus_update_memory_access(s);
    return 1;
}

static int cirrus_bitblt_videotovideo(CirrusVGAState* s) {
    const int ret = (s->cirrus_blt_mode & CIRRUS_BLTMODE_PATTERNCOPY) ? cirrus_bitblt_common_patterncopy(s)
                                                                       : cirrus_bitblt_videotovideo_copy(s);
    if (ret == 1) cirrus_bitblt_reset(s);
    return ret;
}

static void cirrus_bitblt_start(CirrusVGAState* s) {
    CL_DMA_WAIT(1);   // (auto start: GR2A written)
    s->blits++;
    s->vga.gr[0x31] |= CIRRUS_BLT_BUSY;
    s->cirrus_blt_width = (s->vga.gr[0x20] | (s->vga.gr[0x21] << 8)) + 1;
    s->cirrus_blt_height = (s->vga.gr[0x22] | (s->vga.gr[0x23] << 8)) + 1;
    s->cirrus_blt_dstpitch = (s->vga.gr[0x24] | (s->vga.gr[0x25] << 8));
    s->cirrus_blt_srcpitch = (s->vga.gr[0x26] | (s->vga.gr[0x27] << 8));
    s->cirrus_blt_dstaddr = (s->vga.gr[0x28] | (s->vga.gr[0x29] << 8) | (s->vga.gr[0x2a] << 16));
    s->cirrus_blt_srcaddr = (s->vga.gr[0x2c] | (s->vga.gr[0x2d] << 8) | (s->vga.gr[0x2e] << 16));
    s->cirrus_blt_mode = s->vga.gr[0x30];
    s->cirrus_blt_modeext = s->vga.gr[0x33];
    const uint8_t blt_rop = s->vga.gr[0x32];
    s->cirrus_blt_dstaddr &= s->cirrus_addr_mask;
    s->cirrus_blt_srcaddr &= s->cirrus_addr_mask;

    switch (s->cirrus_blt_mode & CIRRUS_BLTMODE_PIXELWIDTHMASK) {
    case CIRRUS_BLTMODE_PIXELWIDTH8: s->cirrus_blt_pixelwidth = 1; break;
    case CIRRUS_BLTMODE_PIXELWIDTH16: s->cirrus_blt_pixelwidth = 2; break;
    case CIRRUS_BLTMODE_PIXELWIDTH24: s->cirrus_blt_pixelwidth = 3; break;
    default: s->cirrus_blt_pixelwidth = 4; break;
    }
    s->cirrus_blt_mode &= ~CIRRUS_BLTMODE_PIXELWIDTHMASK;
    if ((s->cirrus_blt_mode & (CIRRUS_BLTMODE_MEMSYSSRC | CIRRUS_BLTMODE_MEMSYSDEST)) ==
        (CIRRUS_BLTMODE_MEMSYSSRC | CIRRUS_BLTMODE_MEMSYSDEST))
        goto bitblt_ignore;   // memory to memory

    if ((s->cirrus_blt_modeext & CIRRUS_BLTMODEEXT_SOLIDFILL) &&
        (s->cirrus_blt_mode & (CIRRUS_BLTMODE_MEMSYSDEST | CIRRUS_BLTMODE_TRANSPARENTCOMP |
                               CIRRUS_BLTMODE_PATTERNCOPY | CIRRUS_BLTMODE_COLOREXPAND)) ==
            (CIRRUS_BLTMODE_PATTERNCOPY | CIRRUS_BLTMODE_COLOREXPAND)) {
        cirrus_bitblt_fgcol(s);
        cirrus_bitblt_solidfill(s, blt_rop);
        return;
    }
    const int ri = rop_to_index[blt_rop], pw = s->cirrus_blt_pixelwidth - 1;
    if ((s->cirrus_blt_mode & (CIRRUS_BLTMODE_COLOREXPAND | CIRRUS_BLTMODE_PATTERNCOPY)) ==
        CIRRUS_BLTMODE_COLOREXPAND) {
        if (s->cirrus_blt_mode & CIRRUS_BLTMODE_TRANSPARENTCOMP) {
            if (s->cirrus_blt_modeext & CIRRUS_BLTMODEEXT_COLOREXPINV) cirrus_bitblt_bgcol(s);
            else cirrus_bitblt_fgcol(s);
            s->cirrus_rop = cirrus_colorexpand_transp[ri][pw];
        } else {
            cirrus_bitblt_fgcol(s);
            cirrus_bitblt_bgcol(s);
            s->cirrus_rop = cirrus_colorexpand[ri][pw];
        }
    } else if (s->cirrus_blt_mode & CIRRUS_BLTMODE_PATTERNCOPY) {
        if (s->cirrus_blt_mode & CIRRUS_BLTMODE_COLOREXPAND) {
            if (s->cirrus_blt_mode & CIRRUS_BLTMODE_TRANSPARENTCOMP) {
                if (s->cirrus_blt_modeext & CIRRUS_BLTMODEEXT_COLOREXPINV) cirrus_bitblt_bgcol(s);
                else cirrus_bitblt_fgcol(s);
                s->cirrus_rop = cirrus_colorexpand_pattern_transp[ri][pw];
            } else {
                cirrus_bitblt_fgcol(s);
                cirrus_bitblt_bgcol(s);
                s->cirrus_rop = cirrus_colorexpand_pattern[ri][pw];
            }
        } else {
            s->cirrus_rop = cirrus_patternfill[ri][pw];
        }
    } else {
        if (s->cirrus_blt_mode & CIRRUS_BLTMODE_TRANSPARENTCOMP) {
            if (s->cirrus_blt_pixelwidth > 2) goto bitblt_ignore;   // (8 or 16 bits a pixel only)
            if (s->cirrus_blt_mode & CIRRUS_BLTMODE_BACKWARDS) {
                s->cirrus_blt_dstpitch = -s->cirrus_blt_dstpitch;
                s->cirrus_blt_srcpitch = -s->cirrus_blt_srcpitch;
                s->cirrus_rop = cirrus_bkwd_transp_rop[ri][pw];
            } else {
                s->cirrus_rop = cirrus_fwd_transp_rop[ri][pw];
            }
        } else {
            if (s->cirrus_blt_mode & CIRRUS_BLTMODE_BACKWARDS) {
                s->cirrus_blt_dstpitch = -s->cirrus_blt_dstpitch;
                s->cirrus_blt_srcpitch = -s->cirrus_blt_srcpitch;
                s->cirrus_rop = cirrus_bkwd_rop[ri];
            } else {
                s->cirrus_rop = cirrus_fwd_rop[ri];
                if (s->cirrus_rop == cirrus_bitblt_rop_fwd_src && t386_cirrus_fastcopy) s->cirrus_rop = cirrus_bitblt_copy_fwd;
            }
        }
    }
    if (s->cirrus_blt_mode & CIRRUS_BLTMODE_MEMSYSSRC) {
        if (!cirrus_bitblt_cputovideo(s)) goto bitblt_ignore;
    } else if (s->cirrus_blt_mode & CIRRUS_BLTMODE_MEMSYSDEST) {
        goto bitblt_ignore;   // video to CPU: not done (nor in QEMU)
    } else {
        if (!cirrus_bitblt_videotovideo(s)) goto bitblt_ignore;
    }
    return;
bitblt_ignore:
    cirrus_bitblt_reset(s);
}

static void cirrus_write_bitblt(CirrusVGAState* s, unsigned reg_value) {
    const unsigned old_value = s->vga.gr[0x31];
    s->vga.gr[0x31] = reg_value;
    if ((old_value & CIRRUS_BLT_RESET) && !(reg_value & CIRRUS_BLT_RESET)) cirrus_bitblt_reset(s);
    else if (!(old_value & CIRRUS_BLT_START) && (reg_value & CIRRUS_BLT_START)) cirrus_bitblt_start(s);
}

/* banks */

static void cirrus_update_bank_ptr(CirrusVGAState* s, unsigned bank_index) {
    unsigned offset, limit;
    if (s->vga.gr[0x0b] & 0x01) offset = s->vga.gr[0x09 + bank_index];   // dual bank
    else offset = s->vga.gr[0x09];                                        // single bank
    if (s->vga.gr[0x0b] & 0x20) offset <<= 14;
    else offset <<= 12;
    limit = s->real_vram_size <= offset ? 0 : s->real_vram_size - offset;
    if (!(s->vga.gr[0x0b] & 0x01) && bank_index != 0) {
        if (limit > 0x8000) {
            offset += 0x8000;
            limit -= 0x8000;
        } else {
            limit = 0;
        }
    }
    s->cirrus_bank_base[bank_index] = limit ? offset : 0;
    s->cirrus_bank_limit[bank_index] = limit;
}

/* ports 3C4/3C5: the sequencer */

static int cirrus_vga_read_sr(CirrusVGAState* s) {
    const uint8_t i = s->sr_index;
    if (i <= 4) return s->s->sr[i];
    if ((i & 0x1f) == 0x10) return s->vga.sr[0x10];   // graphics cursor X (its low 3 bits in the index)
    if ((i & 0x1f) == 0x11) return s->vga.sr[0x11];   // ... and Y
    if (i <= 0x1f) return s->vga.sr[i];
    return 0xff;
}

static void cirrus_vga_write_sr(CirrusVGAState* s, uint32_t val) {
    const uint8_t i = s->sr_index;
    if (i <= 4) {
        s->s->sr[i] = val & sr_mask[i];
        s->vga.sr[i] = s->s->sr[i];
        return;
    }
    if ((i & 0x1f) == 0x10) {
        s->vga.sr[0x10] = val;
        s->hw_cursor_x = (val << 3) | (i >> 5);
        return;
    }
    if ((i & 0x1f) == 0x11) {
        s->vga.sr[0x11] = val;
        s->hw_cursor_y = (val << 3) | (i >> 5);
        return;
    }
    switch (i) {
    case 0x06:   // unlock the extensions
        s->vga.sr[0x06] = (val & 0x17) == 0x12 ? 0x12 : 0x0f;
        break;
    case 0x07:
        s->vga.sr[0x07] = val;
        cirrus_update_memory_access(s);
        break;
    case 0x17:   // configuration readback and extended control
        s->vga.sr[0x17] = (s->vga.sr[0x17] & 0x38) | (val & 0xc7);
        cirrus_update_memory_access(s);
        break;
    default:
        if (i >= 0x08 && i <= 0x1f) s->vga.sr[i] = val;
        break;
    }
}

/* port 3C6: the hidden DAC register (after four reads) */

static int cirrus_read_hidden_dac(CirrusVGAState* s) {
    if (++s->cirrus_hidden_dac_lockindex == 5) {
        s->cirrus_hidden_dac_lockindex = 0;
        return s->cirrus_hidden_dac_data;
    }
    return 0xff;
}

static void cirrus_write_hidden_dac(CirrusVGAState* s, int reg_value) {
    if (s->cirrus_hidden_dac_lockindex == 4) s->cirrus_hidden_dac_data = reg_value;
    s->cirrus_hidden_dac_lockindex = 0;
}

/* port 3C9: the palette, or the cursor's colours (SR12 bit 1) */

static int cirrus_vga_read_palette(CirrusVGAState* c) {
    VGAState* s = c->s;
    int val;
    if (c->vga.sr[0x12] & CIRRUS_CURSOR_HIDDENPEL)
        val = c->cirrus_hidden_palette[(s->dac_read_index & 0x0f) * 3 + s->dac_sub_index];
    else
        val = s->palette[s->dac_read_index * 3 + s->dac_sub_index];
    if (++s->dac_sub_index == 3) {
        s->dac_sub_index = 0;
        s->dac_read_index++;
    }
    return val;
}

static void cirrus_vga_write_palette(CirrusVGAState* c, int reg_value) {
    VGAState* s = c->s;
    s->dac_cache[s->dac_sub_index] = reg_value;
    if (++s->dac_sub_index == 3) {
        if (c->vga.sr[0x12] & CIRRUS_CURSOR_HIDDENPEL)
            memcpy(&c->cirrus_hidden_palette[(s->dac_write_index & 0x0f) * 3], s->dac_cache, 3);
        else
            memcpy(&s->palette[s->dac_write_index * 3], s->dac_cache, 3);
        s->dac_sub_index = 0;
        s->dac_write_index++;
    }
}

/* ports 3CE/3CF: the graphics controller */

static int cirrus_vga_read_gr(CirrusVGAState* s, unsigned reg_index) {
    if (reg_index == 0x31 && cl_dma.on) t386_cirrus_dma_poll(0);   // (the blitter's state: idle once it has ended)
    switch (reg_index) {
    case 0x00: return s->cirrus_shadow_gr0;   // background colour's low byte
    case 0x01: return s->cirrus_shadow_gr1;   // foreground's
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x06:
    case 0x07:
    case 0x08: return s->s->gr[reg_index];
    default: break;
    }
    return reg_index < 0x3a ? s->vga.gr[reg_index] : 0xff;
}

static void cirrus_vga_write_gr(CirrusVGAState* s, unsigned reg_index, int reg_value) {
    if (reg_index == 0x31 && cl_dma.on) {
        // auto start on or off (one system's driver writes 80h right after each start): kept, the copy goes on, still
        // busy; a start or a reset waits for its end first
        if (!((reg_value | s->vga.gr[0x31]) & CIRRUS_BLT_RESET) && !(reg_value & CIRRUS_BLT_START)) {
            const unsigned st = CIRRUS_BLT_START | CIRRUS_BLT_BUSY;
            s->vga.gr[0x31] = (reg_value & ~(st | CIRRUS_BLT_FIFOUSED)) | (s->vga.gr[0x31] & st);
            return;
        }
        CL_DMA_WAIT(0);
    }
    switch (reg_index) {
    case 0x00:
        s->s->gr[0] = s->vga.gr[0] = reg_value & gr_mask[0];
        s->cirrus_shadow_gr0 = reg_value;
        break;
    case 0x01:
        s->s->gr[1] = s->vga.gr[1] = reg_value & gr_mask[1];
        s->cirrus_shadow_gr1 = reg_value;
        break;
    case 0x02:
    case 0x03:
    case 0x04:
    case 0x06:
    case 0x07:
    case 0x08:
        if (reg_index == 0x06) s->s->comp_ntsc = 0;
        s->s->gr[reg_index] = s->vga.gr[reg_index] = reg_value & gr_mask[reg_index];
        break;
    case 0x05:   // (write modes 4 and 5 in bit 2: vga.c's copy keeps the VGA's bits)
        s->vga.gr[0x05] = reg_value & 0x7f;
        s->s->gr[0x05] = reg_value & gr_mask[0x05];
        cirrus_update_memory_access(s);
        break;
    case 0x09:   // bank offsets
    case 0x0a:
    case 0x0b:
        s->vga.gr[reg_index] = reg_value;
        cirrus_update_bank_ptr(s, 0);
        cirrus_update_bank_ptr(s, 1);
        cirrus_update_memory_access(s);
        break;
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13:
    case 0x14:
    case 0x15:   // colours' upper bytes
    case 0x20:
    case 0x22:
    case 0x24:
    case 0x26:
    case 0x28:
    case 0x29:
    case 0x2c:
    case 0x2d:
    case 0x2f:
    case 0x30:
    case 0x32:
    case 0x33:
    case 0x34:
    case 0x35:
    case 0x38:
    case 0x39: s->vga.gr[reg_index] = reg_value; break;
    case 0x21:
    case 0x23:
    case 0x25:
    case 0x27: s->vga.gr[reg_index] = reg_value & 0x1f; break;
    case 0x2a:   // destination's top byte: starts the blit in auto start mode
        s->vga.gr[reg_index] = reg_value & 0x3f;
        if (s->vga.gr[0x31] & CIRRUS_BLT_AUTOSTART) cirrus_bitblt_start(s);
        break;
    case 0x2e: s->vga.gr[reg_index] = reg_value & 0x3f; break;
    case 0x31: cirrus_write_bitblt(s, reg_value); break;
    default: break;
    }
}

/* ports 3D4/3D5: the CRT controller's extensions (CR19-27; the rest vga.c's) */

static int cirrus_vga_read_cr(CirrusVGAState* c, unsigned reg_index) {
    VGAState* s = c->s;
    switch (reg_index) {
    case 0x24: return s->ar_flip_flop << 7;   // attribute controller toggle readback
    case 0x26: return s->ar_index & 0x3f;     // attribute controller index readback
    case 0x19:
    case 0x1a:
    case 0x1b:
    case 0x1c:
    case 0x1d:
    case 0x22:
    case 0x25:
    case 0x27: return s->cr[reg_index];
    default: return reg_index <= 0x18 ? s->cr[reg_index] : 0xff;
    }
}

/* the blitter's registers, memory-mapped (B8000, BAR 1 + 100h, the top of BAR 0) */

static const uint8_t cirrus_mmio_gr[0x41] = {
    // the graphics controller's register for each byte (0: none; GR00 is the background colour's low byte)
    [CIRRUS_MMIO_BLTBGCOLOR + 0] = 0x00 | 0x80, [CIRRUS_MMIO_BLTBGCOLOR + 1] = 0x10,
    [CIRRUS_MMIO_BLTBGCOLOR + 2] = 0x12, [CIRRUS_MMIO_BLTBGCOLOR + 3] = 0x14,
    [CIRRUS_MMIO_BLTFGCOLOR + 0] = 0x01, [CIRRUS_MMIO_BLTFGCOLOR + 1] = 0x11,
    [CIRRUS_MMIO_BLTFGCOLOR + 2] = 0x13, [CIRRUS_MMIO_BLTFGCOLOR + 3] = 0x15,
    [CIRRUS_MMIO_BLTWIDTH + 0] = 0x20, [CIRRUS_MMIO_BLTWIDTH + 1] = 0x21,
    [CIRRUS_MMIO_BLTHEIGHT + 0] = 0x22, [CIRRUS_MMIO_BLTHEIGHT + 1] = 0x23,
    [CIRRUS_MMIO_BLTDESTPITCH + 0] = 0x24, [CIRRUS_MMIO_BLTDESTPITCH + 1] = 0x25,
    [CIRRUS_MMIO_BLTSRCPITCH + 0] = 0x26, [CIRRUS_MMIO_BLTSRCPITCH + 1] = 0x27,
    [CIRRUS_MMIO_BLTDESTADDR + 0] = 0x28, [CIRRUS_MMIO_BLTDESTADDR + 1] = 0x29,
    [CIRRUS_MMIO_BLTDESTADDR + 2] = 0x2a,
    [CIRRUS_MMIO_BLTSRCADDR + 0] = 0x2c, [CIRRUS_MMIO_BLTSRCADDR + 1] = 0x2d,
    [CIRRUS_MMIO_BLTSRCADDR + 2] = 0x2e,
    [CIRRUS_MMIO_BLTWRITEMASK] = 0x2f, [CIRRUS_MMIO_BLTMODE] = 0x30, [CIRRUS_MMIO_BLTROP] = 0x32,
    [CIRRUS_MMIO_BLTMODEEXT] = 0x33,
    [CIRRUS_MMIO_BLTTRANSPARENTCOLOR + 0] = 0x34, [CIRRUS_MMIO_BLTTRANSPARENTCOLOR + 1] = 0x35,
    [CIRRUS_MMIO_BLTTRANSPARENTCOLORMASK + 0] = 0x38, [CIRRUS_MMIO_BLTTRANSPARENTCOLORMASK + 1] = 0x39,
    [CIRRUS_MMIO_BLTSTATUS] = 0x31,
};

static uint8_t cirrus_mmio_blt_read(CirrusVGAState* s, unsigned address);
static void cirrus_mmio_blt_write(CirrusVGAState* s, unsigned address, uint8_t value);

/* write modes 4 and 5: a byte's bits as 8 pixels of the foreground (and in 5 the background) colour */

static void cirrus_mem_writeb_mode4and5_8bpp(CirrusVGAState* s, unsigned mode, unsigned offset, uint32_t mem_value) {
    unsigned val = mem_value;
    for (int x = 0; x < 8; x++) {
        uint8_t* dst = s->vga.vram_ptr + ((offset + x) & s->cirrus_addr_mask);
        if (val & 0x80) *dst = s->cirrus_shadow_gr1;
        else if (mode == 5) *dst = s->cirrus_shadow_gr0;
        val <<= 1;
    }
    t386_vram_mark(offset & s->cirrus_addr_mask, 8);
}

static void cirrus_mem_writeb_mode4and5_16bpp(CirrusVGAState* s, unsigned mode, unsigned offset, uint32_t mem_value) {
    unsigned val = mem_value;
    for (int x = 0; x < 8; x++) {
        uint8_t* dst = s->vga.vram_ptr + ((offset + 2 * x) & s->cirrus_addr_mask & ~1);
        if (val & 0x80) {
            dst[0] = s->cirrus_shadow_gr1;
            dst[1] = s->vga.gr[0x11];
        } else if (mode == 5) {
            dst[0] = s->cirrus_shadow_gr0;
            dst[1] = s->vga.gr[0x10];
        }
        val <<= 1;
    }
    t386_vram_mark(offset & s->cirrus_addr_mask, 16);
}

// A byte of video memory at offset (after the bank or BAR 0), written as GR05 and GR0B say
static inline void cirrus_vram_writeb(CirrusVGAState* s, uint32_t offset, uint8_t val) {
    if ((s->vga.gr[0x0b] & 0x14) == 0x14) offset <<= 4;
    else if (s->vga.gr[0x0b] & 0x02) offset <<= 3;
    offset &= s->cirrus_addr_mask;
    const unsigned mode = s->vga.gr[0x05] & 0x7;
    if (mode < 4 || mode > 5 || !(s->vga.gr[0x0b] & 0x4)) {
        s->vga.vram_ptr[offset] = val;
        t386_vram_mark(offset, 1);
    } else if ((s->vga.gr[0x0b] & 0x14) != 0x14) {
        cirrus_mem_writeb_mode4and5_8bpp(s, mode, offset, val);
    } else {
        cirrus_mem_writeb_mode4and5_16bpp(s, mode, offset, val);
    }
}

static inline uint8_t cirrus_vram_readb(CirrusVGAState* s, uint32_t offset) {
    if ((s->vga.gr[0x0b] & 0x14) == 0x14) offset <<= 4;
    else if (s->vga.gr[0x0b] & 0x02) offset <<= 3;
    return s->vga.vram_ptr[offset & s->cirrus_addr_mask];
}

// A byte of the blitter's data from the CPU
static inline void cirrus_blt_data(CirrusVGAState* s, uint8_t val) {
    *s->cirrus_srcptr++ = val;
    if (s->cirrus_srcptr >= s->cirrus_srcptr_end) cirrus_bitblt_cputovideo_next(s);
}

/* the A0000 window in the Cirrus modes (t386_vga_write_fast / t386_vga_read_fast: off from A0000) */

static uint8_t cirrus_window_readb(CirrusVGAState* s, uint32_t addr) {
    if (addr < 0x10000) {
        const unsigned bank_index = addr >> 15;
        uint32_t bank_offset = addr & 0x7fff;
        if (bank_offset >= s->cirrus_bank_limit[bank_index]) return 0xff;
        return cirrus_vram_readb(s, bank_offset + s->cirrus_bank_base[bank_index]);
    }
    if (addr >= 0x18000 && addr < 0x18100 && (s->vga.sr[0x17] & 0x44) == 0x04)
        return cirrus_mmio_blt_read(s, addr & 0xff);
    return 0xff;
}

static void cirrus_window_writeb(CirrusVGAState* s, uint32_t addr, uint8_t val) {
    if (addr < 0x10000) {
        if (s->cirrus_srcptr != s->cirrus_srcptr_end) {
            cirrus_blt_data(s, val);
            return;
        }
        const unsigned bank_index = addr >> 15;
        uint32_t bank_offset = addr & 0x7fff;
        if (bank_offset < s->cirrus_bank_limit[bank_index])
            cirrus_vram_writeb(s, bank_offset + s->cirrus_bank_base[bank_index], val);
    } else if (addr >= 0x18000 && addr < 0x18100 && (s->vga.sr[0x17] & 0x44) == 0x04) {
        cirrus_mmio_blt_write(s, addr & 0xff, val);
    }
}

/* BAR 0: video memory (mapped straight to the TLB where it can be), the blitter's data at 16 MB */

static uint8_t cirrus_linear_readb(CirrusVGAState* s, uint32_t addr) {
    addr &= s->cirrus_addr_mask;
    if ((s->vga.sr[0x17] & 0x44) == 0x44 && (addr & s->linear_mmio_mask) == s->linear_mmio_mask)
        return cirrus_mmio_blt_read(s, addr & 0xff);
    return cirrus_vram_readb(s, addr);
}

static void cirrus_linear_writeb(CirrusVGAState* s, uint32_t addr, uint8_t val) {
    addr &= s->cirrus_addr_mask;
    if ((s->vga.sr[0x17] & 0x44) == 0x44 && (addr & s->linear_mmio_mask) == s->linear_mmio_mask)
        cirrus_mmio_blt_write(s, addr & 0xff, val);
    else if (s->cirrus_srcptr != s->cirrus_srcptr_end)
        cirrus_blt_data(s, val);
    else
        cirrus_vram_writeb(s, addr, val);
}

// Which accesses BAR 0's video memory may take straight (t386_lfb_size): QEMU's map_linear_vram; while the blitter
// waits for data, reads still may (they read video memory then too), writes not (t386_lfb_wblock)
static void cirrus_update_memory_access(CirrusVGAState* s) {
    uint32_t size = s->real_vram_size;
    const unsigned mode = s->vga.gr[0x05] & 0x7;
    if ((s->vga.gr[0x0b] & 0x14) == 0x14 || (s->vga.gr[0x0b] & 0x02) ||
        (mode >= 4 && mode <= 5 && (s->vga.gr[0x0b] & 0x4)))
        size = 0;
    else if ((s->vga.sr[0x17] & 0x44) == 0x44)
        size -= 0x1000;   // (the blitter's registers in its last 256 bytes)
    if (!s->bar0) size = 0;
    const int wblock = s->cirrus_srcptr != s->cirrus_srcptr_end;
    if (size != t386_lfb_size || s->bar0 != t386_lfb_base) {
        t386_lfb_base = s->bar0;
        t386_lfb_ram = s->vga.vram_ptr;
        t386_lfb_size = size;
        t386_tlb_forget();
    }
    if (wblock != t386_lfb_wblock) {
        t386_lfb_wblock = wblock;
        if (wblock) t386_lfb_block_writes();
    }
    t386_vga_fw_update();   // (the translator's window writes: none in the Cirrus modes)
}

/* ports 3B0-3DF */

#define CL_TRACE(...)

uint32_t vga_ioport_read(VGAState* s, uint32_t addr);
void vga_ioport_write(VGAState* s, uint32_t addr, uint32_t val);

static uint8_t cirrus_mmio_blt_read(CirrusVGAState* s, unsigned address) {
    const uint8_t r = address <= 0x40 ? cirrus_mmio_gr[address] : 0;
    const uint8_t v = r ? cirrus_vga_read_gr(s, r & 0x7f) : 0xff;
    CL_TRACE("cl read_blt offset 0x%x val 0x%x\n", address, v);
    return v;
}

static void cirrus_mmio_blt_write(CirrusVGAState* s, unsigned address, uint8_t value) {
    CL_TRACE("cl write_blt offset 0x%x val 0x%x\n", address, value);
    const uint8_t r = address <= 0x40 ? cirrus_mmio_gr[address] : 0;
    if (r) cirrus_vga_write_gr(s, r & 0x7f, value);
}

// The Cirrus card's port reads (t386_pc.c, in place of vga.c's)
static uint32_t cirrus_ioport_read1(uint32_t addr);
uint32_t t386_cirrus_ioport_read(uint32_t addr) {
    const uint32_t v = cirrus_ioport_read1(addr);
    if (addr != 0x3da && addr != 0x3ba) CL_TRACE("cl read_io addr 0x%x val 0x%x\n", addr, v);
    return v;
}
static uint32_t cirrus_ioport_read1(uint32_t addr) {
    CirrusVGAState* c = t386_cl;
    VGAState* s = c->s;
    if ((addr >= 0x3b0 && addr <= 0x3bf && (s->msr & MSR_COLOR_EMULATION)) ||
        (addr >= 0x3d0 && addr <= 0x3df && !(s->msr & MSR_COLOR_EMULATION)))
        return 0xff;
    switch (addr) {
    case 0x3c4: return c->sr_index;
    case 0x3c5: return cirrus_vga_read_sr(c);
    case 0x3c6: return cirrus_read_hidden_dac(c);
    case 0x3c8: c->cirrus_hidden_dac_lockindex = 0; return s->dac_write_index;
    case 0x3c9: return cirrus_vga_read_palette(c);
    case 0x3ce: return c->gr_index;
    case 0x3cf: return cirrus_vga_read_gr(c, c->gr_index);
    case 0x3b5:
    case 0x3d5: return cirrus_vga_read_cr(c, s->cr_index);
    default: return vga_ioport_read(s, addr);
    }
}

void t386_cirrus_ioport_write(uint32_t addr, uint32_t val) {
    CirrusVGAState* c = t386_cl;
    VGAState* s = c->s;
    val &= 0xff;
    CL_TRACE("cl write_io addr 0x%x val 0x%x\n", addr, val);
    if ((addr >= 0x3b0 && addr <= 0x3bf && (s->msr & MSR_COLOR_EMULATION)) ||
        (addr >= 0x3d0 && addr <= 0x3df && !(s->msr & MSR_COLOR_EMULATION)))
        return;
    switch (addr) {
    case 0x3c4:
        c->sr_index = val;
        s->sr_index = val & 7;
        break;
    case 0x3c5: cirrus_vga_write_sr(c, val); break;
    case 0x3c6: cirrus_write_hidden_dac(c, val); break;
    case 0x3c9: cirrus_vga_write_palette(c, val); break;
    case 0x3ce:
        c->gr_index = val;
        s->gr_index = val & 0x0f;
        break;
    case 0x3cf: cirrus_vga_write_gr(c, c->gr_index, val); break;
    case 0x3b5:
    case 0x3d5:
        if (s->cr_index >= 0x19) {
            if (s->cr_index <= 0x1d) s->cr[s->cr_index] = val;   // (CR22, 24, 26, 27: read only)
            break;
        }
        vga_ioport_write(s, addr, val);
        break;
    default: vga_ioport_write(s, addr, val); break;
    }
    t386_vga_fw_update();
}

/* the window, BAR 0 and BAR 1 for the PC's memory callbacks */

// A size-byte write to the A0000 window (off from A0000) in a Cirrus mode: done (1), or not one (0: vga.c's)
static inline int t386_cirrus_window_write(uint32_t off, int size, uint32_t v) {
    if (off < 0x10000) CL_DMA_WAIT(2);   // (video memory through the banks; not the registers at B8000)
    CirrusVGAState* c = t386_cl;
    if (!c || !(c->vga.sr[0x07] & 0x01)) return 0;
    for (int i = 0; i < size; i++, v >>= 8) cirrus_window_writeb(c, off + i, v & 0xff);
    return 1;
}
static inline int t386_cirrus_window_read(uint32_t off, int size, uint32_t* out) {
    if (off < 0x10000) CL_DMA_WAIT(2);
    CirrusVGAState* c = t386_cl;
    if (!c || !(c->vga.sr[0x07] & 0x01)) return 0;
    uint32_t v = 0;
    for (int i = 0; i < size; i++) v |= (uint32_t)cirrus_window_readb(c, off + i) << (8 * i);
    *out = v;
    return 1;
}

// (the same for a build whose vga.c accesses don't go through t386_vga_write_fast / t386_vga_read_fast)
int t386_cirrus_win_write(uint32_t off, int size, uint32_t v) { return t386_cirrus_window_write(off, size, v); }
int t386_cirrus_win_read(uint32_t off, int size, uint32_t* out) { return t386_cirrus_window_read(off, size, out); }

// BAR 0's offset off is the blitter's registers (in its last 256 bytes when SR17 says so): no wait for the copy in
// the background there (BAR 1's registers don't wait either; GR31 written does, cirrus_vga_write_gr)
static inline bool cl_bar0_regs(CirrusVGAState* c, uint32_t off) {
    return off < 0x1000000 && (c->vga.sr[0x17] & 0x44) == 0x44 && ((off & c->cirrus_addr_mask) & c->linear_mmio_mask) == c->linear_mmio_mask;
}

// An access to BAR 0 or BAR 1 (physical address addr): done (true), or neither's (false)
bool t386_cirrus_iomem_write(uint32_t addr, int size, uint32_t v) {
    CirrusVGAState* c = t386_cl;
    if (!c) return false;
    if (c->bar0 && addr - c->bar0 < 0x2000000) {
        const uint32_t off = addr - c->bar0;
        if (cl_dma.on && !cl_bar0_regs(c, off)) t386_cirrus_dma_poll(3 + 1);   // (video memory, not the registers)
        if (off < 0x1000000) {
            for (int i = 0; i < size; i++, v >>= 8) cirrus_linear_writeb(c, off + i, v & 0xff);
        } else if (off < 0x1400000) {   // the blitter's data
            for (int i = 0; i < size; i++, v >>= 8)
                if (c->cirrus_srcptr != c->cirrus_srcptr_end) cirrus_blt_data(c, v & 0xff);
        }
        return true;
    }
    if (c->bar1 && addr - c->bar1 < 0x1000) {
        const uint32_t off = addr - c->bar1;
        for (int i = 0; i < size; i++, v >>= 8) {
            if (off + i >= 0x100) cirrus_mmio_blt_write(c, off + i - 0x100, v & 0xff);
            else t386_cirrus_ioport_write(off + i + 0x3c0, v & 0xff);
        }
        return true;
    }
    return false;
}

bool t386_cirrus_iomem_read(uint32_t addr, int size, uint32_t* out) {
    CirrusVGAState* c = t386_cl;
    if (!c) return false;
    uint32_t v = 0;
    if (c->bar0 && addr - c->bar0 < 0x2000000) {
        const uint32_t off = addr - c->bar0;
        if (cl_dma.on && !cl_bar0_regs(c, off)) t386_cirrus_dma_poll(4 + 1);   // (video memory, not the registers)
        for (int i = 0; i < size; i++)
            v |= (uint32_t)(off < 0x1000000 ? cirrus_linear_readb(c, off + i) : 0xff) << (8 * i);
        *out = v;
        return true;
    }
    if (c->bar1 && addr - c->bar1 < 0x1000) {
        const uint32_t off = addr - c->bar1;
        for (int i = 0; i < size; i++)
            v |= (off + i >= 0x100 ? cirrus_mmio_blt_read(c, off + i - 0x100)
                                   : t386_cirrus_ioport_read(off + i + 0x3c0)) << (8 * i);
        *out = v;
        return true;
    }
    return false;
}

extern int t386_movsio;   // (vendor/patches/0059: serial "movsio 0" for both, measuring)
// tiny386's bulk write into BAR 0 (pc.c's iomem_write_string: the interpreter's REP MOVS): done, or not BAR 0's
bool t386_cirrus_write_string(uint32_t addr, const uint8_t* buf, int len) {
    CirrusVGAState* c = t386_cl;
    if (!c || len <= 0) return false;
    CL_DMA_WAIT(5);
    if (c->bar0 && addr - c->bar0 < 0x2000000) {
        // In bulk where it can be (REP MOVS: a game's frame, 256 KB, into an off-screen surface was ~3% of core 1
        // byte by byte): while the blitter waits for the CPU's data (a system-memory-to-screen blit) into its
        // buffer a line's part at a time, else into plain video memory. The blitter's registers in BAR 0's last
        // 256 bytes (SR17 bits 2 and 6), the shifted and colour-expanding write modes, and the bytes after a
        // blit's last line take the byte-by-byte way.
        uint32_t off = addr - c->bar0;
        for (int i = 0; i < len;) {
            const bool mmio = (c->vga.sr[0x17] & 0x44) == 0x44;
            if (!mmio && t386_movsio && off < 0x1400000 && c->cirrus_srcptr != c->cirrus_srcptr_end) {
                int n = (int)(c->cirrus_srcptr_end - c->cirrus_srcptr);
                if (n > len - i) n = len - i;
                memcpy(c->cirrus_srcptr, buf + i, n);
                c->cirrus_srcptr += n;
                i += n, off += n;
                if (c->cirrus_srcptr >= c->cirrus_srcptr_end) cirrus_bitblt_cputovideo_next(c);
            } else if (!mmio && t386_movsio && off < 0x1000000 && c->cirrus_srcptr == c->cirrus_srcptr_end &&
                       !(c->vga.gr[0x0b] & 0x16) &&
                       ((off & c->cirrus_addr_mask) + (uint32_t)(len - i) - 1 <= c->cirrus_addr_mask)) {
                // plain video memory (no address shift, no colour expansion): all of the rest at once, as
                // cirrus_vram_writeb's plain case byte by byte (a game's frame into an off-screen surface)
                const uint32_t o = off & c->cirrus_addr_mask;
                memcpy(c->vga.vram_ptr + o, buf + i, len - i);
                t386_vram_mark(o, len - i);
                off += len - i, i = len;
            } else {
                t386_cirrus_iomem_write(c->bar0 + off, 1, buf[i]);
                i++, off++;
            }
        }
        return true;
    }
    if (addr - 0xa0000 < 0x20000 && (c->vga.sr[0x07] & 0x01)) {
        for (int i = 0; i < len; i++) cirrus_window_writeb(c, addr - 0xa0000 + i, buf[i]);
        return true;
    }
    return false;
}

/* the PCI device */

static void cirrus_set_bar(void* opaque, int bar_num, uint32_t addr, bool enabled) {
    CirrusVGAState* c = t386_cl;
    if (bar_num == 0) c->bar0 = enabled ? addr : 0;
    else if (bar_num == 1) c->bar1 = enabled ? addr : 0;
    cirrus_update_memory_access(c);
}

static void cirrus_reset(CirrusVGAState* c) {
    VGAState* s = c->s;
    memset(c->vga.sr, 0, sizeof(c->vga.sr));
    memset(c->vga.gr, 0, sizeof(c->vga.gr));
    memcpy(c->vga.sr, s->sr, 5);
    memcpy(c->vga.gr, s->gr, 9);
    c->cirrus_shadow_gr0 = s->gr[0];
    c->cirrus_shadow_gr1 = s->gr[1];
    c->vga.sr[0x06] = 0x0f;
    c->vga.sr[0x1f] = 0x2d;   // memory clock
    c->vga.gr[0x18] = 0x0f;   // fastest memory configuration
    c->vga.sr[0x0f] = c->real_vram_size >= 0x400000 ? 0x98 : 0x18;   // DRAM: 4 or 2 MB (SeaBIOS's clext.c reads it)
    c->vga.sr[0x17] = 0x20;   // PCI
    c->vga.sr[0x15] = c->real_vram_size >= 0x400000 ? 4 : 3;
    s->cr[0x27] = CIRRUS_ID_CLGD5446;
    c->cirrus_hidden_dac_lockindex = 5;
    c->cirrus_hidden_dac_data = 0;
    c->cirrus_srcptr = c->cirrus_srcptr_end = c->cirrus_bltbuf;
    cirrus_update_bank_ptr(c, 0);
    cirrus_update_bank_ptr(c, 1);
}

// The Cirrus card in place of tiny386's PCI VGA (t386_pc.c: vga_pci_init, when t386_cirrus_wanted
// and video memory is 2 or 4 MB)
PCIDevice* t386_cirrus_pci_init(VGAState* s, PCIBus* bus) {
    if (!t386_cirrus_wanted || s->vga_ram_size < 0x200000) return NULL;
    CirrusVGAState* c = pcmalloc(sizeof(*c));
    memset(c, 0, sizeof(*c));
    c->s = s;
    c->vga.vram_ptr = s->vga_ram;
    c->vga.vram_size = c->real_vram_size = s->vga_ram_size >= 0x400000 ? 0x400000 : 0x200000;
    c->cirrus_addr_mask = c->real_vram_size - 1;
    c->linear_mmio_mask = c->real_vram_size - 256;
    for (int i = 0; i < 256; i++) rop_to_index[i] = CIRRUS_ROP_NOP_INDEX;
    rop_to_index[CIRRUS_ROP_0] = 0;
    rop_to_index[CIRRUS_ROP_SRC_AND_DST] = 1;
    rop_to_index[CIRRUS_ROP_NOP] = 2;
    rop_to_index[CIRRUS_ROP_SRC_AND_NOTDST] = 3;
    rop_to_index[CIRRUS_ROP_NOTDST] = 4;
    rop_to_index[CIRRUS_ROP_SRC] = 5;
    rop_to_index[CIRRUS_ROP_1] = 6;
    rop_to_index[CIRRUS_ROP_NOTSRC_AND_DST] = 7;
    rop_to_index[CIRRUS_ROP_SRC_XOR_DST] = 8;
    rop_to_index[CIRRUS_ROP_SRC_OR_DST] = 9;
    rop_to_index[CIRRUS_ROP_NOTSRC_OR_NOTDST] = 10;
    rop_to_index[CIRRUS_ROP_SRC_NOTXOR_DST] = 11;
    rop_to_index[CIRRUS_ROP_SRC_OR_NOTDST] = 12;
    rop_to_index[CIRRUS_ROP_NOTSRC] = 13;
    rop_to_index[CIRRUS_ROP_NOTSRC_OR_DST] = 14;
    rop_to_index[CIRRUS_ROP_NOTSRC_AND_NOTDST] = 15;
    t386_cl = c;
    cirrus_reset(c);
    PCIDevice* d = pci_register_device(bus, "Cirrus", -1, 0x1013, 0x00b8, 0x00, 0x0300);
    pci_register_bar(d, 0, 0x2000000, PCI_ADDRESS_SPACE_MEM_PREFETCH, c, cirrus_set_bar);
    pci_register_bar(d, 1, 0x1000, PCI_ADDRESS_SPACE_MEM, c, cirrus_set_bar);
    return d;
}

/* for the native renderer: a Cirrus mode's picture */

typedef struct {
    int w, h, bpp;
    uint32_t start, pitch;   // bytes
} T386CirrusMode;

static bool t386_cirrus_mode(T386CirrusMode* m) {
    CirrusVGAState* c = t386_cl;
    if (!c || !(c->vga.sr[0x07] & 0x01)) return false;
    const uint8_t* cr = c->s->cr;
    m->bpp = cirrus_get_bpp(c);
    m->w = (cr[0x01] + 1) * 8;
    m->h = (cr[0x12] | ((cr[0x07] & 0x02) << 7) | ((cr[0x07] & 0x40) << 3)) + 1;
    if (cr[0x1a] & 0x01) m->h *= 2;   // interlaced
    m->pitch = (cr[0x13] | ((cr[0x1b] & 0x10) << 4)) << 3;
    m->start = 4 * ((cr[0x0c] << 8) | cr[0x0d] | ((cr[0x1b] & 0x01) << 16) | ((cr[0x1b] & 0x0c) << 15) |
                    ((cr[0x1d] & 0x80) << 12));
    return true;
}

// The hardware cursor: shown (false: not), its place, size (32 or 64) and the address of its two planes' first line
// (32: AND plane 128 bytes after the XOR plane, 4 bytes a line; 64: 16 bytes a line, AND plane 8 bytes on)
typedef struct {
    int x, y, size;
    const uint8_t* src;
    uint16_t color0, color1;   // RGB565
} T386CirrusCursor;

static uint16_t cirrus_rgb565(const uint8_t* p) {   // (6-bit palette entries)
    return ((p[0] >> 1) << 11) | (p[1] << 5) | (p[2] >> 1);
}

static bool t386_cirrus_cursor(T386CirrusCursor* k) {
    CirrusVGAState* c = t386_cl;
    if (!c || !(c->vga.sr[0x12] & CIRRUS_CURSOR_SHOW)) return false;
    const uint8_t* src = c->vga.vram_ptr + c->real_vram_size - 16 * 1024;
    if (c->vga.sr[0x12] & CIRRUS_CURSOR_LARGE) k->size = 64, src += (c->vga.sr[0x13] & 0x3c) * 256;
    else k->size = 32, src += (c->vga.sr[0x13] & 0x3f) * 256;
    k->src = src;
    k->x = c->hw_cursor_x;
    k->y = c->hw_cursor_y;
    k->color0 = cirrus_rgb565(&c->cirrus_hidden_palette[0x0 * 3]);
    k->color1 = cirrus_rgb565(&c->cirrus_hidden_palette[0xf * 3]);
    return true;
}

// The cursor's line cy (0 .. size - 1) over a picture line d of w pixels (QEMU's vga_draw_cursor_line: AND 0 XOR 1
// inverts, AND 1 XOR 0 colour 0, both colour 1)
static void t386_cirrus_cursor_line(const T386CirrusCursor* k, int cy, uint16_t* d, int w) {
    const int poffset = k->size == 64 ? 8 : 128;
    const uint8_t* p0 = k->src + cy * (k->size == 64 ? 16 : 4);
    const uint8_t* p1 = p0 + poffset;
    int x1 = k->x, x2 = k->x + k->size;
    if (x1 >= w) return;
    if (x2 > w) x2 = w;
    for (int x = x1; x < x2; x++) {
        const int i = x - k->x;
        const int b0 = (p0[i >> 3] >> (7 - (i & 7))) & 1, b1 = (p1[i >> 3] >> (7 - (i & 7))) & 1;
        switch (b0 | (b1 << 1)) {
        case 1: d[x] ^= 0xffff; break;
        case 2: d[x] = k->color0; break;
        case 3: d[x] = k->color1; break;
        default: break;
        }
    }
}

// The card's state in a line (serial "S"): mode, banks, BARs, blits
int t386_cirrus_report(char* buf, int size) {
    CirrusVGAState* c = t386_cl;
    if (!c) return snprintf(buf, size, "cirrus: off");
    T386CirrusMode m;
    const bool ext = t386_cirrus_mode(&m);
    return snprintf(buf, size,
                    "cirrus: SR07 %02x SR17 %02x GR05 %02x GR06 %02x GR0B %02x banks %x/%x %x/%x, BAR0 %08x BAR1 %08x "
                    "(direct %u KB%s), %u blits (%u rows copied whole), cursor %s %d,%d; %s %d x %d x %d at %x pitch %u",
                    c->vga.sr[7], c->vga.sr[0x17], c->vga.gr[5], c->s->gr[6], c->vga.gr[0x0b], c->cirrus_bank_base[0],
                    c->cirrus_bank_limit[0], c->cirrus_bank_base[1], c->cirrus_bank_limit[1], c->bar0, c->bar1,
                    t386_lfb_size >> 10, t386_lfb_wblock ? ", writes held" : "", c->blits, cirrus_fast_rows,
                    (c->vga.sr[0x12] & 1) ? "on" : "off", c->hw_cursor_x, c->hw_cursor_y, ext ? "mode" : "VGA",
                    ext ? m.w : 0, ext ? m.h : 0, ext ? m.bpp : 0, ext ? m.start : 0, ext ? m.pitch : 0);
}

// The blitter's copies in the background in a line (serial "S", after the card's): how many, waited for by what,
// and the copies not done so by why (cl_dma_try)
int t386_cirrus_dma_report(char* buf, int size) {
    return snprintf(buf, size,
                    "cirrus copies in the background %u (%u KB), waited for %u (GR31 %u, start %u, window %u, write %u, "
                    "read %u, string %u), found running %u; not: small %u, not one piece %u, unaligned %u, overlap %u, "
                    "off %u, refused %u",
                    t386_cl_dma_why[0], t386_cl_dma_kb, t386_cl_dma_waits, t386_cl_dma_wait_by[0], t386_cl_dma_wait_by[1],
                    t386_cl_dma_wait_by[2], t386_cl_dma_wait_by[3], t386_cl_dma_wait_by[4], t386_cl_dma_wait_by[5],
                    t386_cl_dma_open, t386_cl_dma_why[1], t386_cl_dma_why[2], t386_cl_dma_why[3], t386_cl_dma_why[4],
                    t386_cl_dma_why[5], t386_cl_dma_why[6]);
}
