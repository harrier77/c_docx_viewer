/*
 * viewer_caret.c - caret inline basato sulla layout cache.
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti in viewer_state.c.
 *
 * Il testo modificato viene tenuto in un buffer locale (g_caret_text) e
 * disegnato come overlay dopo Present().  Al termine del debounce viene
 * applicato con ld_paragraph_replace_text: prova a preservare la formattazione
 * dei run patchando l'OOXML; in caso di struttura complessa può degradare.
 */

/* Copia del run sotto il caret: la cache puo' essere invalidata prima del
 * ri-ancora, quindi non conserviamo il puntatore al TextRun. */
static TextRun g_caret_run;

/* Formato DirectWrite privato del caret: NON passa dalla font cache globale
 * (che e' usata anche dal worker di render e non e' thread-safe). */
static IDWriteTextFormat *g_caret_format = NULL;
static char g_caret_fmt_family[64];
static int  g_caret_fmt_size = 0;
static int  g_caret_fmt_bold = 0;
static int  g_caret_fmt_italic = 0;

static void caret_release_format(void)
{
    if (g_caret_format) {
        IDWriteTextFormat_Release(g_caret_format);
        g_caret_format = NULL;
    }
    g_caret_fmt_family[0] = '\0';
    g_caret_fmt_size = 0;
}

/* Crea/aggiorna il formato privato in base all'identita' del run. */
static void caret_ensure_format(const TextRun *r)
{
    const char *fam;
    int size, bold, italic;
    WCHAR *wfam;
    HRESULT hr;

    if (!r || !g_dwrite_factory) return;
    fam = r->family[0] ? r->family : "Aptos";
    size = r->font_size > 0 ? r->font_size : 12;
    bold = r->bold;
    italic = r->italic;

    if (g_caret_format &&
        g_caret_fmt_size == size && g_caret_fmt_bold == bold &&
        g_caret_fmt_italic == italic &&
        strcmp(g_caret_fmt_family, fam) == 0)
        return;

    caret_release_format();
    wfam = u8_to_w(fam);
    if (!wfam) return;
    hr = IDWriteFactory_CreateTextFormat(g_dwrite_factory, wfam, NULL,
        bold ? DWRITE_FONT_WEIGHT_BOLD : DWRITE_FONT_WEIGHT_NORMAL,
        italic ? DWRITE_FONT_STYLE_ITALIC : DWRITE_FONT_STYLE_NORMAL,
        DWRITE_FONT_STRETCH_NORMAL, (FLOAT)size, L"en-US", &g_caret_format);
    free(wfam);
    if (FAILED(hr) || !g_caret_format) {
        g_caret_format = NULL;
        return;
    }
    lstrcpynA(g_caret_fmt_family, fam, sizeof(g_caret_fmt_family));
    g_caret_fmt_size = size;
    g_caret_fmt_bold = bold;
    g_caret_fmt_italic = italic;
}

/* ------------------------------------------------------------------ */
/* Utility testo / font                                                */
/* ------------------------------------------------------------------ */

static void caret_utf8_slice(const char *s, int from, int to, char *out, size_t cap)
{
    int n, len;
    if (!s || cap == 0) {
        if (cap) out[0] = '\0';
        return;
    }
    len = (int)strlen(s);
    if (from < 0) from = 0;
    if (from > len) from = len;
    if (to < from) to = from;
    if (to > len) to = len;
    n = to - from;
    if ((size_t)n >= cap) n = (int)cap - 1;
    memcpy(out, s + from, (size_t)n);
    out[n] = '\0';
}

/* Converte un indice UTF-16 (DWrite) in offset byte UTF-8. */
static int caret_utf16_to_utf8(const WCHAR *ws, int wlen, int index)
{
    int i, bytes = 0;
    for (i = 0; i < index && i < wlen; i++) {
        WCHAR c = ws[i];
        if (c >= 0xD800 && c <= 0xDBFF && (i + 1) < wlen &&
            ws[i + 1] >= 0xDC00 && ws[i + 1] <= 0xDFFF) {
            bytes += 4;
            i++;
        } else if (c < 0x80) {
            bytes += 1;
        } else if (c < 0x800) {
            bytes += 2;
        } else {
            bytes += 3;
        }
    }
    return bytes;
}

