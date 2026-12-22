#include "wml.h"
#include "xmlbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------- relationships ------------------------- */

int wml_parse_rels(const char *xml, size_t len, wml_rels *rels)
{
    xscan s;
    xtok t;

    rels->items = NULL;
    rels->count = 0;

    xs_init(&s, xml, len);
    while (xs_next(&s, &t)) {
        char id[48], target[768];

        if (t.kind != XT_TAG || t.closing || !xname_is(&t, "Relationship"))
            continue;
        if (!xattr(t.attrs, t.attrs_len, "Id", id, sizeof(id)))
            continue;
        if (!xattr(t.attrs, t.attrs_len, "Target", target, sizeof(target)))
            continue;

        {
            wml_rel *np = (wml_rel *)realloc(rels->items,
                                             (size_t)(rels->count + 1) * sizeof(wml_rel));
            if (!np)
                return 0;
            rels->items = np;
            strcpy(np[rels->count].id, id);
            strcpy(np[rels->count].target, target);
            rels->count++;
        }
    }
    return 1;
}

void wml_free_rels(wml_rels *rels)
{
    free(rels->items);
    rels->items = NULL;
    rels->count = 0;
}

static const char *rel_lookup(const wml_rels *rels, const char *id)
{
    int i;

    if (!rels)
        return NULL;
    for (i = 0; i < rels->count; i++)
        if (strcmp(rels->items[i].id, id) == 0)
            return rels->items[i].target;
    return NULL;
}

/* ------------------- formattazione paragrafo (OOXML) ------------------- */

void wml_para_fmt_init(wml_para_fmt *f)
{
    if (!f)
        return;
    f->before = f->after = f->line = -1;
    f->left = f->right = f->first = f->hanging = -1;
    f->line_rule[0] = 0;
}

static int attr_int(const xtok *t, const char *name, int *out)
{
    char v[24];

    if (!xattr(t->attrs, t->attrs_len, name, v, sizeof(v)))
        return 0;
    *out = atoi(v);
    return 1;
}

static void parse_spacing(const xtok *t, wml_para_fmt *f)
{
    char v[12];

    attr_int(t, "w:before", &f->before);
    attr_int(t, "w:after", &f->after);
    attr_int(t, "w:line", &f->line);
    if (xattr(t->attrs, t->attrs_len, "w:lineRule", v, sizeof(v)))
        snprintf(f->line_rule, sizeof(f->line_rule), "%s", v);
}

static void parse_ind(const xtok *t, wml_para_fmt *f)
{
    char v[24];

    if (xattr(t->attrs, t->attrs_len, "w:left", v, sizeof(v)) ||
        xattr(t->attrs, t->attrs_len, "w:start", v, sizeof(v)))
        f->left = atoi(v);
    if (xattr(t->attrs, t->attrs_len, "w:right", v, sizeof(v)) ||
        xattr(t->attrs, t->attrs_len, "w:end", v, sizeof(v)))
        f->right = atoi(v);
    attr_int(t, "w:firstLine", &f->first);
    attr_int(t, "w:hanging", &f->hanging);
}

/* Completa dst con i valori di src non ancora impostati (ereditarieta'). */
static void fmt_merge(wml_para_fmt *dst, const wml_para_fmt *src)
{
    if (dst->before < 0) dst->before = src->before;
    if (dst->after < 0)  dst->after = src->after;
    if (dst->line < 0)   dst->line = src->line;
    if (!dst->line_rule[0])
        snprintf(dst->line_rule, sizeof(dst->line_rule), "%s", src->line_rule);
    if (dst->left < 0)    dst->left = src->left;
    if (dst->right < 0)   dst->right = src->right;
    /* firstLine e hanging sono la stessa proprieta' (rientro speciale):
     * vince la sorgente piu' vicina che ne definisce almeno uno. */
    if (dst->first < 0 && dst->hanging < 0) {
        dst->first = src->first;
        dst->hanging = src->hanging;
    }
}

/* --------------------------- stili (w:jc) --------------------------- */

void wml_free_styles(wml_styles *st)
{
    if (!st)
        return;
    free(st->items);
    st->items = NULL;
    st->count = 0;
    st->def_idx = -1;
    st->doc_jc[0] = 0;
    st->doc_font[0] = 0;
    st->doc_size_half = 0;
    st->doc_color[0] = 0;
    wml_para_fmt_init(&st->doc_fmt);
}

/* Legge w:val di <w:color> se composto da esattamente 6 cifre esadecimali. */
static int parse_hex_color(const xtok *t, char out[7])
{
    char val[16];
    int k;

    if (!xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val)) ||
        strlen(val) != 6)
        return 0;
    for (k = 0; k < 6; k++) {
        char ch = val[k];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
              (ch >= 'A' && ch <= 'F')))
            return 0;
    }
    strcpy(out, val);
    return 1;
}

/* Legge word/styles.xml e tiene cio' che serve all'HTML: w:jc, w:spacing,
 * w:ind, w:sz e w:color di ogni stile, la catena w:basedOn, lo stile
 * predefinito e i valori di w:docDefaults. Gli altri aspetti sono ignorati. */
