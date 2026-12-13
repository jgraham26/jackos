#include <stdint.h>
#include "io.h"

extern volatile uint64_t g_ticks;

static uint64_t s_tsc_boot = 0;
static uint64_t s_tsc_mult_ns = 0;

static inline uint64_t rdtsc_ordered(void) {
    uint32_t lo, hi;
    __asm__ volatile("lfence; rdtsc" : "=a"(lo), "=d"(hi) :: "memory");
    return ((uint64_t)hi << 32) | lo;
}

void tsc_init(void) {
    /* PIT frequency = 1,193,182 Hz -> 11,932 ticks = ~10.00015 ms (10,000,151 ns) */
    const uint16_t pit_ticks = 11932;

    /* Enable PIT Channel 2 gate (bit 0 = 1), disable speaker output (bit 1 = 0) */
    uint8_t gate = inb(0x61);
    outb(0x61, (gate & ~0x02) | 0x01);

    /* Program PIT Channel 2: mode 0 (one-shot), binary, lobyte/hibyte (0xB0) */
    outb(0x43, 0xB0);
    outb(0x42, (uint8_t)(pit_ticks & 0xFF));
    outb(0x42, (uint8_t)((pit_ticks >> 8) & 0xFF));

    /* Reset PIT Channel 2 counter by toggling gate low -> high */
    gate = inb(0x61) & ~0x02;
    outb(0x61, gate & ~0x01);
    outb(0x61, gate | 0x01);

    uint64_t tsc0 = rdtsc_ordered();

    /* Poll PIT Channel 2 OUT pin (bit 5 of port 0x61) until it goes high */
    while ((inb(0x61) & 0x20) == 0) {
        __asm__ volatile("pause");
    }

    uint64_t tsc1 = rdtsc_ordered();

    uint64_t delta_tsc = tsc1 - tsc0;
    if (delta_tsc == 0) delta_tsc = 10000000ULL; /* Fallback 1 GHz */

    /* Fixed-point (<< 22) nanoseconds per TSC tick for 10,000,151 ns elapsed */
    s_tsc_mult_ns = (10000151ULL << 22) / delta_tsc;
    s_tsc_boot = tsc1;
}

uint64_t tsc_get_monotonic_ns(void) {
    if (s_tsc_mult_ns == 0) {
        return g_ticks * 1000000ULL;
    }
    uint64_t elapsed = rdtsc_ordered() - s_tsc_boot;
    return (uint64_t)(((__uint128_t)elapsed * s_tsc_mult_ns) >> 22);
}