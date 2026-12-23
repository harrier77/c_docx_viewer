/*
 * viewer_render.c - richieste di render, caricamento e stato di paginazione.
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 */

/* Fase 2b: snapshot geometrico del blocco modificato, preso PRIMA di
 * invalidare la cache. La cache viene liberata/ricostruita dal worker, ma
 * y/h sono interi: bastano a calcolare il dirty rect dopo il render.
 * -1 = nessuno snapshot valido (ricadere sull'invalidazione completa). */
static int  g_relayout_dirty_para = -1;
static int  g_relayout_old_y;
static int  g_relayout_old_h;
/* Altezza di FLUSSO del blocco (content_h): il box del paragrafo senza
 * l'espansione ai run fatta da cache_on_text_run per l'hit-test. p->h puo'
 * differire di 1-3 px: il confronto con ld_paragraph_box va fatto su questa. */
static int  g_relayout_old_flow_h;
static int  g_relayout_old_next_y;
static int  g_relayout_old_doc_h;
static int  g_relayout_old_scroll;
static void *g_relayout_old_doc;
static unsigned g_relayout_old_gen;

static void relayout_forget_old_geometry(void)
{
    g_relayout_dirty_para = -1;
    g_relayout_old_doc = NULL;
}

/* Chiamata da handle_edit_applied() prima di layout_cache_invalidate(). */
static void relayout_capture_old_geometry(int para_index)
{
    LayoutParagraph *p;

    relayout_forget_old_geometry();
    if (!g_layout_cache || !g_layout_cache->valid || para_index < 0)
        return;
    p = layout_cache_find_block(g_layout_cache, para_index);
    if (!p)
        return;

    g_relayout_dirty_para = para_index;
    g_relayout_old_y = p->y;
    g_relayout_old_h = p->h;
    g_relayout_old_flow_h = p->content_h;
    /* Confine di flusso dopo il blocco: il prossimo blocco, o la fine
     * documento. Serve a capire se qualcosa DOPO si e' spostato anche
     * quando p->h non cambia (margini collassati, page-break). */
    {
        LayoutParagraph *next = layout_cache_block_at(g_layout_cache, p->order + 1);
        g_relayout_old_next_y = next ? next->y : g_doc_h;
    }
    g_relayout_old_doc_h = g_doc_h;
    g_relayout_old_scroll = LAY->scroll;
    g_relayout_old_doc = g_doc;
    g_relayout_old_gen = g_load_gen;
    RLOG("[REL_DIRTY] snapshot para=%d y=%d h=%d flow_h=%d next_y=%d doc_h=%d scroll=%d\n",
            para_index, p->y, p->h, p->content_h, g_relayout_old_next_y, g_doc_h, LAY->scroll);
}

/* Invalidazione mirata dopo il render di un paragrafo modificato.
 * Fallback obbligatorio a tutta la finestra quando lo snapshot non e' piu'
 * coerente (documento ricaricato, scroll corretto, cache non valida). */
