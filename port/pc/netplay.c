/*
 * Online play: delay-based lockstep over a direct UDP link (netplay.h, docs/ONLINE.md).
 *
 * Frames and controls. The game calls netplay_frame() once per frame, before the frame runs. A player's
 * controls read before frame F are used for frame F + delay, and sent at once: with a connection faster
 * than the delay the other side already has them when it gets there, and nobody waits. Frames 1..delay
 * have no controls (both sides agree on that). Every input packet repeats all the controls the other side
 * has not acknowledged yet, so a lost packet costs nothing but the next one.
 *
 * Same game on both sides. The host checks the joiner has the same game files and the same build, then
 * gives it its EEPROM (settings, high scores), its options (unlock all / uncensored) and its clock. From
 * there both copies run the same machine with the same controls. Once a second both compare a fingerprint
 * of main RAM: if they ever differ the log says so (and the player is told once).
 *
 * The protocol is the same as the Hyper Neo Geo 64 ports' (ReBuriki / SamuRecomp netplay), without the
 * rollback: Fighting Layer's machine has no save states, so a late packet means a short wait.
 */
#ifdef _WIN32
#if !defined(_WIN32_WINNT) || _WIN32_WINNT < 0x0600
#undef _WIN32_WINNT
#define _WIN32_WINNT 0x0600     /* inet_pton / inet_ntop (Windows Vista and later) */
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef int socklen_t;
#define CLOSESOCK closesocket
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int SOCKET;
#define INVALID_SOCKET (-1)
#define CLOSESOCK close
#endif

#include "netplay.h"
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef NETPLAY_LOG
#include "../core/log.h"
#define NETPLAY_LOG rt_log
#else
void NETPLAY_LOG(const char *fmt, ...);
#endif

#define MAGIC       0x314E4C52u     /* "RLN1" */
#define PROTO       1u
#define BUILD       "ReLayer-Online netplay 1"   /* change whenever the emulation's behaviour changes */
#define HIST        1024u           /* frames of controls remembered (a power of two) */
#define CHECK_EVERY 60u             /* frames between the two games comparing their memory */
#define FRAME_MS    (1000.0 / 60.0)
#define TIMEOUT_MS  10000.0
#define MAX_SEND    64u             /* controls per packet */

enum { T_HELLO = 1, T_CONFIG, T_EEPROM, T_READY, T_START, T_INPUT, T_BYE };

#pragma pack(push, 1)
typedef struct { uint32_t magic; uint8_t type; } Hdr;
typedef struct { Hdr h; uint32_t proto; uint64_t content; char build[32]; } Hello;
typedef struct { Hdr h; uint8_t ok, delay, unlock, uncensored; int64_t clock; uint16_t eeprom_size; char reason[120]; } Config;
typedef struct { Hdr h; uint16_t size; uint8_t data[NETPLAY_EEPROM_MAX]; } Eeprom;
typedef struct { uint32_t frame; uint32_t hash_lo, hash_hi; } Check;
typedef struct {
    Hdr h;
    uint32_t frame;        /* the sender's current frame */
    uint32_t ack;          /* the sender has the receiver's controls up to this frame */
    uint32_t first;        /* frame of in[0] */
    uint32_t t_send;       /* sender's clock (ms), echoed back for the ping */
    uint32_t t_echo;       /* the receiver's t_send most recently seen, and */
    uint16_t hold;         /*   how long ago that was (ms) */
    uint8_t count, idle;   /* idle: the sender's game is paused (its menu is open) */
    Check checks[3];       /* the sender's latest memory fingerprints */
    uint32_t in[MAX_SEND];
} InputPkt;
#pragma pack(pop)

/* ---------------------------------------------------------------- time */
static double now_ms(void) {
#ifdef _WIN32
    static LARGE_INTEGER freq, start;
    LARGE_INTEGER t;
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start); }
    QueryPerformanceCounter(&t);
    return (double)(t.QuadPart - start.QuadPart) * 1000.0 / (double)freq.QuadPart;
