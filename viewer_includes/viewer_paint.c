/*
 * viewer_paint.c - disegno del frame (WM_PAINT).
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 */

static void capture_last_frame(int w, int h)
{
    /* Invariante: durante apply/render il paint puo' mostrare un frame
     * vuoto/intermedio; non deve mai sovrascrivere l'ultimo frame valido.
     * Senza documento non c'e' nulla di valido da salvare: altrimenti una
     * finestra ancora vuota (es. primo paint prima del load) diventerebbe
     * il "last frame" e verrebbe riusata durante il render successivo. */
    if (!g_doc || g_render_busy || g_doc_state == DOC_STATE_APPLYING)
        return;

    HDC screen = GetDC(g_hwnd);
    if (!g_last_frame_dc)
        g_last_frame_dc = CreateCompatibleDC(screen);
    if (g_last_frame_bmp && (g_last_frame_w != w || g_last_frame_h != h))
    {
        DeleteObject(g_last_frame_bmp);
        g_last_frame_bmp = NULL;
    }
    if (!g_last_frame_bmp)
    {
        g_last_frame_bmp = CreateCompatibleBitmap(screen, w, h);
        SelectObject(g_last_frame_dc, g_last_frame_bmp);
        g_last_frame_w = w;
        g_last_frame_h = h;
    }
    BitBlt(g_last_frame_dc, 0, 0, w, h, screen, 0, 0, SRCCOPY);
    DLOG("[PAINT] last frame captured %dx%d\n", w, h);
    ReleaseDC(g_hwnd, screen);
}