static void invalidate_after_relayout(int used_w)
{
    LayoutParagraph *p;
    RECT content, rc, rc_doc, rc_client;
    int delta, flow_delta, new_next_y, top, bottom, old_bottom, new_bottom;
    double z;

    if (g_relayout_dirty_para < 0 || !g_layout_cache ||
        !g_layout_cache->valid || g_relayout_old_doc != g_doc ||
        g_relayout_old_gen != g_load_gen ||
        LAY->scroll != g_relayout_old_scroll ||
        used_w != g_layout_cache->layout_width ||
        g_paint_blanked)
        goto full;

    p = layout_cache_find_block(g_layout_cache, g_relayout_dirty_para);
    if (!p)
        goto full;

    /* Diagnostica: la cache puo' contenere piu' nodi con lo stesso id
     * (on_paragraph_start ripetuto quando i run si alternano tra
     * paragrafi). Stampa tutti i candidati con il loro ordine. */
    if (g_layout_cache->blocks)
    {
        int i;
        for (i = 0; i < g_layout_cache->block_count; i++)
        {
            LayoutParagraph *bp = g_layout_cache->blocks[i];
            if (bp && bp->id == g_relayout_dirty_para)
                RLOG("[REL_BLOCK] para=%d slot=%d order=%d y=%d h=%d flow_h=%d runs=%d\n",
                        bp->id, i, bp->order, bp->y, bp->h, bp->content_h, bp->run_count);
        }
    }

    /* delta != 0 oppure qualcosa dopo si e' spostato (flow_delta) oppure
     * e' cambiata l'altezza documento: l'area sporca arriva a fine
     * documento (il client la limita poi al viewport). Altrimenti basta
     * l'unione del box vecchio e nuovo. */
    delta = p->h - g_relayout_old_h;
    {
        LayoutParagraph *next = layout_cache_block_at(g_layout_cache, p->order + 1);
        new_next_y = next ? next->y : g_doc_h;
    }
    flow_delta = new_next_y - g_relayout_old_next_y;
    top = g_relayout_old_y < p->y ? g_relayout_old_y : p->y;
    if (delta != 0 || flow_delta != 0 || g_doc_h != g_relayout_old_doc_h)
    {
        bottom = g_doc_h;
    }
    else
    {
        old_bottom = g_relayout_old_y + g_relayout_old_h;
        new_bottom = p->y + p->h;
        bottom = old_bottom > new_bottom ? old_bottom : new_bottom;
    }
    if (bottom <= top)
        bottom = top + 1;

    layout_content_rect(g_doc_h, &content);
    z = g_zoom > 0.0f ? (double)g_zoom : 1.0;
    /* Orizzontale conservativo: l'intera larghezza client. La modifica puo'
     * cambiare il wrapping e la posizione orizzontale dei run; il dirty
     * verticale e' comunque limitato al blocco (o a tutto cio' che segue). */
    rc.left = 0;
    rc.right = LAY->cw;
    rc.top = (LONG)((content.top + top) * z);
    rc.bottom = (LONG)((content.top + bottom) * z) + 1;

    rc_client.left = 0;
    rc_client.top = TOOLBAR_HEIGHT;
    rc_client.right = LAY->cw;
    rc_client.bottom = LAY->ch;
    rc_doc = rc;
    if (IntersectRect(&rc, &rc_doc, &rc_client) && !IsRectEmpty(&rc))
    {
        RLOG("[REL_DIRTY] para=%d old=(%d,%d) new=(%d,%d) delta=%d flow=%d invalidate=(%ld,%ld,%ld,%ld)\n",
                g_relayout_dirty_para, g_relayout_old_y, g_relayout_old_h,
                p->y, p->h, delta, flow_delta, rc.left, rc.top, rc.right, rc.bottom);
        InvalidateRect(g_hwnd, &rc, FALSE);
    }
    else
    {
        RLOG("[REL_DIRTY] para=%d fuori viewport, nessuna invalidazione\n",
                g_relayout_dirty_para);
    }
    relayout_forget_old_geometry();
    return;

full:
    RLOG("[REL_DIRTY] fallback invalidazione completa (para=%d cache=%p valid=%d gen=%u/%u scroll=%d/%d w=%d/%d blanked=%d)\n",
            g_relayout_dirty_para, (void *)g_layout_cache,
            g_layout_cache ? g_layout_cache->valid : 0,
            g_relayout_old_gen, g_load_gen, g_relayout_old_scroll, LAY->scroll,
            used_w, g_layout_cache ? g_layout_cache->layout_width : -1,
            g_paint_blanked);
    relayout_forget_old_geometry();
    g_paint_blanked = 0;
    InvalidateRect(g_hwnd, NULL, FALSE);
}

/* Richiesta di render generica.  job_kind distingue il render completo
 * (JOB_RENDER) da quello successivo a un edit (JOB_RELAYOUT_PARAGRAPH):
 * in FASE 1 entrambi eseguono ld_render(), ma il secondo porta para_index
 * fino al worker come base per il rilayout locale delle fasi successive. */
