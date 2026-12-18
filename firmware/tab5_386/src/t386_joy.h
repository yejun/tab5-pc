// The PC's game port (201h) with one joystick: two axes and two buttons. Included after pc.c (t386_pc.c);
// t386_joy_hooks() puts the port in front of pc.c's. With no joystick (t386_joy_on 0) the
// port is not there, as before: reads give FFh, which programs take for "no game port".
//
// A write starts the port's four timers; a read gives, in bits 0-3, which are still running (X, Y, then the second
// stick's, which never end: nothing is plugged in there) and in bits 4-7 the buttons (0: pressed). On a PC an axis's
// timer runs 24 us + 11 us per kilohm of the stick's 0-100 kilohm, and programs count how often they can read the
// port until its bit drops. Here the timer is that count itself: an axis's bit drops after T386_JOY_READS(position)
// reads, 16 to 781, about what the Tab5's clock gave at a 486's pace (centre 440). By the clock the count wobbled
// (centre 408-461, 282 at worst, when the devices' poll or the other core's work fell into the loop), which is a
// stick that twitches; counted, a still stick reads the same every time.
#pragma once
#include <stdint.h>

volatile int t386_joy_on;                         // a joystick is plugged in
volatile uint8_t t386_joy_pos[2] = { 128, 128 };  // X (0 left .. 255 right), Y (0 forward/up .. 255 back/down)
volatile uint8_t t386_joy_btn;                    // bit 0: the first button down, bit 1: the second
volatile uint32_t t386_joy_reads, t386_joy_writes;   // (serial "joy")
static uint32_t t386_joy_n = 1u << 30;   // reads since the last write
static uint32_t t386_joy_end[2];         // ... at which X's and Y's bits drop (the stick's place at that write)
#define T386_JOY_READS(pos) (16 + (pos) * 3u)

static u8 (*t386_joy_prev_read8)(void*, int);
static void (*t386_joy_prev_write8)(void*, int, u8);
static u8 t386_joy_read8(void* o, int port) {
    if (port != 0x201 || !t386_joy_on) return t386_joy_prev_read8(o, port);
    const uint32_t n = t386_joy_n;
    if (n < 1u << 30) t386_joy_n = n + 1;
    ++t386_joy_reads;
    return 0xcc | (~t386_joy_btn & 3) << 4 | (n < t386_joy_end[0]) | (n < t386_joy_end[1]) << 1;
}
static void t386_joy_write8(void* o, int port, u8 val) {
    if (port != 0x201 || !t386_joy_on) {
        t386_joy_prev_write8(o, port, val);
        return;
    }
    t386_joy_n = 0;
    t386_joy_end[0] = T386_JOY_READS(t386_joy_pos[0]);
    t386_joy_end[1] = T386_JOY_READS(t386_joy_pos[1]);
    ++t386_joy_writes;
}
static void t386_joy_hooks(CPU_CB* cb) {
    t386_joy_prev_read8 = cb->io_read8;
    t386_joy_prev_write8 = cb->io_write8;
    cb->io_read8 = t386_joy_read8;
    cb->io_write8 = t386_joy_write8;
}
