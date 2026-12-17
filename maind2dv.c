/*
 * maind2dv.c - Visualizzatore DOCX con litedocx.dll e renderer Direct2D
 * (Win32 + Direct2D/DirectWrite, C puro, MinGW GCC).
 *
 * Punto di ingresso del viewer. Contiene lo stato condiviso, i tipi, il
 * message loop e il wnd_proc; le funzioni sono organizzate per argomento
 * nei file viewer_*.c dentro viewer_includes/ (build unity, un solo TU).
 *
 * Variante di docxview_new.c che usa SOLO il ramo Direct2D: nessun
 * RENDERER_GDI, nessun selettore di renderer (variabile d'ambiente o
 * argomento --renderer=), nessun fallback GDI.
 * Lo zoom e' puro zoom del renderer: il layout resta a zoom 1.0 e non
 * viene mai rifatto al cambio di zoom.
 */
#include "litedocx_c.h"
#include "debug_log.h"

#include <windows.h>
#include <commctrl.h>
#undef WINAPI_FAMILY_PARTITION
/* COBJMACROS rende pubblici i metodi delle interfacce COM (ID2D1*, IDWrite*, ) */
#define COBJMACROS
#include <dwrite.h>
#include <commdlg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <math.h>

#include "layout.h"
#include "renderer.h"
#include "text_utf8.h"
#include "document.h"
#include "miniz_zip/miniz.h"
#include "docx2html/docx2html_c.h"

/* Accesso allo stato di layout (vedi func_gdi/layout.h). */
#define LAY layout_get()
/* Alias storico: l'implementazione vive in func_gdi/text_utf8.c. */
#define u8_to_w utf8_to_wide



/* PAGE_MAX_W, PAGE_DESK_MARGIN, PAGE_TOP_GAP, PAGE_SHADOW_OFF
 * sono definiti in func_gdi/layout.h. */


/* ------------------------------------------------------------------
 * Moduli del viewer, inclusi nello stesso translation unit (build unity).
 * Ordine di dipendenza: stato -> log -> font -> callback -> job -> render
 * -> lifecycle -> paint -> input -> comandi.
 * ------------------------------------------------------------------ */
#include "viewer_includes/viewer_state.c"
#include "viewer_includes/viewer_log.c"
#include "viewer_includes/viewer_fonts.c"
#include "viewer_includes/viewer_callbacks.c"
#include "viewer_includes/viewer_jobs.c"
#include "viewer_includes/viewer_render.c"
#include "viewer_includes/viewer_save.c"
#include "viewer_includes/viewer_caret.c"
#include "viewer_includes/viewer_lifecycle.c"
#include "viewer_includes/viewer_paint.c"
#include "viewer_includes/viewer_input.c"
#include "viewer_includes/viewer_commands.c"
#include "viewer_includes/viewer_editor_ui.c"
#include "viewer_includes/viewer_layout_ui.c"
#include "viewer_includes/viewer_preview.c"

/* Prototipi delle funzioni usate dagli handler asincroni (definite nei
 * moduli viewer_*.c inclusi sopra; dichiarate qui per visibilita'). */
void request_hit_test_for_preview(int doc_x, int doc_y, int is_preview, int screen_y);
void show_document_preview(int para_index, int screen_y, int para_y,
                           int click_dx, int click_dy);
void preview_follow_main(void);
int g_preview_hwnd_open(void);
/* Entry point per re-render completo (usato da viewer_layout_ui.c dopo aver
 * cambiato il padding di layout). Definito in viewer_render.c (incluso prima). */
void viewer_relayout_all(void);