static void viewer_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    /* Fase 2: WM_PAINT porta gia' il rettangolo sporco. Se il renderer
     * supporta BeginDrawEx/PresentEx si ridisegna/presenta solo quello. */
    RECT dirty = ps.rcPaint;
    RECT rc_client = {0, 0, LAY->cw, LAY->ch};
    if (IsRectEmpty(&dirty)) {
        EndPaint(hwnd, &ps);
        return;
    }
    {
        RECT clipped;
        if (IntersectRect(&clipped, &dirty, &rc_client))
            dirty = clipped;
        else
            dirty = rc_client;
    }

    /* La toolbar e' una child window: il paint del viewer copre solo
     * l'area sotto di essa. Un dirty che parte dalla toolbar e arriva a
     * fondo schermo e' quindi un frame completo del documento, anche se
     * ps.rcPaint non parte da y=0. */
    int full_paint = (dirty.left <= 0 && dirty.top <= TOOLBAR_HEIGHT &&
                      dirty.right >= LAY->cw && dirty.bottom >= LAY->ch);
    int doc_unsafe = g_render_busy || g_doc_state == DOC_STATE_APPLYING;
    /* Con caret attivo l'overlay puo' uscire dal dirty: per ora si
     * ridisegna tutto (il caret invalida comunque l'intera finestra). */
    int partial = !full_paint && !doc_unsafe && !g_caret_active &&
                  g_renderer && g_renderer->vtbl->BeginDrawEx &&
                  g_renderer->vtbl->PresentEx;
    const RECT *dirty_ptr = partial ? &dirty : NULL;

    DLOG("[PAINT] zoom=%.2f g_render_busy=%d g_doc=%p scroll=%d cw=%d ch=%d dirty=(%ld,%ld,%ld,%ld) partial=%d\n",
            g_zoom, g_render_busy, g_doc, LAY->scroll, LAY->cw, LAY->ch,
            dirty.left, dirty.top, dirty.right, dirty.bottom, partial);

    if (!g_renderer) {
        DLOG("[PAINT] ERROR: g_renderer is NULL!\n");
        RECT rc_all = {0, 0, LAY->cw, LAY->ch};
        FillRect(hdc, &rc_all, (HBRUSH)(COLOR_WINDOW + 1));
        EndPaint(hwnd, &ps);
        return;
    }

    /* UX: finche' il documento non e' di nuovo disegnabile, mostra
     * l'ultimo frame valido invece della pagina bianca. Il frame e'
     * riusato solo se la bitmap esiste e le dimensioni corrispondono
     * a quelle correnti (resize/cambio documento: niente riuso).
     * Il BitBlt avviene direttamente sulla finestra PRIMA di BeginDraw:
     * il renderer D2D esegue Clear() in BeginDraw e riversa i comandi
     * su memdc in EndDraw, quindi un BitBlt fatto nel mezzo verrebbe
     * sovrascritto e la finestra resterebbe vuota. */
    if (doc_unsafe && g_last_frame_bmp &&
        g_last_frame_w == LAY->cw && g_last_frame_h == LAY->ch)
    {
        BitBlt(hdc, 0, 0, LAY->cw, LAY->ch, g_last_frame_dc, 0, 0, SRCCOPY);
        DLOG("[PAINT] doc_unsafe: riuso last frame %dx%d\n", LAY->cw, LAY->ch);
        EndPaint(hwnd, &ps);
        return;
    }

    DLOG("[PAINT] g_renderer OK, calling BeginDraw...\n");
    int began = partial
        ? g_renderer->vtbl->BeginDrawEx(g_renderer, hwnd, LAY->cw, LAY->ch, dirty_ptr)
        : g_renderer->vtbl->BeginDraw(g_renderer, hwnd, LAY->cw, LAY->ch);
    if (!began) {
        DLOG("[PAINT] ERROR: BeginDraw failed!\n");
        RECT rc_all = {0, 0, LAY->cw, LAY->ch};
        FillRect(hdc, &rc_all, (HBRUSH)(COLOR_WINDOW + 1));
        EndPaint(hwnd, &ps);
        return;
    }
    DLOG("[PAINT] BeginDraw OK\n");

    /* UX: finche' il documento non e' di nuovo disegnabile, mostra
     * l'ultimo frame valido invece della pagina bianca (vedi sopra). */
    if (doc_unsafe)
    {
        /* Nessun frame riusabile: qui sotto verra' disegnata la pagina
         * bianca. Segnala che la finestra non e' piu' affidabile, cosi'
         * il prossimo render done invalida tutto invece del solo blocco. */
        DLOG("[PAINT] doc_unsafe senza last frame riusabile: frame incompleto\n");
        g_paint_blanked = 1;
    }

    /* D2D: zoom == sola trasformazione di scala applicata dal renderer.
     * Stesso meccanismo dell'esempio di riferimento funzionante
     * (esempio_zoom_d2d.c), SENZA lo spostamento (dx/dy) del root del
     * blocco di testo: matrice puramente scalare, ancorata all'origine.
     *   - il layout NON viene toccato (LAY->zoom resta 1.0): niente
     *     re-render, niente riposizionamento del blocco, niente
     *     duplicazione del testo;
     *   - il renderer scala coordinate e font al momento del disegno
     *     (d_zoom, vedi renderer_d2d.c: FillRect/FrameRect/DrawText/...).
     * ATTENZIONE: questo ramo NON deve uscire da WM_PAINT: deve
     * proseguire con document_draw -> Present (EndDraw + BitBlt) ->
     * EndPaint, altrimenti la pagina resta vuota e si genera un loop
     * di repaint (EndPaint mai chiamato). */
    {
        /* Riallinea il pan orizzontale ai limiti della nuova scala:
         * la larghezza del viewport in px di layout dipende dallo zoom. */
        sync_view_scale();
        layout_clamp_scroll_x();
        DLOG("[PAINT] SetTransform zoom=%.2f\n", g_zoom);
        g_renderer->vtbl->SetTransform(g_renderer,
                                       g_zoom, 0.0f,
                                       0.0f, g_zoom,
                                       0.0f, 0.0f);
    }

    /* Sfondo scrivania: in un frame parziale solo l'area sporca (il resto
     * del back buffer resta il frame precedente e non viene presentato). */
    DLOG("[PAINT] FillRect desktop bg\n");
    if (partial)
        g_renderer->vtbl->FillRect(g_renderer, dirty.left, dirty.top,
                                   dirty.right - dirty.left,
                                   dirty.bottom - dirty.top,
                                   RGB(240, 240, 242));
    else
        g_renderer->vtbl->FillRect(g_renderer, 0, 0, LAY->cw, LAY->ch,
                                   RGB(240, 240, 242));

    /* Fase 3: la geometria di paint vive in func_gdi/document.c.
     * Se un render e' in corso il documento viene modificato dal worker:
     * document_draw non chiama ld_draw e mostra la pagina bianca.
     * clip_scale = 1/zoom: il renderer scala il disegno, quindi l'area
     * logica che copre il viewport e' piu' grande quando zoom < 1. */
    DLOG("[PAINT] calling document_draw g_doc=%p g_doc_h=%d g_render_busy=%d clip_scale=%.2f\n",
            g_doc, g_doc_h, g_render_busy, g_zoom > 0.0f ? 1.0f / g_zoom : 1.0f);
    /* Durante un apply (editor o caret) il worker sta mutando il DOM:
     * chiamare ld_draw ora leggerebbe un albero a meta' (garbage/crash).
     * Con doc_unsafe document_draw mostra la pagina bianca: qui si
     * arriva solo se non c'e' un frame salvato riusabile (bitmap assente
     * o dimensioni non corrispondenti), comportamento invariato. */
    {
        RECT doc_clip;
        const RECT *doc_clip_ptr = NULL;
        if (partial) {
            /* ps.rcPaint e' in pixel finestra: il renderer applica lo zoom,
             * quindi si torna in coordinate documento togliendo l'origine
             * del contenuto (stessa mappatura di document_draw_view). */
            double z = g_zoom > 0.0f ? (double)g_zoom : 1.0;
            RECT content;
            layout_content_rect(g_doc_h, &content);
            doc_clip.left = (LONG)(dirty.left / z) - content.left;
            doc_clip.top = (LONG)(dirty.top / z) - content.top;
            doc_clip.right = (LONG)(dirty.right / z) + 1 - content.left;
            doc_clip.bottom = (LONG)(dirty.bottom / z) + 1 - content.top;
            doc_clip_ptr = &doc_clip;
        }
        document_draw_clip(g_doc, g_renderer, g_doc_h,
                           doc_unsafe,
                           g_zoom > 0.0f ? 1.0f / g_zoom : 1.0f,
                           doc_clip_ptr);
    }
    DLOG("[PAINT] document_draw returned\n");

    /* Overlay del caret: disegnato con lo stesso renderer D2D della pagina,
     * prima di Present, cosi' l'anteprima del run modificato usa la stessa
     * baseline DirectWrite del documento (il vecchio overlay GDI la
     * spostava di pochi pixel verso l'alto). */
    caret_draw(g_renderer);

    DLOG("[PAINT] calling Present...\n");
    if (partial)
        g_renderer->vtbl->PresentEx(g_renderer, hdc, LAY->cw, LAY->ch, dirty_ptr);
    else
        g_renderer->vtbl->Present(g_renderer, hdc, LAY->cw, LAY->ch);
    DLOG("[PAINT] Present returned\n");
    /* Riporta il renderer a scala 1.0 (la trasformata viene reimpostata
     * a ogni WM_PAINT prima dei draw). */
    g_renderer->vtbl->ResetTransform(g_renderer);
    if (!doc_unsafe && !partial)
        g_paint_blanked = 0;
    /* Aggiorna il frame salvato solo con un contenuto stabile: mai con
     * la pagina vuota/intermedia mostrata mentre doc_unsafe, ne' dopo un
     * frame incompleto (g_paint_blanked), che potrebbe aver lasciato un
     * buco nella finestra. */
    if (!doc_unsafe && !partial && g_doc && !g_paint_blanked)
        capture_last_frame(LAY->cw, LAY->ch);
    EndPaint(hwnd, &ps);
}