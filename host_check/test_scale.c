/* ===========================================================================
 * 双线性缩放微对拍：YMGUI_Draw_ImgScaledBilinear
 *   ①放大(8x6→18x14) 逐像素 == 独立参考实现（中心采样/8 位小数/钳边）
 *   ②缩小(8x6→5x4)   逐像素 == 参考
 *   ③同尺寸(8x6→8x6) == 源图（无插值偏移）
 *   ④band 偏移 + 窄 clip：vis 内 == 参考；vis 外缓冲保持 0xAAAA
 *   ⑤与最近邻版必不同（证明真的在插值）
 *   ⑥colorkey 图回退最近邻（两版输出逐字节相同）
 * 链接：只需 YMGUI 库 + ymgui_mem_host.c + host_lcd_stub.c（不依赖 phone_shell）
 * =========================================================================== */
#include <stdio.h>
#include <string.h>
#include "YMGUI_DrawImg.h"

#define SW 64
#define SH 48
#define XCAP 320

static GYpx s_buf[SW * SH];
static GYpx s_ref[SW * SH];
static GYpx s_img[8 * 6];
static GYpx s_kimg[8 * 6];
static GYScaleAxis s_xaxis[XCAP];

/* --- 独立参考：按 YMGUI_ScaleBilinear.h 的公式原样重写（不复用库函数） --- */
static void ax(int pos, int src, int dst, int *i0, int *i1, int *frac)
{
    long long fixed = ((long long)pos * 256 + 128) * src / dst - 128;
    if (fixed < 0) fixed = 0;
    if (fixed > (long long)(src - 1) * 256) fixed = (long long)(src - 1) * 256;
    *i0 = (int)(fixed >> 8);
    *i1 = (*i0 + 1 < src) ? (*i0 + 1) : *i0;
    *frac = (int)(fixed & 255);
}

static void unpack(GYpx p, int *r, int *g, int *b)
{
    *r = ((p >> 11) & 0x1F) << 3;
    *g = ((p >> 5) & 0x3F) << 2;
    *b = (p & 0x1F) << 3;
}

