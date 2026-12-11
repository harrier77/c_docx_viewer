/*
 * viewer_preview.c - finestra non modale di anteprima del documento (Direct2D).
 *
 * La finestra e' modeless: la mutua esclusione con la finestra principale e'
 * garantita dal lock g_doc_state == DOC_STATE_EDITOR, non da un ciclo
 * messaggi annidato ne' da EnableWindow(g_hwnd, FALSE).
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 *
 * L'anteprima riusa lo stesso documento gia' caricato (g_doc) e lo stesso
 * layout della finestra principale, ma lo disegna con un renderer Direct2D
 * separato e con una DocView propria (scroll e dimensioni indipendenti).
 * La finestra ospita anche il pulsante Applica: il testo modificato viene
 * applicato in memoria a g_doc[para_index] dal worker; nessuna scrittura
 * su disco (il salvataggio resta demandato alla finestra principale).
 */

#define PREVIEW_CLASS_NAME L"D2DDocPreviewClass"

typedef struct PreviewState
{
    HWND      hwnd;
    Renderer *renderer;
    int       cw, ch;
    int       scroll;
    int       page_w;
    double    page_left_doc;
    float     zoom;
    int       doc_h;
    int       para_index;   /* paragrafo da ridisegnare (-1 = documento completo) */
    void     *para_doc;     /* documento isolato con il solo paragrafo */
    /* Stato del pulsante Applica. Il testo modificato e' una copia UTF-8 del
     * paragrafo reale: verra' applicato a g_doc[para_index] dal worker. */
    char     *original_text;
    char     *edit_text;
    int       text_modified;
    int       apply_pending;
    /* Caret locale della modale. Non usa g_caret_* ne' il timer di debounce:
     * le modifiche restano nel buffer edit_text finche' non si preme Applica. */
    LayoutCache *cache;      /* layout cache del solo para_doc */
    TextRun      caret_run;  /* copia del run cliccato */
    RECT         caret_rc;   /* box caret in coordinate documento */
    int          caret_active;
    int          caret_offset; /* offset byte in edit_text */
    int          para_y_doc;   /* Y del paragrafo in coordinate documento (-1 se non disponibile) */
    int          para_top_preview; /* top logico del paragrafo isolato nella
                                      modale (coord. client a zoom 1.0):
                                      content.top del paint + box.y di
                                      ld_paragraph_box(para_doc, 0) */
    int          nc_top;       /* spessore bordo superiore non-client */
} PreviewState;

static PreviewState g_preview;
static int          g_preview_class_registered = 0;

#define IDC_PREVIEW_APPLY       2001
#define PREVIEW_BUTTON_W        72
#define PREVIEW_BUTTON_H        22
#define PREVIEW_BUTTON_MARGIN   8
/* Padding simmetrico ai lati della pagina: a sinistra deve contenere il
 * pulsante Applica (larghezza + margine), a destra resta simmetrico. 
  a 10 inizialemente può essere a 0*/
#define PREVIEW_SIDE_PADDING    1
/* Larghezza (px) della zona invisibile di resize sui bordi della modale
 * senza bordo visibile: riconosciuta in WM_NCHITTEST (HTLEFT/HTTOP/...). */
#define PREVIEW_RESIZE_BORDER   3

static void preview_update_scrollbar(void);
static void preview_extract_cache(void);
static void preview_sync_buffer(void);
static void preview_update_page_left(void);
static void preview_layout_buttons(void);

/* Helper pubblico per altri moduli (inclusi prima di viewer_preview.c nel
 * build unity): indica se la finestra di anteprima e' attualmente aperta.
 * Evita di esporre la struttura g_preview (che resta statica). */
int g_preview_hwnd_open(void)
{
    return g_preview.hwnd != NULL;
}

/* La cache layout del paragrafo isolato serve solo al caret della modale:
 * viene popolata in show_document_preview (il para_doc e' creato e
 * renderizzato sullo stesso thread UI) e liberata alla chiusura. */
static void preview_free_cache(void)
{
    if (g_preview.cache)
    {
        layout_cache_destroy(g_preview.cache);
        g_preview.cache = NULL;
    }
}

static void preview_free_text(void)
{
    if (g_preview.original_text)
    {
        ld_free_string(g_preview.original_text);
        g_preview.original_text = NULL;
    }
    free(g_preview.edit_text);
    g_preview.edit_text = NULL;
    g_preview.text_modified = 0;
    g_preview.apply_pending = 0;
    preview_free_cache();
}

/* Ri-estrae la layout cache del documento isolato. Va richiamata dopo ogni
 * modifica del buffer (ld_paragraph_replace_text ricostruisce il DOM e
 * invalida il layout) e alla prima apertura della modale. */
static void preview_extract_cache(void)
{
    if (!g_preview.para_doc)
        return;
    if (!g_preview.cache)
        g_preview.cache = layout_cache_create();
    if (!g_preview.cache)
        return;

    layout_cache_invalidate(g_preview.cache);
    layout_cache_set_layout_params(g_preview.cache,
        document_content_width(),
        LAY->page_w - 2 * LAYOUT_VISUAL_PADDING_X,
        LAYOUT_VISUAL_PADDING_X,
        LAYOUT_PREVIEW_MARGIN_Y);
    ld_set_layout_cache_callbacks(g_preview.para_doc, &g_cache_ops,
                                  g_preview.cache);
    ld_extract_layout(g_preview.para_doc);
    layout_cache_update_bounds(g_preview.cache);
    g_preview.cache->valid = 1;
}

/* Il pulsante e' attivo solo quando esiste una modifica reale e non c'e' gia'
 * un apply in volo: evita doppi commit e lascia il documento a riposo. */
static void preview_update_apply_button(void)
{
    HWND button = g_preview.hwnd ? GetDlgItem(g_preview.hwnd, IDC_PREVIEW_APPLY) : NULL;
    BOOL enabled = FALSE;

    if (!button)
        return;

    if (g_preview.para_index >= 0 && g_preview.para_doc &&
        g_preview.original_text && g_preview.edit_text &&
        g_preview.text_modified && !g_preview.apply_pending &&
        g_doc_state == DOC_STATE_EDITOR &&
        !g_render_busy && !g_load_active && g_worker_started)
        enabled = TRUE;

    EnableWindow(button, enabled);
}

/* Centro verticale (pixel client) dell'ultima riga di testo del paragrafo
 * isolato: serve a collocare il pulsante Applica a quell'altezza, nello
 * spazio a destra. Usa la cache layout gia' estratta per la modale. */
static int preview_last_line_center_y(void)
{
    const LayoutParagraph *para = NULL;
    const TextRun *run;
    int line_top = 0, line_h = 20;
    int found = 0, last_bottom = 0;
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
    DocView view;
    RECT page, shadow, content, clip;

    if (g_preview.cache && g_preview.cache->valid && g_preview.cache->root)
        para = g_preview.cache->root->first_child;

    if (para)
    {
        for (run = para->runs; run; run = run->next)
        {
            int bottom;

            int run_y = layout_run_abs_y(para, run);

            if (!run->text || !run->text[0] || run->h <= 0)
                continue;
            bottom = run_y + run->h;
            if (!found || bottom > last_bottom)
            {
                found = 1;
                last_bottom = bottom;
                line_top = run_y;
                line_h = run->h;
            }
        }
        if (!found)
        {
            /* Paragrafo vuoto: usa il box del paragrafo come riga. */
            line_top = para->y;
            line_h = para->h > 0 ? para->h : 20;
        }
    }

    /* content.top in coordinate documento: modale senza gap ne' margine y. */
    view.cw = g_preview.cw;
    view.ch = g_preview.ch;
    view.scroll = g_preview.scroll;
    view.scroll_x = 0;
    view.page_w = g_preview.page_w;
    view.page_left_doc = g_preview.page_left_doc;
    view.zoom = 1.0;
    view.top_gap = 0;
    view.margin_y = 0;
    view.bottom_gap = g_preview.para_doc ? 0 : PAGE_BOTTOM_GAP;

    layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow, &content, &clip);

    return (int)(((double)content.top + (double)line_top +
                  (double)line_h / 2.0) * zoom + 0.5);
}

/* Bordo sinistro della "pagina bianca" in pixel client, con lo stesso calcolo
 * usato dal paint (zoom applicato, nessun margine/gap). Serve a posizionare
 * il pulsante Applica subito a sinistra dell'area bianca. */
static int preview_page_left_client(void)
{
    DocView view;
    RECT page, shadow, content, clip;
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    view.cw = g_preview.cw;
    view.ch = g_preview.ch;
    view.scroll = g_preview.scroll;
    view.scroll_x = 0;
    view.page_w = g_preview.page_w;
    view.page_left_doc = g_preview.page_left_doc;
    view.zoom = 1.0;
    view.top_gap = 0;
    view.margin_y = 0;
    view.bottom_gap = g_preview.para_doc ? 0 : PAGE_BOTTOM_GAP;

    layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow, &content, &clip);

    return (int)((double)page.left * zoom + 0.5);
}

static void preview_layout_buttons(void)
{
    HWND button = g_preview.hwnd ? GetDlgItem(g_preview.hwnd, IDC_PREVIEW_APPLY) : NULL;
    int  x, y;

    if (!button)
        return;

    /* Nel caso paragrafo allinea il pulsante al centro dell'ultima riga;
     * per il documento completo resta in basso come prima. */
    if (g_preview.para_doc)
    {
        y = preview_last_line_center_y() - PREVIEW_BUTTON_H / 2;
        if (y > g_preview.ch - PREVIEW_BUTTON_H)
            y = g_preview.ch - PREVIEW_BUTTON_H;
        if (y < 0)
            y = 0;
    }
    else
    {
        y = g_preview.ch - PREVIEW_BUTTON_MARGIN - PREVIEW_BUTTON_H;
    }

    /* A sinistra, appena fuori dal bordo sinistro della pagina bianca.
     * Se lo spazio e' insufficiente resta dentro il client (x >= 2). */
    x = preview_page_left_client() - PREVIEW_BUTTON_MARGIN - PREVIEW_BUTTON_W;
    if (x < 2)
        x = 2;

    MoveWindow(button, x, y,
               PREVIEW_BUTTON_W, PREVIEW_BUTTON_H, TRUE);
    preview_update_apply_button();
}

