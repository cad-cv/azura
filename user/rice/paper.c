// Draws the wallpaper: dusk over misty blue mountains and a lake, as PPM.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#define W 1920
#define H 1080
static float hash(int x, int y) { unsigned n = x * 374761393u + y * 668265263u; n = (n ^ n >> 13) * 1274126177u; return ((n ^ n >> 16) & 0xffffff) / 16777215.f; }
static float smooth(float t) { return t * t * (3 - 2 * t); }
static float noise(float x, float y) { int i = floorf(x), j = floorf(y); float u = smooth(x - i), v = smooth(y - j);
    return (hash(i, j) * (1 - u) + hash(i + 1, j) * u) * (1 - v) + (hash(i, j + 1) * (1 - u) + hash(i + 1, j + 1) * u) * v; }
static float fbm(float x, float y, int n) { float s = 0, a = .5; while (n--) s += a * noise(x, y), x *= 2.03f, y *= 2.03f, a *= .5f; return s; }
static float ridge(float x, int n) { float s = 0, a = .5; for (int i = 0; i < n; i++) s += a * (1 - fabsf(2 * noise(x, i * 17.3f) - 1)), x *= 2.1f, a *= .48f; return s; }
typedef struct { float r, g, b; } C;
static C mix(C a, C b, float t) { t = t < 0 ? 0 : t > 1 ? 1 : t; return (C){a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
#define L 6
#define LAKE 838
static float top[L][W];
static C scene(int x, float y)
{
    static const C sky[] = {{9, 13, 38}, {24, 34, 88}, {62, 72, 150}, {146, 120, 190}, {240, 164, 178}, {255, 206, 170}};
    float k = y / 700 * 5; int i = k > 4 ? 4 : k; C c = mix(sky[i], sky[i + 1], k - i);
    float cloud = fbm(x / 420.f, y / 70.f, 5); c = mix(c, (C){255, 190, 200}, (cloud - .5f) * 1.3f * (y / 700));
    float star = hash(x, (int)y * 3 + 1); if (star > .9991f && y < 430) c = mix(c, (C){255, 255, 255}, (1 - y / 430) * (.35f + .65f * hash(x + 9, y)));
    float d = hypotf(x - 1370, y - 330); // the moon
    c = mix(c, (C){255, 226, 214}, .55f * expf(-d / 130)); if (d < 62) c = mix(c, (C){255, 244, 232}, (62 - d) * .9f);
    static const C near = {10, 15, 38}, far = {150, 130, 196};
    for (int l = 0; l < L; l++) if (y >= top[l][x]) {
        float depth = (float)l / (L - 1), below = (y - top[l][x]) / 200; C m = mix(far, near, powf(depth, .75f));
        float light = noise(x / 34.f + l * 9, y / 22.f + x / 50.f) - .5f; m.r += light * 16 * depth, m.g += light * 18 * depth, m.b += light * 26 * depth;
        c = mix(m, mix(far, (C){214, 166, 200}, .35f), below * (1 - depth) * .95f + (1 - depth) * .12f); }
    return c;
}
int main(void)
{
    for (int l = 0; l < L; l++) for (int x = 0; x < W; x++) {
        float t = (float)l / (L - 1), wide = 520 - 240 * t;
        top[l][x] = 505 + 300 * t - (250 - 110 * t) * (ridge(x / wide + l * 31.7f, 7) - .42f) * 1.5f;
        if (l >= L - 2) { float tree = 1 - fabsf(2 * noise(x / 7.f, l * 5.f) - 1); top[l][x] -= tree * tree * 26 * noise(x / 60.f, l * 3.f); } }
    printf("P6\n%d %d\n255\n", W, H);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        C c;
        if (y < LAKE) c = scene(x, y); else {
            float d = y - LAKE, wave = (fbm(x / 90.f, y / 3.5f, 3) - .45f) * (3 + d * .10f); int sx = x + wave * 2.5f; sx = sx < 0 ? 0 : sx >= W ? W - 1 : sx;
            float up = LAKE - 3 - d * 2.6f - wave * 5; c = mix(scene(sx, up < 0 ? 0 : up), (C){14, 22, 58}, .34f + d / 900);
            if (d < 26) c = mix(c, (C){196, 172, 214}, .35f * (1 - d / 26)); }
        float v = hypotf((x - W / 2.f) / W, (y - H / 2.f) / H); c = mix(c, (C){5, 7, 22}, v * v * .75f);
        float n = hash(x + 7777, y) + hash(x, y + 7777) - 1; float q[3] = {c.r + n, c.g + n, c.b + n};
        for (int i = 0; i < 3; i++) putchar(q[i] < 0 ? 0 : q[i] > 255 ? 255 : (int)(q[i] + .5f));
    }
}