int wml_parse_styles(const char *xml, size_t len, wml_styles *st)
{
    xscan s;
    xtok t;
    int in_doc = 0, in_pprd = 0, in_ppr = 0;
    int in_style = 0, style_ppr = 0, idx = -1;
    int in_rpr = 0, rpr_style = 0;
    char docdefault_font[64] = "";

    if (!st)
        return 0;
    st->items = NULL;
    st->count = 0;
    st->def_idx = -1;
    st->doc_jc[0] = 0;
    st->doc_font[0] = 0;
    st->doc_size_half = 0;
    st->doc_color[0] = 0;
    wml_para_fmt_init(&st->doc_fmt);

    xs_init(&s, xml, len);
    while (xs_next(&s, &t)) {
        if (t.kind != XT_TAG)
            continue;

        if (!t.closing) {
            if (xname_is(&t, "docDefaults")) {
                if (!t.self_closing) in_doc = 1;
                continue;
            }
            if (in_doc && xname_is(&t, "pPrDefault")) {
                if (!t.self_closing) in_pprd = 1;
                continue;
            }
            if (in_pprd && xname_is_w(&t, "pPr")) {
                if (!t.self_closing) in_ppr = 1;
                continue;
            }
            if (in_ppr && xname_is_w(&t, "jc")) {
                char v[16];
                if (!xattr(t.attrs, t.attrs_len, "w:val", v, sizeof(v)))
                    strcpy(v, "left"); /* val predefinito di ST_Jc */
                snprintf(st->doc_jc, sizeof(st->doc_jc), "%s", v);
                continue;
            }
            if (in_ppr && xname_is_w(&t, "spacing")) {
                parse_spacing(&t, &st->doc_fmt);
                continue;
            }
            if (in_ppr && xname_is_w(&t, "ind")) {
                parse_ind(&t, &st->doc_fmt);
                continue;
            }
            if ((in_doc || in_style) && xname_is_w(&t, "rPr")) {
                if (!t.self_closing) {
                    in_rpr = 1;
                    rpr_style = in_style;
                }
                continue;
            }
            if (in_rpr && xname_is_w(&t, "rFonts")) {
                char v[64];
                if (!xattr(t.attrs, t.attrs_len, "w:ascii", v, sizeof(v)) &&
                    !xattr(t.attrs, t.attrs_len, "w:hAnsi", v, sizeof(v)) &&
                    !xattr(t.attrs, t.attrs_len, "w:cs", v, sizeof(v)))
                    v[0] = 0;
                if (v[0]) {
                    if (rpr_style && idx >= 0)
                        snprintf(st->items[idx].font, sizeof(st->items[idx].font), "%s", v);
                    else if (!rpr_style)
                        snprintf(docdefault_font, sizeof(docdefault_font), "%s", v);
                }
                continue;
            }
            if (in_rpr && xname_is_w(&t, "sz")) {
                char v[16];
                if (xattr(t.attrs, t.attrs_len, "w:val", v, sizeof(v))) {
                    int sz = atoi(v);
                    if (rpr_style && idx >= 0)
                        st->items[idx].size_half = sz;
                    else if (!rpr_style)
                        st->doc_size_half = sz;
                }
                continue;
            }
            if (in_rpr && xname_is_w(&t, "color")) {
                char hex[7];
                if (parse_hex_color(&t, hex)) {
                    if (rpr_style && idx >= 0)
                        strcpy(st->items[idx].color, hex);
                    else if (!rpr_style)
                        strcpy(st->doc_color, hex);
                }
                continue;
            }
            if (xname_is_w(&t, "style")) {
                char id[64], dflt[8], type[24];
                idx = -1;
                if (xattr(t.attrs, t.attrs_len, "w:styleId", id, sizeof(id))) {
                    wml_style *np = (wml_style *)realloc(
                        st->items, (size_t)(st->count + 1) * sizeof(wml_style));
                    if (!np) {
                        wml_free_styles(st);
                        return 0;
                    }
                    st->items = np;
                    idx = st->count++;
                    memset(&st->items[idx], 0, sizeof(wml_style));
                    wml_para_fmt_init(&st->items[idx].fmt);
                    snprintf(st->items[idx].id, sizeof(st->items[idx].id), "%s", id);
                    /* Solo lo stile predefinito di tipo paragrafo: il file
                     * contiene anche default per carattere, tabella, lista. */
                    if (xattr(t.attrs, t.attrs_len, "w:type", type, sizeof(type)) &&
                        strcmp(type, "paragraph") == 0 &&
                        xattr(t.attrs, t.attrs_len, "w:default", dflt, sizeof(dflt)) &&
                        strcmp(dflt, "1") == 0)
                        st->def_idx = idx;
                }
                in_style = (idx >= 0 && !t.self_closing);
                style_ppr = 0;
                continue;
            }
            if (in_style && xname_is_w(&t, "basedOn")) {
                char v[64];
                if (idx >= 0 && xattr(t.attrs, t.attrs_len, "w:val", v, sizeof(v)))
                    snprintf(st->items[idx].based_on, sizeof(st->items[idx].based_on),
                             "%s", v);
                continue;
            }
            if (in_style && xname_is_w(&t, "pPr")) {
                if (!t.self_closing) style_ppr = 1;
                continue;
            }
            if (in_style && style_ppr && xname_is_w(&t, "jc")) {
                char v[16];
                if (idx >= 0) {
                    if (!xattr(t.attrs, t.attrs_len, "w:val", v, sizeof(v)))
                        strcpy(v, "left");
                    snprintf(st->items[idx].jc, sizeof(st->items[idx].jc), "%s", v);
                }
                continue;
            }
            if (in_style && style_ppr && idx >= 0 && xname_is_w(&t, "spacing")) {
                parse_spacing(&t, &st->items[idx].fmt);
                continue;
            }
            if (in_style && style_ppr && idx >= 0 && xname_is_w(&t, "ind")) {
                parse_ind(&t, &st->items[idx].fmt);
                continue;
            }
            continue;
        }

        /* tag di chiusura */
        if (xname_is(&t, "docDefaults")) {
            in_doc = 0; in_pprd = 0; in_ppr = 0;
        } else if (xname_is(&t, "pPrDefault")) {
            in_pprd = 0; in_ppr = 0;
        } else if (xname_is_w(&t, "pPr")) {
            if (in_ppr) in_ppr = 0;
            if (style_ppr) style_ppr = 0;
        } else if (xname_is_w(&t, "rPr")) {
            in_rpr = 0;
        } else if (xname_is_w(&t, "style")) {
            in_style = 0;
            style_ppr = 0;
            in_rpr = 0;
            idx = -1;
        }
    }

    /* Font predefinito effettivo: stile predefinito (o Normal), seguendo la
     * catena w:basedOn; in mancanza, il font di w:docDefaults. */
    {
        int best = st->def_idx, depth;
        if (best < 0) {
            int i;
            for (i = 0; i < st->count; i++)
                if (strcmp(st->items[i].id, "Normal") == 0) { best = i; break; }
        }
        for (depth = 0; best >= 0 && depth < 8 && !st->doc_font[0]; depth++) {
            int i, next = -1;
            if (st->items[best].font[0]) {
                snprintf(st->doc_font, sizeof(st->doc_font), "%s", st->items[best].font);
                break;
            }
            for (i = 0; i < st->count; i++)
                if (strcmp(st->items[i].id, st->items[best].based_on) == 0) { next = i; break; }
            best = next;
        }
    }
    if (!st->doc_font[0] && docdefault_font[0])
        snprintf(st->doc_font, sizeof(st->doc_font), "%s", docdefault_font);

    return 1;
}

static int style_find(const wml_styles *st, const char *id)
{
    int i;

    if (!st || !id || !id[0])
        return -1;
    for (i = 0; i < st->count; i++)
        if (strcmp(st->items[i].id, id) == 0)
            return i;
    return -1;
}