static void request_render_ex(int w, JobKind job_kind, int para_index)
{
    Job *j;

    if (!g_doc || g_load_active)
        return;

    DLOG("[RENDER_REQ] kind=%d para=%d w=%d g_render_busy=%d zoom=%.2f\n",
            job_kind, para_index, w, g_render_busy, g_zoom);

    LOG_RENDER("request_render called");
    log_msg("[RENDER] request_render: w=%d g_render_busy=%d para=%d\n",
            w, g_render_busy, para_index);

    /* Invalida layout cache se la larghezza di layout cambia (resize) */
    if (g_layout_cache && g_layout_cache->layout_width != w) {
        layout_cache_invalidate(g_layout_cache);
    }

    if (!g_worker_started)
    {
        /* Fallback sincrono */
        ld_render(g_doc, w);
        g_doc_content_w = w;
        g_doc_h = document_height(g_doc);
        layout_update_scrollbars(g_hwnd, g_doc_h);
        InvalidateRect(g_hwnd, NULL, FALSE);
        /* Popola layout cache (Fase 3) */
        if (g_layout_cache == NULL) {
            g_layout_cache = layout_cache_create();
        }
        if (g_layout_cache) {
            layout_cache_set_layout_params(g_layout_cache,
                layout_content_width(),
                LAY->page_w - 2 * LAYOUT_VISUAL_PADDING_X,
                LAYOUT_VISUAL_PADDING_X,
                LAYOUT_VISUAL_MARGIN_Y);
            ld_set_layout_cache_callbacks(g_doc, &g_cache_ops, g_layout_cache);
            ld_extract_layout(g_doc);
            g_layout_cache->valid = 1;
            layout_cache_dump_stats(g_layout_cache);
        }
        return;
    }

    if (g_render_busy)
    {
        if (job_kind == JOB_RELAYOUT_PARAGRAPH)
        {
            /* Coalescing: l'ultimo paragrafo modificato vince. Lo
             * snapshot geometrico non e' piu' affidabile (la cache verra'
             * ricostruita dal job in corso): si invalidera' tutto. */
            LOG_RENDER("render busy, queuing pending paragraph");
            g_render_pending_para = para_index;
            relayout_forget_old_geometry();
        }
        else
        {
            LOG_RENDER("render busy, queuing pending width");
            g_render_pending_width = w;
            /* Un render completo copre anche l'edit gia' applicato. */
            g_render_pending_para = -1;
            relayout_forget_old_geometry();
        }
        return;
    }

    j = alloc_job(job_kind);
    if (!j)
        return;
    j->doc = g_doc;
    j->content_w = w;
    j->para_index = para_index;
    /* Fase 3: altezza del blocco prima dell'edit, per confrontare la misura
     * locale con il risultato del render completo. 0 = snapshot non valido. */
    j->old_h = (job_kind == JOB_RELAYOUT_PARAGRAPH && g_relayout_dirty_para == para_index)
                   ? g_relayout_old_flow_h
                   : 0;
    g_render_busy = 1;
    g_render_doc = g_doc;
    g_render_used_w = w;
    g_render_pending_width = -1;
    dbg_log("[TABLE] request_render content_w=%d para=%d\n", w, para_index);
    enqueue_job(j);
    LOG_RENDER("render job enqueued");
}

/* Prototipo: la definizione segue subito dopo (deve precedere l'uso qui in
 * viewer_relayout_all). */
static void request_render(int w);

/* Entry point pubblico per richiedere un re-render completo (es. dopo aver
 * cambiato il padding orizzontale di layout a runtime). Chiamare solo dal
 * thread UI. Ignorato se non c' un documento caricato o se  in corso un
 * caricamento: nel secondo caso la larghezza  gi congelata in
 * g_load_content_w e verr applicata a caricamento completato. */
void viewer_relayout_all(void)
{
    if (!g_doc || g_load_active)
        return;
    request_render(layout_content_width());
}

static void request_render(int w)
{
    request_render_ex(w, JOB_RENDER, -1);
}

/* FASE 1: dopo un edit si passa dal job dedicato.  Il comportamento e'
 * ancora identico a request_render(); cambia solo il tipo di job. */
static void request_paragraph_relayout(int para_index)
{
    request_render_ex(layout_content_width(), JOB_RELAYOUT_PARAGRAPH, para_index);
}