#else
    static double start = -1;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    double t = (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec / 1e6;
    if (start < 0) start = t;
    return t - start;
#endif
}
static void sleep_ms(int ms) {
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    usleep((useconds_t)ms * 1000);
#endif
}

/* Days since 1970-01-01 for a civil date, and back (H. Hinnant's algorithms): the agreed clock is kept as
 * seconds, without depending on the C library's time zone handling. */
static int64_t days_from_civil(int y, int m, int d) {
    y -= m <= 2;
    const int64_t era = (y >= 0 ? y : y - 399) / 400;
    const int64_t yoe = y - era * 400;
    const int64_t doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return era * 146097 + doe - 719468;
}
static void civil_from_days(int64_t z, int *y, int *m, int *d) {
    z += 719468;
    const int64_t era = (z >= 0 ? z : z - 146096) / 146097;
    const int64_t doe = z - era * 146097;
    const int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const int64_t mp = (5 * doy + 2) / 153;
    *d = (int)(doy - (153 * mp + 2) / 5 + 1);
    *m = (int)(mp < 10 ? mp + 3 : mp - 9);
    *y = (int)(yoe + era * 400 + (*m <= 2));
}
/* this PC's local time, as seconds since 1970 */
static int64_t local_clock(void) {
#ifdef _WIN32
    SYSTEMTIME t;
    GetLocalTime(&t);
    return days_from_civil(t.wYear, t.wMonth, t.wDay) * 86400 + t.wHour * 3600 + t.wMinute * 60 + t.wSecond;
#else
    time_t now = time(NULL);
    struct tm lt;
    localtime_r(&now, &lt);
    return days_from_civil(lt.tm_year + 1900, lt.tm_mon + 1, lt.tm_mday) * 86400 + lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec;
#endif
}

/* ---------------------------------------------------------------- the link */
static SOCKET g_sock = INVALID_SOCKET;
static struct sockaddr_in g_peer;
static int g_have_peer;

/* FGT_NET_SIM=delay_ms,jitter_ms,loss_percent[,seed]: a bad connection for tests, applied to what this copy
 * sends. */
static struct { int on; double delay, jitter, loss; uint64_t rng; } g_sim = {0, 0, 0, 0, 0x9E3779B97F4A7C15ull};
#define SIM_MAX 512
static struct { double at; int len; uint8_t data[sizeof(InputPkt)]; } g_delayed[SIM_MAX];
static int g_ndelayed;
static double sim_rand(void) {
    g_sim.rng ^= g_sim.rng << 13; g_sim.rng ^= g_sim.rng >> 7; g_sim.rng ^= g_sim.rng << 17;
    return (double)(g_sim.rng >> 11) / (double)(1ull << 53);
}
static void raw_send(const void *p, int len) {
    if (g_have_peer) sendto(g_sock, (const char *)p, len, 0, (const struct sockaddr *)&g_peer, sizeof g_peer);
}
static void send_pkt(const void *p, int len) {
    if (!g_sim.on || len > (int)sizeof g_delayed[0].data) { raw_send(p, len); return; }
    if (sim_rand() * 100.0 < g_sim.loss) return;
    if (g_ndelayed == SIM_MAX) return;
    g_delayed[g_ndelayed].at = now_ms() + g_sim.delay + sim_rand() * g_sim.jitter;
    g_delayed[g_ndelayed].len = len;
    memcpy(g_delayed[g_ndelayed].data, p, (size_t)len);
    g_ndelayed++;
}
static void flush_sim(void) {
    const double t = now_ms();
    for (int i = 0; i < g_ndelayed;) {
        if (g_delayed[i].at <= t) {
            raw_send(g_delayed[i].data, g_delayed[i].len);
            g_delayed[i] = g_delayed[--g_ndelayed];
        } else i++;
    }
}
static int recv_pkt(uint8_t *buf, int cap, struct sockaddr_in *from) {
    socklen_t fl = sizeof *from;
    const int got = (int)recvfrom(g_sock, (char *)buf, cap, 0, (struct sockaddr *)from, &fl);
    return got > 0 ? got : 0;     /* nothing waiting, or an error such as "port unreachable" from an earlier send */
}
static int same_addr(const struct sockaddr_in *a, const struct sockaddr_in *b) {
    return a->sin_addr.s_addr == b->sin_addr.s_addr && a->sin_port == b->sin_port;
}
static Hdr hdr(uint8_t type) { Hdr h; h.magic = MAGIC; h.type = type; return h; }