/* Offset byte dentro il testo del run corrispondente a doc_x. */
static int caret_offset_in_run(const TextRun *r, int doc_x)
{
    IDWriteTextLayout *layout = NULL;
    DWRITE_HIT_TEST_METRICS hm;
    WINBOOL trailing = 0, inside = 0;
    WCHAR *ws;
    int wlen, utf8_off = 0;
    HRESULT hr;

    if (!r) return 0;
    if (doc_x <= r->x) return 0;
    if (r->text && doc_x >= r->x + r->w) return (int)strlen(r->text);

    caret_ensure_format(r);
    if (!g_caret_format) return 0;
    ws = u8_to_w(r->text ? r->text : "");
    if (!ws) return 0;
    wlen = (int)lstrlenW(ws);
    hr = IDWriteFactory_CreateTextLayout(g_dwrite_factory, ws, wlen, g_caret_format,
                                         (FLOAT)(r->w > 0 ? r->w : 10000),
                                         (FLOAT)(r->h > 0 ? r->h : 1000),
                                         &layout);
    if (FAILED(hr) || !layout) {
        free(ws);
        return 0;
    }
    IDWriteTextLayout_SetWordWrapping(layout, DWRITE_WORD_WRAPPING_NO_WRAP);
    ZeroMemory(&hm, sizeof(hm));
    IDWriteTextLayout_HitTestPoint(layout,
                                   (FLOAT)(doc_x - r->x),
                                   (FLOAT)(r->h > 0 ? r->h / 2 : 8),
                                   &trailing, &inside, &hm);
    /* Il layout DirectWrite referenzia ws: va liberato solo dopo Release. */
    {
        int utf16_pos = (int)hm.textPosition;
        if (trailing) utf16_pos += (int)hm.length;
        utf8_off = caret_utf16_to_utf8(ws, wlen, utf16_pos);
    }
    IDWriteTextLayout_Release(layout);
    free(ws);
    if (utf8_off < 0) utf8_off = 0;
    if (r->text && utf8_off > (int)strlen(r->text))
        utf8_off = (int)strlen(r->text);
    return utf8_off;
}

/* Larghezza in pixel del prefisso [0, byte_count) del testo del run. */
static int caret_prefix_width(const TextRun *r, int byte_count, const char *text)
{
    IDWriteTextLayout *layout = NULL;
    DWRITE_TEXT_METRICS metrics;
    char buf[512];
    WCHAR *ws;
    int w = 0;
    HRESULT hr;

    caret_ensure_format(r);
    if (!g_caret_format || byte_count <= 0 || !text) return 0;
    caret_utf8_slice(text, 0, byte_count, buf, sizeof(buf));
    if (!buf[0]) return 0;
    ws = u8_to_w(buf);
    if (!ws) return 0;
    hr = IDWriteFactory_CreateTextLayout(g_dwrite_factory, ws, lstrlenW(ws),
                                         g_caret_format, 10000.0f, 10000.0f, &layout);
    if (SUCCEEDED(hr) && layout) {
        if (SUCCEEDED(IDWriteTextLayout_GetMetrics(layout, &metrics)))
            w = (int)(metrics.widthIncludingTrailingWhitespace + 0.5f);
        IDWriteTextLayout_Release(layout);
    }
    free(ws);
    return w > 0 ? w : 0;
}

/* Associa i run del paragrafo agli offset nel testo plain.
 * I run NON contengono gli spazi: un mapping puramente sequenziale deriva di
 * un byte per spazio e l'offset del caret finisce dentro la parola sbagliata
 * (l'edit sovrascriveva caratteri esistenti). Si posiziona quindi ogni run
 * cercando il suo testo nel plain, poi si estendono i range per coprire i
 * buchi: ogni offset del testo appartiene a un run. */
