/* ===========================================================================
 * M0-2 微对拍：直接调 YMGUI_Draw_Img（非缩放路径），覆盖
 *   ①完整在内部 ②左上越界(x/y 为负) ③右下越界 ④透明键(colorkey)
 *   ⑤band 偏移(buf_area 小于屏幕) + 更窄 clip
 * 目的：把"逐像素 GY_PutPx"改成"不透明整行 memcpy"后，输出必须**逐字节不变**。
 * 用法：编译运行后每行打印 "用例 缓冲FNV-1a64"；改前/改后 diff 输出即可。
 * =========================================================================== */
#include <stdio.h>
#include <string.h>
#include "YMGUI_DrawImg.h"

#define SW 40
#define SH 20

static GYpx s_buf[SW * SH];
static GYpx s_img[16 * 8];
static GYpx s_kimg[16 * 8];

static unsigned long long fnv(const void *p, size_t n)
{
    const unsigned char *b = (const unsigned char *)p;
    unsigned long long h = 1469598103934665603ULL;
    size_t i;

    for (i = 0; i < n; i++)
    {
        h ^= b[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static void reset(GYsurface *s)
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
    GYimg     img  = {s_img, 16, 8, 0, 0};
    GYimg     kimg = {s_kimg, 16, 8, 1, 0x1234};
    int       i;

    for (i = 0; i < 16 * 8; i++)
    {
        s_img[i]  = (GYpx)(0x1000 + i * 7);
        s_kimg[i] = (GYpx)((i % 5 == 0) ? 0x1234 : (0x2000 + i * 3));
    }

    reset(&s);
    YMGUI_Draw_Img(&s, &img, 3, 5);
    printf("c1_inside      %016llx\n", fnv(s_buf, sizeof(s_buf)));

    reset(&s);
    YMGUI_Draw_Img(&s, &img, -5, -3);
    printf("c2_off_topleft %016llx\n", fnv(s_buf, sizeof(s_buf)));

    reset(&s);
    YMGUI_Draw_Img(&s, &img, 30, 14);
    printf("c3_off_botright %016llx\n", fnv(s_buf, sizeof(s_buf)));

    reset(&s);
    YMGUI_Draw_Img(&s, &kimg, 3, 5);
    printf("c4_colorkey    %016llx\n", fnv(s_buf, sizeof(s_buf)));

    reset(&s);
    s.buf_area = (GYrect){10, 4, 20, 12};
    s.clip     = (GYrect){12, 6, 10, 8};
    YMGUI_Draw_Img(&s, &img, 8, 2);
    printf("c5_band_offset %016llx\n", fnv(s_buf, sizeof(s_buf)));

    return 0;
}