/* Handlers per messaggi asincroni (Fase 4) */
static void handle_hit_result(HitResult *r)
{
    DLOG("[HIT_HANDLER] handle_hit_result called r=%p g_doc=%p g_load_gen=%u g_layout_epoch=%d g_doc_state=%d\n",
            r, g_doc, g_load_gen, g_layout_epoch, g_doc_state);
    if (!r) {
        DLOG("[HIT_HANDLER] r is NULL\n");
        return;
    }
    DLOG("[HIT_HANDLER] r->doc=%p r->gen=%u r->epoch=%d r->hit=%d r->index=%d r->text=%p\n",
            r->doc, r->gen, r->epoch, r->hit, r->index, r->text);
    if (r->doc != g_doc || r->gen != g_load_gen || r->epoch != g_layout_epoch)
    {
        DLOG("[HIT_HANDLER] STALE: doc mismatch (r->doc=%p vs g_doc=%p) gen mismatch (%u vs %u) epoch mismatch (%d vs %d)\n",
                r->doc, g_doc, r->gen, g_load_gen, r->epoch, g_layout_epoch);
        if (r->text) ld_free_string(r->text);
        free(r);
        if (g_doc_state == DOC_STATE_HITTEST)
            g_doc_state = DOC_STATE_IDLE;
        return;
    }
    if (g_doc_state == DOC_STATE_HITTEST)
        g_doc_state = DOC_STATE_IDLE;
    
    if (r->is_preview)
    {
        /* Anteprima (doppio click sinistro): la modale ridisegna da zero il
         * paragrafo individuato (o il documento completo se non c'era hit). */
        DLOG("[HIT][PREVIEW] hit=%d index=%d screen_y=%d para_y=%d click=(%d,%d)\n", r->hit, r->index, r->screen_y, r->para_y, r->click_dx, r->click_dy);
        if (r->text) ld_free_string(r->text);
        int para_index = (r->hit && r->index >= 0) ? r->index : -1;
        /* click_dx/dy: offset del click dentro il box del paragrafo, cosi'
         * la finestra puo' attivare il caret gia' nel punto cliccato. */
        show_document_preview(para_index, r->screen_y, r->para_y,
                              r->click_dx, r->click_dy);
        free(r);
        return;
    }

    if (r->hit && r->index >= 0)
    {
        DLOG("[HIT] hit para=%d, calling begin_paragraph_edit_at_index\n", r->index);
        if (r->text) ld_free_string(r->text);
        /* Per ora apriamo l'editor direttamente */
        begin_paragraph_edit_at_index(r->index);
    }
    else
    {
        DLOG("[HIT] NO HIT (hit=%d index=%d)\n", r->hit, r->index);
        if (r->text) ld_free_string(r->text);
        g_doc_state = DOC_STATE_IDLE;
    }
    free(r);
}

static void handle_run_hit_result(RunHitResult *r)
{
    if (!r) return;
    if (r->doc != g_doc || r->gen != g_load_gen || r->epoch != g_layout_epoch)
    {
        free(r);
        if (g_doc_state == DOC_STATE_HITTEST)
            g_doc_state = DOC_STATE_IDLE;
        return;
    }
    if (g_doc_state == DOC_STATE_HITTEST)
        g_doc_state = DOC_STATE_IDLE;

    log_msg("[RUN-HIT] hit=%d para=%d run=%d off=%d [%d..%d) inRun=%d box=%d,%d %dx%d\n",
            r->hit, r->info.para_index, r->info.run_index, r->info.char_offset,
            r->info.run_char_start, r->info.run_char_end, r->info.run_char_offset,
            r->info.x, r->info.y, r->info.w, r->info.h);

    if (g_run_view_pending)
    {
        g_run_view_pending = 0;
        if (r->hit && r->info.para_index >= 0 &&
            r->info.run_char_start >= 0 && r->info.run_char_end >= r->info.run_char_start &&
            !g_edit_hwnd)
        {
            char *para = ld_paragraph_get_text(g_doc, r->info.para_index);
            if (para)
            {
                int plen = (int)strlen(para);
                int s = r->info.run_char_start;
                int e = r->info.run_char_end;
                if (s > plen) s = plen;
                if (e > plen) e = plen;
                if (e > s)
                {
                    int n = e - s;
                    char *run_text = (char *)malloc((size_t)n + 1);
                    if (run_text)
                    {
                        memcpy(run_text, para + s, (size_t)n);
                        run_text[n] = '\0';
                        g_doc_state = DOC_STATE_EDITOR;
                        show_run_viewer(r->info.para_index, &r->info, run_text);
                        free(run_text);
                    }
                }
                free(para);
            }
        }
    }
    free(r);
}