/* ---------------------------------------------------------------- the session */
static struct {
    int active, host, delay, peer_left, peer_idle;
    int64_t clock;
    NetGame game;
    uint32_t local[HIST], remote[HIST];
    uint32_t local_have;           /* our controls are known up to this frame */
    uint32_t remote_have;          /* theirs have arrived up to this frame */
    uint32_t peer_ack;             /* they have ours up to this frame */
    uint32_t sampled;              /* newest frame our controls were read for */
    uint32_t frame;                /* the frame being played */
    uint32_t peer_frame; double peer_frame_at;
    uint32_t echo_t; double echo_at;
    double rtt, last_recv;
    Check mine[16], theirs[16];
    uint32_t mine_n, theirs_n, compared, checks_ok, checks_bad, first_bad;
    uint32_t waits; double wait_ms;
} n;

static uint64_t ram_fingerprint(const uint8_t *p, uint32_t size) {
    /* four interleaved FNV-style lanes over 64-bit words (fast: this runs on 4 MB once a second) */
    uint64_t h[4] = {1469598103934665603ull, 0x9E3779B97F4A7C15ull, 0xC2B2AE3D27D4EB4Full, 0x165667B19E3779F9ull};
    for (uint32_t i = 0; i + 32 <= size; i += 32) {
        uint64_t w[4];
        memcpy(w, p + i, 32);
        for (int k = 0; k < 4; k++) h[k] = (h[k] ^ w[k]) * 1099511628211ull;
    }
    return h[0] ^ (h[1] * 3) ^ (h[2] * 5) ^ (h[3] * 7);
}

static void compare_checks(void) {
    for (uint32_t i = 0; i < 16; i++) {
        const Check *a = &n.mine[i];
        if (!a->frame || a->frame <= n.compared) continue;
        for (uint32_t j = 0; j < 16; j++) {
            if (n.theirs[j].frame != a->frame) continue;
            if (n.theirs[j].hash_lo == a->hash_lo && n.theirs[j].hash_hi == a->hash_hi) n.checks_ok++;
            else if (!n.checks_bad++) {
                n.first_bad = a->frame;
                NETPLAY_LOG("netplay: OUT OF STEP: the two games' memory differs at frame %u", a->frame);
                if (n.game.notice) n.game.notice("Online: the two games are out of step");
            }
            if (a->frame > n.compared) n.compared = a->frame;
        }
    }
}