/* FASE 5/6: Renderizza un range di pagine (es. pagina 0, o 1-2 per lookahead).
 * Se il range  gi coperto, non tocca il worker e non alza g_render_busy:
 * cos lo scroll su pagine gi layoutate non produce pagina bianca. */
static void request_render_range(int first_page, int last_page)
{
    Job *j;

    if (!g_doc || g_load_active)
        return;

    if (first_page < 0)
        first_page = 0;
    if (last_page < first_page)
        last_page = first_page;

    LOG_RENDER("request_render_range called");
    log_msg("[RENDER] request_render_range: first=%d last=%d g_last_rendered_page=%d g_render_busy=%d g_layout_complete=%d\n",
            first_page, last_page, g_last_rendered_page, g_render_busy, g_layout_complete);

    /* Gi layoutato fino a last_page: niente job, niente busy. */
    if (g_last_rendered_page >= 0 && last_page <= g_last_rendered_page)
    {
        LOG_RENDER("range already rendered, skipping");
        return;
    }

    if (!g_worker_started)
    {
        /* Fallback sincrono */
        ld_render_range(g_doc, first_page, LAY->ch, layout_content_width());
        {
            int page_count = ld_get_page_count(g_doc);
            if (page_count > 0)
                g_last_rendered_page = page_count - 1;
            else if (last_page > g_last_rendered_page)
                g_last_rendered_page = last_page;
        }
        g_doc_h = document_height(g_doc);
        layout_update_scrollbars(g_hwnd, g_doc_h);
        InvalidateRect(g_hwnd, NULL, FALSE);
        /* Popola layout cache (Fase 3) */
        if (g_layout_cache == NULL) {
            g_layout_cache = layout_cache_create();
        }
        if (g_layout_cache) {
            layout_cache_set_layout_params(g_layout_cache,
                layout_content_width(),
                LAY->page_w - 2 * LAYOUT_VISUAL_PADDING_X,
                LAYOUT_VISUAL_PADDING_X,
                LAYOUT_VISUAL_MARGIN_Y);
            ld_set_layout_cache_callbacks(g_doc, &g_cache_ops, g_layout_cache);
            ld_extract_layout(g_doc);
            g_layout_cache->valid = 1;
            layout_cache_dump_stats(g_layout_cache);
        }
        return;
    }

    if (g_render_busy)
    {
        /* Accoda range pending separato da width pending */
        if (g_render_pending_first_page < 0 || last_page > g_render_pending_last_page)
        {
            g_render_pending_first_page = first_page;
            g_render_pending_last_page = last_page;
        }
        LOG_RENDER("render busy, queued pending range");
        return;
    }

    j = alloc_job(JOB_RENDER_RANGE);
    if (!j)
        return;
    j->doc = g_doc;
    j->content_w = layout_content_width();
    j->viewport_h = LAY->ch;
    j->first_page = first_page;
    j->last_page = last_page;
    g_render_busy = 1;
    g_render_doc = g_doc;
    g_render_used_w = last_page; /* reused as last_page for range jobs */
    g_render_pending_first_page = first_page;
    g_render_pending_last_page = last_page;
    enqueue_job(j);
    LOG_RENDER("JOB_RENDER_RANGE enqueued");
}

