#include "css.h"

#include <stdio.h>
#include <string.h>

static char g_css[4096];

const char *docx_default_css(int font_px, const char *font)
{
    int fp = (font_px > 0 && font_px < 200) ? font_px : 16;
    int h1 = fp * 7 / 4;
    int h2 = fp * 3 / 2;
    int h3 = fp * 5 / 4;
    int h4 = fp * 9 / 8;
    int h5 = fp;
    int h6 = fp * 15 / 16;
    char family[160];
    size_t n = 0;
    const char *p;

    if (h6 < 1)
        h6 = 1;

    /* Nome del font del DOCX, con virgolette e backslash protetti. */
    if (!font || !font[0])
        font = "Aptos";
    family[n++] = '"';
    for (p = font; *p && n + 3 < sizeof(family); p++) {
        if (*p == '"' || *p == '\\')
            family[n++] = '\\';
        family[n++] = *p;
    }
    family[n++] = '"';
    family[n] = 0;

    snprintf(g_css, sizeof(g_css),
             "body{margin:0;padding:18px 22px;color:#1f2328;background:#ffffff;"
             "font-family:%s,\"Segoe UI\",Arial,sans-serif;"
             "font-size:%dpx;line-height:normal;}\n"
             "h1,h2,h3,h4,h5,h6{color:#0f4761;font-weight:bold;"
             "line-height:1.25;margin:18px 0 8px 0;}\n"
             "h1{font-size:%dpx;}\n"
             "h2{font-size:%dpx;}\n"
             "h3{font-size:%dpx;}\n"
             "h4{font-size:%dpx;}\n"
             "h5{font-size:%dpx;}\n"
             "h6{font-size:%dpx;}\n"
             "p{margin:0 0 10px 0;}\n"
             "a{color:#0969da;text-decoration:underline;}\n"
             "strong{font-weight:bold;}\n"
             "em{font-style:italic;}\n"
             "u{text-decoration:underline;}\n"
             "table{border-collapse:collapse;margin:10px 0;}\n"
             "td{border:1px solid #aaa;padding:6px 10px;vertical-align:top;}\n",
             family, fp, h1, h2, h3, h4, h5, h6);
    return g_css;
}

static char g_page_css[1024];

const char *docx_page_css(int page_w, int page_h,
                          int margin_top, int margin_right,
                          int margin_bottom, int margin_left)
{
    int w_mm, h_mm;

    if (page_w <= 0) page_w = 794;   /* A4 @96dpi */
    if (page_h <= 0) page_h = 1123;
    if (margin_top < 0) margin_top = 96;
    if (margin_right < 0) margin_right = 96;
    if (margin_bottom < 0) margin_bottom = 96;
    if (margin_left < 0) margin_left = 96;

    /* px -> mm: px * 25.4 / 96 = px * 254 / 960 */
    w_mm = (page_w * 254 + 480) / 960;
    h_mm = (page_h * 254 + 480) / 960;
    if (w_mm < 1) w_mm = 1;
    if (h_mm < 1) h_mm = 1;

    snprintf(g_page_css, sizeof(g_page_css),
             "html{background:#f0f0f2;}\n"
             "body{box-sizing:border-box;width:%dpx;max-width:calc(100%% - 48px);"
             "min-height:calc(100vh - 48px);margin:24px auto;"
             "padding:%dpx %dpx %dpx %dpx;"
             "border:1px solid #d2d2d7;box-shadow:4px 4px 0 #bebec3;}\n"
             "@media print{@page{size:%dmm %dmm;margin:0;}"
             "html{background:#fff;}"
             "body{width:auto;max-width:none;min-height:0;margin:0;"
             "border:0;box-shadow:none;}}\n",
             page_w, margin_top, margin_right, margin_bottom, margin_left,
             w_mm, h_mm);
    return g_page_css;
}
