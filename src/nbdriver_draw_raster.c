// SPDX-License-Identifier: GPL-2.0-only
#ifdef __KERNEL__
#include <linux/errno.h>
#include <linux/string.h>
#include <linux/sched.h>
#define nbdriver_draw_yield() cond_resched()
#else
#include <errno.h>
#include <string.h>
#define nbdriver_draw_yield() ((void)0)
#endif
#include "nbdriver_draw_backend.h"
#include "nbdriver_draw_font_ascii.h"
static int bound(int v)
{
    return v >= -16384 && v <= 16384;
}
static int utf8(const unsigned char *s, unsigned int n, unsigned int *cp)
{
    unsigned int c, i, k, min;
    if (!n)
    {
        return -EINVAL;
    }
    c = s[0];
    if (c < 128)
    {
        *cp = c;
        return 1;
    }
    if ((c & 0xe0) == 0xc0)
    {
        k = 2;
        min = 0x80;
        c &= 31;
    }
    else if ((c & 0xf0) == 0xe0)
    {
        k = 3;
        min = 0x800;
        c &= 15;
    }
    else if ((c & 0xf8) == 0xf0)
    {
        k = 4;
        min = 0x10000;
        c &= 7;
    }
    else
    {
        return -EINVAL;
    }
    if (k > n)
    {
        return -EINVAL;
    }
    for (i = 1; i < k; i++)
    {
        if ((s[i] & 0xc0) != 0x80)
        {
            return -EINVAL;
        }
        c = (c << 6) | (s[i] & 63);
    }
    if (c < min || c > 0x10ffff || (c >= 0xd800 && c <= 0xdfff))
    {
        return -EINVAL;
    }
    *cp = c;
    return k;
}
int nbdriver_draw_validate(const void *data, unsigned int bytes)
{
    const struct nbdriver_draw_packet *p = data;
    const struct nbdriver_draw_command *cmd;
    unsigned int i, offset;
    if (bytes < sizeof(*p) || bytes > NBDRIVER_DRAW_MAX_PACKET || p->magic != NBDRIVER_DRAW_MAGIC ||
        p->version != NBDRIVER_DRAW_ABI_VERSION || p->bytes != bytes || p->commands > NBDRIVER_DRAW_MAX_COMMANDS ||
        (p->flags & ~NBDRIVER_DRAW_CLEAR) || p->reserved[0] || p->reserved[1] || p->reserved[2])
    {
        return -EINVAL;
    }
    offset = sizeof(*p) + p->commands * sizeof(struct nbdriver_draw_command);
    if (offset > bytes)
    {
        return -EINVAL;
    }
    cmd = (const void *)(p + 1);
    for (i = 0; i < p->commands; i++)
    {
        unsigned int j, cp;
        int count;
        const struct nbdriver_draw_command *c = &cmd[i];
        if (!bound(c->x) || !bound(c->y) || c->reserved[0] || c->reserved[1])
        {
            return -EINVAL;
        }
        if (c->op == NBDRIVER_DRAW_TEXT)
        {
            if (c->scale < 1 || c->scale > 8 || c->text_bytes > 4096 || c->text_offset < offset ||
                c->text_offset > bytes || c->text_bytes > bytes - c->text_offset || c->x2 ||
                c->y2 || c->thickness)
            {
                return -EINVAL;
            }
            for (j = 0; j < c->text_bytes; j += count)
            {
                count =
                    utf8((const unsigned char *)data + c->text_offset + j, c->text_bytes - j, &cp);
                if (count < 0 || (cp < 32 && cp != '\n' && cp != '\t'))
                {
                    return -EINVAL;
                }
            }
        }
        else
        {
            if (c->text_offset || c->text_bytes || c->scale)
            {
                return -EINVAL;
            }
            if (c->op == NBDRIVER_DRAW_LINE)
            {
                if (!bound(c->x2) || !bound(c->y2))
                {
                    return -EINVAL;
                }
            }
            else if (c->op == NBDRIVER_DRAW_RECT || c->op == NBDRIVER_DRAW_FILL)
            {
                if (c->x2 < 1 || c->x2 > 16384 || c->y2 < 1 || c->y2 > 16384)
                {
                    return -EINVAL;
                }
            }
            else
            {
                return -EINVAL;
            }
            if (c->op != NBDRIVER_DRAW_FILL && (!c->thickness || c->thickness > 32))
            {
                return -EINVAL;
            }
            if (c->op == NBDRIVER_DRAW_FILL && c->thickness)
            {
                return -EINVAL;
            }
        }
    }
    return 0;
}
static unsigned int premultiply(unsigned int c)
{
    unsigned int a = c >> 24, r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
    return (a << 24) | (((r * a + 127) / 255) << 16) | (((g * a + 127) / 255) << 8) |
           ((b * a + 127) / 255);
}
static void pixel(struct nbdriver_draw_canvas *v, int x, int y, unsigned int src)
{
    unsigned int *p, d, inv, a, r, g, b;
    if (x < 0 || y < 0 || (unsigned int)x >= v->width || (unsigned int)y >= v->height)
    {
        return;
    }
    p = &v->pixels[(unsigned int)y * v->stride + x];
    if ((src >> 24) == 255)
    {
        *p = src;
        return;
    }
    if (!(src >> 24))
    {
        return;
    }
    d = *p;
    inv = 255 - (src >> 24);
    a = (src >> 24) + ((d >> 24) * inv + 127) / 255;
    r = ((src >> 16) & 255) + (((d >> 16) & 255) * inv + 127) / 255;
    g = ((src >> 8) & 255) + (((d >> 8) & 255) * inv + 127) / 255;
    b = (src & 255) + ((d & 255) * inv + 127) / 255;
    *p = (a << 24) | (r << 16) | (g << 8) | b;
}
static int smaller(int a, int b)
{
    return a < b ? a : b;
}
static int larger(int a, int b)
{
    return a > b ? a : b;
}
static void line(struct nbdriver_draw_canvas *v, const struct nbdriver_draw_command *c, unsigned int color)
{
    int x, y, r = (c->thickness + 1) / 2;
    int left = larger(0, smaller(c->x, c->x2) - r),
        right = smaller(v->width - 1, larger(c->x, c->x2) + r);
    int top = larger(0, smaller(c->y, c->y2) - r),
        bottom = smaller(v->height - 1, larger(c->y, c->y2) + r);
    long long dx = (long long)c->x2 - c->x, dy = (long long)c->y2 - c->y, len = dx * dx + dy * dy;
    long long radius = (long long)c->thickness * c->thickness;
    for (y = top; y <= bottom; y++)
    {
        if (!(y & 31))
        {
            nbdriver_draw_yield();
        }
        for (x = left; x <= right; x++)
        {
            long long px = (long long)x - c->x, py = (long long)y - c->y, dot = px * dx + py * dy,
                      cross;
            int inside;
            if (!len || dot <= 0)
            {
                inside = 4 * (px * px + py * py) <= radius;
            }
            else if (dot >= len)
            {
                px = x - c->x2;
                py = y - c->y2;
                inside = 4 * (px * px + py * py) <= radius;
            }
            else
            {
                cross = px * dy - py * dx;
                inside = 4 * cross * cross <= radius * len;
            }
            if (inside)
            {
                pixel(v, x, y, color);
            }
        }
    }
}
static void rectangle(struct nbdriver_draw_canvas *v, const struct nbdriver_draw_command *c, unsigned int color)
{
    int x, y, left = larger(0, c->x), top = larger(0, c->y);
    int right = smaller(v->width, c->x + c->x2), bottom = smaller(v->height, c->y + c->y2);
    for (y = top; y < bottom; y++)
    {
        if (!(y & 31))
        {
            nbdriver_draw_yield();
        }
        for (x = left; x < right; x++)
        {
            if (c->op == NBDRIVER_DRAW_FILL || x - c->x < (int)c->thickness ||
                c->x + c->x2 - x <= (int)c->thickness || y - c->y < (int)c->thickness ||
                c->y + c->y2 - y <= (int)c->thickness)
            {
                pixel(v, x, y, color);
            }
        }
    }
}
static int text(struct nbdriver_draw_canvas *v, const struct nbdriver_draw_command *c, const unsigned char *s,
                nbdriver_draw_glyph_lookup lookup, void *context, unsigned int color)
{
    unsigned int i = 0, cp, row, col, sy, sx, line_height = 16;
    int x = c->x, y = c->y, count;
    while (i < c->text_bytes)
    {
        const struct nbdriver_draw_glyph *g;
        const unsigned char *bits;
        unsigned int w, h, advance, pitch;
        count = utf8(s + i, c->text_bytes - i, &cp);
        if (count < 0)
        {
            return count;
        }
        i += count;
        if (cp == '\n')
        {
            x = c->x;
            y += line_height * c->scale;
            line_height = 16;
            continue;
        }
        if (cp == '\t')
        {
            x += 32 * c->scale;
            continue;
        }
        g = lookup ? lookup(context, cp) : 0;
        if (g)
        {
            w = g->width;
            h = g->height;
            advance = g->advance;
            bits = g->bits;
        }
        else if (cp >= 32 && cp < 127)
        {
            w = 8;
            h = 16;
            advance = 8;
            bits = nbdriver_draw_ascii + (cp - 32) * 16;
        }
        else
        {
            return -ENOENT;
        }
        if (h > line_height)
        {
            line_height = h;
        }
        pitch = (w + 7) / 8;
        for (row = 0; row < h; row++)
        {
            for (col = 0; col < w; col++)
            {
                if (bits[row * pitch + col / 8] & (128 >> (col % 8)))
                {
                    for (sy = 0; sy < c->scale; sy++)
                    {
                        for (sx = 0; sx < c->scale; sx++)
                        {
                            pixel(v, x + col * c->scale + sx, y + row * c->scale + sy, color);
                        }
                    }
                }
            }
        }
        x += advance * c->scale;
    }
    return 0;
}
int nbdriver_draw_render(struct nbdriver_draw_canvas *v, const void *data, nbdriver_draw_glyph_lookup lookup, void *context)
{
    const struct nbdriver_draw_packet *p = data;
    const struct nbdriver_draw_command *cmd = (const void *)(p + 1);
    unsigned int i;
    int ret;
    for (i = 0; i < p->commands; i++)
    {
        unsigned int color = premultiply(cmd[i].argb);
        if (cmd[i].op == NBDRIVER_DRAW_LINE)
        {
            line(v, &cmd[i], color);
        }
        else if (cmd[i].op == NBDRIVER_DRAW_TEXT)
        {
            ret = text(v, &cmd[i], (const unsigned char *)data + cmd[i].text_offset, lookup,
                       context, color);
            if (ret)
            {
                return ret;
            }
        }
        else
        {
            rectangle(v, &cmd[i], color);
        }
    }
    return 0;
}