/* Chiamato da handle_edit_applied (maind2dv.c) quando arriva il risultato
 * del JOB_APPLY_EDIT della modale. */
static void preview_apply_finished(int ok, const char *error)
{
    g_preview.apply_pending = 0;
    if (!ok && g_preview.hwnd)
    {
        MessageBoxA(g_preview.hwnd,
                    error && error[0] ? error : "Impossibile applicare la modifica.",
                    "d2dview - Applica", MB_OK | MB_ICONERROR);
    }
    preview_update_apply_button();
}

static void preview_on_apply_clicked(HWND hwnd)
{
    char *xml = NULL;

    (void)hwnd;

    if (!g_preview.para_doc || g_preview.para_index < 0 ||
        !g_preview.edit_text || !g_preview.text_modified ||
        g_preview.apply_pending || g_doc_state != DOC_STATE_EDITOR ||
        g_render_busy || g_load_active || !g_worker_started)
        return;

    /* Il buffer isolato contiene gia' il testo digitato nel suo OOXML: si
     * applica quel paragrafo (indice locale 0 nel buffer) al documento reale
     * all'indice para_index. Passando dall'OOXML si preserva la formattazione
     * dei run; nessuna scrittura su disco. */
    if (!ld_paragraph_get_ooxml(g_preview.para_doc, 0, &xml) || !xml || !xml[0])
    {
        if (xml) ld_free_string(xml);
        if (g_preview.hwnd)
            MessageBoxA(g_preview.hwnd,
                        "Impossibile leggere il paragrafo modificato dal buffer.",
                        "d2dview - Applica", MB_OK | MB_ICONERROR);
        return;
    }

    g_preview.apply_pending = 1;
    preview_update_apply_button();
    if (!request_preview_apply(g_preview.para_index, xml))
    {
        g_preview.apply_pending = 0;
        preview_update_apply_button();
    }
    ld_free_string(xml);
}

/* Ctrl+S: esegue la stessa azione del pulsante Applica. Gestito solo mentre
 * la finestra di anteprima e' aperta; la funzione e' richiamata sia da
 * preview_proc sia dal wnd_proc principale (la finestra e' modeless e il
 * focus puo' essere sulla main). Ritorna 1 se la shortcut e' stata gestita. */
int preview_try_apply_shortcut(void)
{
    if (!g_preview.hwnd)
        return 0;

    preview_on_apply_clicked(g_preview.hwnd);

    /* Come per il click sul pulsante: il focus torna alla preview per poter
     * continuare a digitare se l'apply fallisce. */
    if (g_preview.hwnd)
        SetFocus(g_preview.hwnd);
    return 1;
}

/* Click sulla finestra principale con la preview aperta e testo modificato:
 * esegue lo stesso Applica di Ctrl+S, senza riaprire alcun paragrafo.
 * A differenza di preview_try_apply_shortcut() NON riporta il focus alla
 * preview: il click arriva dalla main, che conserva il focus. Ritorna 1 se
 * l'apply e' stato avviato (il click va consumato dal chiamante); 0 se non
 * c'e' nulla da applicare. In caso di fallimento del job la preview resta
 * aperta con le modifiche intatte (preview_apply_finished in maind2dv.c). */
int preview_try_apply_on_main_click(void)
{
    if (!g_preview.hwnd || !g_preview.text_modified ||
        g_preview.apply_pending)
        return 0;

    preview_on_apply_clicked(g_preview.hwnd);
    return 1;
}

/* Click sulla finestra principale con la preview aperta e NESSUNA modifica:
 * equivale al ramo di chiusura di Esc in preview_proc (VK_ESCAPE senza
 * caret attivo): DestroyWindow, con teardown che chiude caret/renderer/
 * para_doc e riporta lo stato a IDLE. Il ramo Esc con caret attivo
 * (preview_caret_cancel) e' ininfluente qui perche' e' subordinato a
 * !text_modified: il buffer coincide gia' con l'originale e il caret viene
 * chiuso comunque dal teardown. Durante un apply in volo non si chiude:
 * la chiusura resta di competenza di handle_edit_applied. Ritorna 1 se la
 * finestra e' stata chiusa (il click va consumato dal chiamante). */
int preview_try_escape_on_main_click(void)
{
    if (!g_preview.hwnd || g_preview.text_modified ||
        g_preview.apply_pending)
        return 0;

    DestroyWindow(g_preview.hwnd);
    return 1;
}

/* ------------------------------------------------------------------ */
/* Caret locale della modale                                           */
/*                                                                     */
/* Riusa gli helper DirectWrite/di misura di viewer_caret.c (stesso TU */
/* unity) ma tiene stato, buffer e disegno separati da g_caret_*, che   */
/* appartiene alla finestra principale.                                 */
/* ------------------------------------------------------------------ */

static void preview_caret_update_pos(void)
{
    int base, local, len;
    const char *run_text;

    if (!g_preview.edit_text)
        return;

    base = g_preview.caret_run.char_start >= 0 ? g_preview.caret_run.char_start : 0;
    len = (int)strlen(g_preview.edit_text);
    if (base > len)
        base = len;
    local = g_preview.caret_offset - base;
    if (local < 0)
        local = 0;

    run_text = g_preview.edit_text + base;
    g_preview.caret_rc.left = g_preview.caret_run.x +
        caret_prefix_width(&g_preview.caret_run, local, run_text);
    g_preview.caret_rc.right = g_preview.caret_rc.left + 1;
}

static void preview_caret_set_from_run(const LayoutParagraph *para,
                                       const TextRun *run, int offset)
{
    int base, local, run_y;

    if (!run)
        return;

    base = run->char_start >= 0 ? run->char_start : 0;
    local = offset - base;
    if (local < 0)
        local = 0;

    /* TextRun::y e' relativa al paragrafo; il caret lavora in coordinate
     * assolute come il resto dell'anteprima. */
    run_y = layout_run_abs_y(para, run);
    g_preview.caret_run = *run;
    g_preview.caret_run.y = run_y;
    g_preview.caret_rc.left = run->x +
        caret_prefix_width(run, local, run->text ? run->text : "");
    g_preview.caret_rc.top = run_y;
    g_preview.caret_rc.right = g_preview.caret_rc.left + 1;
    g_preview.caret_rc.bottom = run_y + (run->h > 0 ? run->h : 20);
}

/* Dopo un re-render del buffer la cache e i run sono nuovi: ri-ancora il
 * caret al run che contiene l'offset corrente, cosi' la barra resta allineata
 * al testo effettivamente disegnato. */
static void preview_reanchor_caret(void)
{
    const LayoutParagraph *para;
    const TextRun *run;
    const TextRun *best = NULL;
    int best_dist = 0x7fffffff;

    if (!g_preview.caret_active || !g_preview.edit_text)
        return;
    if (!g_preview.cache || !g_preview.cache->valid)
        return;

    para = g_preview.cache->root ? g_preview.cache->root->first_child : NULL;
    if (!para)
        return;

    caret_map_runs((LayoutParagraph *)para, g_preview.edit_text);

    for (run = para->runs; run; run = run->next)
    {
        int s, e, dist;

        if (!run->text || !run->text[0] || run->w <= 0 || run->h <= 0)
            continue;

        s = run->char_start;
        e = run->char_end;
        if (s < 0) s = 0;
        if (e < s) e = s;

        if (g_preview.caret_offset >= s && g_preview.caret_offset <= e)
        {
            best = run;
            break;
        }

        dist = g_preview.caret_offset < s ? s - g_preview.caret_offset
                                          : g_preview.caret_offset - e;
        if (dist < best_dist)
        {
            best_dist = dist;
            best = run;
        }
    }

    if (best)
    {
        preview_caret_set_from_run(para, best, g_preview.caret_offset);
        g_preview.caret_run.text = best->text;
    }
    else
    {
        /* Paragrafo svuotato: nessun run su cui ancorarsi, usa il box del
         * paragrafo per non perdere la barra del caret. */
        int h = para->h > 0 ? para->h : 20;

        ZeroMemory(&g_preview.caret_run, sizeof(g_preview.caret_run));
        g_preview.caret_run.x = para->x;
        g_preview.caret_run.y = para->y;
        g_preview.caret_run.h = h;
        g_preview.caret_rc.left = para->x;
        g_preview.caret_rc.top = para->y;
        g_preview.caret_rc.right = para->x + 1;
        g_preview.caret_rc.bottom = para->y + h;
    }
}

/* Scrive il buffer di editing nell'OOXML del documento isolato e lo
 * ridisegna: i caratteri digitati entrano nella view e nel document.xml del
 * buffer (non solo in un overlay). Al momento di Applica sara' sufficiente
 * estrarre l'OOXML del paragrafo 0 del buffer e applicarlo a g_doc. */
static void preview_sync_buffer(void)
{
    int h;

    if (!g_preview.para_doc || !g_preview.edit_text)
        return;

    if (!ld_paragraph_replace_text(g_preview.para_doc, 0, g_preview.edit_text))
        return;

    ld_clear_page_cache(g_preview.para_doc);
    ld_render(g_preview.para_doc, document_content_width());

    h = ld_height(g_preview.para_doc);
    if (h > 0)
        g_preview.doc_h = h;

    preview_extract_cache();
    preview_reanchor_caret();
    preview_update_scrollbar();
    preview_layout_buttons();
}

static void preview_caret_close(void)
{
    g_preview.caret_active = 0;
    g_preview.caret_offset = 0;
    ZeroMemory(&g_preview.caret_run, sizeof(g_preview.caret_run));
    ZeroMemory(&g_preview.caret_rc, sizeof(g_preview.caret_rc));
    caret_release_format();
}

/* ESC con caret attivo: scarta il buffer (nessuna modifica e' ancora stata
 * applicata a g_doc) e riporta la modale al testo originale. */
static void preview_caret_cancel(void)
{
    if (g_preview.original_text)
    {
        free(g_preview.edit_text);
        g_preview.edit_text = _strdup(g_preview.original_text);
        g_preview.text_modified = 0;
    }
    preview_caret_close();
    preview_update_apply_button();
    if (g_preview.hwnd)
        InvalidateRect(g_preview.hwnd, NULL, FALSE);
}

