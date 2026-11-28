#pragma once
/*
 * Online play for two players over a direct UDP link (netplay.c). See docs/ONLINE.md.
 *
 * Delay-based lockstep: both copies run the whole game from power-on with the same EEPROM, options and
 * clock, and feed it the same controls on every frame. Each player's controls are sent to the other at
 * once and used a few frames later (the input delay), so on a connection faster than the delay nobody ever
 * waits. When the other player's controls for a frame have not arrived, the game waits for them. There is
 * no rollback: Fighting Layer's machine has no save states.
 *
 * The protocol (netplay.c) does not depend on the game: the game is reached through NetGame below, so the
 * same file also builds on Linux for tests/netplay_test.c.
 */
#include <stdint.h>

#define NETPLAY_DEFAULT_PORT 7700

typedef struct {
    int host;                     /* --netplay-host [PORT] */
    const char *join;             /* --netplay-join ADDRESS[:PORT] */
    int port;
    int delay;                    /* --netplay-delay N: frames between pressing and the game seeing it (host decides) */
} NetplayOptions;

/* What netplay needs from the game. */
typedef struct {
    uint64_t content;             /* fingerprint of the game files: both players must have the same */
    uint8_t *eeprom;              /* settings / high-score EEPROM: the joiner gets the host's */
    int eeprom_size;              /* at most NETPLAY_EEPROM_MAX */
    int *unlock_all, *uncensored; /* the host's options, given to the joiner */
    const uint8_t *ram;           /* compared between the two copies once a second (out-of-step detection) */
    uint32_t ram_size;
    /* Called about 60 times a second while netplay waits (lobby or the other player): keep the window alive
     * and show `msg`. Returns 1 if the player cancelled (lobby only). */
    int (*wait)(const char *title, const char *msg);
    void (*wait_end)(void);
    /* The online game is over (`why` says why). Does not return. */
    void (*ended)(const char *why);
    void (*notice)(const char *msg);  /* short message on screen (toast) */
    int headless;
} NetGame;

#define NETPLAY_EEPROM_MAX 2048

/* Before the game starts: wait for the other player, check both have the same game and build, and give the
 * joiner the host's EEPROM, options and clock. Returns 0 with a message in err if that fails. */
int  netplay_start(const NetplayOptions *opt, const NetGame *game, char *err, int err_size);

int  netplay_active(void);
int  netplay_is_host(void);

/* Once per frame, before the game runs frame `frame` (1, 2, 3...). `local` is this player's own controls
 * (bits 0-15 player bits, bit 16 coin). Waits if the other player's controls for this frame are not there
 * yet. Fills both players' controls for the frame: out[0] = player 1, out[1] = player 2. */
void netplay_frame(uint32_t frame, uint32_t local, uint32_t out[2]);

/* While this copy stands still on purpose (its pause menu is open): keeps telling the other copy it is
 * there, so that one waits instead of deciding the connection is lost. */
void netplay_idle(void);

/* The agreed clock, advancing with the frame number (60 frames a second). */
void netplay_local_time(uint32_t frame, int *year, int *month, int *day, int *weekday, int *hour, int *minute, int *second);

const char *netplay_status(void);         /* "" when not playing online */
const char *netplay_local_address(void);  /* this PC's address on its own network */
void netplay_shutdown(void);              /* at exit: statistics in the log, goodbye to the other player */