static void handle(const uint8_t *buf, int len) {
    Hdr h;
    if (len < (int)sizeof h) return;
    memcpy(&h, buf, sizeof h);
    if (h.magic != MAGIC) return;
    if (h.type == T_BYE) { n.peer_left = 1; return; }
    if (h.type != T_INPUT) return;
    InputPkt p;
    const int fixed = (int)offsetof(InputPkt, in);
    if (len < fixed) return;
    memset(&p, 0, sizeof p);
    memcpy(&p, buf, (size_t)(len < (int)sizeof p ? len : (int)sizeof p));
    if (p.count > MAX_SEND || len < fixed + (int)p.count * 4) return;
    const double t = now_ms();
    n.last_recv = t;
    n.peer_idle = p.idle;
    if (p.frame >= n.peer_frame) { n.peer_frame = p.frame; n.peer_frame_at = t; }
    if (p.ack > n.peer_ack && p.ack <= n.local_have) n.peer_ack = p.ack;
    if (p.t_echo) {
        const double sample = (double)(uint32_t)((uint32_t)t - p.t_echo) - p.hold;
        if (sample >= 0 && sample < 5000) n.rtt = n.rtt < 0 ? sample : n.rtt * 0.9 + sample * 0.1;
    }
    n.echo_t = p.t_send; n.echo_at = t;
    for (uint32_t i = 0; i < p.count; i++) {
        const uint32_t f = p.first + i;
        if (f != n.remote_have + 1) continue;          /* already have it, or a gap (it will be sent again) */
        n.remote[f % HIST] = p.in[i];
        n.remote_have = f;
    }
    for (int i = 0; i < 3; i++) {
        const Check *c = &p.checks[i];
        if (!c->frame) continue;
        int known = 0;
        for (int k = 0; k < 16; k++) known |= n.theirs[k].frame == c->frame;
        if (!known) n.theirs[n.theirs_n++ % 16] = *c;
    }
    compare_checks();
}

static void poll_net(void) {
    flush_sim();
    uint8_t buf[2048];
    struct sockaddr_in from;
    for (int got; (got = recv_pkt(buf, sizeof buf, &from)) > 0;)
        if (g_have_peer && same_addr(&from, &g_peer)) handle(buf, got);
}

static void send_inputs(uint32_t frame, int idle) {
    InputPkt p;
    memset(&p, 0, sizeof p);
    p.h = hdr(T_INPUT);
    const double t = now_ms();
    p.frame = frame;
    p.ack = n.remote_have;
    p.first = n.peer_ack + 1;
    uint32_t count = n.local_have - n.peer_ack;
    if (count > MAX_SEND) count = MAX_SEND;
    p.count = (uint8_t)count;
    p.idle = (uint8_t)idle;
    for (uint32_t i = 0; i < count; i++) p.in[i] = n.local[(p.first + i) % HIST];
    p.t_send = (uint32_t)t ? (uint32_t)t : 1;
    p.t_echo = n.echo_t;
    double hold = t - n.echo_at;
    p.hold = (uint16_t)(hold < 0 ? 0 : hold > 65535 ? 65535 : hold);
    for (uint32_t i = 0; i < 3 && i < n.mine_n; i++) p.checks[i] = n.mine[(n.mine_n - 1 - i) % 16];
    send_pkt(&p, (int)offsetof(InputPkt, in) + (int)count * 4);
}

static void bye(void) {
    if (!g_have_peer) return;
    Hdr b = hdr(T_BYE);
    for (int i = 0; i < 3; i++) raw_send(&b, sizeof b);
}

static void report(void) {
    NETPLAY_LOG("netplay: %s, delay %d: waited %u times (%.0f ms in all), ping %.0f ms",
                n.host ? "host" : "joined", n.delay, n.waits, n.wait_ms, n.rtt < 0 ? 0.0 : n.rtt);
    if (n.checks_bad)
        NETPLAY_LOG("netplay: memory compared %u times: %u the same, %u different (first at frame %u)",
                    n.checks_ok + n.checks_bad, n.checks_ok, n.checks_bad, n.first_bad);
    else
        NETPLAY_LOG("netplay: memory compared %u times: always the same", n.checks_ok);
}

void netplay_shutdown(void) {
    static int done;
    if (done || !n.active) return;
    done = 1;
    report();
    bye();
}

static void stop(const char *why) {
    NETPLAY_LOG("netplay: %s (frame %u)", why, n.frame);
    netplay_shutdown();
    if (n.game.wait_end) n.game.wait_end();
    n.game.ended(why);
    exit(1);                       /* ended() does not return; just in case */
}

/* Keep the faster copy from running ahead of the other: sleep a little when we are ahead of where the
 * other player is now (their last frame plus the time since, minus half the ping). */