static void preview_caret_replace(int from, int to, const char *insert)
{
    int len, ins, newlen;
    char *buf;

    if (!g_preview.edit_text)
        return;

    len = (int)strlen(g_preview.edit_text);
    if (from < 0) from = 0;
    if (to < from) to = from;
    if (to > len) to = len;
    ins = insert ? (int)strlen(insert) : 0;
    newlen = len - (to - from) + ins;
    buf = (char *)malloc((size_t)newlen + 1);
    if (!buf)
        return;
    if (from > 0)
        memcpy(buf, g_preview.edit_text, (size_t)from);
    if (ins > 0)
        memcpy(buf + from, insert, (size_t)ins);
    if (to < len)
        memcpy(buf + from + ins, g_preview.edit_text + to, (size_t)(len - to));
    buf[newlen] = '\0';
    free(g_preview.edit_text);
    g_preview.edit_text = buf;

    g_preview.caret_offset = from + ins;

    g_preview.text_modified =
        !g_preview.original_text ||
        strcmp(g_preview.edit_text, g_preview.original_text) != 0;

    /* Aggiorna OOXML + view del buffer e ri-ancora il caret. */
    preview_sync_buffer();
    preview_update_apply_button();
}

static void preview_caret_on_char(const char *utf8)
{
    if (!g_preview.caret_active || !g_preview.edit_text || !utf8 || !utf8[0])
        return;

    preview_caret_replace(g_preview.caret_offset, g_preview.caret_offset, utf8);
    preview_caret_update_pos();
    if (g_preview.hwnd)
        InvalidateRect(g_preview.hwnd, NULL, FALSE);
}

