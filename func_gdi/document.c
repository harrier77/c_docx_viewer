/*
 * document.c - geometria di paint del documento.
 *
 * Il codice e' lo stesso che stava in WM_PAINT: stessi colori, stessi
 * rettangoli, stesso ordine di disegno.  L'unica differenza e' che ora passa
 * dal renderer astratto invece che da variabili GDI globali.
 */
#include "document.h"

#include "litedocx_c.h"

/* Colori storici del viewer (non ancora configurabili). */
#define DOC_DESK_COLOR    RGB(240, 240, 242)
#define DOC_SHADOW_COLOR  RGB(190, 190, 195)
#define DOC_PAGE_COLOR    RGB(255, 255, 255)
#define DOC_BORDER_COLOR  RGB(210, 210, 215)

int document_height(void *doc)
{
    return doc ? ld_height(doc) : 0;
}

int document_content_width(void)
{
    return layout_content_width();
}

/* Renderer usato dalla ld_draw() in corso. Le callback litedocx lo leggono
 * per disegnare sul target giusto (finestra principale o anteprima). */
static Renderer *s_active_draw_renderer = NULL;

Renderer *document_active_renderer(void)
{
    return s_active_draw_renderer;
}

static void document_draw_view_core(void *doc, Renderer *r, const DocView *view,
                                    int doc_h, int render_busy, float clip_scale,
                                    int para_index, const RECT *clip_override);

static void document_draw_blank_page(Renderer *r, const DocView *view, int doc_h)
{
    RECT rc_page, rc_shd;

    layout_view_page_rect(view, doc_h, &rc_page, &rc_shd);
    (void)rc_shd; /* l'ombra non viene disegnata durante un render */

    r->vtbl->FillRect(r,
                      rc_page.left, rc_page.top,
                      rc_page.right - rc_page.left,
                      rc_page.bottom - rc_page.top,
                      DOC_PAGE_COLOR);
    r->vtbl->FrameRect(r,
                       rc_page.left, rc_page.top,
                       rc_page.right - rc_page.left,
                       rc_page.bottom - rc_page.top,
                       DOC_BORDER_COLOR);
}

void document_draw_view(void *doc, Renderer *r, const DocView *view, int doc_h,
                        int render_busy, float clip_scale)
{
    document_draw_view_core(doc, r, view, doc_h, render_busy, clip_scale, 0, NULL);
}

void document_draw_view_para(void *doc, Renderer *r, const DocView *view, int doc_h,
                        int render_busy, float clip_scale, int para_index)
{
    document_draw_view_core(doc, r, view, doc_h, render_busy, clip_scale,
                            para_index, NULL);
}

void document_draw_view_clip(void *doc, Renderer *r, const DocView *view, int doc_h,
                             int render_busy, float clip_scale,
                             const RECT *clip_override)
{
    document_draw_view_core(doc, r, view, doc_h, render_busy, clip_scale, 0,
                            clip_override);
}