static void apply_loaded_doc(unsigned id, void *doc)
{
    if (g_shutdown)
    {
        if (doc)
            dispose_doc(doc);
        return;
    }

    LOG_RENDER("apply_loaded_doc called");
    log_msg("[RENDER] apply_loaded_doc: id=%u g_load_gen=%u doc=%p\n", id, g_load_gen, doc);

    /* Un nuovo documento rende invalido il caret del precedente. */
    caret_close();

    /* Risultato di una richiesta superata: va distrutto sul worker. */
    if (id != g_load_gen)
    {
        if (doc)
            dispose_doc(doc);
        return;
    }

    g_load_active = 0;

    if (doc)
    {
        if (g_doc)
            dispose_doc(g_doc);
        g_doc = doc;

        /* CRITICAL: page width comes from the document format (w:pgSz via
         * ld_page_width: A4=794, Letter=816 px @96dpi), not from a fixed cap.
         * A fixed ceiling cannot distinguish A4 from Letter and either
         * stretches A4 or shrinks Letter. This must run right after g_doc is
         * assigned and before justification width / request_render, so the
         * first layout already uses the document's own page width. */
        layout_set_page_width(ld_page_width(g_doc));
        g_doc_content_w = layout_content_width();

        /* Invalida layout cache per nuovo documento */
        if (g_layout_cache) {
            layout_cache_invalidate(g_layout_cache);
        }

        /* Set visual padding so layout box is centered inside visual box */
        ld_set_visual_padding(g_doc, LAYOUT_VISUAL_PADDING_X, LAYOUT_VISUAL_MARGIN_Y);
        /* Allinea justification_width a layout_content_width() cosi' il testo
         * giustificato non sborda oltre la larghezza effettiva di layout. */
        int justification_w = layout_content_width();
        if (justification_w > 0)
            ld_set_justification_width(g_doc, justification_w);

        lstrcpynA(g_path, g_load_path, sizeof(g_path));
        {
            const char *p = strrchr(g_load_path, '\\');
            if (!p)
                p = strrchr(g_load_path, '/');
            sprintf(g_title, "d2dview - %s", p ? p + 1 : g_load_path);
        }
        SetWindowTextA(g_hwnd, g_title);
        LAY->scroll = 0;
        LAY->scroll_x = 0;
        LAY->pan_rem_x = 0.0;
        LAY->pan_rem_y = 0.0;

        /* Stima altezza documento SENZA chiamare ld_get_page_height/count
         * (possono triggerare full render sul thread UI - vedi D7). */
        g_doc_h = 2000; /* fallback iniziale, sar aggiornato dopo render */
        g_page_h_est = 1000;
        g_first_rendered_page = -1;
        g_last_rendered_page = -1;
        g_layout_complete = 0;

        /* Lancia UN SOLO job di layout completo in background */
        g_render_pending_width = -1;
        g_render_pending_first_page = -1;
        g_render_pending_last_page = -1;
        request_render(layout_content_width());

        layout_update_scrollbars(g_hwnd, g_doc_h);
        InvalidateRect(g_hwnd, NULL, TRUE);
    }
    else
    {
        sprintf(g_title, "d2dview - [Errore apertura file]");
        SetWindowTextA(g_hwnd, g_title);
        if (g_doc && layout_content_width() != g_doc_content_w)
            request_render(layout_content_width());
        layout_update_scrollbars(g_hwnd, g_doc_h);
        InvalidateRect(g_hwnd, NULL, TRUE);
    }
}

/* Coda comune di un render (completo o locale): smaltisce i lavori in
 * attesa, aggiorna le scrollbar e invalida l'area sporca. Estratta da
 * on_render_done per essere riusata dal rilayout locale (Fase 4b). */
static void finish_render_tail(int used_w)
{
    /* Pending width (resize) ha priorita' su pending range/paragraph */
    if (!g_load_active && g_render_pending_width >= 0 && g_render_pending_width != used_w)
    {
        int w = g_render_pending_width;
        g_render_pending_width = -1;
        g_render_pending_para = -1;
        relayout_forget_old_geometry();
        request_render(w);
        /* Non processare pending range se c'era pending width */
        g_render_pending_first_page = -1;
        g_render_pending_last_page = -1;
        layout_update_scrollbars(g_hwnd, g_doc_h);
        InvalidateRect(g_hwnd, NULL, FALSE);
        return;
    }

    /* Pending range (scroll) */
    if (!g_load_active && g_render_pending_first_page >= 0)
    {
        int first = g_render_pending_first_page;
        int last = g_render_pending_last_page;
        g_render_pending_first_page = -1;
        g_render_pending_last_page = -1;
        relayout_forget_old_geometry();
        request_render_range(first, last);
        return;
    }

    /* Pending paragraph relayout (edit arrivato mentre un render era in
     * corso): coalescato all'ultimo paragrafo. Lo snapshot non e' piu'
     * valido, quindi il prossimo done invalidera' tutta la finestra. */
    if (!g_load_active && g_render_pending_para >= 0)
    {
        int para = g_render_pending_para;
        g_render_pending_para = -1;
        request_paragraph_relayout(para);
        return;
    }

    g_render_pending_width = -1;
    g_render_pending_para = -1;
    g_render_pending_first_page = -1;
    g_render_pending_last_page = -1;
    g_render_used_w = -1;
    layout_update_scrollbars(g_hwnd, g_doc_h);
    invalidate_after_relayout(used_w);
}

