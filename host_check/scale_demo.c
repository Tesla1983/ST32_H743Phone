/* ===========================================================================
 * 双线性 vs 最近邻 可视化对比（宿主，只用于目视）
 *   源图 48x36：上 1/3 彩色竖条、中 1/3 棋盘格、下 1/3 灰度渐变+斜线
 *   分别用最近邻 / 双线性 拉伸到 284x230，并排输出 568x230 raw565
 *   用法: scale_demo <out.raw565>
 * =========================================================================== */
#include <stdio.h>
#include <string.h>
#include "YMGUI_DrawImg.h"

#define IW 48
#define IH 36
#define DW 284
#define DH 230

static GYpx src_img[IW * IH];
static GYpx out_buf[(DW * 2) * DH];
static GYScaleAxis xaxis[320];

static GYpx rgb565(int r, int g, int b)
{
    return (GYpx)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}

int main(int argc, char **argv)
{
    GYsurface s;
    GYimg img = {src_img, IW, IH, 0, 0};
    FILE *f;

    if (argc < 2)
    {
        fprintf(stderr, "usage: scale_demo <out.raw565>\n");
        return 2;
    }

    for (int y = 0; y < IH; y++)
    {
        for (int x = 0; x < IW; x++)
        {
            GYpx p;
            if (y < IH / 3)
            {
                int bar = x / (IW / 6);
                static const int cols[6][3] = {
                    {255, 0, 0}, {0, 255, 0}, {0, 0, 255},
                    {255, 255, 0}, {0, 255, 255}, {255, 0, 255}};
                p = rgb565(cols[bar % 6][0], cols[bar % 6][1], cols[bar % 6][2]);
            }
            else if (y < 2 * IH / 3)
            {
                int c = ((x / 4) + ((y - IH / 3) / 4)) & 1;
                p = c ? rgb565(255, 255, 255) : rgb565(0, 0, 0);
            }
            else
            {
                int g = x * 255 / (IW - 1);
                int d = (x - (y - 2 * IH / 3)) == 0 ? 0 : g;
                p = rgb565(d, d, d);
            }
            src_img[y * IW + x] = p;
        }
    }

    memset(out_buf, 0, sizeof(out_buf));

    s.buf = out_buf;
    s.buf_area = (GYrect){0, 0, DW, DH};
    s.clip = (GYrect){0, 0, DW, DH};
    s.stride = DW * 2;
    YMGUI_Draw_ImgScaled(&s, &img, (GYrect){0, 0, DW, DH});

    s.buf = out_buf + DW;
    s.buf_area = (GYrect){0, 0, DW, DH};
    s.clip = (GYrect){0, 0, DW, DH};
    s.stride = DW * 2;
    YMGUI_Draw_ImgScaledBilinear(&s, &img, (GYrect){0, 0, DW, DH}, xaxis, 320);

    f = fopen(argv[1], "wb");
    if (f == NULL)
    {
        fprintf(stderr, "cannot write %s\n", argv[1]);
        return 1;
    }
    fwrite(out_buf, sizeof(GYpx), (size_t)(DW * 2) * DH, f);
    fclose(f);
    printf("wrote %s (%dx%d)\n", argv[1], DW * 2, DH);
    return 0;
}