/* Risolve w:sz (half points) di uno stile seguendo la catena w:basedOn.
 * Per gli stili di paragrafo, se lo stile non esiste o non definisce w:sz,
 * si ricade sullo stile predefinito e poi su w:docDefaults. Per gli stili di
 * carattere (allow_default = 0) l'assenza di w:sz significa ereditare dal
 * paragrafo, quindi si ritorna 0. */
static int resolve_size_half(const wml_styles *st, const char *style_id,
                              int allow_default)
{
    int idx, hops = 0;

    if (!st)
        return 0;
    idx = (style_id && style_id[0]) ? style_find(st, style_id) : -1;
    if (idx < 0) {
        if (!allow_default)
            return 0;
        idx = st->def_idx;
    }
    while (idx >= 0 && hops++ < 16) {
        if (st->items[idx].size_half > 0)
            return st->items[idx].size_half;
        idx = style_find(st, st->items[idx].based_on);
    }
    return allow_default ? st->doc_size_half : 0;
}

/* Risolve w:color (6 cifre hex) di uno stile seguendo la catena w:basedOn. */
static const char *resolve_color(const wml_styles *st, const char *style_id,
                                 int allow_default)
{
    int idx, hops = 0;

    if (!st)
        return NULL;
    idx = (style_id && style_id[0]) ? style_find(st, style_id) : -1;
    if (idx < 0) {
        if (!allow_default)
            return NULL;
        idx = st->def_idx;
    }
    while (idx >= 0 && hops++ < 16) {
        if (st->items[idx].color[0])
            return st->items[idx].color;
        idx = style_find(st, st->items[idx].based_on);
    }
    return (allow_default && st->doc_color[0]) ? st->doc_color : NULL;
}

/* Valore OOXML di w:jc -> text-align CSS. NULL se non riconosciuto. */
static const char *jc_to_css(const char *jc)
{
    if (!jc || !jc[0])
        return NULL;
    if (strcmp(jc, "left") == 0 || strcmp(jc, "start") == 0)
        return "left";
    if (strcmp(jc, "right") == 0 || strcmp(jc, "end") == 0)
        return "right";
    if (strcmp(jc, "center") == 0)
        return "center";
    if (strcmp(jc, "both") == 0 || strcmp(jc, "bothStr") == 0 ||
        strcmp(jc, "distribute") == 0 || strcmp(jc, "thaiDistribute") == 0)
        return "justify";
    return NULL;
}

/* --------------------------- converter --------------------------- */

typedef struct {
    int block;      /* fuori da w:p: il div ha senso, inline no */
    int div_open;   /* <div> gia' emesso a <w:sdtContent> */
    int in_pr;      /* dentro w:sdtPr */
    char tag[64];
    char alias[64];
} wml_sdt_frame;

typedef struct wml_ctx {
    htmlbuf *out;
    const wml_rels *rels;
    const zip_arc *zip;         /* archivio DOCX per i media, puo' essere NULL */

    const wml_styles *styles;   /* stili di styles.xml, puo' essere NULL */

    int alt_depth;      /* dentro mc:AlternateContent */
    int alt_skip;       /* dentro mc:Fallback: ignora fino alla chiusura */
    int in_drawing;     /* dentro w:drawing */
    int img_w;          /* larghezza in px da wp:extent, 0 se assente */
    int img_block;      /* drawing ancorato con wrapTopAndBottom */

    int heading;        /* 0 = <p>, 1..6 = <hN> */
    char jc[16];        /* w:jc diretto del paragrafo, "" se assente */
    char style_id[64];  /* w:pStyle del paragrafo, "" se assente */
    char rstyle[64];    /* w:rStyle del run, "" se assente */
    wml_para_fmt fmt;   /* w:spacing/w:ind diretti del paragrafo */
    int in_tbl;           /* inside a table */
    int in_tr;            /* inside a table row */
    int in_tc;            /* inside a table cell */
    int tc_open;          /* <td> emitted for current cell */
    int tcpr, trpr;       /* inside w:tcPr / w:trPr */
    int tc_bg_on, tr_bg_on; /* w:shd fill di cella / riga */
    char tc_bg[7], tr_bg[7];
    int tc_span;            /* w:gridSpan della cella corrente */
    int in_para;
    int para_tag_open;
    int para_content;
    int paragraphs;

    int in_run;
    int run_open;
    int bold, italic, underline;
    int color_on;
    char color[7];
    int bg_on;          /* evidenziazione/sfondo del run */
    char bg[7];
    int size_half;      /* w:sz: half points */

    int ppr;            /* inside w:pPr */
    int rpr;            /* inside w:rPr (1 = run props, 2 = ignored pPr rPr) */
    int capture;        /* inside w:t */
    int preserve;
    int skip;           /* inside w:instrText / w:delText */
    int link_open;

    int err;

    /* w:sdt (rich-text content control): per gli SDT block-level il
     * contenuto e' racchiuso in <div class="<tag>" id="<alias>">,
     * con tag/alias letti da w:sdtPr (w:tag / w:alias @w:val). */
    wml_sdt_frame sdt[16];
    int sdt_depth;
} wml_ctx;

static int truthy(const xtok *t)
{
    char val[16];

    if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val))) {
        if (strcmp(val, "0") == 0 || strcmp(val, "false") == 0 ||
            strcmp(val, "none") == 0 || strcmp(val, "off") == 0)
            return 0;
        if (strcmp(val, "1") == 0 || strcmp(val, "true") == 0 ||
            strcmp(val, "on") == 0 || strcmp(val, "single") == 0 ||
            strcmp(val, "double") == 0)
            return 1;
        if (strcmp(val, "auto") == 0)
            return 0;
        /* any other value (e.g. "single") counts as on */
        return 1;
    }
    return 1;
}

/* Risolve l'allineamento del paragrafo corrente con le regole di Word:
 * w:jc diretto > stile del paragrafo (catena w:basedOn) > stile
 * predefinito > w:docDefaults. Restituisce il valore CSS o NULL. */
static const char *resolve_jc(const wml_ctx *c)
{
    char jc[16];
    const wml_styles *st = c->styles;
    int idx = -1, hops = 0;

    jc[0] = 0;
    if (c->jc[0]) {
        snprintf(jc, sizeof(jc), "%s", c->jc);
    } else if (st) {
        idx = style_find(st, c->style_id);
        if (idx < 0)
            idx = st->def_idx;
        while (idx >= 0 && hops++ < 16) {
            if (st->items[idx].jc[0]) {
                snprintf(jc, sizeof(jc), "%s", st->items[idx].jc);
                break;
            }
            idx = style_find(st, st->items[idx].based_on);
        }
        if (!jc[0] && st->doc_jc[0])
            snprintf(jc, sizeof(jc), "%s", st->doc_jc);
    }
    return jc_to_css(jc);
}