static void on_render_done(void *doc, int used_w)
{
    if (g_shutdown)
        return;

    DLOG("[RENDER_DONE] used_w=%d g_render_busy=%d zoom=%.2f\n", used_w, g_render_busy, g_zoom);

    LOG_RENDER("on_render_done called");
    log_msg("[RENDER] on_render_done: used_w=%d g_render_busy=%d g_render_pending_width=%d g_render_pending_para=%d g_render_pending_first=%d g_render_pending_last=%d\n",
            used_w, g_render_busy, g_render_pending_width, g_render_pending_para, g_render_pending_first_page, g_render_pending_last_page);

    g_render_busy = 0;
    g_render_doc = NULL;

    if (doc != g_doc)
    {
        relayout_forget_old_geometry();
        return;
    }

    g_doc_content_w = used_w;
    g_doc_h = document_height(doc);

    /* ld_render_range oggi, al primo richiamo, fa full layout di tutto il
     * documento. Quindi dopo il primo RENDER_DONE possiamo considerare
     * TUTTE le pagine gi layoutate: niente altri job a ogni salto. */
    {
        int page_count = ld_get_page_count(g_doc);
        if (page_count > 0)
            g_last_rendered_page = page_count - 1;
        else if (g_render_pending_last_page >= 0 && g_render_pending_last_page > g_last_rendered_page)
            g_last_rendered_page = g_render_pending_last_page;

        if (g_first_rendered_page < 0)
            g_first_rendered_page = 0;

        /* Aggiorna stima altezza pagina con valore REALE dopo full layout */
        int page_h = ld_get_page_height(g_doc, 0);
        if (page_h > 0)
            g_page_h_est = page_h;
        log_msg("[RENDER] on_render_done: page_count=%d g_last_rendered_page=%d g_page_h_est=%d\n",
                page_count, g_last_rendered_page, g_page_h_est);
    }

    /* Layout completo dopo il primo full render */
    g_layout_complete = 1;
    LOG_RENDER("layout complete flag set");
    DLOG("[RENDER_DONE] g_layout_complete=1, creating/checking layout cache\n");

    /* La cache e' gia' stata popolata dal worker (worker_extract_layout in
     * viewer_jobs.c): qui sul thread UI si fa solo il ri-ancora del caret.
     * Estrarre qui correva con il job successivo del worker (crash). */
    if (g_layout_cache) {
        layout_cache_dump_stats(g_layout_cache);
        DLOG("[RENDER_DONE] layout cache ready (extracted by worker)\n");
        /* Dopo un commit il caret e' stato nascosto (reanchor=1): qui la
         * cache e' di nuovo valida e si pu ricalcolare la posizione. */
        caret_reanchor_after_render();
    } else {
        DLOG("[RENDER_DONE] ERROR: g_layout_cache is NULL!\n");
    }

    finish_render_tail(used_w);
}

static void start_async_load(const char *path)
{
    Job *j;
    int cw;

    init_callbacks();
    cw = layout_content_width();

    lstrcpynA(g_load_path, path, sizeof(g_load_path));
    g_load_gen++;
    g_load_active = 1;
    g_load_content_w = cw;
    g_render_pending_width = -1;
    g_render_pending_para = -1;
    g_render_pending_first_page = -1;
    g_render_pending_last_page = -1;
    g_paint_blanked = 0;

    /* UI mostra subito lo stato */
    SetWindowTextA(g_hwnd, "d2dview - Caricamento...");

    if (!g_worker_started)
    {
        /* Fallback sincrono: il worker non  disponibile. */
        void *doc = ld_open_file(path, &g_cb, LAY->page_w, LAY->ch > 0 ? LAY->ch : 600);
        /* D1: NON chiamare ld_render qui - apply_loaded_doc lancer request_render */
        g_load_active = 0;
        apply_loaded_doc(g_load_gen, doc);
        return;
    }

    j = alloc_job(JOB_LOAD);
    if (!j)
    {
        g_load_active = 0;
        MessageBoxA(g_hwnd, "Memoria insufficiente", "Errore", MB_OK | MB_ICONERROR);
        return;
    }
    j->id = g_load_gen;
    lstrcpynA(j->path, path, sizeof(j->path));
    j->content_w = cw;
    j->viewport_w = LAY->page_w;
    j->viewport_h = LAY->ch > 0 ? LAY->ch : 600;
    enqueue_job(j);
}