/* WM_CHAR: un carattere UTF-16 (con eventuale surrogate pair) -> UTF-8. */
static void preview_caret_on_wchar(WCHAR ch)
{
    static WCHAR high_surrogate = 0;
    char utf8[5];
    int n = 0;

    if (!g_preview.caret_active)
    {
        high_surrogate = 0;
        return;
    }
    if (ch < 0x20 && ch != L'\t')
    {
        high_surrogate = 0;
        return;
    }
    if (ch == 0x7F)
    {
        high_surrogate = 0;
        return;
    }
    if (ch >= 0xD800 && ch <= 0xDBFF)
    {
        high_surrogate = ch;
        return;
    }
    if (ch >= 0xDC00 && ch <= 0xDFFF)
    {
        unsigned long cp;
        if (!high_surrogate)
            return;
        cp = 0x10000UL +
             (((unsigned long)(high_surrogate - 0xD800)) << 10) +
             (unsigned long)(ch - 0xDC00);
        high_surrogate = 0;
        utf8[0] = (char)(0xF0 | (cp >> 18));
        utf8[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        utf8[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        utf8[3] = (char)(0x80 | (cp & 0x3F));
        n = 4;
    }
    else
    {
        high_surrogate = 0;
        if (ch < 0x80)
        {
            utf8[0] = (char)ch;
            n = 1;
        }
        else if (ch < 0x800)
        {
            utf8[0] = (char)(0xC0 | (ch >> 6));
            utf8[1] = (char)(0x80 | (ch & 0x3F));
            n = 2;
        }
        else
        {
            utf8[0] = (char)(0xE0 | (ch >> 12));
            utf8[1] = (char)(0x80 | ((ch >> 6) & 0x3F));
            utf8[2] = (char)(0x80 | (ch & 0x3F));
            n = 3;
        }
    }
    utf8[n] = '\0';
    preview_caret_on_char(utf8);
}

static void preview_caret_on_key(int vk)
{
    int len, from, to;

    if (!g_preview.caret_active || !g_preview.edit_text)
        return;

    len = (int)strlen(g_preview.edit_text);
    switch (vk)
    {
    case VK_BACK:
        if (g_preview.caret_offset <= 0)
            return;
        from = caret_prev_char_start(g_preview.edit_text, g_preview.caret_offset);
        preview_caret_replace(from, g_preview.caret_offset, NULL);
        preview_caret_update_pos();
        break;
    case VK_DELETE:
        if (g_preview.caret_offset >= len)
            return;
        to = caret_next_char_end(g_preview.edit_text, g_preview.caret_offset, len);
        preview_caret_replace(g_preview.caret_offset, to, NULL);
        preview_caret_update_pos();
        break;
    case VK_LEFT:
        if (g_preview.caret_offset > 0)
            g_preview.caret_offset =
                caret_prev_char_start(g_preview.edit_text, g_preview.caret_offset);
        /* Il caret puo' spostarsi su un altro run: ri-aggancialo nella cache
         * corrente (il testo non cambia, non serve riscrivere il buffer). */
        preview_reanchor_caret();
        break;
    case VK_RIGHT:
        if (g_preview.caret_offset < len)
            g_preview.caret_offset =
                caret_next_char_end(g_preview.edit_text, g_preview.caret_offset, len);
        preview_reanchor_caret();
        break;
    default:
        return;
    }

    if (g_preview.hwnd)
        InvalidateRect(g_preview.hwnd, NULL, FALSE);
}

/* Converte il click (pixel client) in coordinate documento della modale:
 * il renderer applica SetTransform(zoom), quindi logical = client / zoom;
 * ld_draw disegna il documento a partire da content.left/top. */
static void preview_caret_hit_test(int client_x, int client_y)
{
    DocView view;
    RECT page, shadow, content, clip;
    const LayoutParagraph *para = NULL;
    const TextRun *run;
    int doc_x, doc_y, run_off, offset;
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    if (!g_preview.para_doc || !g_preview.cache || !g_preview.cache->valid ||
        !g_preview.edit_text || zoom <= 0.0)
        return;

    view.cw = g_preview.cw;
    view.ch = g_preview.ch;
    view.scroll = g_preview.scroll;
    view.scroll_x = 0;
    view.page_w = g_preview.page_w;
    view.page_left_doc = g_preview.page_left_doc;
    /* Come la finestra principale: la geometria di layout resta a zoom 1.0,
     * la scala la applica il renderer (SetTransform). Cosi' content.left/top
     * sono in coordinate logiche e il click va diviso per lo zoom. */
    view.zoom = 1.0;
    view.top_gap = 0;
    view.margin_y = 0;
    view.bottom_gap = g_preview.para_doc ? 0 : PAGE_BOTTOM_GAP;

    layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow, &content, &clip);

    doc_x = (int)((double)client_x / zoom) - content.left;
    doc_y = (int)((double)client_y / zoom) - content.top;

    run = layout_cache_find_run_at(g_preview.cache, doc_x, doc_y, &para);
    if (!run || !para || !run->text || !run->text[0] ||
        run->w <= 0 || run->h <= 0)
        return;

    caret_map_runs((LayoutParagraph *)para, g_preview.edit_text);

    /* Il testo del run in cache e' quello ORIGINALE: dopo una modifica va
     * misurato sul buffer edit_text (stesso intervallo char_start..char_end)
     * per non sbagliare l'offset al click successivo. */
    {
        char run_text[512];
        TextRun mapped = *run;
        int base = run->char_start >= 0 ? run->char_start : 0;
        int end = run->char_end >= base
                      ? run->char_end
                      : (int)strlen(g_preview.edit_text);

        caret_utf8_slice(g_preview.edit_text, base, end, run_text, sizeof(run_text));
        mapped.text = run_text;

        run_off = caret_offset_in_run(&mapped, doc_x);
        if (doc_x >= run->x + run->w - 1)
            run_off = (int)strlen(run_text);

        offset = base + run_off;
        if (offset < base) offset = base;
        if (offset > end) offset = end;

        g_preview.caret_active = 1;
        g_preview.caret_offset = offset;
        preview_caret_set_from_run(para, &mapped, offset);
        /* mapped.text punta a un buffer locale: il caret conserva solo le
         * metriche del run, non il puntatore (tornato poi a quello in cache). */
        g_preview.caret_run.text = run->text;
    }
    if (g_preview.hwnd)
        InvalidateRect(g_preview.hwnd, NULL, FALSE);
}

/* Overlay: ridisegna il run modificato e la barra del caret con lo stesso
 * renderer DirectWrite del documento. content e' in coordinate logiche
 * (prima della trasformazione di zoom). */
static void preview_caret_draw(Renderer *r, const RECT *content)
{
    char slice[512];
    int run_start, run_end, x, y, h;
    int preview_w, clear_w;
    DwFontHandle font;

    if (!r || !content || !g_preview.caret_active || !g_preview.edit_text)
        return;

    run_start = g_preview.caret_run.char_start >= 0
                    ? g_preview.caret_run.char_start
                    : g_preview.caret_offset;
    run_end = g_preview.caret_run.char_end;
    if (run_end < run_start)
        run_end = run_start;

    slice[0] = '\0';
    if (run_end > run_start)
        caret_utf8_slice(g_preview.edit_text, run_start, run_end,
                         slice, sizeof(slice));

    caret_ensure_format(&g_preview.caret_run);

    clear_w = g_preview.caret_run.w > 0 ? g_preview.caret_run.w : 0;
    if (g_caret_format && slice[0])
    {
        preview_w = caret_prefix_width(&g_preview.caret_run,
                                       (int)strlen(slice), slice);
        if (preview_w > clear_w)
            clear_w = preview_w;
    }

    x = content->left + g_preview.caret_run.x;
    y = content->top + g_preview.caret_run.y;
    h = g_preview.caret_rc.bottom - g_preview.caret_rc.top;
    if (h < 8)
        h = 20;

    /* Ridisegna il run solo se il testo e' cambiato: senza modifiche il
     * documento ha gia' disegnato il testo originale e basta il caret. */
    if (!g_preview.caret_run.text || strcmp(slice, g_preview.caret_run.text) != 0)
    {
        /* Copre il testo originale anche quando la modifica lo accorcia
         * o lo svuota del tutto. */
        r->vtbl->FillRect(r, x, y, clear_w + 4, h, RGB(255, 255, 255));

        if (g_caret_format && slice[0])
        {
            ZeroMemory(&font, sizeof(font));
            font.format = g_caret_format;
            r->vtbl->DrawText(r, slice, &font, g_preview.caret_run.color,
                              x, y, clear_w, h);
        }
    }

    r->vtbl->FillRect(r,
                      content->left + g_preview.caret_rc.left,
                      content->top + g_preview.caret_rc.top,
                      2, h, RGB(0, 0, 0));
}

static int preview_max_scroll(void)
{
    double content_h;
    double view_h;
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
    int    max_s;

    /* Modale con paragrafo isolato: la pagina coincide con il rettangolo del
     * paragrafo (meno i soli bordi della finestra), quindi nessun margine
     * inferiore. Lo scroll serve solo se la vista viene ridotta sotto
     * l'altezza del paragrafo. */
    if (g_preview.para_doc) {
        content_h = (double)g_preview.doc_h;
        view_h = (double)g_preview.ch / zoom;
        max_s = (int)(content_h - view_h);
        return max_s < 0 ? 0 : max_s;
    }

    content_h = (double)PAGE_PREVIEW_TOP_GAP + (double)(g_preview.doc_h + 120);
    view_h = (double)g_preview.ch / zoom;
    max_s = (int)(content_h - view_h);
    return max_s < 0 ? 0 : max_s;
}

static void preview_update_page_left(void)
{
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    /* Centra la pagina nel client della modale, mantenendo la stessa
     * larghezza non scalata usata dal layout della finestra principale.
     * Con top_gap = 0 (vedi WM_PAINT in preview_proc) document_draw_view_para
     * salta l'ombra (no_shadow), quindi la pagina coincide col client: il
     * margine simmetrico resta quello fissato da PREVIEW_SIDE_PADDING. */
    g_preview.page_left_doc =
        ((double)g_preview.cw - (double)g_preview.page_w * zoom) / (2.0 * zoom);
}

/* Ricalcola la larghezza orizzontale della modale (client = pagina al
 * corrente zoom + 2 * PREVIEW_SIDE_PADDING) e la riposiziona centrata
 * sull'area client di g_hwnd, cosi' che la pagina della modale resti
 * allineata a quella della finestra principale (stesso centro).
 * Chiamare dopo ogni cambio di zoom, di scroll_x e di dimensione della main
 * (con g_preview.hwnd != NULL). L'altezza della modale e' mantenuta invariata. */
void preview_follow_main(void)
{
    int w, x, y, cur_h;
    RECT wr, rc_main;

    if (!g_preview.hwnd || !g_hwnd)
        return;

    /* Larghezza desiderata: pagina al zoom corrente + 2 * PREVIEW_SIDE_PADDING.
     * Stessa formula usata in show_document_preview per coerenza. */
    {
        double zoom    = g_zoom > 0.0f ? (double)g_zoom : 1.0;
        int    page_px = (int)((double)(g_preview.page_w > 0 ? g_preview.page_w : 800) * zoom + 0.5);

        w = page_px + 2 * PREVIEW_SIDE_PADDING;
        if (w < 420) w = 420;
    }

    /* Altezza (finestra, bordi inclusi) invariata rispetto all'apertura. */
    GetWindowRect(g_preview.hwnd, &wr);
    cur_h = wr.bottom - wr.top;

    /* Y: invariato (mantenuto dal SetWindowPos, SWP_NOMOVE non e' usato).
     * Prendiamo l'attuale Y screen per non spostare la modale verticalmente. */
    y = wr.top;

    /* X: centrato sull'area client di g_hwnd (stesso calcolo di
     * show_document_preview): con client della modale stretto quanto la pagina
     * (+2*PREVIEW_SIDE_PADDING), la pagina della modale resta centrata nello
     * stesso punto della pagina della finestra principale. */
    GetClientRect(g_hwnd, &rc_main);
    MapWindowPoints(g_hwnd, HWND_DESKTOP, (POINT *)&rc_main, 2);
    x = rc_main.left + ((rc_main.right - rc_main.left) - w) / 2;
    if (x < 0) x = 0;

    g_preview.cw = w;
    preview_update_page_left();
    preview_update_scrollbar();
    preview_layout_buttons();

    /* Ridimensiona e riposiziona: X, larghezza cambiano; Y e altezza restano. */
    SetWindowPos(g_preview.hwnd, NULL, x, y, w, cur_h,
                 SWP_NOZORDER | SWP_NOACTIVATE);

    if (g_preview.hwnd && IsWindow(g_preview.hwnd))
        InvalidateRect(g_preview.hwnd, NULL, TRUE);
}

static void preview_update_scrollbar(void)
{
    SCROLLINFO si;
    int        page_h;
    int        content_max;
    double     zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    if (!g_preview.hwnd)
        return;

    page_h = (int)((double)g_preview.ch / zoom);
    if (page_h < 1)
        page_h = 1;

    /* Paragrafo isolato: altezza pagina = altezza paragrafo, senza il gap
     * inferiore di 120 px usato dalla finestra principale. */
    if (g_preview.para_doc)
        content_max = g_preview.doc_h > 0 ? g_preview.doc_h - 1 : 0;
    else
        content_max = PAGE_PREVIEW_TOP_GAP + g_preview.doc_h + 120 - 1;

    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask  = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin   = 0;
    si.nMax   = content_max;
    si.nPage  = (UINT)page_h;
    si.nPos   = g_preview.scroll;
    SetScrollInfo(g_preview.hwnd, SB_VERT, &si, TRUE);
}

static void preview_set_scroll(int scroll)
{
    int max_s = preview_max_scroll();

    if (scroll < 0)
        scroll = 0;
    if (scroll > max_s)
        scroll = max_s;

    if (scroll != g_preview.scroll)
    {
        g_preview.scroll = scroll;
        SetScrollPos(g_preview.hwnd, SB_VERT, scroll, TRUE);
        InvalidateRect(g_preview.hwnd, NULL, FALSE);
    }
}

/* Teardown completo della finestra di anteprima.
 *
 * Prima era eseguito dopo il ciclo messaggi modale di show_document_preview;
 * ora la finestra e' modeless, quindi la pulizia avviene qui, invocata da
 * WM_DESTROY sia per la chiusura dell'utente sia per DestroyWindow() fatto
 * da handle_edit_applied() al termine dell'Applica.
 *
 * Ordine: caret, renderer, para_doc, buffer/cache, stato. Il renderer viene
 * distrutto una sola volta (WM_DESTROY non lo fa piu' separatamente). */
static void preview_teardown(void)
{
    int was_open = (g_preview.hwnd != NULL);

    preview_caret_close();

    if (g_preview.renderer)
    {
        g_preview.renderer->vtbl->Destroy(g_preview.renderer);
        g_preview.renderer = NULL;
    }
    if (g_preview.para_doc)
    {
        ld_destroy(g_preview.para_doc);
        g_preview.para_doc = NULL;
    }
    preview_free_text();

    g_preview.hwnd = NULL;

    /* Bottone Applica nascosto: distruggerlo qui impedirebbe a
     * preview_try_apply_shortcut() (Ctrl+S) di riusarlo; se la funzione
     * torna, bastera' restituire WS_VISIBLE alla CreateWindowExW qui sopra. */

    /* Il lock dell'anteprima era EDITOR per tutta la durata della finestra.
     * APPLYING resta invece di competenza di handle_edit_applied(): non va
     * forzato a IDLE mentre un job di apply e' ancora in volo. */
    if (g_doc_state == DOC_STATE_EDITOR)
        g_doc_state = DOC_STATE_IDLE;

    /* Durante lo shutdown della finestra principale non toccare piu' g_hwnd:
     * la preview viene distrutta prima di dispose_doc() (vedi lifecycle). */
    if (was_open && !g_shutdown && g_hwnd && IsWindow(g_hwnd))
    {
        InvalidateRect(g_hwnd, NULL, FALSE);
        resume_pending_render();
    }
}

/* Chiusura esplicita richiesta dallo shutdown della finestra principale,
 * prima che g_doc venga liberato. */
void close_document_preview(void)
{
    if (g_preview.hwnd)
    {
        DestroyWindow(g_preview.hwnd);
        g_preview.hwnd = NULL;
    }
}

static LRESULT CALLBACK preview_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
        g_preview.hwnd = hwnd;
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            g_preview.cw = rc.right - rc.left;
            g_preview.ch = rc.bottom - rc.top;
        }
        preview_update_page_left();
        preview_update_scrollbar();

        CreateWindowExW(0, L"BUTTON", L"Applica",
                        /* WS_VISIBLE rimosso: il bottone non va piu' mostrato.
                         * Si crea comunque (senza tab stop) perche' la sua
                         * logica resta attiva via preview_try_apply_shortcut()
                         * (Ctrl+S) e i codici di layout/disabilitazione sono
                         * invariati (GetDlgItem NULL => no-op). */
                        WS_CHILD | BS_PUSHBUTTON,
                        0, 0, PREVIEW_BUTTON_W, PREVIEW_BUTTON_H,
                        hwnd, (HMENU)(UINT_PTR)IDC_PREVIEW_APPLY,
                        GetModuleHandle(NULL), NULL);
        {
            HWND button = GetDlgItem(hwnd, IDC_PREVIEW_APPLY);
            if (button)
                SendMessageW(button, WM_SETFONT,
                             (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
        }
        preview_layout_buttons();
        return 0;

    case WM_SIZE:
        g_preview.cw = LOWORD(lp);
        g_preview.ch = HIWORD(lp);
        preview_update_page_left();
        if (g_preview.scroll > preview_max_scroll())
            g_preview.scroll = preview_max_scroll();
        preview_update_scrollbar();
        preview_layout_buttons();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

    case WM_NCCALCSIZE:
        /* Nessun bordo visibile: l'area client coincide con l'intera
         * finestra (inset 0, prima era 1px). WS_THICKFRAME resta negli
         * stili di creazione solo per la gestione NC standard della
         * sizing-drag e della scrollbar; il resize e' intercettato dalle
         * zone invisibili di PREVIEW_RESIZE_BORDER px in WM_NCHITTEST.
         * g_preview.nc_top (0) in show_document_preview deve restare
         * coerente con questo inset. */
        if (wp) {
            return WVR_REDRAW;
        }
        /* wParam == FALSE: lp e' il rect della finestra proposto;
         * lasciarlo invariato = client a filo bordo, senza gli inset
         * standard di DefWindowProc. */
        return 0;

    case WM_MOUSEACTIVATE:
        /* Senza WS_CAPTION la finestra non si attiva da sola al click. */
        if (g_preview.hwnd && GetFocus() != g_preview.hwnd)
            SetFocus(g_preview.hwnd);
        return MA_ACTIVATE;

    case WM_NCHITTEST: {
        POINT pt = { (short)LOWORD(lp), (short)HIWORD(lp) };
        ScreenToClient(hwnd, &pt);
        RECT rc;
        GetClientRect(hwnd, &rc);

        /* Top 24px = drag area (simula caption), ma solo fuori dal rettangolo
         * della pagina cosi' la prima riga del testo resta cliccabile. */
        if (pt.y < 24) {
            DocView view;
            RECT page, shadow, content, clip;
            double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
            view.cw = g_preview.cw;
            view.ch = g_preview.ch;
            view.scroll = g_preview.scroll;
            view.scroll_x = 0;
            view.page_w = g_preview.page_w;
            view.page_left_doc = g_preview.page_left_doc;
            view.zoom = 1.0;
            view.top_gap = 0;
            view.margin_y = LAYOUT_PREVIEW_MARGIN_Y;
            view.bottom_gap = g_preview.para_doc ? 0 : PAGE_BOTTOM_GAP;
            layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow,
                                    &content, &clip);
            if (pt.x < (int)(page.left * zoom) ||
                pt.x >= (int)(page.right * zoom) ||
                pt.y < (int)(page.top * zoom)) {
                return HTCAPTION;
            }
        }

        /* Zone invisibili di resize sui bordi (niente bordo visibile).
         * La priorita' resta alla drag-area HTCAPTION qui sopra per
         * pt.y < 24 fuori dalla pagina, come prima. */
        if (pt.x < PREVIEW_RESIZE_BORDER && pt.y < PREVIEW_RESIZE_BORDER) return HTTOPLEFT;
        if (pt.x >= rc.right - PREVIEW_RESIZE_BORDER && pt.y < PREVIEW_RESIZE_BORDER) return HTTOPRIGHT;
        if (pt.x < PREVIEW_RESIZE_BORDER && pt.y >= rc.bottom - PREVIEW_RESIZE_BORDER) return HTBOTTOMLEFT;
        if (pt.x >= rc.right - PREVIEW_RESIZE_BORDER && pt.y >= rc.bottom - PREVIEW_RESIZE_BORDER) return HTBOTTOMRIGHT;
        if (pt.x < PREVIEW_RESIZE_BORDER) return HTLEFT;
        if (pt.x >= rc.right - PREVIEW_RESIZE_BORDER) return HTRIGHT;
        if (pt.y < PREVIEW_RESIZE_BORDER) return HTTOP;
        if (pt.y >= rc.bottom - PREVIEW_RESIZE_BORDER) return HTBOTTOM;

        return HTCLIENT;
    }

    case WM_ERASEBKGND:
        return 1;

    case WM_PAINT:
    {
        PAINTSTRUCT ps;
        HDC         hdc = BeginPaint(hwnd, &ps);
        Renderer   *r = g_preview.renderer;
        DocView     view;
        float       zoom = g_preview.zoom > 0.0f ? g_preview.zoom : 1.0f;

        if (!r)
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)(COLOR_WINDOW + 1));
            EndPaint(hwnd, &ps);
            return 0;
        }

        if (!r->vtbl->BeginDraw(r, hwnd, g_preview.cw, g_preview.ch))
        {
            RECT rc;
            GetClientRect(hwnd, &rc);
            FillRect(hdc, &rc, (HBRUSH)(COLOR_WINDOW + 1));
            EndPaint(hwnd, &ps);
            return 0;
        }

        r->vtbl->SetTransform(r, zoom, 0.0f, 0.0f, zoom, 0.0f, 0.0f);
        /* Sfondo in coordinate logiche: il rettangolo viene scalato dalla
         * trasformazione, quindi si divide per lo zoom per coprire tutto il
         * client anche quando zoom < 1. */
        r->vtbl->FillRect(r, 0, 0,
                          (int)(g_preview.cw / zoom) + 2,
                          (int)(g_preview.ch / zoom) + 2,
                          RGB(240, 240, 242));

        view.cw = g_preview.cw;
        view.ch = g_preview.ch;
        view.scroll = g_preview.scroll;
        view.scroll_x = 0;
        view.page_w = g_preview.page_w;
        view.page_left_doc = g_preview.page_left_doc;
        /* Geometria a zoom 1.0, come la vista principale: il renderer applica
         * SetTransform(zoom). page_left_doc e' gia' calcolato in modo da
         * centrare la pagina una volta applicata la trasformazione. */
        view.zoom = 1.0;
        view.top_gap = 0;
        view.margin_y = 0;
        view.bottom_gap = g_preview.para_doc ? 0 : PAGE_BOTTOM_GAP;

        /* Se un render fosse in corso (non dovrebbe, la modale si apre solo
         * da idle) document_draw_view_para mostra la pagina bianca invece di
         * leggere un DOM a meta'.
         * Con g_preview.para_index > 0 ridisegna da zero SOLO quel paragrafo
         * (box completo, no ritaglio); altrimenti il documento completo. */
        void *draw_doc = g_preview.para_doc ? g_preview.para_doc : g_doc;
        int   draw_para = g_preview.para_doc ? 0 : g_preview.para_index;
        int   draw_busy = g_preview.para_doc ? 0 : g_render_busy;
        document_draw_view_para(draw_doc, r, &view, g_preview.doc_h, draw_busy,
                                zoom > 0.0f ? 1.0f / zoom : 1.0f, draw_para);

        /* Overlay del caret della modale: stesso rettangolo contenuto usato
         * da document_draw_view_para per posizionare il documento. */
        {
            RECT page, shadow, content, clip;
            layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow,
                                    &content, &clip);
            preview_caret_draw(r, &content);
        }

        r->vtbl->Present(r, hdc, g_preview.cw, g_preview.ch);
        r->vtbl->ResetTransform(r);
        EndPaint(hwnd, &ps);
        return 0;
    }

    case WM_LBUTTONDOWN:
        /* Il click apre/riposiziona il caret sul run sotto il punto.
         * SetFocus e' necessario perche' il pulsante Applica puo' aver
         * preso il focus: senza di esso WM_CHAR non arriverebbe qui. */
        SetFocus(hwnd);
        preview_caret_hit_test((int)(short)LOWORD(lp), (int)(short)HIWORD(lp));
        return 0;

    case WM_CHAR:
        if (g_preview.caret_active)
        {
            preview_caret_on_wchar((WCHAR)wp);
            return 0;
        }
        break;

    case WM_MOUSEWHEEL:
    {
        int delta = GET_WHEEL_DELTA_WPARAM(wp);
        preview_set_scroll(g_preview.scroll - delta / 3);
        return 0;
    }

    case WM_VSCROLL:
    {
        int old_scroll = g_preview.scroll;
        int step = (int)((double)g_preview.ch / (g_preview.zoom > 0.0f ? g_preview.zoom : 1.0));

        if (step < 1)
            step = 1;

        switch (LOWORD(wp))
        {
        case SB_LINEUP:   g_preview.scroll -= 30; break;
        case SB_LINEDOWN: g_preview.scroll += 30; break;
        case SB_PAGEUP:   g_preview.scroll -= step; break;
        case SB_PAGEDOWN: g_preview.scroll += step; break;
        case SB_THUMBTRACK:
        {
            SCROLLINFO si;
            ZeroMemory(&si, sizeof(si));
            si.cbSize = sizeof(si);
            si.fMask  = SIF_TRACKPOS;
            GetScrollInfo(hwnd, SB_VERT, &si);
            g_preview.scroll = si.nTrackPos;
            break;
        }
        }

        if (g_preview.scroll != old_scroll)
            preview_set_scroll(g_preview.scroll);
        return 0;
    }

    case WM_COMMAND:
        if (LOWORD(wp) == IDC_PREVIEW_APPLY && HIWORD(wp) == BN_CLICKED)
        {
            preview_on_apply_clicked(hwnd);
            /* Il pulsante ha preso il focus: riportalo alla modale perche'
             * l'utente possa continuare a digitare se l'apply fallisce. */
            if (g_preview.hwnd)
                SetFocus(hwnd);
            return 0;
        }
        break;

    case WM_KEYDOWN:
        /* Ctrl+S = pulsante Applica. Vale anche col caret attivo: il tasto
         * non e' un carattere di editing e non deve finire nel buffer. */
        if (wp == 'S' && (GetKeyState(VK_CONTROL) & 0x8000))
        {
            preview_try_apply_shortcut();
            return 0;
        }

        /* Con il caret attivo i tasti di editing restano nella modale.
         * ESC annulla la modifica locale (non chiude la finestra). */
        if (g_preview.caret_active)
        {
            switch (wp)
            {
            case VK_ESCAPE:
                preview_caret_cancel();
                return 0;
            case VK_BACK:
            case VK_DELETE:
            case VK_LEFT:
            case VK_RIGHT:
                preview_caret_on_key((int)wp);
                return 0;
            }
        }

        switch (wp)
        {
        case VK_ESCAPE:
            /* Durante un apply la chiusura deve attendere il risultato del
             * worker: altrimenti lo stato resterebbe APPLYING. */
            if (!g_preview.apply_pending)
                DestroyWindow(hwnd);
            return 0;
        case VK_HOME:
            preview_set_scroll(0);
            return 0;
        case VK_END:
            preview_set_scroll(preview_max_scroll());
            return 0;
        case VK_PRIOR:
            preview_set_scroll(g_preview.scroll -
                               (int)((double)g_preview.ch /
                                     (g_preview.zoom > 0.0f ? g_preview.zoom : 1.0)));
            return 0;
        case VK_NEXT:
            preview_set_scroll(g_preview.scroll +
                               (int)((double)g_preview.ch /
                                     (g_preview.zoom > 0.0f ? g_preview.zoom : 1.0)));
            return 0;
        case VK_UP:
            preview_set_scroll(g_preview.scroll - 30);
            return 0;
        case VK_DOWN:
            preview_set_scroll(g_preview.scroll + 30);
            return 0;
        }
        break;

    case WM_CLOSE:
        if (!g_preview.apply_pending)
            DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        preview_teardown();
        return 0;
    }

    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ensure_preview_class(void)
{
    WNDCLASSEXW wc;

    if (g_preview_class_registered)
        return;

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = preview_proc;
    wc.hInstance     = GetModuleHandle(NULL);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = PREVIEW_CLASS_NAME;
    RegisterClassExW(&wc);
    g_preview_class_registered = 1;
}

