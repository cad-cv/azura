// Headless framebuffer checks. main feeds the production renderer and
// compares every pixel of each selected cell, including its margins.
#include "../user/terminal.h"
#include <stdio.h>
#include <stdlib.h>

static uint32_t pixels[W * H];

// Reviewed ASCII 32..126, one base-32 digit per five-pixel scanline.
static const char *const reference[] = {
    "00000000", "44444040", "aa000000", "aavavaa0", "4fke5u40", // 32
    "pp248jj0", "cik8lid0", "44000000", "24888420", "84222480", // 37
    "0level00", "044v4400", "00000480", "000v0000", "00000040", // 42
    "11248gg0", "ehjlphe0", "4c4444e0", "eh1248v0", "u11e11u0", // 47
    "26aiv220", "vggu11u0", "egguhhe0", "v1248880", "ehhehhe0", // 52
    "ehhf11e0", "04004000", "04004800", "12484210", "00v0v000", // 57
    "g84248g0", "eh124040", "ehnlngf0", "ehhvhhh0", "uhhuhhu0", // 62
    "fgggggf0", "uhhhhhu0", "vgguggv0", "vgguggg0", "fggnhhf0", // 67
    "hhhvhhh0", "e44444e0", "72222ic0", "hikokih0", "ggggggv0", // 72
    "hrllhhh0", "hppljjh0", "ehhhhhe0", "uhhuggg0", "ehhhlid0", // 77
    "uhhukih0", "fgge11u0", "v4444440", "hhhhhhe0", "hhhhha40", // 82
    "hhhllla0", "hha4ahh0", "hha44440", "v1248gv0", "e88888e0", // 87
    "gg842110", "e22222e0", "4ah00000", "000000v0", "84000000", // 92
    "00e1fhf0", "gguhhhu0", "00fgggf0", "11fhhhf0", "00ehvgf0", // 97
    "688s8880", "00fhhf1e", "gguhhhh0", "40c444e0", "202222ic", // 102
    "ggikoki0", "c44444e0", "00qllll0", "00uhhhh0", "00ehhhe0", // 107
    "00uhhugg", "00fhhf11", "00mpggg0", "00fge1u0", "88s88860", // 112
    "00hhhhf0", "00hhha40", "00hhlla0", "00ha4ah0", "00hhhf1e", // 117
    "00v248v0", "34484430", "44444440", "o44244o0", "009m0000", // 122
};

static void check(int r, int c, char ch, uint32_t ink, uint32_t paper)
{
    for (int y = 0; y < 8; y++) {
        char digit = reference[ch - 32][y];
        int bits = digit <= '9' ? digit - '0' : digit - 'a' + 10;
        for (int x = 0; x < 8; x++) {
            uint32_t want = bits & (32 >> x) ? ink : paper;
            uint32_t got = pixels[(r * 8 + y) * W + c * 8 + x];
            if (got != want) {
                fprintf(stderr, "cell (%d,%d) '%c' pixel (%d,%d) got %06x expected %06x\n",
                        r, c, ch, x, y, got, want);
                exit(1);
            }
        }
    }
}

static void feed(const char *s)
{
    while (*s)
        render(s++, 1);
}

static void plain(int r, int c, char ch)
{
    check(r, c, ch, WHITE, 0);
}

static void cursor(int r, int c)
{
    check(r, c, ' ', WHITE, WHITE);
}

static void erases(void)
{
    for (int line = 0; line <= 1; line++)
        for (int mode = 0; mode <= 2; mode++) {
            char seq[64];
            snprintf(seq, sizeof seq, "\033[HAAA\nAAA\nAAA\033[2;2H\033[%d%c\033[5;1H",
                     mode, line ? 'K' : 'J');
            feed(seq);
            for (int i = 0; i < 9; i++) {
                int in_range = !line || i / 3 == 1;
                int cleared = mode == 2 || (mode == 0 ? i >= 4 : i <= 4);
                plain(i / 3, i % 3, in_range && cleared ? ' ' : 'A');
            }
        }
}

int main(void)
{
    fb = pixels;
    char printable[95];
    for (int i = 0; i < 95; i++)
        printable[i] = i + 32;
    render(printable, sizeof printable);
    for (int i = 0; i < 95; i++)
        plain(0, i, printable[i]);
    cursor(0, 95);
    feed("\033[2J\033[H\033[7mH\033[27mi");
    check(0, 0, 'H', 0, WHITE);
    plain(0, 1, 'i');
    cursor(0, 2);
    for (int i = 3; i < ROWS * COLS; i++)
        plain(i / COLS, i % COLS, ' ');

    feed("\033[3;6H\033[s\033[2B\033[3DX\033[uY");
    plain(4, 2, 'X');
    plain(2, 5, 'Y');
    feed("\033[A\033[2C\033[31;44mA\033[1;7mB\033[27;39;49mC");
    check(1, 8, 'A', 0xaa0000, 0x0000aa);
    check(1, 9, 'B', 0x0000aa, 0xff5555);
    plain(1, 10, 'C');
    feed("\033[0m\033[H\033[?25h\033[9z\033(B\033]0;title\007\033[C");
    check(0, 0, 'H', 0, WHITE);
    cursor(0, 1);
    feed("\033[999999999999999999B\033[999C");
    plain(0, 1, 'i');
    cursor(ROWS - 1, COLS - 1);
    erases();
    puts("PASS fbterm_pixels");
}
