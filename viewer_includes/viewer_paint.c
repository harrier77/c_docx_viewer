/*
 * viewer_paint.c - disegno del frame (WM_PAINT).
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 */

static void capture_last_frame(int w, int h)
{
    /* Invariante: durante apply/render il paint puo' mostrare un frame
     * vuoto/intermedio; non deve mai sovrascrivere l'ultimo frame valido. */
    if (g_render_busy || g_doc_state == DOC_STATE_APPLYING)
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
    ReleaseDC(g_hwnd, screen);
}

static void viewer_paint(HWND hwnd)
{
    PAINTSTRUCT ps;
    HDC hdc = BeginPaint(hwnd, &ps);

    DLOG("[PAINT] zoom=%.2f g_render_busy=%d g_doc=%p scroll=%d cw=%d ch=%d\n",
            g_zoom, g_render_busy, g_doc, LAY->scroll, LAY->cw, LAY->ch);

    if (!g_renderer) {
        DLOG("[PAINT] ERROR: g_renderer is NULL!\n");
        RECT rc_all = {0, 0, LAY->cw, LAY->ch};
        FillRect(hdc, &rc_all, (HBRUSH)(COLOR_WINDOW + 1));
        EndPaint(hwnd, &ps);
        return;
    }
    DLOG("[PAINT] g_renderer OK, calling BeginDraw...\n");
    if (!g_renderer->vtbl->BeginDraw(g_renderer, hwnd, LAY->cw, LAY->ch)) {
        DLOG("[PAINT] ERROR: BeginDraw failed!\n");
        RECT rc_all = {0, 0, LAY->cw, LAY->ch};
        FillRect(hdc, &rc_all, (HBRUSH)(COLOR_WINDOW + 1));
        EndPaint(hwnd, &ps);
        return;
    }
    DLOG("[PAINT] BeginDraw OK\n");

    /* Documento non disegnabile in questo paint: il worker lo sta
     * modificando (render/relayout in corso, g_render_busy) o sta
     * applicando una modifica (DOC_STATE_APPLYING). In entrambi i casi
     * ld_draw leggerebbe un albero a meta', quindi si tiene visibile
     * l'ultimo frame stabile invece della pagina vuota/intermedia. */
    int doc_unsafe = g_render_busy || g_doc_state == DOC_STATE_APPLYING;

    /* UX: finche' il documento non e' di nuovo disegnabile, mostra
     * l'ultimo frame valido invece della pagina bianca. Il frame e'
     * riusato solo se la bitmap esiste e le dimensioni corrispondono
     * a quelle correnti (resize/cambio documento: niente riuso). */
    if (doc_unsafe && g_last_frame_bmp &&
        g_last_frame_w == LAY->cw && g_last_frame_h == LAY->ch)
    {
        HDC target = (HDC)g_renderer->vtbl->GetNativeTarget(g_renderer);
        if (target)
            BitBlt(target, 0, 0, LAY->cw, LAY->ch, g_last_frame_dc, 0, 0, SRCCOPY);
        g_renderer->vtbl->Present(g_renderer, hdc, LAY->cw, LAY->ch);
        g_renderer->vtbl->ResetTransform(g_renderer);
        EndPaint(hwnd, &ps);
        return;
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

    /* Sfondo scrivania */
    DLOG("[PAINT] FillRect desktop bg\n");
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
    document_draw(g_doc, g_renderer, g_doc_h,
                  doc_unsafe,
                  g_zoom > 0.0f ? 1.0f / g_zoom : 1.0f);
    DLOG("[PAINT] document_draw returned\n");

    /* Overlay del caret: disegnato con lo stesso renderer D2D della pagina,
     * prima di Present, cosi' l'anteprima del run modificato usa la stessa
     * baseline DirectWrite del documento (il vecchio overlay GDI la
     * spostava di pochi pixel verso l'alto). */
    caret_draw(g_renderer);

    DLOG("[PAINT] calling Present...\n");
    g_renderer->vtbl->Present(g_renderer, hdc, LAY->cw, LAY->ch);
    DLOG("[PAINT] Present returned\n");
    /* Riporta il renderer a scala 1.0 (la trasformata viene reimpostata
     * a ogni WM_PAINT prima dei draw). */
    g_renderer->vtbl->ResetTransform(g_renderer);
    /* Aggiorna il frame salvato solo con un contenuto stabile: mai con
     * la pagina vuota/intermedia mostrata mentre doc_unsafe. Alla fine
     * del render/apply si torna qui con doc_unsafe = 0 e si cattura il
     * nuovo frame (anche in caso di errore, dove lo stato e' gia'
     * tornato IDLE/EDITOR prima dell'InvalidateRect). */
    if (!doc_unsafe)
        capture_last_frame(LAY->cw, LAY->ch);
    EndPaint(hwnd, &ps);
}