/* Azzera il valore di un attributo (es. "w:top=") dentro <w:pgMar>.
 * Riceve il frammento <w:sectPr> e la sua lunghezza (aggiornata se il buffer
 * viene riallocato) e restituisce il puntatore, possibilmente nuovo. */
static char *preview_zero_pgmar_attr(char *sect_copy, size_t *sect_len,
                                     const char *attr)
{
    char *pg_mar;
    char *value_attr;
    char delimiter;
    char *quote, *value_start, *value_end;
    size_t prefix_len, suffix_len;
    char *modified;

    pg_mar = strstr(sect_copy, "<w:pgMar ");
    if (!pg_mar)
        pg_mar = strstr(sect_copy, "<w:pgMar>");
    if (!pg_mar)
        return sect_copy;

    value_attr = strstr(pg_mar, attr);
    if (!value_attr)
        return sect_copy;

    quote = value_attr + strlen(attr);
    delimiter = *quote;
    if (delimiter != '"' && delimiter != '\'')
        return sect_copy;

    value_start = quote + 1;
    value_end = strchr(value_start, delimiter);
    if (!value_end)
        return sect_copy;

    prefix_len = (size_t)(value_start - sect_copy);
    suffix_len = *sect_len - (size_t)(value_end - sect_copy);

    modified = (char *)malloc(*sect_len + 2);
    if (!modified)
        return sect_copy;

    memcpy(modified, sect_copy, prefix_len);
    modified[prefix_len] = '0';
    memcpy(modified + prefix_len + 1, value_end, suffix_len);
    modified[prefix_len + 1 + suffix_len] = '\0';
    free(sect_copy);
    *sect_len = prefix_len + 1 + suffix_len;
    return modified;
}

