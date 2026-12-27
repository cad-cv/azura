// Draw XRGB8888 bars, a gray ramp and a bitmap label.
// main leaves the scanout intact after unmapping.
#include "fb.h"
#include <stdio.h>
int main(void)
{
    uint32_t *p = screen();
    if (!p) {
        perror("fb0");
        return 1;
    }
    unsigned bars[] = {0xff0000, 0x00ff00, 0x0000ff, 0xffff00, 0xff00ff, 0x00ffff, 0xffffff, 0};
    for (int y = 0; y < H; y++)
        for (int x = 0; x < W; x++)
            p[y * W + x] = y < 512 ? bars[x / 128] : (x / 4) * 0x010101;
    const char label[] = "RAMFB 1024x768";
    for (int i = 0; label[i]; i++)
        glyph(p + i * 8, label[i]);
    return munmap(p, BYTES);
}