static void pace(uint32_t frame) {
    if (n.rtt < 0 || !n.peer_frame || n.peer_idle) return;
    const double theirs = n.peer_frame + (now_ms() - n.peer_frame_at + n.rtt / 2) / FRAME_MS;
    const double ahead = (double)frame - theirs;
    if (ahead > 0.5) sleep_ms((int)(ahead * 3.0 > 8.0 ? 8.0 : ahead * 3.0));
}

void netplay_frame(uint32_t frame, uint32_t local, uint32_t out[2]) {
    out[0] = out[1] = 0;
    if (!n.active) return;
    n.frame = frame;
    if (n.sampled < frame) {                           /* first time at this frame: our controls, for frame + delay */
        n.sampled = frame;
        pace(frame);
        for (uint32_t f = n.local_have + 1; f <= frame + (uint32_t)n.delay; f++) n.local[f % HIST] = local;
        if (frame + (uint32_t)n.delay > n.local_have) n.local_have = frame + (uint32_t)n.delay;
    }
    if (frame % CHECK_EVERY == 0 && n.game.ram) {      /* the machine as it is before this frame: the same on both sides */
        const uint64_t h = ram_fingerprint(n.game.ram, n.game.ram_size);
        Check c = {frame, (uint32_t)h, (uint32_t)(h >> 32)};
        n.mine[n.mine_n++ % 16] = c;
        compare_checks();
    }
    send_inputs(frame, 0);

    const double t0 = now_ms();
    double resent = t0;
    int waited = 0, shown = 0;
    for (;;) {
        poll_net();
        if (n.peer_left) stop("The other player left the game.");
        if (frame <= n.remote_have) break;             /* their controls are here */
        waited = 1;
        const double t = now_ms();
        if (t - resent > 8) { send_inputs(frame, 0); resent = t; }
        if (t - n.last_recv > TIMEOUT_MS) stop("The connection to the other player was lost.");
        if (t - t0 > 300 && n.game.wait && !n.game.headless) {   /* long enough to be worth saying */
            n.game.wait("ONLINE", n.peer_idle ? "The other player has paused the game." : "Waiting for the other player\xE2\x80\xA6");
            shown = 1;
        } else sleep_ms(1);
    }
    if (shown && n.game.wait_end) n.game.wait_end();
    if (waited) { n.waits++; n.wait_ms += now_ms() - t0; }
    const uint32_t mine = n.local[frame % HIST], theirs = n.remote[frame % HIST];
    out[n.host ? 0 : 1] = mine;
    out[n.host ? 1 : 0] = theirs;
}

void netplay_idle(void) {
    if (!n.active) return;
    static double last;
    poll_net();
    if (n.peer_left) stop("The other player left the game.");
    if (now_ms() - last > 50) { last = now_ms(); send_inputs(n.frame, 1); }
}

int netplay_active(void) { return n.active; }
int netplay_is_host(void) { return n.host; }

void netplay_local_time(uint32_t frame, int *y, int *mo, int *d, int *wd, int *h, int *mi, int *s) {
    const int64_t t = n.clock + frame / 60;
    int64_t days = t / 86400, sec = t % 86400;
    if (sec < 0) { sec += 86400; days--; }
    civil_from_days(days, y, mo, d);
    *wd = (int)((days % 7 + 11) % 7);          /* 1970-01-01 was a Thursday (4); 0 = Sunday */
    *h = (int)(sec / 3600); *mi = (int)(sec / 60 % 60); *s = (int)(sec % 60);
}

const char *netplay_status(void) {
    static char s[128];
    if (!n.active) return "";
    if (n.rtt < 0) snprintf(s, sizeof s, "Player %d, connected", n.host ? 1 : 2);
    else snprintf(s, sizeof s, "Player %d  \xC2\xB7  ping %.0f ms  \xC2\xB7  delay %d", n.host ? 1 : 2, n.rtt, n.delay);
    return s;
}