/* Azzera un attributo specifico dentro un tag XML (es. <w:spacing ...>).
 * Ritorna un buffer allocato con malloc (oppure NULL in caso di errore). */
static char *preview_zero_tag_attr(char *xml, const char *tag_start,
                                   const char *tag_end, const char *attr)
{
    const char *attr_pos;
    char delimiter;
    const char *value_start, *value_end;
    size_t xml_len, prefix_len, suffix_len;
    char *modified;

    attr_pos = strstr(tag_start, attr);
    if (!attr_pos || attr_pos >= tag_end)
        return xml;

    delimiter = *(attr_pos + strlen(attr));
    if (delimiter != '"' && delimiter != '\'')
        return xml;

    value_start = attr_pos + strlen(attr) + 1;
    value_end = strchr(value_start, delimiter);
    if (!value_end || value_end >= tag_end)
        return xml;

    xml_len = strlen(xml);
    prefix_len = (size_t)(value_start - xml);
    suffix_len = xml_len - (size_t)(value_end - xml);

    modified = (char *)malloc(prefix_len + 1 + suffix_len + 1);
    if (!modified)
        return xml;

    memcpy(modified, xml, prefix_len);
    modified[prefix_len] = '0';
    memcpy(modified + prefix_len + 1, value_end, suffix_len);
    modified[prefix_len + 1 + suffix_len] = '\0';
    free(xml);
    return modified;
}

/* Forces the paragraph's top margin (w:before) to 0 in the isolated edit modal.
 * IMPORTANT: We must explicitly inject <w:spacing w:before="0"/> even when
 * <w:spacing> or <w:pPr> is absent in para_xml, otherwise inherited styles
 * (styles.xml / docDefaults) would still apply space_before and push the
 * paragraph downwards inside the edit window, breaking alignment with the main view. */
static char *preview_zero_para_before(const char *para_xml)
{
    char *copy = _strdup(para_xml);
    if (!copy)
        return NULL;

    char *ppr = strstr(copy, "<w:pPr>");
    if (!ppr)
        ppr = strstr(copy, "<w:pPr ");

    if (ppr)
    {
        char *ppr_end = strstr(ppr, "</w:pPr>");
        char *spacing = strstr(ppr, "<w:spacing");
        if (spacing && (!ppr_end || spacing < ppr_end) &&
            (spacing[10] == ' ' || spacing[10] == '/' || spacing[10] == '>'))
        {
            char *sp_end = strchr(spacing, '>');
            if (sp_end)
            {
                copy = preview_zero_tag_attr(copy, spacing, sp_end, "w:before=");
                /* Ricalcola i puntatori dopo eventuale riallocazione */
                ppr = strstr(copy, "<w:pPr>");
                if (!ppr) ppr = strstr(copy, "<w:pPr ");
                spacing = ppr ? strstr(ppr, "<w:spacing") : NULL;
                sp_end = spacing ? strchr(spacing, '>') : NULL;
                if (spacing && sp_end)
                    copy = preview_zero_tag_attr(copy, spacing, sp_end, "w:beforeLines=");

                ppr = strstr(copy, "<w:pPr>");
                if (!ppr) ppr = strstr(copy, "<w:pPr ");
                spacing = ppr ? strstr(ppr, "<w:spacing") : NULL;
                sp_end = spacing ? strchr(spacing, '>') : NULL;
                if (spacing && sp_end)
                    copy = preview_zero_tag_attr(copy, spacing, sp_end, "w:beforeAutospacing=");

                ppr = strstr(copy, "<w:pPr>");
                if (!ppr) ppr = strstr(copy, "<w:pPr ");
                spacing = ppr ? strstr(ppr, "<w:spacing") : NULL;
                sp_end = spacing ? strchr(spacing, '>') : NULL;
                if (spacing && sp_end)
                {
                    const char *has_before = strstr(spacing, "w:before=");
                    if (!has_before || has_before >= sp_end)
                    {
                        const char *ins = " w:before=\"0\"";
                        size_t ins_len = strlen(ins);
                        size_t xml_len = strlen(copy);
                        size_t pos = (size_t)(spacing + 10 - copy);
                        char *mod = (char *)malloc(xml_len + ins_len + 1);
                        if (mod)
                        {
                            memcpy(mod, copy, pos);
                            memcpy(mod + pos, ins, ins_len);
                            memcpy(mod + pos + ins_len, copy + pos, xml_len - pos + 1);
                            free(copy);
                            copy = mod;
                        }
                    }
                }
            }
        }
        else
        {
            char *ppr_gt = strchr(ppr, '>');
            if (ppr_gt)
            {
                const char *ins = "<w:spacing w:before=\"0\"/>";
                size_t ins_len = strlen(ins);
                size_t xml_len = strlen(copy);
                size_t pos = (size_t)(ppr_gt + 1 - copy);
                char *mod = (char *)malloc(xml_len + ins_len + 1);
                if (mod)
                {
                    memcpy(mod, copy, pos);
                    memcpy(mod + pos, ins, ins_len);
                    memcpy(mod + pos + ins_len, copy + pos, xml_len - pos + 1);
                    free(copy);
                    copy = mod;
                }
            }
        }
    }
    else
    {
        char *p_tag = strstr(copy, "<w:p>");
        if (!p_tag)
            p_tag = strstr(copy, "<w:p ");
        char *p_gt = p_tag ? strchr(p_tag, '>') : NULL;
        if (p_gt)
        {
            const char *ins = "<w:pPr><w:spacing w:before=\"0\"/></w:pPr>";
            size_t ins_len = strlen(ins);
            size_t xml_len = strlen(copy);
            size_t pos = (size_t)(p_gt + 1 - copy);
            char *mod = (char *)malloc(xml_len + ins_len + 1);
            if (mod)
            {
                memcpy(mod, copy, pos);
                memcpy(mod + pos, ins, ins_len);
                memcpy(mod + pos + ins_len, copy + pos, xml_len - pos + 1);
                free(copy);
                copy = mod;
            }
        }
    }

    return copy;
}

/* Costruisce un documento litedocx in memoria contenente SOLO il paragrafo
 * para_index (estratto con ld_paragraph_get_ooxml, come nel doppio click
 * destro), mantenendo tutte le altre parti comuni del .docx (stili, temi,
 * font, relazioni, media, ecc.). */
