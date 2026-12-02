/*
 * viewer_preview.c - finestra modale di anteprima del documento (Direct2D).
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 *
 * L'anteprima riusa lo stesso documento gia' caricato (g_doc) e lo stesso
 * layout della finestra principale, ma lo disegna con un renderer Direct2D
 * separato e con una DocView propria (scroll e dimensioni indipendenti).
 * Nessuna modifica al documento: la finestra e' di sola lettura.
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
} PreviewState;

static PreviewState g_preview;
static int          g_preview_class_registered = 0;

static int preview_max_scroll(void)
{
    double content_h = (double)PAGE_TOP_GAP + (double)(g_preview.doc_h + 120);
    double view_h;
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;
    int    max_s;

    view_h = (double)g_preview.ch / zoom;
    max_s = (int)(content_h - view_h);
    return max_s < 0 ? 0 : max_s;
}

static void preview_update_page_left(void)
{
    double zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    /* Centra la pagina nel client della modale, mantenendo la stessa
     * larghezza non scalata usata dal layout della finestra principale. */
    g_preview.page_left_doc =
        ((double)g_preview.cw - (double)g_preview.page_w * zoom) / (2.0 * zoom);
}

static void preview_update_scrollbar(void)
{
    SCROLLINFO si;
    int        page_h;
    double     zoom = g_preview.zoom > 0.0f ? (double)g_preview.zoom : 1.0;

    if (!g_preview.hwnd)
        return;

    page_h = (int)((double)g_preview.ch / zoom);
    if (page_h < 1)
        page_h = 1;

    ZeroMemory(&si, sizeof(si));
    si.cbSize = sizeof(si);
    si.fMask  = SIF_RANGE | SIF_PAGE | SIF_POS;
    si.nMin   = 0;
    si.nMax   = PAGE_TOP_GAP + g_preview.doc_h + 120 - 1;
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
        return 0;

    case WM_SIZE:
        g_preview.cw = LOWORD(lp);
        g_preview.ch = HIWORD(lp);
        preview_update_page_left();
        if (g_preview.scroll > preview_max_scroll())
            g_preview.scroll = preview_max_scroll();
        preview_update_scrollbar();
        InvalidateRect(hwnd, NULL, FALSE);
        return 0;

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
        r->vtbl->FillRect(r, 0, 0, g_preview.cw, g_preview.ch,
                          RGB(240, 240, 242));

        view.cw = g_preview.cw;
        view.ch = g_preview.ch;
        view.scroll = g_preview.scroll;
        view.scroll_x = 0;
        view.page_w = g_preview.page_w;
        view.page_left_doc = g_preview.page_left_doc;
        view.zoom = (double)zoom;

        /* Se un render fosse in corso (non dovrebbe, la modale si apre solo
         * da idle) document_draw_view mostra la pagina bianca invece di
         * leggere un DOM a meta'. */
        document_draw_view(g_doc, r, &view, g_preview.doc_h, g_render_busy,
                           zoom > 0.0f ? 1.0f / zoom : 1.0f);

        r->vtbl->Present(r, hdc, g_preview.cw, g_preview.ch);
        r->vtbl->ResetTransform(r);
        EndPaint(hwnd, &ps);
        return 0;
    }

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

    case WM_KEYDOWN:
        switch (wp)
        {
        case VK_ESCAPE:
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
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        if (g_preview.renderer)
        {
            g_preview.renderer->vtbl->Destroy(g_preview.renderer);
            g_preview.renderer = NULL;
        }
        g_preview.hwnd = NULL;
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

/* Apre la finestra modale con il documento completo, disegnato dallo stesso
 * layout della finestra principale tramite un renderer Direct2D dedicato. */
void show_document_preview(void)
{
    RECT rc_main;
    int  w, h, x, y;
    int  quit = 0;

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
    w = rc_main.right - rc_main.left;
    h = rc_main.bottom - rc_main.top;
    if (w < 640) w = 640;
    if (w > 1200) w = 1200;
    if (h < 480) h = 480;
    if (h > 900) h = 900;

    GetWindowRect(g_hwnd, &rc_main);
    x = rc_main.left + ((rc_main.right - rc_main.left) - w) / 2;
    y = rc_main.top + ((rc_main.bottom - rc_main.top) - h) / 2;
    if (x < 0) x = 0;
    if (y < 0) y = 0;

    g_preview.cw = w;
    g_preview.ch = h;
    g_preview.scroll = 0;
    g_preview.page_w = LAY->page_w > 0 ? LAY->page_w : 800;
    g_preview.zoom = g_zoom > 0.0f ? g_zoom : 1.0f;
    g_preview.doc_h = g_doc_h;
    preview_update_page_left();

    g_doc_state = DOC_STATE_EDITOR;

    if (!CreateWindowExW(WS_EX_DLGMODALFRAME, PREVIEW_CLASS_NAME,
                         L"Documento - anteprima",
                         WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_VSCROLL,
                         x, y, w, h, g_hwnd, NULL,
                         GetModuleHandle(NULL), NULL))
    {
        if (g_preview.renderer)
        {
            g_preview.renderer->vtbl->Destroy(g_preview.renderer);
            g_preview.renderer = NULL;
        }
        g_doc_state = DOC_STATE_IDLE;
        return;
    }

    EnableWindow(g_hwnd, FALSE);
    ShowWindow(g_preview.hwnd, SW_SHOWNORMAL);
    SetForegroundWindow(g_preview.hwnd);
    SetFocus(g_preview.hwnd);

    for (;;)
    {
        MSG msg;
        int r = GetMessageW(&msg, NULL, 0, 0);
        if (r == 0)
        {
            quit = 1;
            break;
        }
        if (r == -1)
            break;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (!g_preview.hwnd)
            break;
    }

    if (g_preview.hwnd)
    {
        DestroyWindow(g_preview.hwnd);
        g_preview.hwnd = NULL;
    }
    if (g_preview.renderer)
    {
        g_preview.renderer->vtbl->Destroy(g_preview.renderer);
        g_preview.renderer = NULL;
    }

    EnableWindow(g_hwnd, TRUE);
    SetForegroundWindow(g_hwnd);

    if (quit)
    {
        g_doc_state = DOC_STATE_IDLE;
        PostQuitMessage(0);
        return;
    }

    g_doc_state = DOC_STATE_IDLE;
    InvalidateRect(g_hwnd, NULL, FALSE);
    resume_pending_render();
}
