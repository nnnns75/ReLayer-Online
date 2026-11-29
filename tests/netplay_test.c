/*
 * Test of the online protocol (port/pc/netplay.c) without the game: two copies of a small deterministic
 * "machine" play against each other on this PC, each pressing its own pseudo-random controls.
 * Both must end with the same memory, and netplay's own memory comparison must never report a difference.
 *
 * Build (Linux or MinGW):  cc -O2 -DNETPLAY_LOG=test_log -Iport/pc tests/netplay_test.c port/pc/netplay.c -o netplay_test
 * Run:                     ./netplay_test host 7711 & ./netplay_test join 127.0.0.1:7711
 * Bad connection:          FGT_NET_SIM=40,20,15 (delay ms, jitter ms, % lost) on either or both.
 * NETPLAY_TEST_CORRUPT=1 on the joiner changes one byte of its memory at frame 200: both must report it.
 * Options after the address: frames (default 1800), delay (default 3), pause frame (the host's menu opens
 * there for one second; 0 = never).
 */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <unistd.h>
#else
#include <windows.h>
#define usleep(us) Sleep((us) / 1000)
#endif

static char g_role[8];
void test_log(const char *fmt, ...) {
    va_list a;
    va_start(a, fmt);
    fprintf(stderr, "[%s] ", g_role);
    vfprintf(stderr, fmt, a);
    fputc('\n', stderr);
    va_end(a);
}
#include "netplay.h"

static uint8_t g_ram[1 << 16];
static uint8_t g_eeprom[2048];
static int g_unlock, g_uncensored;

static int g_finished;      /* all frames played: the other copy leaving now is normal */
static void ended(const char *why) { test_log("ENDED: %s", why); exit(g_finished ? 0 : 2); }

static uint64_t fnv(const uint8_t *p, size_t n) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

/* one frame of the "machine": mixes both players' controls, the EEPROM and the clock into memory */
static void machine_frame(uint32_t frame, const uint32_t in[2]) {
    int y, mo, d, wd, h, mi, s;
    netplay_local_time(frame, &y, &mo, &d, &wd, &h, &mi, &s);
    uint64_t x = fnv(g_ram + (frame * 64u) % sizeof g_ram, 64) ^ in[0] * 0x9E3779B1u ^ (uint64_t)in[1] << 32;
    x ^= (uint64_t)(y * 372 + mo * 31 + d) << 20 ^ (uint64_t)(h * 3600 + mi * 60 + s) ^ g_eeprom[frame % 2048] ^ (uint64_t)g_unlock << 7;
    for (int k = 0; k < 8; k++) g_ram[(frame * 8u + (uint32_t)k + (uint32_t)(x >> 50)) % sizeof g_ram] ^= (uint8_t)(x >> (k * 8));
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "usage: netplay_test host PORT | join ADDR:PORT  [frames] [delay] [pause_frame]\n"); return 1; }
    const int host = !strcmp(argv[1], "host");
    snprintf(g_role, sizeof g_role, "%s", host ? "host" : "join");
    const uint32_t frames = argc > 3 ? (uint32_t)atoi(argv[3]) : 1800;
    NetplayOptions opt = {0};
    opt.host = host;
    opt.delay = argc > 4 ? atoi(argv[4]) : 3;
    const uint32_t pause_at = argc > 5 ? (uint32_t)atoi(argv[5]) : 0;
    if (host) opt.port = atoi(argv[2]);
    else opt.join = argv[2];

    /* the two copies start different: the joiner must end up with the host's EEPROM and options */
    for (int i = 0; i < 2048; i++) g_eeprom[i] = (uint8_t)(host ? i * 7 + 3 : 0xFF);
    g_unlock = host ? 1 : 0;
    g_uncensored = host ? 0 : 1;
    const uint64_t ee_before = fnv(g_eeprom, sizeof g_eeprom);

    NetGame game = {0};
    game.content = 0x1234567890ABCDEFull;
    game.eeprom = g_eeprom; game.eeprom_size = sizeof g_eeprom;
    game.unlock_all = &g_unlock; game.uncensored = &g_uncensored;
    game.ram = g_ram; game.ram_size = sizeof g_ram;
    game.ended = ended;
    game.headless = 1;
    char err[256];
    if (!netplay_start(&opt, &game, err, sizeof err)) { test_log("start failed: %s", err); return 1; }
    test_log("eeprom %s, unlock %d, uncensored %d", fnv(g_eeprom, sizeof g_eeprom) == ee_before ? "kept" : "received", g_unlock, g_uncensored);

    uint64_t rng = host ? 0x1111 : 0x2222;
    for (uint32_t f = 1; f <= frames; f++) {
        rng ^= rng << 13; rng ^= rng >> 7; rng ^= rng << 17;
        const uint32_t local = (uint32_t)(rng >> 40) & 0x1FFFFu;   /* player bits + coin */
        uint32_t in[2];
        netplay_frame(f, local, in);
        machine_frame(f, in);
        if (!host && f == 200 && getenv("NETPLAY_TEST_CORRUPT")) g_ram[123] ^= 1;   /* checks the out-of-step detection */
        if (host && pause_at && f == pause_at) {   /* the host opens its menu for a second */
            test_log("pausing at frame %u", f);
            for (int i = 0; i < 100; i++) { netplay_idle(); usleep(10000); }
        }
        usleep(16667);                             /* about 60 frames a second, like the game */
    }
    g_finished = 1;
    printf("%s RESULT %016llx\n", g_role, (unsigned long long)fnv(g_ram, sizeof g_ram));
    fflush(stdout);
    for (int i = 0; i < 300; i++) { netplay_idle(); usleep(10000); }   /* 3 s: let the other side finish too */
    netplay_shutdown();
    return 0;
}
