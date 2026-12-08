#include "ui.h"
#include <switch.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <stdint.h>
#include <string.h>

enum { WIDTH = 1280, HEIGHT = 720 };
#define BG       RGBA8(24, 26, 33, 255)
#define PANEL    RGBA8(36, 39, 49, 255)
#define LINE     RGBA8(57, 63, 77, 255)
#define WHITE    RGBA8(236, 239, 248, 255)
#define MUTED    RGBA8(170, 179, 200, 255)
#define ACCENT   RGBA8(122, 222, 210, 255)
#define BRAND    RGBA8(199, 92, 250, 255)
#define SELECTED RGBA8(46, 64, 66, 255)

static struct {
    Framebuffer buffer;
    uint8_t *pixels;
    uint32_t stride;
    unsigned cursor, row;
    bool open, pl_open, unavailable, console_open;
    FT_Library library;
    FT_Face face;
} ui;

static void rect(unsigned x, unsigned y, unsigned w, unsigned h, uint32_t color)
{
    if (x >= WIDTH || y >= HEIGHT)
        return;
    if (w > WIDTH - x) w = WIDTH - x;
    if (h > HEIGHT - y) h = HEIGHT - y;
    for (unsigned row = y; row < y + h; ++row) {
        uint32_t *out = (uint32_t *)(ui.pixels + row * ui.stride);
        for (unsigned col = x; col < x + w; ++col)
            out[col] = color;
    }
}

static uint32_t blend(uint32_t fg, uint32_t bg, unsigned alpha)
{
    uint32_t rb = ((fg & 0x00ff00ffU) * alpha + (bg & 0x00ff00ffU) * (256 - alpha)) >> 8;
    uint32_t g = ((fg & 0x0000ff00U) * alpha + (bg & 0x0000ff00U) * (256 - alpha)) >> 8;
    return 0xff000000U | (rb & 0x00ff00ffU) | (g & 0x0000ff00U);
}

static unsigned text(unsigned left, unsigned baseline, unsigned size, const char *label,
                     uint32_t color, unsigned width)
{
    if (FT_Set_Pixel_Sizes(ui.face, 0, size))
        return 0;
    unsigned x = left;
    for (const unsigned char *s = (const unsigned char *)label; *s; ++s) {
        if (FT_Load_Char(ui.face, *s, FT_LOAD_RENDER))
            continue;
        FT_GlyphSlot g = ui.face->glyph;
        unsigned advance = (unsigned)(g->advance.x >> 6);
        if (x - left + advance > width)
            break;
        if (g->bitmap.pixel_mode == FT_PIXEL_MODE_GRAY && g->bitmap.pitch > 0) {
            for (unsigned row = 0; row < g->bitmap.rows; ++row) {
                int y = (int)baseline - g->bitmap_top + (int)row;
                if (y < 0 || y >= HEIGHT)
                    continue;
                uint32_t *out = (uint32_t *)(ui.pixels + (unsigned)y * ui.stride);
                for (unsigned col = 0; col < g->bitmap.width; ++col) {
                    int dest = (int)x + g->bitmap_left + (int)col;
                    if (dest < 0 || dest >= WIDTH)
                        continue;
                    unsigned alpha = g->bitmap.buffer[row * g->bitmap.pitch + col];
                    if (alpha)
                        out[dest] = alpha == 255 ? color : blend(color, out[dest], alpha);
                }
            }
        }
        x += advance;
    }
    return x - left;
}

static bool open_font(void)
{
    if (ui.face)
        return true;
    Result result = plInitialize(PlServiceType_User);
    if (R_FAILED(result))
        return false;
    ui.pl_open = true;
    PlFontData font;
    return R_SUCCEEDED(plGetSharedFontByType(&font, PlSharedFontType_Standard)) &&
           !FT_Init_FreeType(&ui.library) &&
           !FT_New_Memory_Face(ui.library, font.address, font.size, 0, &ui.face);
}

bool ui_active(void)
{
    return ui.open;
}