/* Accoda una dichiarazione CSS da un valore in twips: 15 twips = 1 px. */
static void css_twips(char *buf, size_t cap, size_t *n, const char *prop, int tw)
{
    if (tw % 15 == 0)
        *n += (size_t)snprintf(buf + *n, cap - *n, "%s:%dpx;", prop, tw / 15);
    else
        *n += (size_t)snprintf(buf + *n, cap - *n, "%s:%.2fpx;", prop, tw / 15.0);
}

/* Accoda l'attributo style="..." con font-size, allineamento e margini/
 * rientri risolti secondo le regole di Word: proprieta' dirette > stile del
 * paragrafo (catena w:basedOn) > stile predefinito > w:docDefaults.
 * La font-size viene emessa solo per gli stili presenti nel documento, cosi'
 * gli stili di styles.xml non utilizzati non entrano nell'HTML generato.
 * Se il paragrafo non ha nulla da dichiarare non viene emesso alcun
 * attributo e il CSS predefinito resta invariato. */
static void emit_para_style(wml_ctx *c)
{
    wml_para_fmt f;
    const wml_styles *st = c->styles;
    const char *align = resolve_jc(c);
    int size_half = resolve_size_half(st, c->style_id, 1);
    const char *color = resolve_color(st, c->style_id, 1);
    char css[320];
    size_t n = 0;
    int idx = -1, hops = 0;

    f = c->fmt;
    if (st) {
        idx = style_find(st, c->style_id);
        if (idx < 0)
            idx = st->def_idx;
        while (idx >= 0 && hops++ < 16) {
            fmt_merge(&f, &st->items[idx].fmt);
            idx = style_find(st, st->items[idx].based_on);
        }
        fmt_merge(&f, &st->doc_fmt);
    }

    css[0] = 0;
    if (size_half > 0)
        n += (size_t)snprintf(css + n, sizeof(css) - n, "font-size:%.2fpx;",
                              size_half * 2.0 / 3.0);
    if (color)
        n += (size_t)snprintf(css + n, sizeof(css) - n, "color:#%s;", color);
    if (align)
        n += (size_t)snprintf(css + n, sizeof(css) - n, "text-align:%s;", align);
    if (f.before >= 0)
        css_twips(css, sizeof(css), &n, "margin-top", f.before);
    if (f.after >= 0)
        css_twips(css, sizeof(css), &n, "margin-bottom", f.after);
    if (f.left >= 0)
        css_twips(css, sizeof(css), &n, "margin-left", f.left);
    if (f.right >= 0)
        css_twips(css, sizeof(css), &n, "margin-right", f.right);
    if (f.hanging >= 0)
        css_twips(css, sizeof(css), &n, "text-indent", -f.hanging);
    else if (f.first >= 0)
        css_twips(css, sizeof(css), &n, "text-indent", f.first);
    if (f.line > 0) {
        if (f.line_rule[0] && strcmp(f.line_rule, "auto") != 0)
            css_twips(css, sizeof(css), &n, "line-height", f.line);
        else if (f.line % 240 == 0)
            n += (size_t)snprintf(css + n, sizeof(css) - n, "line-height:%d;",
                                  f.line / 240);
        else
            n += (size_t)snprintf(css + n, sizeof(css) - n, "line-height:%.3f;",
                                  f.line / 240.0);
    }

    if (css[0])
        hb_printf(c->out, " style=\"%s\"", css);
}

/* Lo sfondo della cella e' indispensabile per le righe di intestazione:
 * Word usa spesso testo bianco su w:shd; senza il fill il testo sparisce
 * sul fondo bianco della pagina. */
static void open_td(wml_ctx *c)
{
    const char *bg = NULL;

    if (c->tc_bg_on)
        bg = c->tc_bg;
    else if (c->tr_bg_on)
        bg = c->tr_bg;

    hb_puts(c->out, "<td");
    if (c->tc_span > 1)
        hb_printf(c->out, " colspan=\"%d\"", c->tc_span);
    if (bg)
        hb_printf(c->out, " style=\"background-color:#%s\"", bg);
    hb_puts(c->out, ">");
    c->tc_open = 1;
}

static void open_para(wml_ctx *c)
{
    if (!c->in_para || c->para_tag_open)
        return;
    if (c->in_tc && !c->tc_open)
        open_td(c);
    if (c->heading >= 1 && c->heading <= 6)
        hb_printf(c->out, "<h%d", c->heading);
    else
        hb_puts(c->out, "<p");
    emit_para_style(c);
    hb_puts(c->out, ">");
    c->para_tag_open = 1;
}

static void close_para(wml_ctx *c)
{
    if (!c->in_para)
        return;

    if (!c->para_tag_open) {
        /* empty paragraph: keep the visual gap */
        if (c->in_tc && !c->tc_open)
            open_td(c);
        if (c->heading >= 1 && c->heading <= 6)
            hb_printf(c->out, "<h%d", c->heading);
        else
            hb_puts(c->out, "<p");
        emit_para_style(c);
        if (c->heading >= 1 && c->heading <= 6)
            hb_printf(c->out, ">&#160;</h%d>", c->heading);
        else
            hb_puts(c->out, ">&#160;</p>");
        c->paragraphs++;
    } else {
        if (!c->para_content)
            hb_puts(c->out, "&#160;");
        if (c->heading >= 1 && c->heading <= 6)
            hb_printf(c->out, "</h%d>", c->heading);
        else
            hb_puts(c->out, "</p>");
        c->paragraphs++;
    }
    c->in_para = 0;
    c->para_tag_open = 0;
    c->para_content = 0;
    c->heading = 0;
}

/* Dimensione effettiva del run: w:sz diretto > stile carattere (w:rStyle).
 * Se lo stile carattere non definisce w:sz si lascia 0, cosi' il run eredita
 * la font-size eventualmente gia' emessa sul paragrafo. */
static int run_size_half(const wml_ctx *c)
{
    if (c->size_half > 0)
        return c->size_half;
    return resolve_size_half(c->styles, c->rstyle, 0);
}

static void open_run(wml_ctx *c)
{
    int sz;

    if (!c->in_run || c->run_open || c->skip)
        return;

    sz = run_size_half(c);
    if (c->color_on || sz > 0 || c->bg_on) {
        hb_puts(c->out, "<span style=\"");
        if (c->bg_on)
            hb_printf(c->out, "background-color:#%s;", c->bg);
        if (c->color_on)
            hb_printf(c->out, "color:#%s;", c->color);
        if (sz > 0) {
            /* half points -> px: pt = sz/2; px = pt * 96 / 72 = sz*2/3 */
            hb_printf(c->out, "font-size:%.2fpx;", sz * 2.0 / 3.0);
        }
        hb_puts(c->out, "\">");
    }
    if (c->bold)
        hb_puts(c->out, "<strong>");
    if (c->italic)
        hb_puts(c->out, "<em>");
    if (c->underline)
        hb_puts(c->out, "<u>");
    c->run_open = 1;
}