static void load_docx_file(const char *path)
{
    if (!path || !path[0]) return;
    start_async_load(path);
}

/* Log XML block for debugging */
void log_xml_block(const char *tag, int index, const char *xml)
{
    if (!xml) return;
    DLOG("[XML][%s] idx=%d:\n%s\n", tag, index, xml);
}

/* Riprende render in sospeso dopo editor/hit-test */
void resume_pending_render(void)
{
    if (g_render_pending_width >= 0 && g_render_pending_width != g_doc_content_w)
    {
        int w = g_render_pending_width;
        g_render_pending_width = -1;
        g_render_pending_para = -1;
        request_render(w);
    }
    else if (g_render_pending_para >= 0)
    {
        int para = g_render_pending_para;
        g_render_pending_para = -1;
        request_paragraph_relayout(para);
    }
    else if (g_render_pending_first_page >= 0)
    {
        int first = g_render_pending_first_page;
        int last = g_render_pending_last_page;
        g_render_pending_first_page = -1;
        g_render_pending_last_page = -1;
        request_render_range(first, last);
    }
}

/* Accoda job per applicare modifica XML */
void request_paragraph_apply_xml(const char *xml)
{
    DLOG("[RENDER][APPLY_XML] START g_doc=%p g_edit_index=%d xml=%p len=%d g_worker_started=%d\n",
            g_doc, g_edit_index, xml, xml ? (int)strlen(xml) : 0, g_worker_started);
    if (!g_doc || !xml) {
        DLOG("[RENDER][APPLY_XML] IGNORED: g_doc=%p xml=%p\n", g_doc, xml);
        return;
    }
    if (!g_worker_started) {
        DLOG("[RENDER][APPLY_XML] IGNORED: worker not started\n");
        return;
    }

    Job *j = alloc_job(JOB_APPLY_EDIT);
    if (!j) {
        DLOG("[RENDER][APPLY_XML] alloc_job failed\n");
        return;
    }
    j->doc = g_doc;
    j->gen = g_load_gen;
    j->para_index = g_edit_index;
    j->xml_text = _strdup(xml);
    j->ooxml = 1;
    /* REGRESSION: DOC_STATE_APPLYING is released by handle_edit_applied() in
     * maind2dv.c on every outcome (success, error, stale). Any new early return
     * after this point must still let WM_APP_EDIT_APPLIED reach the UI thread,
     * otherwise double-click editing stays blocked forever. */
    g_doc_state = DOC_STATE_APPLYING;
    DLOG("[RENDER][APPLY_XML] enqueue JOB_APPLY_EDIT gen=%u para_index=%d\n", j->gen, j->para_index);
    enqueue_job(j);
}

/* Accoda job per applicare modifica testo semplice */
void request_paragraph_apply(const char *text)
{
    if (!g_doc || !text) return;
    if (!g_worker_started) return;

    Job *j = alloc_job(JOB_APPLY_EDIT);
    if (!j) return;
    j->doc = g_doc;
    j->gen = g_load_gen;
    j->para_index = g_edit_index;
    j->text = _strdup(text);
    j->ooxml = 0;
    /* REGRESSION: paired with handle_edit_applied() in maind2dv.c; see the
     * matching note in request_paragraph_apply_xml() above. */
    g_doc_state = DOC_STATE_APPLYING;
    enqueue_job(j);
}

/* Commit del caret inline: come request_paragraph_apply ma con indice
 * esplicito e marcato come caret, cos handle_edit_applied ri-ancora invece
 * di trattarlo come una modifica dell'editor OOXML. */