static void caret_map_runs(LayoutParagraph *p, const char *text)
{
    TextRun *r;
    int cursor = 0;
    int len = text ? (int)strlen(text) : 0;

    if (!p) return;
    for (r = p->runs; r; r = r->next) {
        r->char_start = -1;
        r->char_end = -1;
        if (!r->text || !r->text[0]) continue;
        {
            int n = (int)strlen(r->text);
            const char *found = NULL;
            if (text && cursor <= len) found = strstr(text + cursor, r->text);
            if (found) {
                r->char_start = (int)(found - text);
                r->char_end = r->char_start + n;
            } else {
                r->char_start = cursor;
                r->char_end = cursor + n;
                if (r->char_end > len) r->char_end = len;
            }
            cursor = r->char_end;
        }
    }
    /* Buchi (spazi) tra un run e il successivo: il range si estende fino
     * all'inizio del prossimo run; l'ultimo run arriva a fine testo. */
    for (r = p->runs; r; r = r->next) {
        TextRun *next = r->next;
        int end;
        if (r->char_start < 0 || r->char_end <= r->char_start) continue;
        while (next && (next->char_start < 0 || next->char_end <= next->char_start))
            next = next->next;
        end = next ? next->char_start : len;
        if (end > r->char_end) r->char_end = end;
    }
}

/* ------------------------------------------------------------------ */
/* Posizione del caret                                                 */
/* ------------------------------------------------------------------ */

static void caret_set_from_run(const LayoutParagraph *para, const TextRun *r,
                               int offset_in_para)
{
    int base = r->char_start >= 0 ? r->char_start : 0;
    int local = offset_in_para - base;
    const char *measure_text;
    int ry;

    if (local < 0) local = 0;
    /* I run NON contengono gli spazi tra le parole: un offset caduto dopo
     * uno spazio (appena inserito) veniva clampato alla lunghezza del testo
     * del run e il caret tornava indietro di una posizione, pur essendo il
     * testo corretto. Si misura sul testo del paragrafo, come gia' fa
     * caret_update_pos_from_text; mai su r->text, che dopo uno splice puo'
     * puntare a memoria liberata. */
    if (g_caret_text) {
        int len = (int)strlen(g_caret_text);
        if (base < 0) base = 0;
        if (base > len) base = len;
        if (local > len - base) local = len - base;
        measure_text = g_caret_text + base;
    } else {
        int run_len = r->text ? (int)strlen(r->text) : 0;
        if (local > run_len) local = run_len;
        measure_text = r->text ? r->text : "";
    }

    /* TextRun::y e' relativa al paragrafo: il caret usa coordinate
     * assolute come il resto del viewer. */
    ry = layout_run_abs_y(para, r);
    g_caret_run = *r;
    g_caret_run.y = ry;
    g_caret_rc.left = r->x + caret_prefix_width(&g_caret_run, local, measure_text);
    g_caret_rc.top = ry;
    g_caret_rc.right = g_caret_rc.left + 1;
    g_caret_rc.bottom = ry + (r->h > 0 ? r->h : 20);
}

static void caret_update_pos_from_text(void)
{
    int base = g_caret_run.char_start >= 0 ? g_caret_run.char_start : 0;
    int local = g_caret_offset - base;
    int len = g_caret_text ? (int)strlen(g_caret_text) : 0;
    const char *run_text;

    if (base < 0) base = 0;
    if (base > len) base = len;
    if (local < 0) local = 0;
    /* Non leggere g_caret_run.text: la copia del run puo' puntare a testo
     * liberato da uno splice. Il limite sicuro e' il testo del paragrafo. */
    if (local > len - base) local = len - base;

    /* caret_prefix_width misura il prefisso [0,local) della stringa passata.
     * Passare il paragrafo intero misurava i primi 'local' byte del
     * paragrafo invece di quelli del run: il caret finiva centinaia di
     * pixel a destra per i run dopo il primo. */
    run_text = g_caret_text ? g_caret_text + base : "";
    g_caret_rc.left = g_caret_run.x +
        caret_prefix_width(&g_caret_run, local, run_text);
    g_caret_rc.right = g_caret_rc.left + 1;
}