static void document_draw_view_core(void *doc, Renderer *r, const DocView *view, int doc_h,
                        int render_busy, float clip_scale, int para_index,
                        const RECT *clip_override)
{
    RECT rc_page, rc_shd, rc_content, rc_clip;
    Renderer *prev_renderer;

    if (!r || !doc || !view)
        return;

    if (render_busy) {
        /* Un render e' in corso: il documento viene modificato dal worker,
         * quindi non si chiama ld_draw.  Si mostra la pagina bianca. */
        document_draw_blank_page(r, view, doc_h);
        return;
    }

    layout_view_paint_rects(view, doc_h, &rc_page, &rc_shd, &rc_content, &rc_clip);

    /* La preview/edit modale non deve mostrare l'ombra sul bordo inferiore:
     * la finestra e' ancorata al paragrafo e l'ombra grigia (4px, PAGE_SHADOW_OFF)
     * e' un residuo estetico della vista principale. La si salta solo quando
     * la vista ha top_gap == 0: la modale imposta SEMPRE top_gap = 0 (vedi
     * preview_proc/WM_PAINT in viewer_includes/viewer_preview.c), mentre la
     * finestra principale usa layout_view_from_global() (top_gap = PAGE_TOP_GAP
     * = 50) o la "preview" del documento completo con PAGE_PREVIEW_TOP_GAP = 1,
     * entrambe != 0. Nota: NON si usa g_doc_state == DOC_STATE_EDITOR come
     * discriminante, perche' lo stesso stato viene assunti anche dall'editor
     * inline della finestra principale (begin_paragraph_edit_at_index in
     * viewer_editor_ui.c), che deve continuare a mostrare l'ombra. */
    int no_shadow = (view->top_gap == 0);

    /* D2D: il renderer scala il disegno di zoom, quindi l'area logica che
     * finisce a schermo e' piu' grande quando si zooma out (clip_scale > 1).
     * Con clip_scale == 1.0f (GDI) il rettangolo resta identico. */
    if (clip_scale > 1.0f) {
        LONG w = (LONG)((rc_clip.right - rc_clip.left) * clip_scale);
        LONG h = (LONG)((rc_clip.bottom - rc_clip.top) * clip_scale);
        rc_clip.right = rc_clip.left + w;
        rc_clip.bottom = rc_clip.top + h;
        if (rc_clip.right > rc_content.right)
            rc_clip.right = rc_content.right;
        if (rc_clip.bottom > rc_content.bottom)
            rc_clip.bottom = rc_content.bottom;
    }

    /* Dirty paint (Fase 2): restringe la clip della vista principale al
     * rettangolo sporco. clip_override e' in coordinate DOCUMENTO, mentre
     * rc_clip (passata a ld_draw) e' in coordinate schermo/layout: si
     * trasla dell'origine del contenuto prima di intersecare. Per la
     * modale "solo paragrafo" la clip e' gestita dal ramo dedicato. */
    if (clip_override && para_index <= 0) {
        RECT screen_clip, clipped;
        screen_clip.left = clip_override->left + rc_content.left;
        screen_clip.top = clip_override->top + rc_content.top;
        screen_clip.right = clip_override->right + rc_content.left;
        screen_clip.bottom = clip_override->bottom + rc_content.top;
        if (!IntersectRect(&clipped, &rc_clip, &screen_clip) ||
            IsRectEmpty(&clipped))
            return;
        rc_clip = clipped;
    }

    /* Caso "solo paragrafo": replica la formula della vista principale ma
     * traslata il contenuto di (0, -by + centro_vista) cosi' che il paragrafo
     * para_index appaia centrato nella modale. L'offset e' il top-left pagina
     * (rc_content) meno la traslazione verticale; la clip e' la vista intera in
     * coordinate documento [0,0,cw,ch]. */
    if (para_index > 0) {
        int bx = 0, by = 0, bw = 0, bh = 0;

        /* Full layout: il viewer usa ld_render_range (pagine lazy), quindi i
         * paragrafi delle pagine successive non hanno un box valido finche'
         * non si calcola la geometria di tutte le pagine. */
        ld_render(doc, document_content_width());

        if (!ld_paragraph_box(doc, para_index, &bx, &by, &bw, &bh) || bh <= 0) {
            /* Il paragrafo non esiste o non ha box valido: niente da disegnare. */
            return;
        }

        /* Centra il paragrafo verticalmente nella modale: traslazione verticale
         * = centro_vista - centro_paragrafo, in coordinate documento.
         * L'offset sposta il top-left pagina di shift_y, cosi' il paragrafo
         * appare al centro della modale. */
        int view_center = (int)((double)view->ch / view->zoom);
        int para_center = by + bh / 2;
        int shift_y = view_center / 2 - para_center;  /* traslazione in coord. documento */

        /* Offset = top-left pagina (rc_content) traslato di shift_y.
         * La clip va ristretta alla FASCIA DEL PARAGRAFO (in coordinate
         * documento, dopo la traslazione) cosi' appare solo quel paragrafo:
         * fascia = [bx, by+shift_y, bw, bh].
         * Con para_index == 0 (preview/edit ancorata) si usa bh = doc_h: la
         * modale ridisegna il documento isolato intero, quindi la fascia e'
         * l'altezza del paragrafo. La clip verticale viene ulteriormente
         * ristretta a view->ch (client della modale) cosi' il "page box"
         * bianco (visual_box di litehtml, body bg #ffffff) NON supera il
         * bordo inferiore del client: con clip_h = bh > view->ch (il
         * documento isolato e' piu' alto della finestra) lo striscio bianco
         * sotto l'ultima riga verrebbe ritagliato e l'area rimarrebbe
         * grigia (sfondo scrivania), non piu' "ombra". */
        int off_x = rc_content.left;
        int off_y = rc_content.top + shift_y;
        int clip_x = bx;
        int clip_y = by + shift_y;
        int clip_w = view->cw;   /* la finestra intera in orizzontale */
        int clip_h = bh;          /* solo l'altezza del paragrafo in verticale */
        if (para_index == 0 && view->ch > 0) {
            /* Preview/edit ancorata: non far superare il page box al client.
             * clip_h in coordinate documento = view->ch (zoom 1.0 della
             * modale), ma non meno di 1. */
            if (clip_h > view->ch) clip_h = view->ch;
        }

        prev_renderer = s_active_draw_renderer;
        s_active_draw_renderer = r;
        ld_draw(doc, r->vtbl->GetNativeTarget(r),
                off_x, off_y,
                clip_x, clip_y,
                clip_w, clip_h);
        s_active_draw_renderer = prev_renderer;
        return;
    }

    /* Ombra: solo nella finestra principale (non nella preview/edit).
     * Si riempie rc_shd (pagina + PAGE_SHADOW_OFF su tutti i lati) prima della
     * pagina bianca, cosi' ne resta visibile solo la striscia inferiore/destra. */
    if (!no_shadow) {
        r->vtbl->FillRect(r,
                          rc_shd.left, rc_shd.top,
                          rc_shd.right - rc_shd.left,
                          rc_shd.bottom - rc_shd.top,
                          DOC_SHADOW_COLOR);
    }
    r->vtbl->FillRect(r,
                      rc_page.left, rc_page.top,
                      rc_page.right - rc_page.left,
                      rc_page.bottom - rc_page.top,
                      DOC_PAGE_COLOR);
    r->vtbl->FrameRect(r,
                       rc_page.left, rc_page.top,
                       rc_page.right - rc_page.left,
                       rc_page.bottom - rc_page.top,
                       DOC_BORDER_COLOR);

    prev_renderer = s_active_draw_renderer;
    s_active_draw_renderer = r;
    ld_draw(doc, r->vtbl->GetNativeTarget(r),
            rc_content.left, rc_content.top,
            rc_clip.left, rc_clip.top,
            rc_clip.right - rc_clip.left,
            rc_clip.bottom - rc_clip.top);
    s_active_draw_renderer = prev_renderer;
}

void document_draw(void *doc, Renderer *r, int doc_h, int render_busy, float clip_scale)
{
    DocView view;
    layout_view_from_global(&view);
    document_draw_view(doc, r, &view, doc_h, render_busy, clip_scale);
}

void document_draw_clip(void *doc, Renderer *r, int doc_h, int render_busy,
                        float clip_scale, const RECT *clip_override)
{
    DocView view;
    layout_view_from_global(&view);
    document_draw_view_clip(doc, r, &view, doc_h, render_busy, clip_scale,
                            clip_override);
}