static void close_run(wml_ctx *c)
{
    if (!c->run_open)
        return;
    if (c->underline)
        hb_puts(c->out, "</u>");
    if (c->italic)
        hb_puts(c->out, "</em>");
    if (c->bold)
        hb_puts(c->out, "</strong>");
    if (c->color_on || run_size_half(c) > 0 || c->bg_on)
        hb_puts(c->out, "</span>");
    c->run_open = 0;
}

static void reset_run(wml_ctx *c)
{
    c->bold = c->italic = c->underline = 0;
    c->color_on = 0;
    c->color[0] = 0;
    c->bg_on = 0;
    c->bg[0] = 0;
    c->size_half = 0;
    c->rstyle[0] = 0;
    c->run_open = 0;
}

static void start_hyperlink(wml_ctx *c, const xtok *t)
{
    char id[48], anchor[256];
    const char *target = NULL;

    if (c->link_open)
        return;

    if (xattr(t->attrs, t->attrs_len, "r:id", id, sizeof(id)))
        target = rel_lookup(c->rels, id);
    if (!target && xattr(t->attrs, t->attrs_len, "w:anchor", anchor, sizeof(anchor))) {
        open_para(c);
        hb_puts(c->out, "<a href=\"#");
        hb_escape(c->out, anchor, strlen(anchor));
        hb_puts(c->out, "\">");
        c->link_open = 1;
        c->para_content = 1;
        return;
    }
    if (!target)
        return;

    open_para(c);
    hb_puts(c->out, "<a href=\"");
    hb_escape(c->out, target, strlen(target));
    hb_puts(c->out, "\">");
    c->link_open = 1;
    c->para_content = 1;
}

static void end_hyperlink(wml_ctx *c)
{
    if (!c->link_open)
        return;
    hb_puts(c->out, "</a>");
    c->link_open = 0;
}

/* --------------------------- immagini --------------------------- */

#define WML_IMG_MAX_BYTES (16u * 1024u * 1024u)
#define WML_EMU_PER_PX    9525.0   /* 914400 EMU per pollice / 96 px */

/*
 * Nome dell'entry ZIP corrispondente al Target di una relazione:
 * "media/image1.png" -> "word/media/image1.png". Rifiuta URL esterni,
 * drive e path che risalgono l'albero ("..").
 */
static int resolve_media_entry(const char *target, char *out, size_t cap)
{
    char norm[768];
    size_t i, n;

    if (!target || !target[0] || !cap)
        return 0;
    n = strlen(target);
    if (n >= sizeof(norm))
        return 0;
    for (i = 0; i < n; i++)
        norm[i] = (target[i] == '\\') ? '/' : target[i];
    norm[n] = 0;
    if (strchr(norm, ':') || strstr(norm, ".."))
        return 0;
    while (norm[0] == '/')
        memmove(norm, norm + 1, strlen(norm));
    if (strncmp(norm, "word/", 5) == 0)
        snprintf(out, cap, "%s", norm);
    else
        snprintf(out, cap, "word/%s", norm);
    return out[0] != 0;
}