static void caret_schedule_commit(void)
{
    if (!g_hwnd) return;
    if (g_caret_timer) KillTimer(g_hwnd, LD_CARET_TIMER_ID);
    g_caret_timer = 1;
    SetTimer(g_hwnd, LD_CARET_TIMER_ID,
             incr_splice_enabled() ? LD_CARET_DEBOUNCE_INCR_MS : LD_CARET_DEBOUNCE_MS,
             NULL);
}

int caret_begin_from_point(int doc_x, int doc_y)
{
    const LayoutParagraph *para = NULL;
    const TextRun *run;
    char *text;
    int run_off, offset;

    CLOG("[CARET] begin doc=(%d,%d) cache=%p valid=%d state=%d busy=%d load=%d\n",
            doc_x, doc_y, (void*)g_layout_cache,
            g_layout_cache ? g_layout_cache->valid : -1,
            g_doc_state, g_render_busy, g_load_active);
    /* Caret inline solo per i DOCX: HTML/Markdown non hanno indici-paragrafo
     * OOXML ne' ld_paragraph_get_text applicabile (torna NULL per id inventati). */
    if (g_doc && ld_is_html_doc(g_doc) != 0) {
        CLOG("[CARET] FAIL: documento HTML/Markdown, caret disattivo\n");
        return 0;
    }
    if (!g_doc || !g_layout_cache || !g_layout_cache->valid) {
        CLOG("[CARET] FAIL: no doc/layout cache (doc=%p cache=%p valid=%d)\n",
             (void*)g_doc, (void*)g_layout_cache,
             g_layout_cache ? g_layout_cache->valid : -1);
        return 0;
    }
    if (g_doc_state != DOC_STATE_IDLE || g_render_busy || g_load_active) {
        CLOG("[CARET] FAIL: not idle (state=%d render_busy=%d load_active=%d)\n",
             g_doc_state, g_render_busy, g_load_active);
        return 0;
    }

    run = layout_cache_find_run_at(g_layout_cache, doc_x, doc_y, &para);
    CLOG("[CARET] find_run_at -> run=%p para=%p\n", (void*)run, (void*)para);
    if (!run || !para) {
        CLOG("[CARET] FAIL: no run at doc=(%d,%d)\n", doc_x, doc_y);
        return 0;
    }
    if (!run->text || !run->text[0]) {
        CLOG("[CARET] FAIL: run text empty (run=%p text=%p)\n",
             (void*)run, (void*)run->text);
        return 0;
    }

    text = ld_paragraph_get_text(g_doc, para->id);
    if (!text) {
        CLOG("[CARET] FAIL: ld_paragraph_get_text id=%d\n", para->id);
        return 0;
    }

    caret_map_runs((LayoutParagraph *)para, text);
    caret_close();

    g_caret_text = _strdup(text);
    g_caret_original = _strdup(text);
    if (!g_caret_text || !g_caret_original) {
        CLOG("[CARET] FAIL: _strdup (text=%p original=%p)\n",
             (void*)g_caret_text, (void*)g_caret_original);
        caret_close();
        ld_free_string(text);
        return 0;
    }

    g_caret_para = para->id;
    g_caret_gen = g_layout_cache->generation;
    run_off = caret_offset_in_run(run, doc_x);
    offset = run->char_start >= 0 ? run->char_start + run_off : 0;
    CLOG("[CARET] map run='%.20s' char_start=%d char_end=%d run_off=%d run_x=%d doc_x=%d\n",
         run->text ? run->text : "", run->char_start, run->char_end,
         run_off, run->x, doc_x);
    /* Se il click e' sul bordo destro o oltre il run, piazza il caret a fine run. */
    {
        int run_len = run->text ? (int)strlen(run->text) : 0;
        if (doc_x >= run->x + run->w - 1)
            run_off = run_len;
    }
    offset = run->char_start >= 0 ? run->char_start + run_off : run_off;
    /* Il caret deve restare dentro il run cliccato: se la mappa dei
     * caratteri e' sbagliata, non aprirlo su un run diverso. */
    if (run->char_start >= 0 && run->char_end >= run->char_start) {
        if (offset < run->char_start) offset = run->char_start;
        if (offset > run->char_end) offset = run->char_end;
    }
    if (offset < 0) offset = 0;
    if (offset > (int)strlen(g_caret_text))
        offset = (int)strlen(g_caret_text);
    g_caret_offset = offset;
    caret_set_from_run(para, run, offset);
    g_caret_active = 1;
    g_caret_timer = 0;
    g_caret_reanchor = 0;

    ld_free_string(text);
    CLOG("[CARET] opened para=%d offset=%d run_box=(%d,%d %dx%d) caret_rc=(%ld,%ld)\n",
            g_caret_para, g_caret_offset,
            g_caret_run.x, g_caret_run.y, g_caret_run.w, g_caret_run.h,
            g_caret_rc.left, g_caret_rc.top);
    InvalidateRect(g_hwnd, NULL, FALSE);
    return 1;
}