static void *preview_build_para_doc(int para_index, int view_h)
{
    char *para_xml = NULL;
    char *orig_doc_xml = NULL;
    size_t orig_doc_len = 0;
    mz_zip_archive src, dst;
    void *zip_buf = NULL;
    size_t zip_size = 0;
    void *para_doc = NULL;
    int src_open = 0, dst_open = 0;

    if (para_index < 0 || !g_doc || !g_path[0])
        return NULL;

    if (!ld_paragraph_get_ooxml(g_doc, para_index, &para_xml) || !para_xml || !para_xml[0])
    {
        if (para_xml) ld_free_string(para_xml);
        return NULL;
    }

    /* NOTA: è stato provato azzzerare w:before nel buffer OOXML (chiamando una
     * funzione helper rimossa) per risolvere il problema dell'allineamento
     * della modale, ma l'effetto era opposto a quello desiderato: i paragrafi
     * con margine superiore risultavano ancora più disallineati, non meno.
     * La causa è che la cache layout (usata per la modale) applica lo
     * space_before dal callback "on_paragraph_start", che viene popolato
     * dalla cache e non dal buffer OOXML. Quindi la modifica del buffer non
     * ha alcun effetto sulla cache.
     * Il problema dell'allineamento della modale rispetto alla pagina
     * principale quando il paragrafo ha un margine superiore è un limite
     * dell'implementazione attuale della cache layout, non risolvibile
     * modificando solo il buffer OOXML. Per risolvere il problema bisogna
     * agire sulla cache layout (preview_extract_cache o layout_cache.c),
     * non sul buffer OOXML. */

    mz_zip_zero_struct(&src);
    mz_zip_zero_struct(&dst);

    if (!mz_zip_reader_init_file(&src, g_path, 0))
        goto cleanup;
    src_open = 1;

    orig_doc_xml = (char *)mz_zip_reader_extract_file_to_heap(&src, "word/document.xml", &orig_doc_len, 0);
    if (!orig_doc_xml)
        goto cleanup;

    /* Estrae il tag di apertura <w:document ...> per preservare i namespace */
    const char *doc_tag_start = strstr(orig_doc_xml, "<w:document");
    const char *doc_tag_end = doc_tag_start ? strchr(doc_tag_start, '>') : NULL;
    size_t doc_tag_len = (doc_tag_start && doc_tag_end)
                         ? (size_t)(doc_tag_end - doc_tag_start + 1)
                         : 0;

    /* Estrae l'ultimo <w:sectPr ...>...</w:sectPr> per preservare formato pagina e margini */
    const char *sect_start = NULL;
    const char *sect_end = NULL;
    if (orig_doc_xml)
    {
        const char *p = orig_doc_xml;
        while ((p = strstr(p, "<w:sectPr")) != NULL)
        {
            sect_start = p;
            p += 9;
        }
        if (sect_start)
        {
            const char *close_tag = strstr(sect_start, "</w:sectPr>");
            if (close_tag)
                sect_end = close_tag + 11;
            else
                sect_start = NULL;
        }
    }
    size_t sect_len = (sect_start && sect_end) ? (size_t)(sect_end - sect_start) : 0;

    const char *fallback_doc_tag =
        "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">";
    const char *xml_hdr = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>\n";
    const char *body_open = "\n<w:body>\n";
    const char *body_close = "\n</w:body>\n</w:document>";

    /* Strip paragraph top margin (w:before) so the edit modal starts the text at y=0,
     * matching para_y_doc in the main window without double-applying space_before. */
    char *para_xml_zeroed = preview_zero_para_before(para_xml);
    const char *para_use = para_xml_zeroed ? para_xml_zeroed : para_xml;
    size_t para_len = strlen(para_use);
    size_t tag_len = doc_tag_len > 0 ? doc_tag_len : strlen(fallback_doc_tag);
    size_t new_doc_cap = strlen(xml_hdr) + tag_len + strlen(body_open) +
                         para_len + 1 + sect_len + strlen(body_close) + 1;
    char *new_doc_xml = (char *)malloc(new_doc_cap);
    if (!new_doc_xml)
    {
        if (para_xml_zeroed) free(para_xml_zeroed);
        goto cleanup;
    }

    char *w = new_doc_xml;
    memcpy(w, xml_hdr, strlen(xml_hdr)); w += strlen(xml_hdr);
    if (doc_tag_len > 0) {
        memcpy(w, doc_tag_start, doc_tag_len); w += doc_tag_len;
    } else {
        memcpy(w, fallback_doc_tag, tag_len); w += tag_len;
    }
    memcpy(w, body_open, strlen(body_open)); w += strlen(body_open);
    memcpy(w, para_use, para_len); w += para_len;
    if (para_xml_zeroed) free(para_xml_zeroed);
    
    /*if (sect_len > 0) {
        *w++ = '\n';
        memcpy(w, sect_start, sect_len); w += sect_len;
    }*/
    
    //fix w:top e w:bottom a 0 in modal window only
    if (sect_len > 0)
       {
           char *sect_copy = (char *)malloc(sect_len + 1);
           if (!sect_copy)
               goto cleanup;

           memcpy(sect_copy, sect_start, sect_len);
           sect_copy[sect_len] = '\0';

           /* Azzera i margini OOXML superiore e inferiore del documento
            * isolato: la modale non deve mostrare il padding del corpo. */
           sect_copy = preview_zero_pgmar_attr(sect_copy, &sect_len, "w:top=");
           sect_copy = preview_zero_pgmar_attr(sect_copy, &sect_len, "w:bottom=");

           *w++ = '\n';
           memcpy(w, sect_copy, sect_len);
           w += sect_len;
           free(sect_copy);
       }
    //end of fix to w:top and w:bottom
       
    memcpy(w, body_close, strlen(body_close)); w += strlen(body_close);
    *w = '\0';
    size_t new_doc_len = (size_t)(w - new_doc_xml);

    if (!mz_zip_writer_init_heap(&dst, 0, 0))
    {
        free(new_doc_xml);
        goto cleanup;
    }
    dst_open = 1;

    mz_uint nfiles = mz_zip_reader_get_num_files(&src);
    int ok = 1;
    for (mz_uint f = 0; f < nfiles; f++)
    {
        mz_zip_archive_file_stat st;
        if (!mz_zip_reader_file_stat(&src, f, &st)) { ok = 0; break; }
        if (strcmp(st.m_filename, "word/document.xml") == 0)
        {
            if (!mz_zip_writer_add_mem(&dst, "word/document.xml", new_doc_xml, new_doc_len, MZ_DEFAULT_COMPRESSION))
            { ok = 0; break; }
        }
        else
        {
            if (!mz_zip_writer_add_from_zip_reader(&dst, &src, f))
            { ok = 0; break; }
        }
    }
    free(new_doc_xml);

    if (ok && mz_zip_writer_finalize_heap_archive(&dst, &zip_buf, &zip_size))
    {
        int pw = LAY->page_w > 0 ? LAY->page_w : 800;
        para_doc = ld_open_memory(zip_buf, zip_size, &g_cb, pw, view_h > 0 ? view_h : 600);
        if (para_doc)
        {
            ld_set_visual_padding(para_doc, LAYOUT_VISUAL_PADDING_X, LAYOUT_PREVIEW_MARGIN_Y);
            ld_render(para_doc, document_content_width());
        }
    }

cleanup:
    if (zip_buf) mz_free(zip_buf);
    if (dst_open) mz_zip_writer_end(&dst);
    if (orig_doc_xml) mz_free(orig_doc_xml);
    if (src_open) mz_zip_reader_end(&src);
    if (para_xml) ld_free_string(para_xml);
    return para_doc;
}

/* Y (coord. schermo, top della WINDOW) che allinea il top del paragrafo
 * disegnato nella modale a quello del paragrafo nella finestra principale.
 *
 * BUG originario (shift di pochi px verso l'alto all'apertura): la formula
 * usava rc_page.top della main e assumeva il paragrafo isolato a y=0 nella
 * modale. Entrambe le assunzioni sono false:
 *  - la main disegna con ld_draw(..., rc_content.left, rc_content.top):
 *    content.top = page.top + page_margin_y, con
 *    page_margin_y = (int)(LAYOUT_VISUAL_MARGIN_Y * (zoom_layout*0.2))
 *    = (int)(6*0.2) = 1 px logico. Usare page.top poneva la modale
 *    1*zoom px troppo in alto.
 *  - nella modale il paragrafo isolato sta a content.top(preview) +
 *    box.y (placement litehtml), non necessariamente a 0: padding-top del
 *    body residuo / space_before ereditato dagli stili possono spostarlo.
 * Qui si misura il top reale in entrambe le viste e se ne annulla la
 * differenza, invece di indovinarla. Vale sia all'apertura sia in
 * preview_sync_scroll_pos() (stessa formula, prima duplicata e altrettanto
 * sbagliata). para_top_preview e' misurato con scroll modale = 0. */
static int preview_anchor_window_y(int main_client_top_screen)
{
    RECT rc_content;
    double zoom = g_zoom > 0.0f ? (double)g_zoom : 1.0;
    double delta_scaled;
    int delta;

    layout_content_rect(g_doc_h, &rc_content);
    delta = (rc_content.top + g_preview.para_y_doc) - g_preview.para_top_preview;
    delta_scaled = (double)delta * zoom;
    return main_client_top_screen +
           (int)(delta_scaled >= 0.0 ? delta_scaled + 0.5 : delta_scaled - 0.5) -
           g_preview.nc_top;
}

/* Apre la finestra non modale di anteprima. Se para_index >= 0 ridisegna da
 * zero SOLO quel paragrafo in un documento isolato; altrimenti il documento
 * completo. Ritorna subito: la finestra resta aperta finche' l'utente non la
 * chiude o finche' handle_edit_applied() non la distrugge dopo l'Applica.
 * Il lock g_doc_state == DOC_STATE_EDITOR viene mantenuto per tutta la vita
 * della finestra e rilasciato da preview_teardown(). */