static void handle_para_xml_ready(ParaXmlResult *r)
{
    if (!r) return;
    if (r->doc != g_doc || r->gen != g_load_gen || r->epoch != g_layout_epoch)
    {
        if (r->xml) ld_free_string(r->xml);
        free(r);
        return;
    }
    if (r->ok && r->xml)
    {
        DLOG("[XML] para_xml ready idx=%d\n", r->index);
        ld_free_string(r->xml);
    }
    free(r);
}

static void handle_edit_applied(EditResult *r)
{
    DLOG("[EDIT_HANDLER] handle_edit_applied called r=%p g_doc=%p g_load_gen=%u g_doc_state=%d\n",
            r, g_doc, g_load_gen, g_doc_state);
    if (!r) {
        DLOG("[EDIT_HANDLER] r is NULL\n");
        return;
    }
    DLOG("[EDIT_HANDLER] r->doc=%p r->gen=%u r->ok=%d r->preview=%d r->error='%s'\n",
            r->doc, r->gen, r->ok, r->preview, r->error);

    /* Commit dalla modale di anteprima: il worker ha gia' modificato g_doc
     * all'indice reale del paragrafo. Qui si aggiorna solo lo stato UI, si
     * ricostruisce il layout e si chiude la modale: mostrerebbe ancora la
     * copia isolata (para_doc) del testo precedente. */
    if (r->preview)
    {
        if (r->doc != g_doc || r->gen != g_load_gen)
        {
            DLOG("[EDIT_HANDLER][PREVIEW] STALE: doc mismatch (%p vs %p) gen mismatch (%u vs %u)\n",
                    r->doc, g_doc, r->gen, g_load_gen);
            /* La modale e' ancora aperta (o sta per chiudersi): senza APPLYING
             * il suo stato atteso e' EDITOR, altrimenti il caret e il pulsante
             * resterebbero bloccati. */
            if (g_doc_state == DOC_STATE_APPLYING)
                g_doc_state = g_preview.hwnd ? DOC_STATE_EDITOR : DOC_STATE_IDLE;
            preview_apply_finished(0, "Il documento e' cambiato durante l'applicazione.");
            free(r);
            return;
        }

        if (r->ok)
        {
            if (g_doc_state == DOC_STATE_APPLYING)
                g_doc_state = DOC_STATE_IDLE;

            preview_apply_finished(r->ok, r->error);
            DLOG("[EDIT_HANDLER][PREVIEW] apply ok para=%d, relayout + chiusura modale\n",
                    r->para_index);
            relayout_capture_old_geometry(r->para_index);
            ld_clear_page_cache(g_doc);
            if (g_layout_cache)
            {
                /* Fase 4b: con lo splice attivo la cache resta valida (serve
                 * al blocco catturato); se il rilayout locale fallisce il
                 * worker la invalida comunque prima del render completo. */
                if (!incr_splice_enabled())
                    layout_cache_invalidate(g_layout_cache);
                ld_set_layout_cache_callbacks(g_doc, &g_cache_ops, g_layout_cache);
            }
            g_layout_epoch++;
            request_paragraph_relayout(r->para_index);
            if (g_preview.hwnd)
                DestroyWindow(g_preview.hwnd);
            InvalidateRect(g_hwnd, NULL, FALSE);
        }
        else
        {
            DLOG("[EDIT_HANDLER][PREVIEW] apply failed: %s\n", r->error);
            /* La modale resta aperta: torna in EDITOR per permettere di
             * correggere e riprovare l'Applica. */
            if (g_doc_state == DOC_STATE_APPLYING)
                g_doc_state = g_preview.hwnd ? DOC_STATE_EDITOR : DOC_STATE_IDLE;
            preview_apply_finished(r->ok, r->error);
            {
                RECT rc = { 0, TOOLBAR_HEIGHT, LAY->cw, LAY->ch };
                InvalidateRect(g_hwnd, &rc, FALSE);
            }
        }
        free(r);
        return;
    }

    if (r->doc != g_doc || r->gen != g_load_gen)
    {
        DLOG("[EDIT_HANDLER] STALE: doc mismatch (r->doc=%p vs g_doc=%p) gen mismatch (%u vs %u)\n",
                r->doc, g_doc, r->gen, g_load_gen);
        /* REGRESSION FIX: reloading the document while an edit was in flight
         * left g_doc_state stuck in APPLYING, silently blocking all input.
         * Only clear APPLYING here: never clobber an active HITTEST/EDITOR state. */
        if (g_doc_state == DOC_STATE_APPLYING)
            g_doc_state = DOC_STATE_IDLE;
        if (r->caret) caret_close();
        free(r);
        return;
    }

    if (r->ok)
    {
        DLOG("[EDIT] Applicato con successo, richiedo re-render\n");
        /* REGRESSION FIX: request_paragraph_apply_xml() sets DOC_STATE_APPLYING.
         * It MUST be cleared here on success too (the error path already did it):
         * wnd_proc accepts WM_RBUTTONDBLCLK only when g_doc_state == DOC_STATE_IDLE,
         * so missing this silently kills double-click editing after the first apply.
         * Keep the WM_APP_EDIT_APPLIED -> handle_edit_applied() round-trip intact. */
        g_doc_state = DOC_STATE_IDLE;
        /* FASE 1: ld_invalidate_font_cache() era superfluo. Serve solo quando
         * cambia lo zoom (dimensione dei font); un edit non cambia ne' zoom ne'
         * larghezza di layout e le API di edit litedocx ricostruiscono gia'
         * la render tree. Chiamarlo faceva eseguire a ld_render() un secondo
         * clear_font_cache + rebuild_render_tree() completo. */
        ld_clear_page_cache(g_doc);
        /* FASE 1: non azzerare qui lo stato di paginazione: on_render_done()
         * ricalcola page_count e g_last_rendered_page dai valori reali dopo il
         * render. g_layout_complete resta 1, cosi' hit-test e scroll non
         * ripartono dall'inizio durante il rilayout. */
        relayout_capture_old_geometry(r->para_index);
        if (g_layout_cache)
        {
            /* Fase 4b: con lo splice attivo la cache resta valida finche' il
             * worker non ha deciso: locale (splice sul thread UI) o fallback
             * (render completo + estrazione, che la invalida). */
            if (!incr_splice_enabled())
                layout_cache_invalidate(g_layout_cache);
            /* Re-register layout cache callbacks on the new document */
            DLOG("[EDIT] Re-registering layout cache callbacks\n");
            ld_set_layout_cache_callbacks(g_doc, &g_cache_ops, g_layout_cache);
        }
        if (r->caret)
        {
            /* Commit del caret: il ri-ancora avverra' in on_render_done. */
            g_layout_epoch++;
            g_caret_reanchor = 1;
        }
        /* FASE 1: job dedicato al paragrafo modificato; per ora esegue ancora
         * un ld_render() completo, ma para_index arriva fino al worker. */
        request_paragraph_relayout(r->para_index);
    }
    else
    {
        DLOG("[EDIT] Errore applicazione: %s\n", r->error);
        g_doc_state = DOC_STATE_IDLE;
        if (r->caret) caret_close();
        {
            RECT rc = { 0, TOOLBAR_HEIGHT, LAY->cw, LAY->ch };
            InvalidateRect(g_hwnd, &rc, FALSE);
        }
    }
    free(r);
}

