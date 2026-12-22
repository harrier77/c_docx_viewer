#ifndef WML_H
#define WML_H

#include <stddef.h>
#include "htmlbuf.h"
#include "zip.h"

typedef struct wml_rel {
    char id[48];
    char target[768];
} wml_rel;

typedef struct wml_rels {
    wml_rel *items;
    int      count;
} wml_rels;

/* Parse word/_rels/document.xml.rels. Returns 1 on success (count may be 0). */
int  wml_parse_rels(const char *xml, size_t len, wml_rels *rels);
void wml_free_rels(wml_rels *rels);

/* ---- formattazione paragrafo (spaziatura e rientri OOXML) ---- */

/* Valori in twips (1/20 di punto, 15 twips = 1 px a 96 dpi); -1 = assente. */
typedef struct wml_para_fmt {
    int  before;       /* w:spacing w:before */
    int  after;        /* w:spacing w:after */
    int  line;         /* w:spacing w:line */
    char line_rule[12]; /* w:lineRule: "auto", "exact", "atLeast", "" */
    int  left;         /* w:ind w:left/w:start */
    int  right;        /* w:ind w:right/w:end */
    int  first;        /* w:ind w:firstLine */
    int  hanging;      /* w:ind w:hanging (positivo) */
} wml_para_fmt;

void wml_para_fmt_init(wml_para_fmt *f);

/* ---- stili (w:jc, spaziatura, rientri, font) ---- */

typedef struct wml_style {
    char id[64];        /* w:styleId */
    char based_on[64];  /* w:basedOn w:val (catena di ereditarieta') */
    char jc[16];        /* w:jc w:val dentro w:pPr, "" se assente */
    char font[64];      /* w:rFonts (ascii/hAnsi/cs) dello stile, "" se assente */
    int  size_half;     /* w:sz in half points, 0 se assente */
    char color[7];      /* w:color w:val (6 cifre hex), "" se assente */
    wml_para_fmt fmt;   /* w:spacing/w:ind dentro w:pPr */
} wml_style;

typedef struct wml_styles {
    wml_style *items;
    int        count;
    int        def_idx;    /* stile predefinito (w:default="1"), -1 se nessuno */
    char       doc_jc[16]; /* w:jc di w:docDefaults/w:pPrDefault/w:pPr, "" se assente */
    char       doc_font[64]; /* font predefinito effettivo, "" se assente */
    int        doc_size_half; /* w:sz di w:docDefaults/w:rPrDefault, 0 se assente */
    char       doc_color[7]; /* w:color w:val di w:docDefaults/w:rPrDefault, "" se assente */
    wml_para_fmt doc_fmt;  /* w:spacing/w:ind di w:docDefaults/w:pPrDefault */
} wml_styles;

/* Parse word/styles.xml (opzionale). Returns 1 on success. */
int  wml_parse_styles(const char *xml, size_t len, wml_styles *st);
void wml_free_styles(wml_styles *st);

/* ---- geometria di pagina (w:sectPr) ---- */

typedef struct wml_page {
    int width;      /* w:pgSz w:w in twips, 0 se assente */
    int height;     /* w:pgSz w:h in twips, 0 se assente */
    int top;        /* w:pgMar in twips, -1 se assente */
    int right;
    int bottom;
    int left;
    int gutter;     /* w:gutter in twips */
} wml_page;

/* Legge la geometria dall'ultimo w:sectPr di word/document.xml.
 * I campi non presenti restano 0 (dimensioni) o -1 (margini).
 * Ritorna 1 se e' stato trovato almeno un w:sectPr. */
int  wml_parse_page(const char *xml, size_t len, wml_page *pg);

/*
 * Convert word/document.xml into HTML and append it to out.
 * rels/styles/zip may be NULL. styles supplies w:jc inheritance for paragraphs
 * that do not set w:jc directly. zip, when present, is used to read the media
 * entries referenced by drawings/picts and embed them as data: URIs.
 * *paragraphs is incremented for every paragraph emitted. Returns 1 on
 * success, 0 on allocation failure.
 */
int wml_to_html(const char *xml, size_t len, const wml_rels *rels,
                const wml_styles *styles, const zip_arc *zip,
                htmlbuf *out, int *paragraphs);

#endif /* WML_H */
