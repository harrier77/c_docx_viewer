/*
 * viewer_layout_ui.c - finestra modale per cambiare il padding orizzontale
 * di layout (LAYOUT_PADDING_X) a runtime.
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 *
 * La finestra e' MODALE BLOCCANTE: disabilita la finestra principale
 * (EnableWindow(g_hwnd, FALSE)) e gira un proprio loop di messaggi, esattamente
 * come l'editor di paragrafo (viewer_editor_ui.c). All'Applica:
 *   - layout_set_padding_x(valore) aggiorna lo stato globale di Layout;
 *   - viewer_relayout_all() riformatta tutto (request_render con la nuova
 *     larghezza di layout);
 *   - la finestra viene distrutta e la main riabilitata.
 * All'Annulla: si distrugge senza toccare lo stato, nessun re-render.
 *
 * NOTA: questo file viene incluso da maind2dv.c (unity build), quindi NON
 * deve ri-includere <windows.h> / <commctrl.h>: sono gia' inclusi in cima
 * al TU principale. Ri-includerli in mezzo al TU corrompe lo stato del
 * traduttore (guard di inclusione, ri-definizione di tipi/macros).
 */

/* ------------------------- IDs controlli (unici nel TU) ------------------------- */
#define IDC_LAYOUT_HINT     3001
#define IDC_LAYOUT_PADX     3002
#define IDC_LAYOUT_APPLY    3003
#define IDC_LAYOUT_CANCEL   3004

#define LD_LAYOUT_EDIT_CLASS L"LDLayoutEditClass"

static int  g_layout_class_registered = 0;
static HWND g_layout_hwnd      = NULL;  /* finestra modale aperta */
static HWND g_layout_ctl_edit  = NULL;  /* EDIT numerico */

/* Prototipo dell'entry point di re-render (definito in viewer_render.c,
 * incluso prima nel TU) e dei getter/setter di layout (func_gdi/layout.h). */
void viewer_relayout_all(void);

/* ------------------------- procedura della finestra ------------------------- */