bool ui_begin(const char *title)
{
    if (ui.unavailable)
        return false;
    if (!open_font()) {
        ui.unavailable = true;
        return false;
    }
    if (!ui.open) {
        ui_suspend();
        Result result = framebufferCreate(&ui.buffer, nwindowGetDefault(), WIDTH, HEIGHT,
                                          PIXEL_FORMAT_RGBA_8888, 2);
        if (R_FAILED(result)) {
            ui.unavailable = true;
            return false;
        }
        ui.open = true;
        if (R_FAILED(framebufferMakeLinear(&ui.buffer))) {
            ui_close();
            ui.unavailable = true;
            return false;
        }
    }
    ui.pixels = framebufferBegin(&ui.buffer, &ui.stride);
    if (!ui.pixels) {
        ui_close();
        ui.unavailable = true;
        return false;
    }
    rect(0, 0, WIDTH, HEIGHT, BG);
    rect(0, 0, WIDTH, 72, PANEL);
    rect(54, 24, 26, 25, BRAND);
    rect(60, 29, 14, 12, PANEL);
    rect(64, 45, 7, 8, BRAND);
    text(96, 46, 23, "Parsec Direct", WHITE, 430);
    text(56, 136, 44, title, WHITE, 1150);
    rect(56, 157, 1168, 1, LINE);
    ui.cursor = 180;
    ui.row = 0;
    return true;
}

static void row_icon(unsigned y, bool selected)
{
    uint32_t color = selected ? ACCENT : MUTED;
    rect(78, y + 12, 20, 14, color);
    rect(80, y + 14, 16, 10, selected ? SELECTED : PANEL);
    rect(86, y + 26, 4, 4, color);
}

void ui_row(bool focused, const char *label, const char *value)
{
    unsigned y = ui.cursor + ui.row++ * 53;
    if (y + 46 >= 660)
        return;
    rect(56, y, 1168, 46, focused ? SELECTED : PANEL);
    if (focused)
        rect(56, y, 4, 46, ACCENT);
    row_icon(y, focused);
    text(116, y + 31, 25, label, focused ? ACCENT : WHITE, *value ? 670 : 1050);
    if (*value)
        text(818, y + 31, 21, value, focused ? WHITE : MUTED, 375);
}

void ui_tabs(const char *const *names, unsigned count, unsigned selected, unsigned hidden)
{
    unsigned x = 56;
    for (unsigned i = 0; i < count; ++i) {
        if (i == hidden)
            continue;
        rect(x, 178, 174, 43, i == selected ? ACCENT : PANEL);
        text(x + 15, 207, 22, names[i], i == selected ? BG : MUTED, 145);
        x += 184;
    }
    ui.cursor = 238;
}

void ui_note(const char *label)
{
    unsigned y = ui.cursor + ui.row * 53 + 23;
    if (y <= 653)
        text(56, y, 19, label, MUTED, 1168);
}

void ui_footer(const char *controls)
{
    rect(0, 665, WIDTH, 55, PANEL);
    rect(0, 665, WIDTH, 1, LINE);
    text(56, 700, 22, controls, ACCENT, 1168);
}

void ui_present(void)
{
    if (ui.open && ui.pixels) {
        framebufferEnd(&ui.buffer);
        ui.pixels = NULL;
    }
}

void ui_close(void)
{
    if (!ui.open)
        return;
    ui_present();
    framebufferClose(&ui.buffer);
    ui.open = false;
}

void ui_console(void)
{
    ui_close();
    if (!ui.console_open) {
        consoleInit(NULL);
        ui.console_open = true;
    }
}

void ui_suspend(void)
{
    ui_close();
    if (ui.console_open) {
        consoleExit(NULL);
        ui.console_open = false;
    }
}

void ui_shutdown(void)
{
    ui_suspend();
    if (ui.face)
        FT_Done_Face(ui.face);
    if (ui.library)
        FT_Done_FreeType(ui.library);
    if (ui.pl_open)
        plExit();
    memset(&ui, 0, sizeof(ui));
}
