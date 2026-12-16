/*
 * viewer_jobs.c - coda job e worker thread.
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 */

static Job *alloc_job(JobKind kind)
{
    Job *j = (Job *)calloc(1, sizeof(Job));
    if (!j)
        return NULL;
    j->kind = kind;
    j->hwnd = g_hwnd;
    return j;
}

static void enqueue_job(Job *j)
{
    if (!j)
        return;
    EnterCriticalSection(&g_job_lock);
    j->next = NULL;
    if (g_job_tail)
        g_job_tail->next = j;
    else
        g_job_head = j;
    g_job_tail = j;
    LeaveCriticalSection(&g_job_lock);
    SetEvent(g_job_event);
}

static Job *dequeue_job(void)
{
    Job *j;
    EnterCriticalSection(&g_job_lock);
    j = g_job_head;
    if (j)
    {
        g_job_head = j->next;
        if (!g_job_head)
            g_job_tail = NULL;
    }
    LeaveCriticalSection(&g_job_lock);
    return j;
}

/* Estrazione della layout cache: DEVE girare sul worker. ld_extract_layout
 * attraversa il render tree e usa la font cache globale, entrambi di
 * proprieta' del worker; farlo dal thread UI (on_render_done) correva con
 * il job successivo e corrompeva la heap (crash in ld_paragraph_set_text).
 * Durante l'estrazione g_render_busy=1, quindi UI/paint non leggono la
 * cache; il flag valid viene settato qui e il ri-ancora del caret avviene
 * in on_render_done sul thread UI. */
static void worker_extract_layout(void *doc, int content_w)
{
    if (g_shutdown || !doc)
        return;
    if (!g_layout_cache)
        g_layout_cache = layout_cache_create();
    if (!g_layout_cache)
        return;
    layout_cache_invalidate(g_layout_cache);
    layout_cache_set_layout_params(g_layout_cache,
        content_w,
        LAY->page_w - 2 * LAYOUT_VISUAL_PADDING_X,
        LAYOUT_VISUAL_PADDING_X,
        LAYOUT_VISUAL_MARGIN_Y);
    ld_set_layout_cache_callbacks(doc, &g_cache_ops, g_layout_cache);
    ld_extract_layout(doc);
    /* Senza questo aggiornamento la cache resta valida ma con size=0x0. */
    layout_cache_update_bounds(g_layout_cache);
    g_layout_cache->valid = 1;
    DLOG("[RENDER] worker_extract_layout done (w=%d)\n", content_w);
}

static void enqueue_destroy(void *doc)
{
    Job *j;
    if (!doc)
        return;
    j = alloc_job(JOB_DESTROY);
    if (!j)
    {
        ld_destroy(doc); /* fallback: non dovrebbe mai accadere */
        return;
    }
    j->doc = doc;
    enqueue_job(j);
}

/* Distrugge un documento sul thread che lo ha creato: il worker.
 * Se il worker non esiste, siamo in modalità sincrona e va bene il thread UI. */
static void dispose_doc(void *doc)
{
    if (!doc)
        return;
    if (g_worker_started)
        enqueue_destroy(doc);
    else
        ld_destroy(doc);
}