static int net_init(void) {
#ifdef _WIN32
    static int started;
    WSADATA wsa;
    if (!started && WSAStartup(MAKEWORD(2, 2), &wsa)) return 0;
    started = 1;
#endif
    return 1;
}

const char *netplay_local_address(void) {
    static char ip[64] = "unknown";
    static double checked = -1e9;
    if (now_ms() - checked < 5000) return ip;
    checked = now_ms();
    if (!net_init()) return ip;
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s != INVALID_SOCKET) {
        struct sockaddr_in to, me;
        memset(&to, 0, sizeof to); memset(&me, 0, sizeof me);
        to.sin_family = AF_INET; to.sin_port = htons(53);
        inet_pton(AF_INET, "192.0.2.1", &to.sin_addr);   /* nothing is sent: this only picks the outgoing interface */
        socklen_t len = sizeof me;
        if (!connect(s, (struct sockaddr *)&to, sizeof to) && !getsockname(s, (struct sockaddr *)&me, &len) && me.sin_addr.s_addr)
            inet_ntop(AF_INET, &me.sin_addr, ip, sizeof ip);
        CLOSESOCK(s);
    }
    return ip;
}

static int fail(char *err, int size, const char *msg) {
    snprintf(err, (size_t)size, "%s", msg);
    if (g_sock != INVALID_SOCKET) { CLOSESOCK(g_sock); g_sock = INVALID_SOCKET; }
    g_have_peer = 0;
    if (n.game.wait_end) n.game.wait_end();
    return 0;
}

int netplay_start(const NetplayOptions *opt, const NetGame *game, char *err, int err_size) {
    char reason[200];
    err[0] = 0;
    n.game = *game;
    n.rtt = -1;
    if (game->eeprom_size > NETPLAY_EEPROM_MAX) return fail(err, err_size, "Internal error: EEPROM too large.");
    {
        const char *e = getenv("FGT_NET_SIM");
        unsigned long long seed = 0;
        if (e && sscanf(e, "%lf,%lf,%lf,%llu", &g_sim.delay, &g_sim.jitter, &g_sim.loss, &seed) >= 1) {
            g_sim.on = 1;
            g_sim.rng ^= seed * 0x2545F4914F6CDD1Dull + (uint64_t)(opt->host ? 1 : 2);
            NETPLAY_LOG("netplay: simulated connection: %.0f ms + up to %.0f ms, %.0f%% of packets lost", g_sim.delay, g_sim.jitter, g_sim.loss);
        }
    }
    if (!net_init()) return fail(err, err_size, "Windows networking could not be started.");
    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock == INVALID_SOCKET) return fail(err, err_size, "A network connection could not be opened.");
#ifdef _WIN32
    u_long nonblocking = 1;
    ioctlsocket(g_sock, FIONBIO, &nonblocking);
#else
    fcntl(g_sock, F_SETFL, fcntl(g_sock, F_GETFL, 0) | O_NONBLOCK);
