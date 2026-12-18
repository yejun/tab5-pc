// The platform layer the tiny386 core expects (pc.h "Platform HAL", and the hooks its ESP32 code paths refer to).
#include "tab5_config.h"
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <stdatomic.h>
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "pc.h"

extern const uint8_t bios_rom[], vgabios_rom[], vgabios_cirrus_rom[];
extern const size_t bios_rom_len, vgabios_rom_len, vgabios_cirrus_rom_len;

// The emulator's clock, in microseconds. esp_timer_get_time() takes a few hundred cycles (a snapshot of the system
// timer through ROM code), and a program that polls a port in a loop asks for it at every read: 7-11% of core 1 in
// a demo run under an EMS driver. On core 1 (the emulated PC's; mcycle is a counter per core) the time is the
// last one asked of the timer plus the cycles since then, and the timer is asked again after 4 ms' worth of cycles.
// The core's clock does not change speed and mcycle counts on while the core waits for an interrupt. Never earlier
// than the time given last. t386_uticks_fast 0: the timer every time (serial "ufast 0|1").
int t386_uticks_fast = 1;
uint32_t t386_uticks_n, t386_uticks_sync, t386_uticks_bad;   // calls on core 1, those that asked the timer, and
                                                              // those where the cycles disagreed with it (serial "ufast")
#define UT_CYC_PER_US 360u
#define UT_RESYNC (4000u * UT_CYC_PER_US)
uint32_t get_uticks() {
  static uint32_t sync_c, sync_us, last;
  static int have;
  uint32_t hart, c;
  __asm__ volatile("csrr %0, mhartid" : "=r"(hart));
  if (hart != 1 || !t386_uticks_fast) return (uint32_t)esp_timer_get_time();
  ++t386_uticks_n;
  __asm__ volatile("csrr %0, mcycle" : "=r"(c));
  const uint32_t d = c - sync_c;
  uint32_t us;
  if (have && d < UT_RESYNC) {
    us = sync_us + (uint32_t)(((uint64_t)d * (0x100000000ull / UT_CYC_PER_US + 1)) >> 32);
  } else {
    us = (uint32_t)esp_timer_get_time();
    // (a check of the 360 MHz: after a short gap the cycles' count must agree with the timer to 1 in 16, else
    // the timer every time from then on)
    // (want under 64 ms: the 32-bit count of cycles wraps every 12 s, so after a long stop d can look short)
    if (have && d < 4 * UT_RESYNC) {
      const uint32_t want = us - sync_us, got = d / UT_CYC_PER_US;
      if (want > 2000 && want < 64000 && (got - want + want / 16 > want / 8) && ++t386_uticks_bad >= 8) t386_uticks_fast = 0;
    }
    __asm__ volatile("csrr %0, mcycle" : "=r"(sync_c));
    sync_us = us;
    if (!have) last = us;
    have = 1;
    ++t386_uticks_sync;
  }
  // (the timer's answer can lie a little behind the cycles' count: never earlier than the time given last. Only a
  // small step back counts as one: after 36 minutes without a call here, the PC paused or off, the 32-bit time is
  // "behind" the last by its wrap, and holding it would stop the PC's clock for as long again)
  if ((uint32_t)(last - us) < 10000) us = last;
  last = us;
  return us;
}

// Guest RAM, VGA memory and other large blocks: PSRAM, cache-line aligned. Never freed.
void* bigmalloc(size_t size) {
  void* p = heap_caps_aligned_calloc(128, 1, size, MALLOC_CAP_SPIRAM);
  if (!p) {
    fprintf(stderr, "bigmalloc: no PSRAM for %u bytes\n", (unsigned)size);
    abort();
  }
  return p;
}

// Device state goes into the hole in guest RAM between 640K and 768K (pc_new hands it over), as upstream does.
static char* pcram;
static long pcram_off, pcram_len;
void pcmalloc_init(void* ptr, long len) {
  pcram = ptr;
  pcram_off = 0;
  pcram_len = len;
}

long t386_pcmalloc_used(long* len) { *len = pcram_len; return pcram_off; }   // (serial "loads")

void* pcmalloc(long size) {
  size = (size + 31) / 32 * 32;
  if (pcram_off + size > pcram_len) {
    fprintf(stderr, "pcmalloc: %ld bytes don't fit (%ld of %ld used)\n", size, pcram_off, pcram_len);
    abort();
  }
  void* p = pcram + pcram_off;
  pcram_off += size;
  return p;
}

// The files loaded from the card at the PC's start (kernel, linuxstart, ROMs) and how long each took (serial
// "loads": the boot's log is gone by the time a console is attached)
char t386_load_log[400];

// A ROM from a file (absolute path, e.g. on the SD card), or else the BIOS images built into the firmware.
// backward: the image ends at addr (the system BIOS ends at 1 MB).
int load_rom(void* phys_mem, const char* file, uword addr, int backward) {
  const uint8_t* rom = NULL;
  long len = 0;
  const int64_t t0 = esp_timer_get_time();
  FILE* fp = file && file[0] == '/' ? fopen(file, "rb") : NULL;
  if (fp) {
    fseek(fp, 0, SEEK_END);
    len = ftell(fp);
    rewind(fp);
    const int64_t t1 = esp_timer_get_time();
    // one read() of the whole file, which FatFs takes a cluster at a time straight into guest RAM (fread went through
    // stdio's buffer, 512 bytes per card command: a 2.9 MB kernel took 2.1 s, 1.4 MB/s; unbuffered, a byte a call)
    for (long done = 0; done < len;) {
      const ssize_t n = read(fileno(fp), (char*)phys_mem + addr - (backward ? len : 0) + done, len - done);
      if (n <= 0) break;
      done += n;
    }
    fclose(fp);
    const int64_t t2 = esp_timer_get_time();
    fprintf(stderr, "rom %s: %ld bytes\n", file, len);
    const size_t o = strlen(t386_load_log);
    snprintf(t386_load_log + o, sizeof(t386_load_log) - o, "%s%s: %ld bytes, open %.1f ms, read %.1f ms (%.2f MB/s)",
             o ? "; " : "", file, len, (t1 - t0) / 1e3, (t2 - t1) / 1e3, t2 > t1 ? len / (double)(t2 - t1) : 0.0);
    return len;
  }
  const char* base = file ? strrchr(file, '/') : NULL;
  base = base ? base + 1 : file;
  if (base && strcmp(base, "bios.bin") == 0) rom = bios_rom, len = bios_rom_len;
  else if (base && strcmp(base, "vgabios.bin") == 0) rom = vgabios_rom, len = vgabios_rom_len;
  else if (base && strcmp(base, "vgabios-cirrus.bin") == 0) rom = vgabios_cirrus_rom, len = vgabios_cirrus_rom_len;
  if (!rom) {
    fprintf(stderr, "rom %s: not found\n", file ? file : "(none)");
    return 0;
  }
  memcpy((char*)phys_mem + addr - (backward ? len : 0), rom, len);
  fprintf(stderr, "rom %s: built in, %ld bytes\n", base, len);
  return len;
}

// ne2000.c's ESP32 build sends packets through this (no network yet), and ide.c's raw SD card disk
// ("/dev/mmcblk0") uses rawsd (not supported: disks are image files on the card).
void (*_Atomic esp32_send_packet)(uint8_t* buf, int size) = NULL;
void* rawsd = NULL;