static LRESULT CALLBACK layout_editor_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg)
    {
    case WM_CREATE:
        g_layout_hwnd = hwnd;

        /* Hint: spiega cosa fa il campo. */
        CreateWindowExW(0, L"STATIC",
            L"Padding orizzontale di layout (px).\n"
            L"Piu alto = margine bianco interno Piu ampio (testo Piu stretto).\n"
            L"Applica per riformattare l'intero documento.",
            WS_CHILD | WS_VISIBLE,
            0, 0, 10, 10, hwnd, (HMENU)(UINT_PTR)IDC_LAYOUT_HINT,
            GetModuleHandle(NULL), NULL);

        /* Campo EDIT con l'attuale padding (input libero: niente validazione
         * all'apertura; il setter di layout accetta il valore e layout_content_width()
         * clampa comunque a 1). */
        g_layout_ctl_edit = CreateWindowExW(
            WS_EX_CLIENTEDGE, L"EDIT", L"",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | ES_NUMBER | ES_AUTOHSCROLL,
            0, 0, 10, 10, hwnd, (HMENU)(UINT_PTR)IDC_LAYOUT_PADX,
            GetModuleHandle(NULL), NULL);
        {
            char buf[16];
            sprintf(buf, "%d", layout_get_padding_x());
            SetWindowTextA(g_layout_ctl_edit, buf);
        }

        CreateWindowExW(0, L"BUTTON", L"Annulla",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, 0, 10, 10, hwnd, (HMENU)(UINT_PTR)IDC_LAYOUT_CANCEL,
            GetModuleHandle(NULL), NULL);
        CreateWindowExW(0, L"BUTTON", L"Applica",
            WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_PUSHBUTTON,
            0, 0, 10, 10, hwnd, (HMENU)(UINT_PTR)IDC_LAYOUT_APPLY,
            GetModuleHandle(NULL), NULL);

        /* Font di default sui controlli. */
        {
            HWND hint = GetDlgItem(hwnd, IDC_LAYOUT_HINT);
            HWND ba   = GetDlgItem(hwnd, IDC_LAYOUT_APPLY);
            HWND bc   = GetDlgItem(hwnd, IDC_LAYOUT_CANCEL);
            HFONT hfont = (HFONT)SendMessageW(hint, WM_GETFONT, 0, 0);
            if (!hfont)
                hfont = (HFONT)GetStockObject(DEFAULT_GUI_FONT);
            if (hint) SendMessageW(hint, WM_SETFONT, (WPARAM)hfont, TRUE);
            if (ba)   SendMessageW(ba,   WM_SETFONT, (WPARAM)hfont, TRUE);
            if (bc)   SendMessageW(bc,   WM_SETFONT, (WPARAM)hfont, TRUE);
        }
        return 0;

    case WM_SIZE:
    {
        RECT rc;
        int cw, ch, margin = 12, button_w = 96, button_h = 28;
        int edit_y, edit_h;
        GetClientRect(hwnd, &rc);
        cw = rc.right - rc.left;
        ch = rc.bottom - rc.top;

        edit_y = margin;
        edit_h = 26;
        if (g_layout_ctl_edit)
            MoveWindow(g_layout_ctl_edit, margin, edit_y,
                       cw - margin * 2, edit_h, TRUE);

        {
            HWND hint = GetDlgItem(hwnd, IDC_LAYOUT_HINT);
            HWND ba   = GetDlgItem(hwnd, IDC_LAYOUT_APPLY);
            HWND bc   = GetDlgItem(hwnd, IDC_LAYOUT_CANCEL);
            int hint_y = edit_y + edit_h + 6;

            if (ba)
                MoveWindow(ba, cw - margin * 2 - button_w * 2 + 8,
                           ch - margin - button_h, button_w, button_h, TRUE);
            if (bc)
                MoveWindow(bc, cw - margin - button_w,
                           ch - margin - button_h, button_w, button_h, TRUE);
            if (hint)
                MoveWindow(hint, margin, hint_y,
                           cw - margin * 2,
                           ch - hint_y - button_h - margin, TRUE);
        }
        }
        return 0;

    case WM_COMMAND:
        switch (LOWORD(wp))
        {
        case IDC_LAYOUT_APPLY:
        {
            char buf[32];
            int val;
            GetWindowTextA(g_layout_ctl_edit, buf, sizeof(buf));
            val = atoi(buf);
            /* Input libero: il setter applica il valore e la formula di
             * layout_content_width() clampa comunque a 1. Valore vuoto ->
             * atoi restituisce 0 (padding minimo valido). */
            layout_set_padding_x(val);
            /* Riformatta tutto col nuovo padding (richiede un re-render). */
            viewer_relayout_all();
            DestroyWindow(hwnd);
            return 0;
        }
        case IDC_LAYOUT_CANCEL:
            DestroyWindow(hwnd);
            return 0;
        }
        break;

    case WM_CLOSE:
        /* La X equivale ad Annulla: nessun re-render. */
        DestroyWindow(hwnd);
        return 0;

    case WM_DESTROY:
        g_layout_hwnd = NULL;
        g_layout_ctl_edit = NULL;
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static void ensure_layout_class(void)
{
    WNDCLASSEXW wc;
    if (g_layout_class_registered)
        return;
    ZeroMemory(&wc, sizeof(wc));
    wc.cbSize        = sizeof(wc);
    wc.style         = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc   = layout_editor_proc;
    wc.hInstance     = GetModuleHandle(NULL);
    wc.hCursor       = LoadCursor(NULL, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    wc.lpszClassName = LD_LAYOUT_EDIT_CLASS;
    RegisterClassExW(&wc);
    g_layout_class_registered = 1;
}

/* ------------------------- apertura modale bloccante ------------------------- */

/* Apre la finestra modale (bloccante) per impostare il padding orizzontale di
 * layout. Al rientro, se l'utente ha premuto Applica, il documento e' gia'
 * stato riformattato (viewer_relayout_all). Chiama solo dal thread UI. */
void show_layout_dialog(HWND owner)
{
    RECT rc_main;
    int w = 320, h = 200, x, y;
    HWND hwnd;
    MSG msg;
    int quit = 0;
    static ACCEL accels[2];

    if (g_layout_hwnd)
        return;  /* gia' aperta */

    ensure_layout_class();

    GetWindowRect(owner, &rc_main);
    x = rc_main.left + ((rc_main.right - rc_main.left) - w) / 2;
    y = rc_main.top + ((rc_main.bottom - rc_main.top) - h) / 2;

    hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, LD_LAYOUT_EDIT_CLASS,
                           L"Padding orizzontale di layout",
                           WS_POPUP | WS_CAPTION | WS_SYSMENU,
                           x, y, w, h, owner, NULL,
                           GetModuleHandle(NULL), NULL);
    if (!hwnd)
        return;

    accels[0].fVirt = FVIRTKEY;
    accels[0].key   = VK_ESCAPE;
    accels[0].cmd   = IDC_LAYOUT_CANCEL;
    accels[1].fVirt = FVIRTKEY | FCONTROL;
    accels[1].key   = VK_RETURN;
    accels[1].cmd   = IDC_LAYOUT_APPLY;
    {
        HACCEL accel = CreateAcceleratorTableW(accels, 2);

        /* Modale bloccante: la main non riceve input finche' la finestra
         * non e' chiusa. L'acceleratore traduce Esc e Ctrl+Invio. */
        EnableWindow(owner, FALSE);
        ShowWindow(hwnd, SW_SHOWNORMAL);
        SetForegroundWindow(hwnd);
        SetFocus(g_layout_ctl_edit);
        SendMessageW(g_layout_ctl_edit, EM_SETSEL, 0, -1);

        for (;;)
        {
            int r = GetMessageW(&msg, NULL, 0, 0);
            if (r == 0)
            {
                quit = 1;
                break;
            }
            if (r == -1)
                break;
            /* Prima l'acceleratore (Esc -> Annulla, Ctrl+Invio -> Applica);
             * solo se non viene consumato, trasla e distribuisce. */
            if (!TranslateAcceleratorW(hwnd, accel, &msg))
            {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
            if (!g_layout_hwnd)
                break;
        }

        if (accel)
            DestroyAcceleratorTable(accel);
    }

    EnableWindow(owner, TRUE);
    SetForegroundWindow(owner);

    if (quit)
        return;  /* messaggio WM_QUIT: niente da fare */
}