#endif
    const int port = opt->port > 0 ? opt->port : NETPLAY_DEFAULT_PORT;
    uint8_t buf[sizeof(Eeprom) + 64];
    struct sockaddr_in from;
    const double t0 = now_ms();

    if (opt->host) {
        struct sockaddr_in me;
        memset(&me, 0, sizeof me);
        me.sin_family = AF_INET; me.sin_addr.s_addr = htonl(INADDR_ANY); me.sin_port = htons((unsigned short)port);
        if (bind(g_sock, (struct sockaddr *)&me, sizeof me)) {
            snprintf(reason, sizeof reason, "Port %d is already in use on this PC,\nperhaps by another copy of the game.", port);
            return fail(err, err_size, reason);
        }
        NETPLAY_LOG("netplay: hosting on UDP port %d, waiting for the other player", port);
        char lobby[400];
        snprintf(lobby, sizeof lobby,
                 "Waiting for the other player to join.\n"
                 "On the same network they join:  %s\n"
                 "Over the internet they need your public address, and your\n"
                 "router must forward UDP port %d to this PC.        Esc: cancel", netplay_local_address(), port);
        Config cfg;
        memset(&cfg, 0, sizeof cfg);
        cfg.h = hdr(T_CONFIG);
        cfg.ok = 1;
        cfg.delay = (uint8_t)(opt->delay < 1 ? 1 : opt->delay > 15 ? 15 : opt->delay);
        cfg.unlock = (uint8_t)(game->unlock_all ? *game->unlock_all : 0);
        cfg.uncensored = (uint8_t)(game->uncensored ? *game->uncensored : 0);
        cfg.clock = local_clock();
        cfg.eeprom_size = (uint16_t)game->eeprom_size;
        Eeprom ee;
        memset(&ee, 0, sizeof ee);
        ee.h = hdr(T_EEPROM);
        ee.size = (uint16_t)game->eeprom_size;
        if (game->eeprom) memcpy(ee.data, game->eeprom, (size_t)game->eeprom_size);
        double last = -1e9;
        for (int ready = 0; !ready;) {
            for (int got; (got = recv_pkt(buf, sizeof buf, &from)) > 0;) {
                Hdr h;
                if (got < (int)sizeof h) continue;
                memcpy(&h, buf, sizeof h);
                if (h.magic != MAGIC) continue;
                if (h.type == T_HELLO && got >= (int)sizeof(Hello) && !g_have_peer) {
                    Hello he;
                    memcpy(&he, buf, sizeof he);
                    he.build[sizeof he.build - 1] = 0;
                    Config no;
                    memset(&no, 0, sizeof no);
                    no.h = hdr(T_CONFIG);
                    if (he.proto != PROTO || strcmp(he.build, BUILD))
                        snprintf(no.reason, sizeof no.reason, "The two players have different versions of ReLayer-Online.");
                    else if (he.content != game->content)
                        snprintf(no.reason, sizeof no.reason, "The two players' game files differ\n(a different fgtlayer.zip, or modified files).");
                    if (no.reason[0]) {
                        NETPLAY_LOG("netplay: turned a player away: %s", no.reason);
                        sendto(g_sock, (const char *)&no, sizeof no, 0, (struct sockaddr *)&from, sizeof from);
                        continue;
                    }
                    g_peer = from; g_have_peer = 1;
                    char ip[64] = "";
                    inet_ntop(AF_INET, &from.sin_addr, ip, sizeof ip);
                    NETPLAY_LOG("netplay: a player is joining from %s", ip);
                } else if (h.type == T_READY && g_have_peer && same_addr(&from, &g_peer)) ready = 1;
            }
            if (g_have_peer && now_ms() - last > 200) {
                last = now_ms();
                raw_send(&cfg, sizeof cfg);
                raw_send(&ee, (int)offsetof(Eeprom, data) + game->eeprom_size);
            }
            if (game->headless && now_ms() - t0 > 60000) return fail(err, err_size, "Nobody joined.");
            if (game->wait && !game->headless) { if (game->wait("HOSTING AN ONLINE GAME", lobby)) return fail(err, err_size, ""); }
            else sleep_ms(5);
        }
        Hdr start = hdr(T_START);
        for (int i = 0; i < 3; i++) raw_send(&start, sizeof start);
        n.delay = cfg.delay; n.clock = cfg.clock;
    } else {
        char addr[128];
        snprintf(addr, sizeof addr, "%s", opt->join ? opt->join : "");
        int jport = port;
        char *colon = strrchr(addr, ':');
        if (colon) { jport = atoi(colon + 1); *colon = 0; }
        char *a = addr;
        while (*a == ' ') a++;
        for (char *e = a + strlen(a); e > a && e[-1] == ' ';) *--e = 0;
        if (!*a) return fail(err, err_size, "No address to join: type the host's address on the ONLINE page.");
        struct addrinfo hints, *res = NULL;
        memset(&hints, 0, sizeof hints);
        hints.ai_family = AF_INET; hints.ai_socktype = SOCK_DGRAM;
        char port_s[16];
        snprintf(port_s, sizeof port_s, "%d", jport);
        if (getaddrinfo(a, port_s, &hints, &res) || !res) {
            snprintf(reason, sizeof reason, "The address \"%s\" was not found.", a);
            return fail(err, err_size, reason);
        }
        memcpy(&g_peer, res->ai_addr, sizeof g_peer);
        freeaddrinfo(res);
        g_have_peer = 1;
        NETPLAY_LOG("netplay: joining %s, port %d", a, jport);
        char lobby[240];
        snprintf(lobby, sizeof lobby, "Looking for the game at  %s  (port %d).\nThe host should be on the waiting screen.        Esc: cancel", a, jport);
        Hello he;
        memset(&he, 0, sizeof he);
        he.h = hdr(T_HELLO);
        he.proto = PROTO; he.content = game->content;
        snprintf(he.build, sizeof he.build, "%s", BUILD);
        Config cfg;
        memset(&cfg, 0, sizeof cfg);
        static Eeprom ee;
        int have_cfg = 0, have_ee = 0, started = 0;
        double last = -1e9;
        while (!started) {
            for (int got; (got = recv_pkt(buf, sizeof buf, &from)) > 0;) {
                Hdr h;
                if (got < (int)sizeof h || !same_addr(&from, &g_peer)) continue;
                memcpy(&h, buf, sizeof h);
                if (h.magic != MAGIC) continue;
                if (h.type == T_CONFIG && got >= (int)sizeof(Config)) {
                    memcpy(&cfg, buf, sizeof cfg);
                    cfg.reason[sizeof cfg.reason - 1] = 0;
                    if (!cfg.ok) return fail(err, err_size, cfg.reason);
                    have_cfg = 1;
                } else if (h.type == T_EEPROM && got >= (int)offsetof(Eeprom, data)) {
                    memset(&ee, 0, sizeof ee);
                    memcpy(&ee, buf, (size_t)(got < (int)sizeof ee ? got : (int)sizeof ee));
                    if (ee.size == game->eeprom_size && got >= (int)offsetof(Eeprom, data) + ee.size) have_ee = 1;
                } else if ((h.type == T_START || h.type == T_INPUT) && have_cfg && have_ee) started = 1;
            }
            const int all = have_cfg && have_ee;
            if (now_ms() - last > (all ? 100 : 250)) {
                last = now_ms();
                if (all) { Hdr r = hdr(T_READY); raw_send(&r, sizeof r); }
                else raw_send(&he, sizeof he);
            }
            if (now_ms() - t0 > 30000)
                return fail(err, err_size, "There was no answer from that address.\nCheck the address, that the host is on the waiting screen,\nand (over the internet) that their router lets the port through.");
            if (game->wait && !game->headless) { if (game->wait("JOINING AN ONLINE GAME", lobby)) return fail(err, err_size, ""); }
            else sleep_ms(5);
        }
        if (game->eeprom) memcpy(game->eeprom, ee.data, (size_t)game->eeprom_size);
        if (game->unlock_all) *game->unlock_all = cfg.unlock;
        if (game->uncensored) *game->uncensored = cfg.uncensored;
        n.delay = cfg.delay; n.clock = cfg.clock;
    }

    n.host = opt->host;
    n.local_have = n.remote_have = n.peer_ack = (uint32_t)n.delay;   /* frames 1..delay: nothing pressed, by agreement */
    n.last_recv = now_ms();
    n.active = 1;
    atexit(netplay_shutdown);
    NETPLAY_LOG("netplay: connected: %s, input delay %d frames", n.host ? "hosting (player 1)" : "joined (player 2)", n.delay);
    if (game->wait_end) game->wait_end();
    if (game->notice) game->notice(n.host ? "Online: you are player 1" : "Online: you are player 2");
    return 1;
}
