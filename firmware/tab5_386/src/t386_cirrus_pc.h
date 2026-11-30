// The Cirrus card (t386_cirrus.h) in tiny386's PC: included twice by t386_pc.c,
// first before pc.c (T386_CIRRUS_PC_BEFORE: the VGA's ports and PCI device), then after it (its memory callbacks).
#ifdef T386_CIRRUS_PC_BEFORE
#include <stdbool.h>
#include <stdint.h>
#include "pci.h"
#include "vga.h"
struct CirrusVGAState;
extern struct CirrusVGAState* t386_cl;   // (NULL: tiny386's own VGA)
uint32_t t386_cirrus_ioport_read(uint32_t addr);
void t386_cirrus_ioport_write(uint32_t addr, uint32_t val);
PCIDevice* t386_cirrus_pci_init(VGAState* s, PCIBus* bus);   // (NULL: not asked for, or too little video memory)
bool t386_cirrus_iomem_write(uint32_t addr, int size, uint32_t v);
bool t386_cirrus_iomem_read(uint32_t addr, int size, uint32_t* out);
bool t386_cirrus_write_string(uint32_t addr, const uint8_t* buf, int len);
int t386_cirrus_win_write(uint32_t off, int size, uint32_t v);   // (the A0000 window in a Cirrus mode: 0 not)
int t386_cirrus_win_read(uint32_t off, int size, uint32_t* out);
#else
// BAR 0 and BAR 1 (the A0000 window goes through t386_vga_write_fast / t386_vga_read_fast): in front of the
// callbacks there were, once the card exists (t386_lfb_hooks, after pc_new)
static CPU_CB t386_cl_next;
static u8 t386_cl_read8(void* o, uword a) {
    uint32_t v;
    return a >= 0xe0000000 && t386_cirrus_iomem_read(a, 1, &v) ? v : t386_cl_next.iomem_read8(o, a);
}
static u16 t386_cl_read16(void* o, uword a) {
    uint32_t v;
    return a >= 0xe0000000 && t386_cirrus_iomem_read(a, 2, &v) ? v : t386_cl_next.iomem_read16(o, a);
}
static u32 t386_cl_read32(void* o, uword a) {
    uint32_t v;
    return a >= 0xe0000000 && t386_cirrus_iomem_read(a, 4, &v) ? v : t386_cl_next.iomem_read32(o, a);
}
static void t386_cl_write8(void* o, uword a, u8 v) {
    if (a < 0xe0000000 || !t386_cirrus_iomem_write(a, 1, v)) t386_cl_next.iomem_write8(o, a, v);
}
static void t386_cl_write16(void* o, uword a, u16 v) {
    if (a < 0xe0000000 || !t386_cirrus_iomem_write(a, 2, v)) t386_cl_next.iomem_write16(o, a, v);
}
static void t386_cl_write32(void* o, uword a, u32 v) {
    if (a < 0xe0000000 || !t386_cirrus_iomem_write(a, 4, v)) t386_cl_next.iomem_write32(o, a, v);
}
static bool t386_cl_write_string(void* o, uword a, uint8_t* buf, int len) {
    return t386_cirrus_write_string(a, buf, len) || t386_cl_next.iomem_write_string(o, a, buf, len);
}
static void t386_cirrus_hooks(CPU_CB* cb) {
    if (!t386_cl) return;
    t386_cl_next = *cb;
    cb->iomem_read8 = t386_cl_read8;
    cb->iomem_read16 = t386_cl_read16;
    cb->iomem_read32 = t386_cl_read32;
    cb->iomem_write8 = t386_cl_write8;
    cb->iomem_write16 = t386_cl_write16;
    cb->iomem_write32 = t386_cl_write32;
    cb->iomem_write_string = t386_cl_write_string;
}
#endif