static DWORD WINAPI WorkerProc(LPVOID arg)
{
    (void)arg;
    for (;;)
    {
        Job *j = dequeue_job();
        if (!j)
        {
            WaitForSingleObject(g_job_event, INFINITE);
            continue;
        }

        if (j->kind == JOB_QUIT)
        {
            free(j);
            break;
        }

        switch (j->kind)
        {
        case JOB_LOAD:
        {
            LOG_JOB(JOB_LOAD, "start ld_open_file (NO ld_render)");
            void *doc = ld_open_file(j->path, &g_cb,
                                     j->viewport_w > 0 ? j->viewport_w : 800,
                                     j->viewport_h > 0 ? j->viewport_h : 600);
            /* D1: NON chiamare ld_render qui - layout avverrà in background dopo apply_loaded_doc */

            if (g_shutdown)
            {
                if (doc) ld_destroy(doc);
            }
            else if (!doc)
            {
                PostMessageA(j->hwnd, WM_APP_DOC_READY, (WPARAM)j->id, 0);
            }
            else
            {
                PostMessageA(j->hwnd, WM_APP_DOC_READY, (WPARAM)j->id, (LPARAM)doc);
            }
            LOG_JOB(JOB_LOAD, "ld_open_file done, posted WM_APP_DOC_READY");
            break;
        }

        case JOB_RENDER:
            LOG_JOB(JOB_RENDER, "start ld_render");
            LOG_RENDER("ld_render called from JOB_RENDER");
            /* Essential trace: one line per full layout, shows the width
             * contract between viewer and litedocx (see layout_content_width()). */
#if CONSOLE_LOGGING
            DLOG("[RENDER] ld_render content_w=%d\n", j->content_w);
#endif
            if (j->doc && !g_shutdown) {
                LARGE_INTEGER _t0,_t1,_f; QueryPerformanceFrequency(&_f); QueryPerformanceCounter(&_t0);
                ld_render(j->doc, j->content_w);
                QueryPerformanceCounter(&_t1);
                TLOG("JOB_RENDER ld_render took %.2f ms\n", (double)(_t1.QuadPart-_t0.QuadPart)*1000.0/(double)_f.QuadPart);
#if TIMING_LOGS
                TLOG("cb_text_width: fast=%d fallback=%d no_face=%d\n", g_tw_fast_ok, g_tw_fallback, g_tw_no_face);
                g_tw_fast_ok = g_tw_fallback = g_tw_no_face = 0;
#endif
            }
            /* La layout cache per il caret va popolata sul worker (vedi
             * worker_extract_layout); ld_render non la aggiorna. */
            worker_extract_layout(j->doc, j->content_w);
            LOG_JOB(JOB_RENDER, "ld_render done, posting WM_APP_RENDER_DONE");
            if (!g_shutdown)
                PostMessageA(j->hwnd, WM_APP_RENDER_DONE,
                             (WPARAM)j->content_w, (LPARAM)j->doc);
            break;

        case JOB_RENDER_RANGE:
            LOG_JOB(JOB_RENDER_RANGE, "start ld_render_range");
            LOG_RENDER("ld_render_range called from JOB_RENDER_RANGE");
            if (j->doc && !g_shutdown) {
                for (int p = j->first_page; p <= j->last_page; ++p) {
                    ld_render_range(j->doc, p, j->viewport_h, j->content_w);
                }
            }
            worker_extract_layout(j->doc, j->content_w);
            LOG_JOB(JOB_RENDER_RANGE, "ld_render_range done, posting WM_APP_RENDER_DONE");
            if (!g_shutdown)
                PostMessageA(j->hwnd, WM_APP_RENDER_DONE,
                             (WPARAM)j->content_w, (LPARAM)j->doc);
            break;

        case JOB_RELAYOUT_PARAGRAPH:
        {
            /* FASE 3: prototipo di misura. ld_relayout_block() misura il
             * paragrafo in un mini-documento (stessi stili e larghezza) e
             * riporta new_h/delta/deps. Il fallback e' OBBLIGATORIO: dopo un
             * edit il documento principale non e' layoutato, quindi si esegue
             * comunque il render completo e si confrontano i due risultati
             * per validare la misura locale. */
            ld_block_layout bl = {0};
            LARGE_INTEGER  t0, t1, freq;
            int            actual_box = 0;
            int            ax = 0, ay = 0, aw = 0, ah = 0;
            int            actual_delta = 0;
            int            match = -1;
            double         local_ms = 0.0, full_ms = 0.0;
            /* Fase 4: cache temporanea che riceve il blocco ricalcolato dal
             * mini-documento (paragrafi + run via g_cache_ops). Non viene
             * ancora spliced: prima si valida contro il render completo. */
            LayoutCache   *cap = layout_cache_create();

            LOG_JOB(JOB_RELAYOUT_PARAGRAPH, "start local measure + full ld_render (Fase 3)");
            if (j->doc && !g_shutdown)
            {
                QueryPerformanceFrequency(&freq);
                QueryPerformanceCounter(&t0);
                int local_ok = ld_relayout_block_capture(j->doc, j->para_index, j->content_w,
                                                         j->old_h, &bl, &g_cache_ops, cap);
                QueryPerformanceCounter(&t1);
                local_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
#if REL_MEASURE_LOGS
                /* Blocco catturato dal mini-documento: id 0 (unico paragrafo
                 * del mini-doc), y relativa all'origine del mini-documento. */
                if (cap && cap->block_count > 0)
                {
                    LayoutParagraph *cp = cap->blocks[0];
                    RLOG("[REL_CAP] para=%d id=%d pos=(%d,%d) size=%dx%d flow_h=%d runs=%d align=%d\n",
                         j->para_index, cp->id, cp->x, cp->y, cp->w, cp->h,
                         cp->content_h, cp->run_count, (int)cp->alignment);
                }
                else
                    RLOG("[REL_CAP] para=%d nessun blocco catturato\n", j->para_index);
#endif

                /* Fase 4 (strada 2): rilayout del solo paragrafo dentro
                 * l'albero reale (nessuna ricostruzione, nessun layout
                 * completo). Se riesce, l'albero e' gia' coerente col nuovo
                 * testo e il salto del render diventa possibile; altrimenti i
                 * gate conservativi hanno detto no e si ricade. */
                ld_block_layout tl      = {0};
                LARGE_INTEGER   tt0, tt1;
                int             tree_ok = 0;
                double          tree_ms = 0.0;
                QueryPerformanceCounter(&tt0);
                tree_ok = ld_relayout_paragraph_tree(j->doc, j->para_index, j->content_w, &tl);
                QueryPerformanceCounter(&tt1);
                tree_ms = (double)(tt1.QuadPart - tt0.QuadPart) * 1000.0 / (double)freq.QuadPart;
                RLOG("[REL_TREE] para=%d ok=%d old_h=%d new_h=%d delta=%d ms=%.2f\n",
                     j->para_index, tree_ok, tl.old_h, tl.new_h, tl.delta, tree_ms);
                (void)tree_ms;

                /* Fase 4b: cattura fedele e nessuna dipendenza oltre il
                 * contenuto -> splice sul thread UI e salto del render
                 * completo. Ogni altra combinazione resta sul percorso
                 * Fase 3 (render completo obbligatorio). */
                if (incr_splice_enabled() && tree_ok && cap && cap->block_count > 0 &&
                    bl.simple && (bl.deps & ~(unsigned)LD_BLOCK_DEP_CONTENT) == 0 &&
                    j->old_h > 0 && cap->blocks[0]->run_count > 0 &&
                    cap->blocks[0]->content_h == bl.new_h &&
                    layout_cache_find_block(g_layout_cache, j->para_index))
                {
                    LayoutParagraph *fresh = layout_cache_take_block(cap, 0);
                    LocalRelayout *lr = fresh
                        ? (LocalRelayout *)calloc(1, sizeof(*lr)) : NULL;
                    if (lr)
                    {
                        fresh->id = j->para_index;
                        lr->block = fresh;
                        lr->para_index = j->para_index;
                        /* Il delta dell'albero e' quello che il documento
                         * applica davvero: la cache segue lui (bl.delta del
                         * mini-doc e' solo un riscontro). */
                        lr->flow_delta = tl.delta;
                        RLOG("[REL_SPLICE] para=%d mode=local union=%d flow=%d mini=%d runs=%d\n",
                             j->para_index, fresh->h - j->old_h, lr->flow_delta, bl.delta,
                             fresh->run_count);
                        PostMessageA(j->hwnd, WM_APP_RELAYOUT_LOCAL, 0, (LPARAM)lr);
                        layout_cache_destroy(cap);
                        break;
                    }
                    if (fresh)
                        layout_cache_free_block(fresh);
                }
                RLOG("[REL_SPLICE] para=%d mode=full (simple=%d deps=0x%x old_h=%d)\n",
                     j->para_index, bl.simple, bl.deps, j->old_h);

                QueryPerformanceCounter(&t0);
                ld_render(j->doc, j->content_w);
                QueryPerformanceCounter(&t1);
                full_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;

                actual_box = ld_paragraph_box(j->doc, j->para_index, &ax, &ay, &aw, &ah);
                if (actual_box && j->old_h > 0)
                    actual_delta = ah - j->old_h;
                if (local_ok && bl.simple && actual_box)
                    match = (bl.new_h == ah) ? 1 : 0;
                /* DLOG/TLOG possono essere compilati via (build release):
                 * mantieni le misure "usate" per non generare warning. */
                (void)match;
                (void)actual_delta;
                (void)local_ms;
                (void)full_ms;
                RLOG("[REL_LOCAL] para=%d local_ok=%d simple=%d ok=%d fallback=%d deps=0x%x "
                     "old_h=%d local_h=%d delta=%d actual_h=%d actual_delta=%d match=%d "
                     "local_ms=%.2f full_ms=%.2f\n",
                     j->para_index, local_ok, bl.simple, bl.ok, bl.fallback, bl.deps,
                     j->old_h, bl.new_h, bl.delta, actual_box ? ah : -1, actual_delta,
                     match, local_ms, full_ms);
                RLOG("[REL_LOCAL_TIME] para=%d local=%.2f ms full=%.2f ms ratio=%.1f%%\n",
                     j->para_index, local_ms, full_ms,
                     full_ms > 0.0 ? (local_ms * 100.0 / full_ms) : 0.0);
            }
            worker_extract_layout(j->doc, j->content_w);
#if REL_MEASURE_LOGS
            /* Diagnostica disallineamento: il box letto prima e dopo
             * l'estrazione dovrebbe essere identico (nessun layout in mezzo).
             * Se cambia, get_placement non e' stabile durante la draw pass;
             * se resta 1449 ma la cache ha 1450, al collection time si legge
             * un altro valore dallo stesso elemento. */
            {
                int bx = 0, by = 0, bw = 0, bh = 0;
                int box_after = ld_paragraph_box(j->doc, j->para_index, &bx, &by, &bw, &bh);
                RLOG("[REL_BOX2] para=%d before_extract=%d after_extract=%d\n",
                     j->para_index, actual_box ? ah : -1, box_after ? bh : -1);
            }
            /* Confronto blocco catturato vs blocco reale nella cache dopo il
             * render completo: se coincidono, lo splice della Fase 4 e'
             * lecito. La y differisce per costruzione (il mini-doc parte da 0). */
            {
                LayoutParagraph *rp = layout_cache_find_block(g_layout_cache, j->para_index);
                LayoutParagraph *cp = (cap && cap->block_count > 0) ? cap->blocks[0] : NULL;
                if (rp && cp)
                    RLOG("[REL_CAP] para=%d real=(%d,%d %dx%d h=%d flow=%d runs=%d) "
                         "cap=(%d,%d %dx%d h=%d flow=%d runs=%d) match=%d\n",
                         j->para_index, rp->x, rp->y, rp->w, rp->h, rp->h,
                         rp->content_h, rp->run_count, cp->x, cp->y, cp->w,
                         cp->h, cp->h, cp->content_h, cp->run_count,
                         (rp->x == cp->x && rp->w == cp->w && rp->h == cp->h &&
                          rp->run_count == cp->run_count) ? 1 : 0);
            }
#endif
            if (cap)
                layout_cache_destroy(cap);
            LOG_JOB(JOB_RELAYOUT_PARAGRAPH, "ld_render done, posting WM_APP_RENDER_DONE");
            if (!g_shutdown)
                PostMessageA(j->hwnd, WM_APP_RENDER_DONE,
                             (WPARAM)j->content_w, (LPARAM)j->doc);
            break;
        }

       case JOB_HIT_TEST:
           {
               DLOG("[HIT_JOB] JOB_HIT_TEST start doc_x=%d doc_y=%d gen=%u epoch=%d\n",
                       j->doc_x, j->doc_y, j->gen, j->epoch);
               if (!g_shutdown && j->doc)
               {
                   ld_paragraph_hit hit;
                   char *text = NULL;
                   int got = ld_paragraph_hit_test(j->doc, j->doc_x, j->doc_y, &hit, &text);
                   DLOG("[HIT_JOB] ld_paragraph_hit_test got=%d hit.index=%d text=%p\n",
                           got, got ? hit.index : -1, text);
                   HitResult *r = (HitResult *)calloc(1, sizeof(HitResult));
                   if (r)
                   {
                       r->doc = j->doc;
                       r->gen = j->gen;
                       r->epoch = j->epoch;
                       r->hit = got;
                       r->index = got ? hit.index : -1;
                       r->text = text;
                       r->is_preview = j->is_preview;
                       r->screen_y = j->screen_y;
                       r->para_y = got ? hit.y : 0;
                       r->para_h = got ? hit.h : 0;
                       /* Offset del click dentro il box: si trasferisce
                        * invariato nel para_doc isolato (stesso layout),
                        * dove dara' la posizione iniziale del caret. */
                       r->click_dx = got ? j->doc_x - hit.x : 0;
                       r->click_dy = got ? j->doc_y - hit.y : 0;
                       DLOG("[HIT_JOB] PostMessage WM_APP_HIT_RESULT\n");
                       PostMessageA(j->hwnd, WM_APP_HIT_RESULT, 0, (LPARAM)r);
                   }
                   else
                   {
                       DLOG("[HIT_JOB] calloc failed for HitResult\n");
                       ld_free_string(text);
                       PostMessageA(j->hwnd, WM_APP_HIT_RESULT, 0, 0);
                   }
               } else {
                   DLOG("[HIT_JOB] IGNORED: g_shutdown=%ld j->doc=%p\n", g_shutdown, j->doc);
               }
               break;
           }

       case JOB_RUN_HIT_TEST:
           {
               /* Diagnostica read-only: ld_run_hit_test non tocca testo,
                * DOM ne' cache di layout. Esito via WM_APP_RUN_HIT_RESULT. */
               if (!g_shutdown && j->doc)
               {
                   RunHitResult *r = (RunHitResult *)calloc(1, sizeof(RunHitResult));
                   if (r)
                   {
                       r->doc   = j->doc;
                       r->gen   = j->gen;
                       r->epoch = j->epoch;
                       r->doc_x = j->doc_x;
                       r->doc_y = j->doc_y;
                       r->hit   = ld_run_hit_test(j->doc, j->doc_x, j->doc_y, &r->info);
                       PostMessageA(j->hwnd, WM_APP_RUN_HIT_RESULT, 0, (LPARAM)r);
                   }
               }
               break;
           }

           case JOB_GET_PARA_XML:
           {
               if (!g_shutdown && j->doc && j->para_index >= 0)
               {
                   ParaXmlResult *r = (ParaXmlResult *)calloc(1, sizeof(ParaXmlResult));
                   if (r)
                   {
                       r->doc = j->doc;
                       r->gen = j->gen;
                       r->epoch = j->epoch;
                       r->index = j->para_index;
                       r->ok = ld_paragraph_get_xml(j->doc, j->para_index, &r->xml);
                       if (!r->ok)
                       {
                           const char *err = ld_last_error();
                           lstrcpynA(r->error, err ? err : "", sizeof(r->error));
                       }
                       PostMessageA(j->hwnd, WM_APP_PARA_XML_READY, 0, (LPARAM)r);
                   }
               }
               break;
           }

           case JOB_APPLY_EDIT:
        {
            DLOG("[JOB_APPLY_EDIT] START doc=%p gen=%u para_index=%d xml_text=%p ooxml=%d g_shutdown=%ld\n",
                    j->doc, j->gen, j->para_index, j->xml_text, j->ooxml, g_shutdown);
            EditResult *r = (EditResult *)calloc(1, sizeof(EditResult));
            int ok = 0;
            if (!g_shutdown && j->doc)
            {
                if (j->xml_text)
                {
                    DLOG("[XML][WORKER-APPLY] idx=%d bytes=%d ooxml=%d\n",
                            j->para_index, (int)strlen(j->xml_text), j->ooxml);
                    log_xml_block("WORKER-APPLY", j->para_index, j->xml_text);
                    if (j->ooxml)
                    {
                        DLOG("[XML][WORKER-APPLY] calling ld_paragraph_set_ooxml\n");
                        ok = ld_paragraph_set_ooxml(j->doc, j->para_index, j->xml_text); TLOG("JOB_APPLY ld_paragraph_set_ooxml done\n");
                        DLOG("[XML][WORKER-APPLY] ld_paragraph_set_ooxml returned ok=%d\n", ok);
                    }
                    else
                    {
                        DLOG("[XML][WORKER-APPLY] calling ld_paragraph_set_xml\n");
                        ok = ld_paragraph_set_xml(j->doc, j->para_index, j->xml_text);
                        DLOG("[XML][WORKER-APPLY] ld_paragraph_set_xml returned ok=%d\n", ok);
                    }
                    DLOG("[XML][WORKER-APPLY] ok=%d err='%s'\n",
                            ok, ok ? "" : ld_last_error());
                }
                else if (j->text)
                {
                    DLOG("[TEXT][WORKER-APPLY] calling ld_paragraph_replace_text\n");
                    ok = ld_paragraph_replace_text(j->doc, j->para_index, j->text);
                    DLOG("[TEXT][WORKER-APPLY] ld_paragraph_replace_text returned ok=%d\n", ok);
                }
            }
            else
            {
                DLOG("[JOB_APPLY_EDIT] IGNORED: g_shutdown=%ld j->doc=%p\n", g_shutdown, j->doc);
            }
            if (r)
            {
                r->doc = j->doc;
                r->gen = j->gen;
                r->token = j->token;
                r->para_index = j->para_index;
                r->ok = ok;
                r->caret = j->caret;
                r->preview = j->preview;
                if (!ok)
                {
                    const char *err = ld_last_error();
                    lstrcpynA(r->error, err ? err : "", sizeof(r->error));
                }
                DLOG("[JOB_APPLY_EDIT] Posting WM_APP_EDIT_APPLIED ok=%d\n", ok);
                if (!g_shutdown)
                    PostMessageA(j->hwnd, WM_APP_EDIT_APPLIED, 0, (LPARAM)r);
                else
                    free(r);
            }
            else
            {
                DLOG("[JOB_APPLY_EDIT] calloc failed for EditResult\n");
            }
            free(j->text);
            j->text = NULL;
            free(j->xml_text);
            j->xml_text = NULL;
            DLOG("[JOB_APPLY_EDIT] END\n");
            break;
        }

        case JOB_DESTROY:
            if (j->doc)
                ld_destroy(j->doc);
            break;

        default:
            break;
        }
        free(j);
    }
    return 0;
}

static int start_worker(void)
{
    if (g_worker_started)
        return 1;

    InitializeCriticalSection(&g_job_lock);
    g_job_event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!g_job_event)
        return 0;

    g_worker_thread = CreateThread(NULL, 0, WorkerProc, NULL, 0, NULL);
    if (!g_worker_thread)
        return 0;

    g_worker_started = 1;
    return 1;
}