void request_caret_apply(int para_index, const char *text)
{
    if (!g_doc || !text) return;
    if (!g_worker_started) return;

    Job *j = alloc_job(JOB_APPLY_EDIT);
    if (!j) return;
    j->doc = g_doc;
    j->gen = g_load_gen;
    j->para_index = para_index;
    j->text = _strdup(text);
    j->ooxml = 0;
    j->caret = 1;
    g_doc_state = DOC_STATE_APPLYING;
    CLOG("[CARET] enqueue JOB_APPLY_EDIT para=%d gen=%u\n", para_index, j->gen);
    enqueue_job(j);
}

/* Commit del paragrafo modificato nella finestra modale di anteprima.
 * 'ooxml' e' il <w:p> aggiornato del buffer isolato (indice locale 0); il
 * worker lo applica a g_doc all'indice reale para_index preservando la
 * formattazione dei run. Il risultato torna via WM_APP_EDIT_APPLIED con
 * EditResult.preview = 1. */
int request_preview_apply(int para_index, const char *ooxml)
{
    Job *j;

    if (!g_doc || !ooxml || !g_worker_started || para_index < 0)
        return 0;

    j = alloc_job(JOB_APPLY_EDIT);
    if (!j)
        return 0;

    j->xml_text = _strdup(ooxml);
    if (!j->xml_text)
    {
        free(j);
        return 0;
    }
    j->doc = g_doc;
    j->gen = g_load_gen;
    j->para_index = para_index;
    j->ooxml = 1;
    j->preview = 1;
    g_doc_state = DOC_STATE_APPLYING;
    DLOG("[PREVIEW] enqueue JOB_APPLY_EDIT para=%d gen=%u xml=%d bytes\n",
         para_index, j->gen, (int)strlen(ooxml));
    enqueue_job(j);
    return 1;
}

/* Variante con flag 'is_preview': 1 = hit-test richiesto dal doppio click
 * SINISTRO (anteprima modale), 0 = dal doppio click DESTRO (editor OOXML).
 * doc_x, doc_y: coordinate in spazio pagina litedocx (layout a zoom 1.0),
 *               INCLUSO visual padding (18,6) come impostato via ld_set_visual_padding.
 * Imposta g_doc_state = DOC_STATE_HITTEST per bloccare ulteriori input.
 * Risultato arriva via WM_APP_HIT_RESULT -> handle_hit_result (apre la modale
 * se is_preview, altrimenti l'editor).
 * REGRESSION FIX: senza CS_DBLCLKS in window class + questa funzione, doppio click non funzionava. */
void request_hit_test_for_preview(int doc_x, int doc_y, int is_preview, int screen_y)
{
    DLOG("[HIT_REQ] request_hit_test doc=(%d,%d) preview=%d screen_y=%d g_doc=%p g_doc_state=%d g_worker_started=%d\n",
            doc_x, doc_y, is_preview, screen_y, g_doc, g_doc_state, g_worker_started);
    if (!g_doc || g_doc_state != DOC_STATE_IDLE) {
        DLOG("[HIT_REQ] IGNORED: g_doc=%p g_doc_state=%d\n", g_doc, g_doc_state);
        return;
    }
    if (!g_worker_started) {
        DLOG("[HIT_REQ] IGNORED: worker not started\n");
        return;
    }

    Job *j = alloc_job(JOB_HIT_TEST);
    if (!j) {
        DLOG("[HIT_REQ] alloc_job failed\n");
        return;
    }
    j->doc = g_doc;
    j->gen = g_load_gen;
    j->epoch = g_layout_epoch;
    j->doc_x = doc_x;
    j->doc_y = doc_y;
    j->is_preview = is_preview;
    j->screen_y = screen_y;
    g_doc_state = DOC_STATE_HITTEST;
    DLOG("[HIT_REQ] enqueue JOB_HIT_TEST gen=%u epoch=%d preview=%d\n", j->gen, j->epoch, is_preview);
    enqueue_job(j);
}

/* Hit-test per l'editor OOXML (doppio click DESTRO): delega a
 * request_hit_test_for_preview con is_preview=0. */
void request_hit_test(int doc_x, int doc_y)
{
    request_hit_test_for_preview(doc_x, doc_y, 0, 0);
}
