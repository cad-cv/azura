// Streaming framebuffer terminal. render accepts arbitrary PTY chunks
// and preserves the cell under the white block cursor between reads.
#pragma once
#include "fb.h"
#include <string.h>

enum { COLS = W / 8, ROWS = H / 8, WHITE = 0xffffff };
static uint32_t *fb;
static int col, row, saved_col, saved_row;
static int fg = -1, bg, bold, reverse;
static const uint32_t palette[] = {
    0, 0xaa0000, 0x00aa00, 0xaa5500, 0x0000aa, 0xaa00aa, 0x00aaaa, 0xaaaaaa,
    0x555555, 0xff5555, 0x55ff55, 0xffff55, 0x5555ff, 0xff55ff, 0x55ffff, WHITE
};

static void attribute(int n)
{
    if (!n) {
        fg = -1;
        bg = bold = reverse = 0;
    } else if (n == 1)
        bold = 1;
    else if (n == 7 || n == 27)
        reverse = n == 7;
    else if (n >= 30 && n <= 37)
        fg = n - 30;
    else if (n == 39)
        fg = -1;
    else if (n >= 40 && n <= 47)
        bg = n - 40;
    else if (n == 49)
        bg = 0;
}

static uint32_t foreground(void)
{
    return fg < 0 ? WHITE : palette[fg + 8 * bold];
}

static uint32_t background(void)
{
    return reverse ? foreground() : palette[bg];
}

static uint32_t *cell(int index)
{
    return fb + index / COLS * 8 * W + index % COLS * 8;
}

static void erase(int first, int end)
{
    uint32_t color = background();
    for (int i = first; i < end; i++)
        paint(cell(i), ' ', color, color);
}

static int clamp(int n, int limit)
{
    return n < 0 ? 0 : n >= limit ? limit - 1 : n;
}

static void command(unsigned char c, const int *args, int count)
{
    int mode = args[0], n = mode ? mode : 1;
    switch (c) {
    case 'H':
        row = clamp(n - 1, ROWS);
        col = clamp(count > 1 ? args[1] - 1 : 0, COLS);
        break;
    case 'A': row = clamp(row - n, ROWS); break;
    case 'B': row = clamp(row + n, ROWS); break;
    case 'C': col = clamp(col + n, COLS); break;
    case 'D': col = clamp(col - n, COLS); break;
    case 's':
        saved_row = row;
        saved_col = col;
        break;
    case 'u':
        row = saved_row;
        col = saved_col;
        break;
    case 'J':
    case 'K': {
        int start = c == 'J' ? 0 : row * COLS;
        int end = c == 'J' ? ROWS * COLS : start + COLS;
        int here = row * COLS + col;
        if (mode <= 2)
            erase(mode == 0 ? here : start, mode == 1 ? here + 1 : end);
        break;
    }
    case 'm':
        for (int i = 0; i < count; i++)
            attribute(args[i]);
        break;
    }
}

static int escape(unsigned char c)
{
    static enum { TEXT, ESC, INTERMEDIATE, CSI, IGNORE, STRING, STRING_ESC } state;
    static int args[32], last;
    if (state == STRING || state == STRING_ESC) {
        if (c == 7 || (state == STRING_ESC && c == '\\'))
            state = TEXT;
        else
            state = c == 27 ? STRING_ESC : STRING;
    } else if (c == 27)
        state = ESC;
    else if (state == TEXT)
        return 0;
    else if (state == ESC || state == INTERMEDIATE) {
        if (state == ESC && c == '[') {
            last = args[0] = 0;
            state = CSI;
        } else if (state == ESC && c && strchr("]PX^_", c))
            state = STRING;
        else
            state = c >= 0x20 && c <= 0x2f ? INTERMEDIATE : TEXT;
    } else if (c >= 0x40 && c <= 0x7e) {
        if (state == CSI)
            command(c, args, last + 1);
        state = TEXT;
    } else if (state == CSI) {
        if (c >= '0' && c <= '9') {
            // Larger coordinates already exceed both screen dimensions.
            if (args[last] < 1000)
                args[last] = args[last] * 10 + c - '0';
        } else if (c == ';' && last + 1 < (int)(sizeof args / sizeof *args))
            args[++last] = 0;
        else
            state = IGNORE;
    }
    return 1;
}

static void draw(unsigned char c)
{
    if (escape(c))
        return;
    if (c == '\n') {
        col = 0;
        row++;
    } else if (c == '\r')
        col = 0;
    else if (c == '\b') {
        if (col)
            col--;
    } else if (c == '\t')
        col = (col + 8) & ~7;
    else if (c >= 32) {
        paint(cell(row * COLS + col), c, reverse ? palette[bg] : foreground(), background());
        col++;
    }
    if (col == COLS) {
        col = 0;
        row++;
    }
    if (row == ROWS) {
        row--;
        memmove(fb, fb + 8 * W, (H - 8) * W * sizeof *fb);
        erase(row * COLS, ROWS * COLS);
    }
}

static void render(const char *buf, int len)
{
    static uint32_t under[8][8];
    uint32_t *p = cell(row * COLS + col);
    for (int i = 0; i < 8; i++)
        memcpy(p + i * W, under[i], sizeof under[i]);
    for (int i = 0; i < len; i++)
        draw(buf[i]);
    p = cell(row * COLS + col);
    for (int i = 0; i < 8; i++)
        memcpy(under[i], p + i * W, sizeof under[i]);
    glyph(p, 0);
}