/* Fase 4b: commit del rilayout locale sul thread UI (unico proprietario
 * della cache). Sostituisce il blocco editato, trasla i successivi e
 * aggiorna altezza documento/scrollbar; la coda di finish_render_tail
 * gestisce pending e invalidazione mirata. */
static void handle_relayout_local(LocalRelayout *lr)
{
    int idx = -1;
    int union_delta = 0;
#if REL_MEASURE_LOGS
    /* Invariante di deriva: ld_height(doc) e cache->total_height crescono
     * dello stesso delta a ogni splice, quindi la loro differenza (padding
     * e margini di pagina, costante per documento) non deve cambiare. */
    static int inv_base = 0;
    static int inv_have_base = 0;
#endif

    if (!lr)
        return;
    g_render_busy = 0;
    g_render_doc = NULL;
    if (!g_shutdown && g_layout_cache && g_layout_cache->valid)
        idx = layout_cache_find_block_index(g_layout_cache, lr->para_index);
    if (!g_shutdown && idx >= 0 &&
        layout_cache_splice_block(g_layout_cache, idx, lr->block, &union_delta))
    {
        lr->block = NULL;
        layout_cache_shift_after(g_layout_cache, idx, lr->flow_delta);
        g_doc_h += lr->flow_delta;
        if (g_doc_h < 0)
            g_doc_h = 0;
        g_doc_content_w = g_layout_cache->layout_width;
        RLOG("[REL_SPLICE] para=%d idx=%d union=%d flow=%d doc_h=%d total=%d\n",
             lr->para_index, idx, union_delta, lr->flow_delta, g_doc_h,
             g_layout_cache->total_height);
#if REL_MEASURE_LOGS
        if (g_doc)
        {
            int ld_h = ld_height(g_doc);
            int offset = ld_h - g_layout_cache->total_height;
            if (!inv_have_base)
            {
                inv_base = offset;
                inv_have_base = 1;
            }
            RLOG("[REL_INV] para=%d ld_h=%d total=%d offset=%d base=%d match=%d\n",
                 lr->para_index, ld_h, g_layout_cache->total_height,
                 offset, inv_base, offset == inv_base);
        }
#endif
        caret_reanchor_after_render();
        /* Se un edit successivo ha gia' sovrascritto lo snapshot, il
         * mirato non e' affidabile: si invalida tutto (il job pendente
         * del paragrafo nuovo ricostruira' comunque la sua area). */
        if (g_relayout_dirty_para != lr->para_index)
            relayout_forget_old_geometry();
        finish_render_tail(g_layout_cache->layout_width);
    }
    else
    {
        RLOG("[REL_SPLICE] para=%d splice non riuscito: invalidazione completa\n",
             lr->para_index);
        relayout_forget_old_geometry();
        InvalidateRect(g_hwnd, NULL, FALSE);
        /* Se un commit del caret aspettava il re-anchor, senza questa chiamata
         * resterebbe invisibile per sempre: qui non arrivera' nessun altro
         * render a risvegliarlo. */
        caret_reanchor_after_render();
    }
    if (lr->block)
        layout_cache_free_block(lr->block);
    free(lr);
}

