#include "hud.h"
#include <switch.h>
#include <stdio.h>
#include <string.h>

static Mutex lock;
static bool visible;
static char lines[2][64];

void hud_toggle(void)
{
    mutexLock(&lock);
    visible = !visible;
    mutexUnlock(&lock);
}

void hud_update(double fps, double mbps, double rtt, unsigned cap, unsigned ceiling, uint64_t missed)
{
    mutexLock(&lock);
    snprintf(lines[0], sizeof(lines[0]), "%3.0f FPS  RX %4.1f M", fps, mbps);
    if (ceiling)
        snprintf(lines[1], sizeof(lines[1]), "CAP %u/%u RTT %.0f D %llu", cap, ceiling, rtt,
                 (unsigned long long)missed);
    else
        snprintf(lines[1], sizeof(lines[1]), "CAP %u RTT %.0f D %llu", cap, rtt,
                 (unsigned long long)missed);
    mutexUnlock(&lock);
}

static const uint8_t glyph[128][7] = {
    ['0']={14,17,19,21,25,17,14}, ['1']={4,12,4,4,4,4,14},
    ['2']={14,17,1,2,4,8,31}, ['3']={30,1,1,14,1,1,30},
    ['4']={2,6,10,18,31,2,2}, ['5']={31,16,16,30,1,1,30},
    ['6']={14,16,16,30,17,17,14}, ['7']={31,1,2,4,8,8,8},
    ['8']={14,17,17,14,17,17,14}, ['9']={14,17,17,15,1,1,14},
    ['A']={14,17,17,31,17,17,17}, ['C']={14,17,16,16,16,17,14},
    ['D']={30,17,17,17,17,17,30}, ['F']={31,16,16,30,16,16,16},
    ['M']={17,27,21,21,17,17,17}, ['P']={30,17,17,30,16,16,16},
    ['R']={30,17,17,30,20,18,17}, ['S']={15,16,16,14,1,1,30},
    ['T']={31,4,4,4,4,4,4}, ['X']={17,17,10,4,10,17,17},
    ['.']={0,0,0,0,0,0,4}, ['/']={1,1,2,4,8,16,16},
};

bool hud_snapshot(uint8_t pixels[HUD_WIDTH * HUD_HEIGHT])
{
    char copy[2][64];
    mutexLock(&lock);
    bool enabled = visible;
    if (enabled)
        memcpy(copy, lines, sizeof(copy));
    mutexUnlock(&lock);
    if (!enabled)
        return false;
    memset(pixels, 20, HUD_WIDTH * HUD_HEIGHT);
    for (unsigned line = 0; line < 2; ++line) {
        for (unsigned i = 0; i < 26 && copy[line][i]; ++i) {
            unsigned character = (unsigned char)copy[line][i];
            if (character >= sizeof(glyph) / sizeof(glyph[0]))
                continue;
            for (unsigned y = 0; y < 7; ++y)
                for (unsigned x = 0; x < 5; ++x)
                    if (glyph[character][y] & (16U >> x))
                        pixels[(4 + line * 10 + y) * HUD_WIDTH + 4 + i * 6 + x] = 255;
        }
    }
    return true;
}