void caret_close(void)
{
    int was_active = g_caret_active;

    if (g_caret_timer && g_hwnd) {
        KillTimer(g_hwnd, LD_CARET_TIMER_ID);
    }
    free(g_caret_text);
    free(g_caret_original);
    free(g_caret_committed);
    g_caret_text = NULL;
    g_caret_original = NULL;
    g_caret_committed = NULL;
    g_caret_active = 0;
    g_caret_para = -1;
    g_caret_offset = 0;
    g_caret_gen = -1;
    g_caret_timer = 0;
    g_caret_reanchor = 0;
    ZeroMemory(&g_caret_run, sizeof(g_caret_run));
    ZeroMemory(&g_caret_rc, sizeof(g_caret_rc));
    caret_release_format();
    if (was_active && g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

void caret_on_zoom_or_scroll(void)
{
    if (g_caret_active && g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ------------------------------------------------------------------ */
/* Modifica del testo                                                  */
/* ------------------------------------------------------------------ */

static int caret_prev_char_start(const char *s, int off)
{
    int i = off - 1;
    if (!s || off <= 0) return 0;
    while (i > 0 && ((unsigned char)s[i] & 0xC0) == 0x80) i--;
    return i;
}

static int caret_next_char_end(const char *s, int off, int len)
{
    int i = off + 1;
    if (!s || off >= len) return len;
    while (i < len && ((unsigned char)s[i] & 0xC0) == 0x80) i++;
    return i < len ? i : len;
}

static void caret_replace_range(int from, int to, const char *insert)
{
    int len, ins, newlen;
    char *buf;

    if (!g_caret_text) return;
    len = (int)strlen(g_caret_text);
    if (from < 0) from = 0;
    if (to < from) to = from;
    if (to > len) to = len;
    ins = insert ? (int)strlen(insert) : 0;
    newlen = len - (to - from) + ins;
    buf = (char *)malloc((size_t)newlen + 1);
    if (!buf) return;
    if (from > 0) memcpy(buf, g_caret_text, (size_t)from);
    if (ins > 0) memcpy(buf + from, insert, (size_t)ins);
    if (to < len) memcpy(buf + from + ins, g_caret_text + to, (size_t)(len - to));
    buf[newlen] = '\0';
    free(g_caret_text);
    g_caret_text = buf;

    g_caret_offset = from + ins;
    if (g_caret_offset < g_caret_run.char_start)
        g_caret_run.char_start = g_caret_offset;
    if (g_caret_offset > g_caret_run.char_end)
        g_caret_run.char_end = g_caret_offset;
}

void caret_on_char(const char *utf8)
{
    if (!g_caret_active || !g_caret_text || !utf8 || !utf8[0]) return;
    CLOG("[CARET] on_char '%s' offset=%d len=%d\n", utf8, g_caret_offset, (int)strlen(g_caret_text));
    caret_replace_range(g_caret_offset, g_caret_offset, utf8);
    caret_update_pos_from_text();
    caret_schedule_commit();
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

/* WM_CHAR: un carattere UTF-16 (con surrogate pair) -> UTF-8. */
void caret_on_wchar(WCHAR ch)
{
    static WCHAR high_surrogate = 0;
    char utf8[5];
    int n = 0;

    if (!g_caret_active) { high_surrogate = 0; return; }
    /* I caratteri di controllo (Backspace, Enter, Esc, ...) sono gestiti in
     * WM_KEYDOWN: qui si accettano solo caratteri stampabili e il tab. */
    if (ch < 0x20 && ch != L'\t') { high_surrogate = 0; return; }
    if (ch == 0x7F) { high_surrogate = 0; return; }
    if (ch >= 0xD800 && ch <= 0xDBFF) {
        high_surrogate = ch;
        return;
    }
    if (ch >= 0xDC00 && ch <= 0xDFFF) {
        unsigned long cp;
        if (!high_surrogate) return;
        cp = 0x10000UL +
             (((unsigned long)(high_surrogate - 0xD800)) << 10) +
             (unsigned long)(ch - 0xDC00);
        high_surrogate = 0;
        utf8[0] = (char)(0xF0 | (cp >> 18));
        utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    } else {
        high_surrogate = 0;
        if (ch < 0x80) {
            utf8[0] = (char)ch;
            n = 1;
        } else if (ch < 0x800) {
            utf8[0] = (char)(0xC0 | (ch >> 6));
            utf8[1] = (char)(0x80 | (ch & 0x3F));
            n = 2;
        } else {
            utf8[0] = (char)(0xE0 | (ch >> 12));
            utf8[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
            utf8[2] = (char)(0x80 | (ch & 0x3F));
            n = 3;
        }
    }
    utf8[n] = '\0';
    caret_on_char(utf8);
}

void caret_on_key(int vk)
{
    int len, from, to;

    if (!g_caret_active || !g_caret_text) return;
    len = (int)strlen(g_caret_text);

    switch (vk) {
    case VK_BACK:
        if (g_caret_offset <= 0) return;
        from = caret_prev_char_start(g_caret_text, g_caret_offset);
        caret_replace_range(from, g_caret_offset, NULL);
        caret_update_pos_from_text();
        caret_schedule_commit();
        break;
    case VK_DELETE:
        if (g_caret_offset >= len) return;
        to = caret_next_char_end(g_caret_text, g_caret_offset, len);
        caret_replace_range(g_caret_offset, to, NULL);
        caret_update_pos_from_text();
        caret_schedule_commit();
        break;
    case VK_ESCAPE:
        /* Nessun commit e' stato fatto: basta chiudere e scartare il buffer. */
        caret_close();
        return;
    case VK_LEFT:
        if (g_caret_offset > 0)
            g_caret_offset = caret_prev_char_start(g_caret_text, g_caret_offset);
        caret_update_pos_from_text();
        break;
    case VK_RIGHT:
        if (g_caret_offset < len)
            g_caret_offset = caret_next_char_end(g_caret_text, g_caret_offset, len);
        caret_update_pos_from_text();
        break;
    default:
        return;
    }
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

void caret_on_timer(void)
{
    CLOG("[CARET] timer fired active=%d timer=%d\n", g_caret_active, g_caret_timer);
    if (!g_caret_active || !g_caret_timer) return;
    g_caret_timer = 0;
    if (g_hwnd) KillTimer(g_hwnd, LD_CARET_TIMER_ID);

    if (!g_caret_text || !g_caret_original ||
        strcmp(g_caret_text, g_caret_original) == 0) {
        caret_close();
        return;
    }
    /* Se il documento e' occupato, riprova tra poco senza perdere il testo. */
    if (!g_doc || g_doc_state != DOC_STATE_IDLE || g_render_busy || g_load_active) {
        caret_schedule_commit();
        return;
    }
    if (!g_worker_started) {
        caret_close();
        return;
    }

    CLOG("[CARET] commit para=%d len=%d text='%.40s'\n",
            g_caret_para, (int)strlen(g_caret_text), g_caret_text);
    /* Il documento litehtml ha affinita' di thread col worker: la modifica
     * va accodata come job, NON chiamata dal thread UI (crash). */
    g_caret_reanchor = 1;
    /* Snapshot del testo committato: se durante il job l'utente digita
     * ancora, g_caret_text cambia e il re-anchor non deve usarlo per
     * mappare i run del commit precedente (vedi caret_reanchor_after_render). */
    free(g_caret_committed);
    g_caret_committed = _strdup(g_caret_text);
    request_caret_apply(g_caret_para, g_caret_text);
    /* Il caret resta "attivo" ma invisibile finche' non arriva il re-anchor. */
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

/* Il buffer è cambiato durante il job? Serve solo ai log di re-anchor
 * (argomenti dei CLOG): con CARET_DEBUG_LOGS=0 i CLOG spariscono, quindi
 * la funzione va compilata solo nelle build di debug, altrimenti
 * -Wunused-function. */
#if defined(CARET_DEBUG_LOGS) && CARET_DEBUG_LOGS
static int caret_text_changed(void)
{
    return g_caret_committed && g_caret_text &&
           strcmp(g_caret_text, g_caret_committed) != 0;
}
#endif

void caret_reanchor_after_render(void)
{
    LayoutParagraph *para = NULL;
    TextRun *r = NULL;

    if (!g_caret_reanchor) return;
    /* Se un altro job e' gia' partito (render o apply), la cache puo' essere
     * invalidata mentre la leggiamo: rimanda al prossimo RENDER_DONE. */
    if (g_render_busy || g_doc_state != DOC_STATE_IDLE) {
        CLOG("[CARET] reanchor rinviato busy=%d state=%d\n", g_render_busy, g_doc_state);
        return;
    }
    g_caret_reanchor = 0;
    if (!g_caret_active || !g_layout_cache || !g_layout_cache->valid) {
        CLOG("[CARET] reanchor: cache invalida -> close\n");
        caret_close();
        return;
    }
    {
        LayoutParagraph *p = g_layout_cache->root ? g_layout_cache->root->first_child : NULL;
        while (p && p->id != g_caret_para) p = p->next_sibling;
        para = p;
    }
    if (!para) {
        CLOG("[CARET] reanchor: para=%d non trovato -> close\n", g_caret_para);
        caret_close();
        return;
    }
    caret_map_runs(para, g_caret_text);
    for (r = para->runs; r; r = r->next) {
        if (r->char_start >= 0 && r->char_end > r->char_start &&
            g_caret_offset >= r->char_start && g_caret_offset <= r->char_end)
            break;
    }
    if (!r) {
        /* Offset fuori dai range mappati (es. caret a fine paragrafo oltre
         * l'ultimo run): non e' un errore e NON si tocca g_caret_offset -
         * modificarlo spostava il punto di inserimento indietro, e i
         * caratteri successivi sembravano sovrapporsi a quelli nuovi. Si
         * disegna solo il caret sul run piu' vicino. */
        TextRun *best = NULL;
        for (r = para->runs; r; r = r->next) {
            if (r->char_start < 0 || r->char_end <= r->char_start) continue;
            if (!best || r->char_start <= g_caret_offset) best = r;
        }
        if (best) {
            caret_set_from_run(para, best, g_caret_offset);
            CLOG("[CARET] reanchor: offset %d fuori dai run, disegno sul run piu' vicino (changed=%d)\n",
                 g_caret_offset, caret_text_changed());
            if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
            return;
        }
        CLOG("[CARET] reanchor: nessun run per offset=%d changed=%d -> close\n",
             g_caret_offset, caret_text_changed());
        caret_close();
        return;
    }
    g_caret_offset = g_caret_offset < r->char_start ? r->char_start : g_caret_offset;
    if (g_caret_offset > r->char_end) g_caret_offset = r->char_end;
    caret_set_from_run(para, r, g_caret_offset);
    /* Originale = testo dell'ultimo COMMIT, non il buffer attuale: nel frattempo
     * l'utente puo' aver digitato altri caratteri (non ancora applicati). Con
     * il buffer come originale il timer successivo li vedeva "gia' committati"
     * e chiudeva il caret invece di applicarli. */
    free(g_caret_original);
    g_caret_original = _strdup(g_caret_committed ? g_caret_committed : g_caret_text);
    g_caret_gen = g_layout_cache->generation;
    if (g_hwnd) InvalidateRect(g_hwnd, NULL, FALSE);
}

/* ------------------------------------------------------------------ */
/* Overlay                                                            */
/* ------------------------------------------------------------------ */

void caret_draw(Renderer *r)
{
    RECT rc_content;
    char slice[512];
    int x, y, h;
    int run_start, run_end;
    int clear_w;
    DwFontHandle font;

    if (!r || !g_caret_active || g_caret_reanchor || g_render_busy) return;
    if (!g_caret_text) return;
    /* DLOG("[CARET] draw active=%d offset=%d rc=(%ld,%ld)\n",
            g_caret_active, g_caret_offset, g_caret_rc.left, g_caret_rc.top); */

    layout_content_rect(g_doc_h, &rc_content);

    /* Coordinate logiche: e' il renderer ad applicare lo zoom, esattamente
     * come fa document_draw per la pagina. */
    x = rc_content.left + g_caret_run.x;
    y = rc_content.top + g_caret_run.y;
    h = g_caret_rc.bottom - g_caret_rc.top;
    if (h < 8) h = 20;

    /* Anteprima del run modificato: si ridisegna solo la porzione di testo
     * del run, non l'intero paragrafo. */
    run_start = g_caret_run.char_start >= 0 ? g_caret_run.char_start : g_caret_offset;
    run_end = g_caret_run.char_end > run_start ? g_caret_run.char_end : g_caret_offset;
    caret_utf8_slice(g_caret_text, run_start, run_end, slice, sizeof(slice));
    if (!slice[0]) return;

    /* Area da ridisegnare: esattamente il box del run layoutato, mai oltre.
     * Il testo digitato e non ancora committato puo' essere piu' largo del run:
     * cancellando fino alla larghezza dell'anteprima il rettangolo bianco
     * copriva le prime lettere della parola successiva. L'anteprima viene
     * clippata a w; i caratteri in eccesso compaiono al commit (80 ms). */
    clear_w = g_caret_run.w;
    if (clear_w <= 0)
        clear_w = caret_prefix_width(&g_caret_run, run_end - run_start, slice);
    if (clear_w <= 0) return;
    r->vtbl->FillRect(r, x, y, clear_w, h, RGB(255, 255, 255));

    /* Stesso font della pagina quando disponibile: un formato ricreato dalle
     * sole family/size/bold/italic puo' differire dal font realmente risolto
     * per il run (fallback, family multipla, decorazioni) e mostrava glifi
     * mancanti ('?'). */
    if (g_caret_run.font_handle)
    {
        r->vtbl->DrawText(r, slice, g_caret_run.font_handle, g_caret_run.color,
                          x, y, clear_w, h);
    }
    else
    {
        caret_ensure_format(&g_caret_run);
        if (g_caret_format)
        {
            ZeroMemory(&font, sizeof(font));
            font.format = g_caret_format;
            r->vtbl->DrawText(r, slice, &font, g_caret_run.color, x, y, clear_w, h);
        }
    }

    /* Barra del caret sopra la preview: il FillRect bianco del run
     * potrebbe averla coperta. */
    r->vtbl->FillRect(r,
                      rc_content.left + g_caret_rc.left,
                      rc_content.top + g_caret_rc.top,
                      2, h, RGB(0, 0, 0));
}