static int ci_eq(const char *a, const char *b)
{
    while (*a && *b) {
        char ca = *a, cb = *b;
        if (ca >= 'A' && ca <= 'Z') ca = (char)(ca - 'A' + 'a');
        if (cb >= 'A' && cb <= 'Z') cb = (char)(cb - 'A' + 'a');
        if (ca != cb)
            return 0;
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* MIME dei formati che il browser sa mostrare; NULL = non incorporare
 * (es. EMF/WMF/TIFF: il convertitore li ignorava gia' prima). */
static const char *image_mime(const char *path)
{
    const char *dot = strrchr(path, '.');

    if (!dot)
        return NULL;
    if (ci_eq(dot, ".png"))  return "image/png";
    if (ci_eq(dot, ".jpg") || ci_eq(dot, ".jpeg")) return "image/jpeg";
    if (ci_eq(dot, ".gif"))  return "image/gif";
    if (ci_eq(dot, ".bmp"))  return "image/bmp";
    if (ci_eq(dot, ".webp")) return "image/webp";
    if (ci_eq(dot, ".svg"))  return "image/svg+xml";
    return NULL;
}

/* cx/cy di wp:extent (EMU) -> px arrotondati, limitati a 10000. */
static int emu_to_px(const char *v)
{
    char *end = NULL;
    double d;
    long px;

    if (!v || !v[0])
        return 0;
    d = strtod(v, &end);
    if (end == v || d <= 0 || d > 1e9)
        return 0;
    px = (long)(d / WML_EMU_PER_PX + 0.5);
    if (px < 1) px = 1;
    if (px > 10000) px = 10000;
    return (int)px;
}

static void hb_base64(htmlbuf *b, const unsigned char *data, size_t n)
{
    static const char tbl[] =
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    char chunk[4];
    size_t i = 0;

    if (!hb_reserve(b, ((n + 2) / 3) * 4))
        return;
    while (i + 3 <= n) {
        unsigned v = ((unsigned)data[i] << 16) |
                     ((unsigned)data[i + 1] << 8) |
                     (unsigned)data[i + 2];
        chunk[0] = tbl[(v >> 18) & 63];
        chunk[1] = tbl[(v >> 12) & 63];
        chunk[2] = tbl[(v >> 6) & 63];
        chunk[3] = tbl[v & 63];
        hb_putn(b, chunk, 4);
        i += 3;
    }
    if (i < n) {
        unsigned v = (unsigned)data[i] << 16;
        if (i + 1 < n)
            v |= (unsigned)data[i + 1] << 8;
        chunk[0] = tbl[(v >> 18) & 63];
        chunk[1] = tbl[(v >> 12) & 63];
        chunk[2] = (i + 1 < n) ? tbl[(v >> 6) & 63] : '=';
        chunk[3] = '=';
        hb_putn(b, chunk, 4);
    }
}

/* Emette <img src="data:..."> per la relazione rid, se il Target e' un media
 * presente nello ZIP. px_w: larghezza in px (0 = dimensioni naturali);
 * block: immagine ancorata con wrapTopAndBottom, resa a blocco. */
static void emit_image_rel(wml_ctx *c, const char *rid, int px_w, int block)
{
    char entry[768];
    char *blob = NULL;
    size_t blob_len = 0;
    const char *target, *mime;

    if (!c->zip || !c->rels || !rid || !rid[0])
        return;
    target = rel_lookup(c->rels, rid);
    if (!target || !resolve_media_entry(target, entry, sizeof(entry)))
        return;
    mime = image_mime(entry);
    if (!mime)
        return;
    if (!zip_read(c->zip, entry, &blob, &blob_len) || !blob) {
        free(blob);
        return;
    }
    if (blob_len == 0 || blob_len > WML_IMG_MAX_BYTES) {
        free(blob);
        return;
    }

    open_para(c);
    open_run(c);
    hb_printf(c->out, "<img src=\"data:%s;base64,", mime);
    hb_base64(c->out, (const unsigned char *)blob, blob_len);
    hb_puts(c->out, "\" alt=\"\" style=\"");
    if (px_w > 0)
        hb_printf(c->out, "width:%dpx;", px_w);
    hb_puts(c->out, "max-width:100%;height:auto;");
    if (block)
        hb_puts(c->out, "display:block;");
    hb_puts(c->out, "\">");
    c->para_content = 1;
    free(blob);
}

/* Valore esadecimale RGB a 6 cifre? */
static int hex6_ok(const char *val)
{
    int k;

    if (!val || strlen(val) != 6)
        return 0;
    for (k = 0; k < 6; k++) {
        char ch = val[k];
        if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
              (ch >= 'A' && ch <= 'F')))
            return 0;
    }
    return 1;
}

/* Nome di w:highlight -> colore RGB usato da Word; NULL se sconosciuto. */
static const char *highlight_hex(const char *name)
{
    static const struct { const char *name, *hex; } map[] = {
        {"black", "000000"}, {"blue", "0000FF"}, {"cyan", "00FFFF"},
        {"green", "00FF00"}, {"magenta", "FF00FF"}, {"red", "FF0000"},
        {"yellow", "FFFF00"}, {"white", "FFFFFF"},
        {"darkBlue", "000080"}, {"darkCyan", "008080"},
        {"darkGreen", "008000"}, {"darkMagenta", "800080"},
        {"darkRed", "800000"}, {"darkYellow", "808000"},
        {"darkGray", "808080"}, {"lightGray", "C0C0C0"}
    };
    int i;

    for (i = 0; i < (int)(sizeof(map) / sizeof(map[0])); i++)
        if (strcmp(name, map[i].name) == 0)
            return map[i].hex;
    return NULL;
}

static void handle_tag(wml_ctx *c, const xtok *t)
{
    /* text-bearing leaf tags handled before the generic dispatch */
    if (!t->closing && xname_is_w(t, "t")) {
        char space[24];

        if (t->self_closing)
            return;
        open_para(c);
        open_run(c);
        c->capture = 1;
        c->preserve = xattr(t->attrs, t->attrs_len, "xml:space", space, sizeof(space)) &&
                      strcmp(space, "preserve") == 0;
        return;
    }
    if (t->closing && xname_is_w(t, "t")) {
        c->capture = 0;
        c->preserve = 0;
        return;
    }
    if (c->capture)
        return; /* no nested tags inside w:t */

    /* w:sdt: content control. A <w:sdtContent> degli SDT block-level
     * (non dentro un paragrafo) emette <div class="<tag>" id="<alias>">
     * (alias in minuscolo ASCII), chiusa alla fine di sdtContent; gli
     * SDT inline non producono markup, il testo resta nel paragrafo. */
    if (xname_is_w(t, "sdt")) {
        if (t->closing) {
            if (c->sdt_depth > 0) {
                c->sdt_depth--;
                if (c->sdt[c->sdt_depth].div_open)
                    hb_puts(c->out, "</div>");
            }
            return;
        }
        if (!t->self_closing && c->sdt_depth < 16) {
            wml_sdt_frame *f = &c->sdt[c->sdt_depth++];
            memset(f, 0, sizeof(*f));
            f->block = !c->in_para;
        }
        return;
    }
    if (c->sdt_depth > 0) {
        wml_sdt_frame *f = &c->sdt[c->sdt_depth - 1];
        if (xname_is_w(t, "sdtPr")) {
            f->in_pr = t->closing ? 0 : 1;
            return;
        }
        if (f->in_pr) {
            char val[64];
            if (!t->closing && xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val))) {
                if (xname_is_w(t, "tag"))
                    snprintf(f->tag, sizeof(f->tag), "%s", val);
                else if (xname_is_w(t, "alias")) {
                    char *p;
                    for (p = val; *p; p++)
                        if (*p >= 'A' && *p <= 'Z')
                            *p = (char)(*p - 'A' + 'a');
                    snprintf(f->alias, sizeof(f->alias), "%s", val);
                }
            }
            return;
        }
        if (xname_is_w(t, "sdtContent")) {
            if (!t->closing) {
                if (f->block && !f->div_open && (f->tag[0] || f->alias[0])) {
                    hb_puts(c->out, "<div");
                    if (f->tag[0]) {
                        hb_puts(c->out, " class=\"");
                        hb_escape(c->out, f->tag, strlen(f->tag));
                        hb_putc(c->out, '"');
                    }
                    if (f->alias[0]) {
                        hb_puts(c->out, " id=\"");
                        hb_escape(c->out, f->alias, strlen(f->alias));
                        hb_putc(c->out, '"');
                    }
                    hb_puts(c->out, ">");
                    f->div_open = 1;
                }
            } else if (f->div_open) {
                hb_puts(c->out, "</div>");
                f->div_open = 0;
            }
            return;
        }
    }

    /* mc:AlternateContent: elabora mc:Choice, ignora mc:Fallback (resa VML
     * alternativa dello stesso oggetto: senza skip le immagini verrebbero
     * emesse due volte). */
    if (xname_is(t, "AlternateContent")) {
        if (t->closing) {
            if (c->alt_depth > 0)
                c->alt_depth--;
            if (c->alt_depth == 0)
                c->alt_skip = 0;
        } else if (!t->self_closing) {
            c->alt_depth++;
        }
        return;
    }
    if (c->alt_depth > 0 && xname_is(t, "Fallback")) {
        if (!t->closing)
            c->alt_skip++;
        else if (c->alt_skip > 0)
            c->alt_skip--;
        return;
    }
    if (c->alt_skip > 0)
        return;

    /* w:drawing (DrawingML): estensione da wp:extent, immagine da a:blip. */
    if (xname_is_w(t, "drawing")) {
        if (t->closing) {
            c->in_drawing = 0;
        } else if (!t->self_closing) {
            c->in_drawing = 1;
            c->img_w = 0;
            c->img_block = 0;
        }
        return;
    }
    if (c->in_drawing) {
        if (xname_is(t, "extent") && !t->closing) {
            char v[24];
            if (xattr(t->attrs, t->attrs_len, "cx", v, sizeof(v)))
                c->img_w = emu_to_px(v);
            return;
        }
        if (xname_is(t, "wrapTopAndBottom")) {
            if (!t->closing)
                c->img_block = 1;
            return;
        }
        if (xname_is(t, "blip") && !t->closing) {
            char id[48];
            if (xattr(t->attrs, t->attrs_len, "r:embed", id, sizeof(id)) ||
                xattr(t->attrs, t->attrs_len, "r:link", id, sizeof(id)))
                emit_image_rel(c, id, c->img_w, c->img_block);
            return;
        }
    }
    /* VML (w:pict / w:object): anteprima immagine dell'oggetto. */
    if (xname_is(t, "imagedata") && !t->closing) {
        char id[48];
        if (xattr(t->attrs, t->attrs_len, "r:id", id, sizeof(id)) ||
            xattr(t->attrs, t->attrs_len, "o:relid", id, sizeof(id)))
            emit_image_rel(c, id, c->in_drawing ? c->img_w : 0, c->img_block);
        return;
    }

    if (xname_is_w(t, "tbl")) {
        if (t->self_closing) {
            hb_puts(c->out, "<table></table>");
            return;
        }
        if (!t->closing) {
            if (c->in_para)
                close_para(c);
            c->in_tbl = 1;
            c->in_tr = 0;
            c->in_tc = 0;
            c->tc_open = 0;
            hb_puts(c->out, "<table>");
            return;
        } else {
            if (c->in_para)
                close_para(c);
            c->in_tbl = 0;
            c->in_tr = 0;
            c->in_tc = 0;
            c->tc_open = 0;
            hb_puts(c->out, "</table>");
            return;
        }
    }

    if (xname_is_w(t, "tr")) {
        if (t->self_closing) {
            hb_puts(c->out, "<tr></tr>");
            return;
        }
        if (!t->closing) {
            if (c->in_para)
                close_para(c);
            c->in_tr = 1;
            c->trpr = 0;
            c->tr_bg_on = 0;
            c->tr_bg[0] = 0;
            hb_puts(c->out, "<tr>");
            return;
        } else {
            c->in_tr = 0;
            c->trpr = 0;
            c->tr_bg_on = 0;
            c->tr_bg[0] = 0;
            hb_puts(c->out, "</tr>");
            return;
        }
    }

    if (xname_is_w(t, "tc")) {
        if (t->self_closing) {
            hb_puts(c->out, "<td></td>");
            return;
        }
        if (!t->closing) {
            if (c->in_para)
                close_para(c);
            c->in_tc = 1;
            c->tc_open = 0;
            c->tcpr = 0;
            c->tc_bg_on = 0;
            c->tc_bg[0] = 0;
            c->tc_span = 0;
            return;
        } else {
            if (c->in_para)
                close_para(c);
            if (!c->tc_open)
                open_td(c);
            hb_puts(c->out, "</td>");
            c->in_tc = 0;
            c->tc_open = 0;
            c->tcpr = 0;
            c->tc_bg_on = 0;
            c->tc_bg[0] = 0;
            c->tc_span = 0;
            return;
        }
    }

    if (xname_is_w(t, "p")) {
        if (t->self_closing) {
            if (c->in_para)
                close_para(c);
            hb_puts(c->out, "<p>&#160;</p>");
            c->paragraphs++;
            return;
        }
        if (!t->closing) {
            if (c->in_para)
                close_para(c);
            c->in_para = 1;
            c->para_tag_open = 0;
            c->para_content = 0;
            c->heading = 0;
            c->jc[0] = 0;
            c->style_id[0] = 0;
            wml_para_fmt_init(&c->fmt);
            c->ppr = 0;
            c->rpr = 0;
            c->in_run = 0;
            reset_run(c);
        } else {
            close_para(c);
        }
        return;
    }

    if (xname_is_w(t, "tcPr")) {
        c->tcpr = t->closing ? 0 : 1;
        return;
    }
    if (xname_is_w(t, "trPr")) {
        c->trpr = t->closing ? 0 : 1;
        return;
    }
    if (xname_is_w(t, "gridSpan") && !t->closing && c->tcpr) {
        char val[16];
        int n;
        if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val))) {
            n = atoi(val);
            if (n < 1) n = 1;
            if (n > 64) n = 64;
            c->tc_span = n;
        }
        return;
    }
    if (xname_is_w(t, "shd") && !t->closing && !c->rpr && (c->tcpr || c->trpr)) {
        char val[16];
        int ok = 1, k;
        if (xattr(t->attrs, t->attrs_len, "w:fill", val, sizeof(val)) &&
            strlen(val) == 6 && strcmp(val, "auto") != 0) {
            for (k = 0; k < 6; k++) {
                char ch = val[k];
                if (!((ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') ||
                      (ch >= 'A' && ch <= 'F')))
                    ok = 0;
            }
            if (ok) {
                if (c->tcpr) {
                    strcpy(c->tc_bg, val);
                    c->tc_bg_on = 1;
                } else {
                    strcpy(c->tr_bg, val);
                    c->tr_bg_on = 1;
                }
            }
        }
        return;
    }
    if (xname_is_w(t, "pPr")) {
        c->ppr = t->closing ? 0 : 1;
        return;
    }
    if (xname_is_w(t, "rPr")) {
        if (t->closing)
            c->rpr = 0;
        else
            c->rpr = c->ppr ? 2 : 1;
        return;
    }

    if (xname_is_w(t, "pStyle") && !t->closing) {
        char val[64];
        if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val))) {
            snprintf(c->style_id, sizeof(c->style_id), "%s", val);
            if (strncmp(val, "Heading", 7) == 0 && val[7] >= '1' && val[7] <= '9')
                c->heading = val[7] - '0';
            else if (strcmp(val, "Title") == 0)
                c->heading = 1;
        }
        return;
    }

    if (xname_is_w(t, "jc") && c->ppr && !c->rpr && !t->closing) {
        /* allineamento del paragrafo: w:pPr/w:jc */
        char val[16];
        if (!xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val)))
            strcpy(val, "left");
        snprintf(c->jc, sizeof(c->jc), "%s", val);
        return;
    }

    if (xname_is_w(t, "spacing") && c->ppr && !c->rpr && !t->closing) {
        parse_spacing(t, &c->fmt);
        return;
    }
    if (xname_is_w(t, "ind") && c->ppr && !c->rpr && !t->closing) {
        parse_ind(t, &c->fmt);
        return;
    }

    if (xname_is_w(t, "r")) {
        if (t->closing) {
            close_run(c);
            c->in_run = 0;
        } else {
            c->in_run = 1;
            reset_run(c);
        }
        return;
    }

    if (c->rpr == 1) {
        if (xname_is_w(t, "rStyle") && !t->closing) {
            char val[64];
            if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val)))
                snprintf(c->rstyle, sizeof(c->rstyle), "%s", val);
            return;
        }
        if (xname_is_w(t, "b")) {
            if (!t->closing) c->bold = truthy(t);
            return;
        }
        if (xname_is_w(t, "i")) {
            if (!t->closing) c->italic = truthy(t);
            return;
        }
        if (xname_is_w(t, "u")) {
            if (!t->closing) c->underline = truthy(t);
            return;
        }
        if (xname_is_w(t, "color") && !t->closing) {
            char hex[7];
            if (parse_hex_color(t, hex)) {
                strcpy(c->color, hex);
                c->color_on = 1;
            }
            return;
        }
        if (xname_is_w(t, "sz") && !t->closing) {
            char val[16];
            if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val)))
                c->size_half = atoi(val);
            return;
        }
        if (xname_is_w(t, "highlight") && !t->closing) {
            char val[24];
            if (xattr(t->attrs, t->attrs_len, "w:val", val, sizeof(val))) {
                const char *hex = highlight_hex(val);
                if (hex) {
                    snprintf(c->bg, sizeof(c->bg), "%s", hex);
                    c->bg_on = 1;
                } else if (strcmp(val, "none") == 0) {
                    c->bg[0] = 0;
                    c->bg_on = 0;
                }
            }
            return;
        }
        if (xname_is_w(t, "shd") && !t->closing) {
            /* sfondo del testo (w:shd dentro w:rPr), es. testo evidenziato
             * con "Colore sfondo testo" invece di w:highlight */
            char val[16];
            if (xattr(t->attrs, t->attrs_len, "w:fill", val, sizeof(val)) &&
                strcmp(val, "auto") != 0 && hex6_ok(val)) {
                snprintf(c->bg, sizeof(c->bg), "%s", val);
                c->bg_on = 1;
            }
            return;
        }
    }

    if (xname_is_w(t, "br") || xname_is_w(t, "cr")) {
        if (!t->closing) {
            open_para(c);
            open_run(c);
            hb_puts(c->out, "<br>");
            c->para_content = 1;
        }
        return;
    }
    if (xname_is_w(t, "tab") && !t->closing) {
        open_para(c);
        open_run(c);
        hb_puts(c->out, "&#160;&#160;&#160;&#160;");
        c->para_content = 1;
        return;
    }
    if (xname_is_w(t, "noBreakHyphen") && !t->closing) {
        open_para(c);
        open_run(c);
        hb_putc(c->out, '-');
        c->para_content = 1;
        return;
    }

    if (xname_is_w(t, "hyperlink")) {
        if (t->closing)
            end_hyperlink(c);
        else
            start_hyperlink(c, t);
        return;
    }

    if (xname_is_w(t, "instrText") || xname_is_w(t, "delText")) {
        c->skip = t->closing ? 0 : 1;
        return;
    }
}