static LRESULT CALLBACK wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_CREATE:
        return viewer_on_create(hwnd);

    case WM_SIZE:
        viewer_on_size(hwnd, wp, lp);
        /* Se la modale di anteprima e' aperta, la ri-allinea alla finestra
         * principale: ridimensiona e ricalcola la centratura orizzontale
         * (stessa formula di show_document_preview) mantenendo l'altezza. */
        if (g_preview_hwnd_open())
            preview_follow_main();
        break;

    case WM_PAINT:
        viewer_paint(hwnd);
        break;

    /* ---- Click sinistro: apre/chiude il caret inline sul run sotto il
     * puntatore. Ctrl+Click: apre l'anteprima modale (stesso flusso del
     * doppio click di prima). ---- */
    case WM_LBUTTONDOWN: {
        int screen_x = (short)LOWORD(lp);
        int screen_y = (short)HIWORD(lp);
        BOOL ctrl = (GetKeyState(VK_CONTROL) & 0x8000);
        CLOG("[CARET] WM_LBUTTONDOWN ctrl=%d screen=(%d,%d) preview=%d caret_active=%d\n",
             (int)ctrl, screen_x, screen_y,
             g_preview.hwnd != NULL, g_caret_active);

        /* Con la finestra ancorata aperta un click sulla main ha sempre la
         * precedenza, con o senza Ctrl: applica il paragrafo in edit
         * (come Ctrl+S) se ci sono modifiche, altrimenti la chiude (come
         * Esc). Il click e' consumato: nessuna riapertura, che richiede lo
         * stato IDLE, raggiunto solo al termine asincrono dell'apply
         * (handle_edit_applied). */
        if (preview_try_apply_on_main_click())
            return 0;
        if (preview_try_escape_on_main_click())
            return 0;

        /* HTML/Markdown: nessun caret inline ne' anteprima per ora. Il click
         * e' costruito sugli indici-paragrafo OOXML (data-ld-paragraph-index),
         * che questi documenti non hanno. */
        if (g_doc && ld_is_html_doc(g_doc) != 0)
            return 0;

        if (ctrl) {
            /* Ctrl+Click -> anteprima modale */
            caret_close();
            if (g_doc && g_doc_state == DOC_STATE_IDLE) {
                sync_view_scale();
                RECT rc_page, rc_shadow;
                layout_page_rect(g_doc_h, &rc_page, &rc_shadow);
                double inv_zoom = (g_zoom > 0.0f) ? (1.0 / g_zoom) : 1.0;
                int page_x = (int)(screen_x * inv_zoom) - rc_page.left;
                int page_y = (int)(screen_y * inv_zoom) - rc_page.top;
                request_hit_test_for_preview(page_x, page_y, 1, screen_y);
            }
            return 0;
        }
        /* Click sinistro -> caret inline */
        return viewer_on_lbuttondown(hwnd, lp);
    }

    case WM_KEYDOWN:
        /* Ctrl+S con l'anteprima aperta: esegue l'Applica della preview.
         * La finestra di anteprima e' modeless, quindi il focus puo' essere
         * sulla main; senza questo ramo la shortcut funzionerebbe solo con
         * il focus sulla preview. */
        if (g_preview.hwnd && wp == 'S' &&
            (GetKeyState(VK_CONTROL) & 0x8000)) {
            preview_try_apply_shortcut();
            return 0;
        }
        if (g_caret_active) {
            caret_on_key((int)wp);
            return 0;
        }
        break;

    case WM_CHAR:
        if (g_caret_active) {
            caret_on_wchar((WCHAR)wp);
            return 0;
        }
        break;

    case WM_TIMER:
        if (wp == LD_CARET_TIMER_ID) {
            caret_on_timer();
            return 0;
        }
        break;

    /* ---- Pan con tasto centrale (o trascinamento col tasto destro non
     * gestito altrove): sposta il contenuto via scroll_x/scroll, cioe' in
     * coordinate di LAYOUT. Nessun re-render: clip, scrollbar e ancoraggio
     * dello zoom restano coerenti, e vale identico per GDI e D2D. ---- */
    case WM_SETCURSOR:
        return viewer_on_setcursor(hwnd, wp, lp);

    case WM_MBUTTONDOWN:
        return viewer_on_mbuttondown(hwnd, lp);

    case WM_MOUSEMOVE:
        return viewer_on_mousemove(hwnd, wp, lp);

    case WM_MBUTTONUP:
        return viewer_on_mbuttonup(hwnd);

    case WM_CAPTURECHANGED:
        viewer_on_capturechanged();
        return 0;

    case WM_VSCROLL:
        viewer_on_vscroll(hwnd, wp);
        preview_sync_scroll_pos();
        break;

    case WM_MOUSEWHEEL:
        viewer_on_mousewheel(hwnd, wp, lp);
        preview_sync_scroll_pos();
        break;

    /* WM_RBUTTONDBLCLK: doppio click destro su paragrafo -> apre editor OOXML.
     * Converte coordinate schermo (pixel) -> coordinate pagina litedocx (layout a zoom 1.0).
     * litedocx riceve visual padding via ld_set_visual_padding(18,6) e il suo hit-test
     * usa coordinate relative alla pagina INCLUSO il visual padding.
     * FIX: senza CS_DBLCLKS nella window class, WM_RBUTTONDBLCLK non verrebbe mai generato. */
    case WM_RBUTTONDBLCLK: {
        DLOG("[RDBLCLK] WM_RBUTTONDBLCLK received, g_doc=%p g_doc_state=%d\n", g_doc, g_doc_state);
        /* Il doppio click destro apre l'editor OOXML: chiude prima l'eventuale caret. */
        caret_close();
        /* Editor OOXML solo per i DOCX: HTML/Markdown non hanno paragrafi OOXML. */
        if (g_doc && ld_is_html_doc(g_doc) != 0) {
            DLOG("[RDBLCLK] IGNORED: documento HTML/Markdown (editor OOXML solo per DOCX)\n");
            return 0;
        }
        if (g_doc && g_doc_state == DOC_STATE_IDLE) {
            int screen_x = (short)LOWORD(lp);
            int screen_y = (short)HIWORD(lp);
            
            /* Converti coordinate schermo -> coordinate pagina (layout a zoom 1.0).
             * litedocx hit-test si aspetta coordinate pagina INCLUSO visual padding (18,6). */
            sync_view_scale();
            
            RECT rc_page, rc_shadow;
            layout_page_rect(g_doc_h, &rc_page, &rc_shadow);
            
            double inv_zoom = (g_zoom > 0.0f) ? (1.0 / g_zoom) : 1.0;
            int page_x = (int)(screen_x * inv_zoom) - rc_page.left;
            int page_y = (int)(screen_y * inv_zoom) - rc_page.top;
            
            DLOG("[RDBLCLK] screen=(%d,%d) page=(%d,%d) zoom=%.2f page_rect=(%ld,%ld)\n",
                    screen_x, screen_y, page_x, page_y, g_zoom,
                    rc_page.left, rc_page.top);
            
#if D2D_DEBUG_LOGS
            /* Diagnostic-only synchronous hit tests: they duplicate the
             * async request below, so production builds skip them entirely. */
            ld_paragraph_hit hit_sync;
            char *text_sync = NULL;
            int got_sync = ld_paragraph_hit_test(g_doc, page_x, page_y, &hit_sync, &text_sync);
            DLOG("[RDBLCLK][SYNC page] got=%d hit.index=%d text=%p\n",
                    got_sync, got_sync ? hit_sync.index : -1, text_sync);
            if (text_sync) ld_free_string(text_sync);
            
            int doc_x = page_x - LAYOUT_VISUAL_PADDING_X;
            int doc_y = page_y - LAYOUT_VISUAL_MARGIN_Y;
            int got_sync2 = ld_paragraph_hit_test(g_doc, doc_x, doc_y, &hit_sync, &text_sync);
            DLOG("[RDBLCLK][SYNC page-vpad] got=%d hit.index=%d text=%p\n",
                    got_sync2, got_sync2 ? hit_sync.index : -1, text_sync);
            if (text_sync) ld_free_string(text_sync);
#endif
            
            /* Usa coordinate pagina per l'async (litedocx si aspetta questo) */
            request_hit_test(page_x, page_y);
        } else {
            DLOG("[RDBLCLK] IGNORED: g_doc=%p g_doc_state=%d (expected 0=IDLE)\n", g_doc, g_doc_state);
        }
        return 0;
    }

    case WM_APP_DOC_READY:
        apply_loaded_doc((unsigned)wp, (void *)lp);
        return 0;

    case WM_APP_RENDER_DONE:
        on_render_done((void *)lp, (int)wp);
        return 0;

    case WM_APP_HIT_RESULT:
        handle_hit_result((HitResult *)lp);
        return 0;

    case WM_APP_RUN_HIT_RESULT:
        handle_run_hit_result((RunHitResult *)lp);
        return 0;

    case WM_APP_PARA_XML_READY:
        handle_para_xml_ready((ParaXmlResult *)lp);
        return 0;

    case WM_APP_EDIT_APPLIED:
        handle_edit_applied((EditResult *)lp);
        return 0;

    case WM_APP_RELAYOUT_LOCAL:
        handle_relayout_local((LocalRelayout *)lp);
        return 0;

    case WM_COMMAND:
        viewer_on_command(hwnd, wp);
        return 0;

    case WM_CLOSE:
        /* Shutdown ordinato: l'anteprima e' modeless e puo' essere ancora
         * aperta. Va chiusa PRIMA che la finestra principale venga distrutta
         * e g_doc liberato. g_shutdown impedisce a preview_teardown() di
         * riprendere render/invalidare la main durante la chiusura. */
        g_shutdown = 1;
        close_document_preview();
        /* DefWindowProc(WM_CLOSE) -> DestroyWindow; il fallthrough finale
         * ritornerebbe 0 lasciando la finestra aperta. */
        return DefWindowProcW(hwnd, msg, wp, lp);

    case WM_DESTROY:
        viewer_on_destroy();
        break;

    default:
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    return 0;
}