static GYpx pack(int r, int g, int b)
{
    return (GYpx)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

static GYpx ref_px(const GYpx *src, int sw, int xo, int yo, int dw, int dh)
{
    int x0, x1, fx, y0, y1, fy;
    int ar, ag, ab, br, bg, bb, cr, cg, cb, dr, dg, db;
    int ix, iy, r, g, b;

    ax(xo, sw, dw, &x0, &x1, &fx);
    ax(yo, 6,  dh, &y0, &y1, &fy);
    unpack(src[y0 * sw + x0], &ar, &ag, &ab);
    unpack(src[y0 * sw + x1], &br, &bg, &bb);
    unpack(src[y1 * sw + x0], &cr, &cg, &cb);
    unpack(src[y1 * sw + x1], &dr, &dg, &db);
    ix = 256 - fx;
    iy = 256 - fy;
    r = (int)(((unsigned)(ar * ix + br * fx) * (unsigned)iy +
               (unsigned)(cr * ix + dr * fx) * (unsigned)fy) >> 16);
    g = (int)(((unsigned)(ag * ix + bg * fx) * (unsigned)iy +
               (unsigned)(cg * ix + dg * fx) * (unsigned)fy) >> 16);
    b = (int)(((unsigned)(ab * ix + bb * fx) * (unsigned)iy +
               (unsigned)(cb * ix + db * fx) * (unsigned)fy) >> 16);
    return pack(r, g, b);
}

static void surface_init(GYsurface *s)
{
    memset(s_buf, 0xAA, sizeof(s_buf));
    s->buf      = s_buf;
    s->buf_area = (GYrect){0, 0, SW, SH};
    s->clip     = (GYrect){0, 0, SW, SH};
    s->stride   = SW;
}

int main(void)
{
    GYsurface s;
    GYimg     img  = {s_img, 8, 6, 0, 0};
    GYimg     kimg = {s_kimg, 8, 6, 1, 0x1234};
    int       i, bad;

    for (i = 0; i < 8 * 6; i++)
    {
        s_img[i]  = (GYpx)(((i * 37) & 0x1F) << 11 | (((i * 53) & 0x3F) << 5) | ((i * 11) & 0x1F));
        s_kimg[i] = (GYpx)((i % 4 == 0) ? 0x1234 : ((i * 29) & 0x7FFF));
    }

    /* ① 放大 8x6 -> 18x14 */
    surface_init(&s);
    YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){2, 3, 18, 14}, s_xaxis, XCAP);
    bad = 0;
    for (i = 0; i < SW * SH; i++) s_ref[i] = 0xAAAA;
    for (int y = 0; y < 14; y++)
        for (int x = 0; x < 18; x++)
            s_ref[(3 + y) * SW + (2 + x)] = ref_px(s_img, 8, x, y, 18, 14);
    bad += (memcmp(s_buf, s_ref, sizeof(s_buf)) != 0);
    printf("t1_up_18x14     %s\n", bad ? "FAIL" : "OK");

    /* ② 缩小 8x6 -> 5x4 */
    surface_init(&s);
    YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){1, 1, 5, 4}, s_xaxis, XCAP);
    for (i = 0; i < SW * SH; i++) s_ref[i] = 0xAAAA;
    for (int y = 0; y < 4; y++)
        for (int x = 0; x < 5; x++)
            s_ref[(1 + y) * SW + (1 + x)] = ref_px(s_img, 8, x, y, 5, 4);
    bad = (memcmp(s_buf, s_ref, sizeof(s_buf)) != 0);
    printf("t2_down_5x4     %s\n", bad ? "FAIL" : "OK");

    /* ③ 同尺寸 8x6 -> 8x6 必须等于源图 */
    surface_init(&s);
    YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){0, 0, 8, 6}, s_xaxis, XCAP);
    bad = 0;
    for (int y = 0; y < 6; y++)
        for (int x = 0; x < 8; x++)
            if (s_buf[y * SW + x] != s_img[y * 8 + x]) bad++;
    printf("t3_identity     %s (mismatch=%d)\n", bad ? "FAIL" : "OK", bad);

    /* ④ band 偏移 + 窄 clip */
    surface_init(&s);
    s.buf_area = (GYrect){4, 2, 20, 16};
    s.clip     = (GYrect){6, 4, 12, 10};
    YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){5, 3, 10, 8}, s_xaxis, XCAP);
    {
        GYrect dst4 = {5, 3, 10, 8};
        int x0 = dst4.x > s.clip.x ? dst4.x : s.clip.x;
        int y0 = dst4.y > s.clip.y ? dst4.y : s.clip.y;
        int x1 = dst4.x + dst4.w < s.clip.x + s.clip.w ? dst4.x + dst4.w : s.clip.x + s.clip.w;
        int y1 = dst4.y + dst4.h < s.clip.y + s.clip.h ? dst4.y + dst4.h : s.clip.y + s.clip.h;
        if (x0 < s.buf_area.x) x0 = s.buf_area.x;
        if (y0 < s.buf_area.y) y0 = s.buf_area.y;
        if (x1 > s.buf_area.x + s.buf_area.w) x1 = s.buf_area.x + s.buf_area.w;
        if (y1 > s.buf_area.y + s.buf_area.h) y1 = s.buf_area.y + s.buf_area.h;
        for (i = 0; i < SW * SH; i++) s_ref[i] = 0xAAAA;
        for (int y = y0; y < y1; y++)
            for (int x = x0; x < x1; x++)
                /* buffer 下标是"屏幕坐标 − buf_area 原点"（band 偏移） */
                s_ref[(y - s.buf_area.y) * SW + (x - s.buf_area.x)] =
                    ref_px(s_img, 8, x - dst4.x, y - dst4.y, dst4.w, dst4.h);
        bad = (memcmp(s_buf, s_ref, sizeof(s_buf)) != 0);
        printf("t4_band_clip    %s (vis %dx%d @%d,%d)\n", bad ? "FAIL" : "OK",
               x1 - x0, y1 - y0, x0, y0);
        if (bad)
        {
            int shown = 0, total = 0;
            for (int y = 0; y < SH; y++)
                for (int x = 0; x < SW; x++)
                    if (s_buf[y * SW + x] != s_ref[y * SW + x])
                    {
                        total++;
                        if (shown < 8)
                        {
                            printf("   (%2d,%2d) got=%04x want=%04x\n",
                                   x, y, s_buf[y * SW + x], s_ref[y * SW + x]);
                            shown++;
                        }
                    }
            printf("   mismatch total=%d\n", total);
        }
    }

    /* ⑤ 与最近邻必不同 */
    {
        GYpx near_buf[SW * SH];
        int diff = 0;
        surface_init(&s);
        YMGUI_Draw_ImgScaled(&s, &img, (GYrect){2, 3, 18, 14});
        memcpy(near_buf, s_buf, sizeof(near_buf));
        surface_init(&s);
        YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){2, 3, 18, 14}, s_xaxis, XCAP);
        for (i = 0; i < SW * SH; i++) if (near_buf[i] != s_buf[i]) diff++;
        printf("t5_vs_nearest   %s (diff_px=%d)\n", diff > 0 ? "OK" : "FAIL", diff);
    }

    /* ⑥ colorkey 回退最近邻：两版输出逐字节相同 */
    {
        GYpx near_buf[SW * SH];
        surface_init(&s);
        YMGUI_Draw_ImgScaled(&s, &kimg, (GYrect){2, 3, 18, 14});
        memcpy(near_buf, s_buf, sizeof(near_buf));
        surface_init(&s);
        YMGUI_Draw_ImgScaledBilinear(&s, &kimg, (GYrect){2, 3, 18, 14}, s_xaxis, XCAP);
        bad = (memcmp(near_buf, s_buf, sizeof(s_buf)) != 0);
        printf("t6_colorkey_fb  %s\n", bad ? "FAIL" : "OK");
    }

    return 0;
}