void show_document_preview(int para_index, int screen_y_click, int para_y_doc,
                           int click_dx, int click_dy)
{
    RECT rc_main;
    int  w, h, x, y;

    if (!g_doc || g_doc_state != DOC_STATE_IDLE || g_preview.hwnd)
        return;

    /* Il documento deve essere gia' layoutato: durante un render il worker
     * sta modificando il DOM e ld_draw non e' sicuro. */
    if (g_load_active || g_render_busy || !g_layout_complete)
    {
        DLOG("[PREVIEW] IGNORED: doc=%p load=%d busy=%d layout_complete=%d\n",
             g_doc, g_load_active, g_render_busy, g_layout_complete);
        return;
    }

    ensure_preview_class();

    ZeroMemory(&g_preview, sizeof(g_preview));
    g_preview.renderer = renderer_d2d_create(g_dwrite_factory, NULL, NULL);
    if (!g_preview.renderer)
    {
        MessageBoxA(g_hwnd,
                    "Impossibile creare il renderer Direct2D per l'anteprima.",
                    "d2dview - Anteprima", MB_OK | MB_ICONERROR);
        return;
    }

    GetClientRect(g_hwnd, &rc_main);
    h = rc_main.bottom - rc_main.top;
    if (h < 480) h = 480;
    if (h > 700) h = 700;

    /* Larghezza = solo lo spazio realmente necessario: larghezza della pagina
     * bianca al zoom corrente piu' un piccolo margine simmetrico ai due lati.
     * Il margine era calcolato per ospitare il pulsante Applica a sinistra;
     * con il bottone disattivato le fasce grigie sono ridotte a quasi zero.
     * Non ci si allarga fino alla finestra principale: la preview resta stretta. */
    {
        double zoom = g_zoom > 0.0f ? (double)g_zoom : 1.0;
        int page_px = (int)((double)(LAY->page_w > 0 ? LAY->page_w : 800) * zoom + 0.5);
        int side = PREVIEW_SIDE_PADDING;

        w = page_px + 2 * side;
        if (w < 420) w = 420;

        /* A zoom elevati la pagina puo' richiedere piu' del monitor: limita
         * all'area di lavoro per non far uscire la finestra dallo schermo. */
        {
            HMONITOR mon = MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST);
            MONITORINFO mi;
            mi.cbSize = sizeof(mi);
            if (mon && GetMonitorInfoW(mon, &mi))
            {
                int max_w = (mi.rcWork.right - mi.rcWork.left) - 40;
                if (max_w > 0 && w > max_w)
                    w = max_w;
            }
        }
    }

    /* Centra orizzontalmente sull'area CLIENT di g_hwnd (in coordinate
     * schermo), non sul WindowRect: g_hwnd ha bordi e scrollbar asimmetrici a
     * destra, altrimenti la pagina nella modale risulterebbe spostata a destra.
     * L'allineamento orizzontale rispetto alla pagina della finestra principale
     * lo garantisce preview_update_page_left(): la modale e' stretta quanto la
     * pagina (+2*PREVIEW_SIDE_PADDING), quindi con client centrato sull'area
     * client della main anche la pagina della modale lo e' (stesso centro). */
    GetClientRect(g_hwnd, &rc_main);
    MapWindowPoints(g_hwnd, HWND_DESKTOP, (POINT *)&rc_main, 2);
    x = rc_main.left + ((rc_main.right - rc_main.left) - w) / 2;
    if (x < 0) x = 0;

    /* Finestra WS_POPUP senza caption e senza bordo visibile: il client
     * coincide con l'intera finestra (inset NC = 0, vedi WM_NCCALCSIZE),
     * quindi nc_top = 0. WS_THICKFRAME resta solo per la gestione NC
     * standard di sizing-drag/scrollbar. */
    int nc_top = 0;

    /* La coordinata Y viene calcolata dopo la creazione di para_doc e della
     * sua cache layout, perché serve l'offset effettivo della prima riga di
     * testo (non un valore hardcoded) e le coordinate documento del paragrafo.
     * Qui si lascia y = 0; verrà ricalcolato poco prima di CreateWindowExW. */
    y = 0;

    g_preview.cw = w;
    g_preview.ch = h;
    
    g_preview.scroll = 0; /* setting of start scroll scroll in modal window*/      
      
    g_preview.page_w = LAY->page_w > 0 ? LAY->page_w : 800;
    g_preview.zoom = g_zoom > 0.0f ? g_zoom : 1.0f;
    g_preview.doc_h = g_doc_h;
    g_preview.para_index = para_index;
    g_preview.para_doc = (para_index >= 0) ? preview_build_para_doc(para_index, h) : NULL;
    if (g_preview.para_doc)
    {
        int ph = ld_height(g_preview.para_doc);
        if (ph > 0)
            g_preview.doc_h = ph;

        /* Cache layout dedicata al paragrafo isolato: serve a hit-test e
         * caret. Il para_doc vive sul thread UI, quindi l'estrazione qui e'
         * sicura come il ld_render fatto da preview_build_para_doc. */
        preview_extract_cache();
    }

    /* Adatta l'altezza della finestra all'altezza del paragrafo, scalata dallo
     * zoom: lo spazio verticale coincide con il rettangolo del paragrafo,
     * senza alcun margine inferiore residuo. +2*nc_top copre lo spessore
     * dei bordi NC (ora 0: nessun bordo visibile, vedi WM_NCCALCSIZE). */
    if (g_preview.para_doc)
    {
        int ph = ld_height(g_preview.para_doc);
        if (ph > 0)
        {
            double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
            /* Arrotonda al pixel piu' vicino (NON tronca): con la troncatura
             * int(ph*zoom) < ph*zoom, quindi il FillRect di sfondo in WM_PAINT
             * (che va a (int)(ch/zoom)+2 in coordinate logiche) non raggiunge
             * l'ultimo pixel-screen del client e la riga bassa resta "uncleared"
             * nel buffer D2D -> EndDraw riversa uno striscio grigio scuro sul
             * bordo inferiore della modale (l'"ombra" residua). Con
             * round-to-nearest la pagina copre esattamente il client e
             * l'area non coperta e' nulla. */
            int client_h = (int)((double)ph * zoom + 0.5);

            if (client_h < 1)
                client_h = 1;
            h = client_h + 2 * nc_top;
            g_preview.ch = client_h;
            if (y < 0) y = 0;  /* title bar sempre visibile */
        }
    }

    g_preview.para_y_doc = para_y_doc;
    g_preview.nc_top     = nc_top;

    /* Top reale del paragrafo isolato nelle coordinate logiche del client
     * modale: stessi parametri di DocView del WM_PAINT (top_gap=0,
     * margin_y=0, zoom=1, scroll=0) piu' il box.y effettivo di litehtml. */
    g_preview.para_top_preview = 0;
    /* Box del paragrafo isolato, riusato a fine funzione per convertire
     * click_dx/dy (offset del click di apertura dentro il box) nel punto
     * client della modale dove piazzare subito il caret. */
    int para_bx = 0, para_by = 0, para_box_ok = 0;
    if (g_preview.para_doc)
    {
        int bx = 0, by = 0, bw = 0, bh = 0;
        if (ld_paragraph_box(g_preview.para_doc, 0, &bx, &by, &bw, &bh))
        {
            DocView view;
            RECT page, shadow, content, clip;
            view.cw = g_preview.cw;
            view.ch = g_preview.ch;
            view.scroll = g_preview.scroll;
            view.scroll_x = 0;
            view.page_w = g_preview.page_w;
            view.page_left_doc = g_preview.page_left_doc;
            view.zoom = 1.0;
            view.top_gap = 0;
            view.margin_y = 0;
            view.bottom_gap = 0;
            layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow,
                                    &content, &clip);
            g_preview.para_top_preview = content.top + by;
            para_bx = bx;
            para_by = by;
            para_box_ok = 1;
        }
    }

    /* Posiziona la modale con il TESTO del paragrafo allineato a quello
     * della finestra principale (vedi preview_anchor_window_y). */
    if (para_y_doc >= 0 && para_index >= 0)
    {
        y = preview_anchor_window_y(rc_main.top);
    }
    else
    {
        /* Fallback: centra sul click (coordinate client -> screen) */
        POINT pt = { 0, screen_y_click };
        ClientToScreen(g_hwnd, &pt);
        y = pt.y - h / 2;
    }

    if (y < 0) y = 0;  /* title bar sempre visibile */

    /* Buffer di lavoro del caret della modale: il testo originale viene letto
     * da g_doc (non da para_doc) cosi' l'Applica potra' scrivere esattamente
     * lo stesso paragrafo. */
    if (para_index >= 0 && g_doc)
    {
        g_preview.original_text = ld_paragraph_get_text(g_doc, para_index);
        if (g_preview.original_text)
            g_preview.edit_text = _strdup(g_preview.original_text);
    }

    /* Per l'anteprima del solo paragrafo lo scroll resta a 0. Il para_doc
     * viene disegnato dal ramo standard di document_draw_view_para
     * (draw_para = 0, nessuna traslazione verticale): hit-test e caret usano
     * esattamente gli stessi rettangoli/coordinate del disegno. */

    preview_update_page_left();

    /* Punto client della modale corrispondente al click che l'ha aperta:
     * content del paint (page_left_doc ora aggiornato) + box del para_doc
     * + offset del click dentro il box, scalato per lo zoom come fa il
     * renderer. Verra' usato dopo ShowWindow per attivare il caret. */
    int opening_caret_x = 0, opening_caret_y = 0, opening_caret_ok = 0;
    if (g_preview.para_doc && para_box_ok)
    {
        DocView view;
        RECT page, shadow, content, clip;
        double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
        double lx, ly;
        view.cw = g_preview.cw;
        view.ch = g_preview.ch;
        view.scroll = g_preview.scroll;
        view.scroll_x = 0;
        view.page_w = g_preview.page_w;
        view.page_left_doc = g_preview.page_left_doc;
        view.zoom = 1.0;
        view.top_gap = 0;
        view.margin_y = 0;
        view.bottom_gap = 0;
        layout_view_paint_rects(&view, g_preview.doc_h, &page, &shadow,
                                &content, &clip);
        lx = (double)(content.left + para_bx + click_dx) * zoom;
        ly = (double)(content.top + para_by + click_dy) * zoom;
        opening_caret_x = (int)(lx >= 0.0 ? lx + 0.5 : lx - 0.5);
        opening_caret_y = (int)(ly >= 0.0 ? ly + 0.5 : ly - 0.5);
        opening_caret_ok = 1;
    }

    g_doc_state = DOC_STATE_EDITOR;

    g_preview.hwnd = CreateWindowExW(0, PREVIEW_CLASS_NAME,
                                     L"Documento - anteprima",
                                     WS_POPUP | WS_THICKFRAME |
                                         WS_VSCROLL | WS_CLIPCHILDREN,
                                     x, y, w, h, g_hwnd, NULL,
                                     GetModuleHandle(NULL), NULL);
    if (!g_preview.hwnd)
    {
        if (g_preview.renderer)
        {
            g_preview.renderer->vtbl->Destroy(g_preview.renderer);
            g_preview.renderer = NULL;
        }
        if (g_preview.para_doc)
        {
            ld_destroy(g_preview.para_doc);
            g_preview.para_doc = NULL;
        }
        preview_free_text();
        g_preview.hwnd = NULL;
        g_doc_state = DOC_STATE_IDLE;
        return;
    }

    /* Modeless: nessun ciclo messaggi annidato e nessuna EnableWindow(FALSE).
     * La finestra principale resta attiva; il lock DOC_STATE_EDITOR impedisce
     * le operazioni concorrenti su g_doc. La pulizia avviene in WM_DESTROY. */
    ShowWindow(g_preview.hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(g_preview.hwnd);
    SetFocus(g_preview.hwnd);

    /* Il click che ha aperto la modale vale anche come click interno:
     * stessa funzione del WM_LBUTTONDOWN della modale, stesso punto.
     * Se sul punto non c'e' un run (paragrafo vuoto) non succede nulla,
     * come per un click interno equivalente. Cache ed edit_text sono
     * gia' pronti (estratti prima della creazione della finestra). */
    if (opening_caret_ok)
        preview_caret_hit_test(opening_caret_x, opening_caret_y);
}

/* Mantiene la finestra di anteprima/edit ancorata al paragrafo quando
 * la finestra principale viene scrollata. */
void preview_sync_scroll_pos(void)
{
    if (!g_preview.hwnd || !IsWindow(g_preview.hwnd))
        return;
    if (g_preview.para_y_doc < 0 || g_preview.para_index < 0)
        return;

    RECT rc_main;
    GetClientRect(g_hwnd, &rc_main);
    MapWindowPoints(g_hwnd, HWND_DESKTOP, (POINT *)&rc_main, 2);

    /* Stessa formula (e stessa correzione) dell'apertura: content.top
     * main meno il top reale del paragrafo nella modale. */
    int new_y = preview_anchor_window_y(rc_main.top);

    RECT rc_prev;
    GetWindowRect(g_preview.hwnd, &rc_prev);

    SetWindowPos(g_preview.hwnd, NULL, rc_prev.left, new_y, 0, 0,
                 SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_NOSENDCHANGING);
}