int WINAPI WinMain(HINSTANCE inst, HINSTANCE prev, LPSTR cmd, int show)
{
    WNDCLASSEXW wc;
    HWND hwnd;
    MSG msg;
    HMENU menu, filemenu;

    DLOG("[RENDERER] kind=d2d\n");

    {
        INITCOMMONCONTROLSEX icc;
        icc.dwSize = sizeof(icc);
        icc.dwICC = ICC_TAB_CLASSES | ICC_BAR_CLASSES;
        InitCommonControlsEx(&icc);
    }

    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize = sizeof(wc);
    /* CS_DBLCLKS: abilita i doppi click.
     * Sinistro -> anteprima del documento; destro -> editor OOXML del paragrafo. */
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = wnd_proc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_WINDOW + 1);
    wc.lpszClassName = L"D2DViewClass";
    RegisterClassExW(&wc);

    if (!start_worker())
        MessageBoxA(NULL,
                    "Impossibile avviare il thread di caricamento.\n"
                    "L'apertura dei file avverra' in modo sincrono.",
                    "Avviso", MB_OK | MB_ICONWARNING);

    menu = CreateMenu();
    filemenu = CreatePopupMenu();
    AppendMenuA(filemenu, MF_STRING, 100, "&Apri...\tCtrl+O");
    AppendMenuA(filemenu, MF_STRING, 101, "&Ricarica\tF5");
    AppendMenuA(filemenu, MF_STRING, 104, "Salva\tCtrl+S");
    AppendMenuA(filemenu, MF_STRING, 105, "Esporta &HTML...");
    AppendMenuA(filemenu, MF_SEPARATOR, 0, NULL);
    AppendMenuA(filemenu, MF_STRING, 102, "&Esci");
    AppendMenuA(menu, MF_POPUP, (UINT_PTR)filemenu, "&File");
    AppendMenuA(menu, MF_STRING, 103, "&?");

    layout_init(900, 700);

    hwnd = CreateWindowExW(0, L"D2DViewClass", L"d2dview",
                           WS_OVERLAPPEDWINDOW | WS_VSCROLL | WS_CLIPCHILDREN,
                           CW_USEDEFAULT, CW_USEDEFAULT, LAY->cw, LAY->ch,
                           NULL, menu, inst, NULL);
    if (!hwnd) return 1;

    ShowWindow(hwnd, SW_SHOWMAXIMIZED);
    UpdateWindow(hwnd);

    if (cmd && cmd[0]) {
        char path[MAX_PATH];
        char *p = cmd;
        if (*p == '"') {
            p++;
            lstrcpynA(path, p, sizeof(path));
            char *e = strchr(path, '"');
            if (e) *e = 0;
        } else {
            lstrcpynA(path, p, sizeof(path));
        }
        load_docx_file(path);
    }

    while (GetMessage(&msg, NULL, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessage(&msg);
    }
    return 0;
}