/* ----------------------- geometria di pagina ----------------------- */

int wml_parse_page(const char *xml, size_t len, wml_page *pg)
{
    xscan s;
    xtok t;
    wml_page cur;
    int in_sect = 0, found = 0;

    if (!pg)
        return 0;
    memset(pg, 0, sizeof(*pg));
    pg->top = pg->right = pg->bottom = pg->left = -1;

    memset(&cur, 0, sizeof(cur));
    cur.top = cur.right = cur.bottom = cur.left = -1;

    xs_init(&s, xml, len);
    while (xs_next(&s, &t)) {
        if (t.kind != XT_TAG)
            continue;

        if (xname_is_w(&t, "sectPr")) {
            if (!t.closing) {
                memset(&cur, 0, sizeof(cur));
                cur.top = cur.right = cur.bottom = cur.left = -1;
                in_sect = 1;
                if (t.self_closing) {
                    *pg = cur;
                    found = 1;
                    in_sect = 0;
                }
            } else if (in_sect) {
                *pg = cur;
                found = 1;
                in_sect = 0;
            }
            continue;
        }
        if (!in_sect || t.closing)
            continue;

        if (xname_is_w(&t, "pgSz")) {
            char v[24];
            if (xattr(t.attrs, t.attrs_len, "w:w", v, sizeof(v)))
                cur.width = atoi(v);
            if (xattr(t.attrs, t.attrs_len, "w:h", v, sizeof(v)))
                cur.height = atoi(v);
        } else if (xname_is_w(&t, "pgMar")) {
            char v[24];
            if (xattr(t.attrs, t.attrs_len, "w:top", v, sizeof(v)))
                cur.top = atoi(v);
            if (xattr(t.attrs, t.attrs_len, "w:right", v, sizeof(v)))
                cur.right = atoi(v);
            if (xattr(t.attrs, t.attrs_len, "w:bottom", v, sizeof(v)))
                cur.bottom = atoi(v);
            if (xattr(t.attrs, t.attrs_len, "w:left", v, sizeof(v)))
                cur.left = atoi(v);
            if (xattr(t.attrs, t.attrs_len, "w:gutter", v, sizeof(v)))
                cur.gutter = atoi(v);
        }
    }
    return found;
}

int wml_to_html(const char *xml, size_t len, const wml_rels *rels,
                const wml_styles *styles, const zip_arc *zip,
                htmlbuf *out, int *paragraphs)
{
    wml_ctx c;
    xscan s;
    xtok t;

    memset(&c, 0, sizeof(c));
    c.out = out;
    c.rels = rels;
    c.zip = zip;
    c.styles = styles;

    xs_init(&s, xml, len);
    while (xs_next(&s, &t)) {
        if (t.kind == XT_TEXT) {
            if (c.capture && !c.skip && t.text_len) {
                hb_wml_text(out, t.text, t.text_len, c.preserve);
                c.para_content = 1;
            }
            continue;
        }
        handle_tag(&c, &t);
        if (out->err)
            return 0;
    }

    if (c.link_open)
        end_hyperlink(&c);
    close_run(&c);
    close_para(&c);

    if (paragraphs)
        *paragraphs += c.paragraphs;
    return out->err ? 0 : 1;
}
