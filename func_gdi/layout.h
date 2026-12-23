/*
 * layout.h - stato e calcoli di pagina, zoom e scroll.
 *
 * Estratto da docxview_new.c. Nessuna dipendenza da GDI/renderer:
 * il layout produce solo coordinate intere in pixel schermo.
 */
#ifndef LAYOUT_H
#define LAYOUT_H

#include <windows.h>

/* Default page width (px @96dpi, Letter) used before any document is loaded
 * or when it declares an invalid width. Once a document is open, the real
 * width comes from ld_page_width() (the DOCX w:pgSz: A4 -> 794, Letter ->
 * 816) via layout_set_page_width(). Do NOT turn this into a fixed layout cap:
 * a fixed ceiling cannot distinguish A4 from Letter. */
#define PAGE_DEFAULT_W    816
/* Absolute safety ceiling: prevents an anomalous w:pgSz (e.g. a huge custom
 * size) from producing a page wider than any reasonable viewport. */
#define PAGE_MAX_W        1600
#define PAGE_DESK_MARGIN   24
#define PAGE_TOP_GAP       20
/* Gap inferiore pagina (default). 0 = nessun gap (usato dalla modale). */
#define PAGE_BOTTOM_GAP    120
/* Gap superiore valido SOLO per la finestra modale di anteprima. */
#define PAGE_PREVIEW_TOP_GAP 1
#define PAGE_SHADOW_OFF     4

/* Padding: valori legati tra loro, non cambiare uno senza gli altri. (es: 190, 18,6)*/
#define LAYOUT_PADDING_X_DEFAULT   0     /* default; litedocx applica gia' i margini w:pgMar su <body> */
#define LAYOUT_VISUAL_PADDING_X   1
#define LAYOUT_VISUAL_MARGIN_Y     6
/* Padding superiore valido SOLO per la finestra modale di anteprima. */
#define LAYOUT_PREVIEW_MARGIN_Y    6

/* Limiti zoom (ex docxview_new.c) */
#define LAYOUT_ZOOM_STEP 0.1
#define LAYOUT_ZOOM_MIN  0.90
#define LAYOUT_ZOOM_MAX  1.5

typedef struct Layout
{
    int    cw, ch;          /* area client */
    int    page_w, page_x;  /* pagina non scalata */
    double zoom;
    int    scroll;          /* scroll verticale, pixel schermo */
    int    scroll_x;        /* pan orizzontale (px di layout, >0 = pagina a sinistra) */
    double page_left_doc;   /* bordo sinistro pagina in coordinate documento */
    double view_scale;      /* px schermo per px di layout (GDI: 1.0; D2D: zoom) */
    double pan_rem_x;       /* resto frazionario del pan (px di layout) */
    double pan_rem_y;
    int    padding_x;       /* padding orizzontale di layout (ex LAYOUT_PADDING_X, default 143) */
    int    page_cap_w;      /* larghezza nativa pagina del documento (px @96dpi);
                               PAGE_MAX_W e' solo il tetto: page_w = min(page_cap_w,
                               cw - 2*PAGE_DESK_MARGIN) con i fallback di compute_page */
} Layout;

/* Vista indipendente usata dal disegno del documento.
 * La finestra principale la costruisce dallo stato globale Layout; la
 * finestra di anteprima ne ha una propria, con scroll e dimensioni separate,
 * pur disegnando lo stesso documento e la stessa larghezza di pagina. */
typedef struct DocView
{
    int    cw, ch;          /* area client della vista */
    int    scroll;          /* scroll verticale, px di layout */
    int    scroll_x;        /* pan orizzontale, px di layout */
    int    page_w;          /* larghezza pagina non scalata */
    double page_left_doc;   /* bordo sinistro pagina in coordinate documento */
    double zoom;            /* scala applicata dal renderer */
    int    top_gap;         /* gap superiore pagina; 0 = PAGE_TOP_GAP */
    int    margin_y;        /* margine interno pagina; 0 = LAYOUT_VISUAL_MARGIN_Y */
    int    bottom_gap;      /* gap inferiore pagina; 0 = nessun gap */
} DocView;

Layout *layout_get(void);

void layout_init(int cw, int ch);
void layout_resize(int cw, int ch);
void layout_set_zoom(double zoom);

/* Imposta la larghezza nativa della pagina del documento appena caricato
 * (px @96dpi da ld_page_width(), es. A4=794, Letter=816) e ricalcola
 * page_w/page_x/page_left_doc con gli stessi clamp di layout_resize().
 * Valori <= 0 ricadono su PAGE_DEFAULT_W; valori enormi sono limitati a
 * PAGE_MAX_W. Da chiamare DOPO aver assegnato g_doc e PRIMA di
 * layout_content_width()/request_render(), cosi' il primo layout usa gia'
 * la larghezza del documento. Lo zoom resta separato (e' applicato da
 * layout_content_width()), quindi qui va il valore non scalato. */
void layout_set_page_width(int px);

/* Padding orizzontale di layout (ex #define LAYOUT_PADDING_X): modificabile a
 * runtime e condiviso da tutte le viste (Layout globale). La larghezza di
 * layout passa da (page_w - LAYOUT_PADDING_X) a (page_w - padding_x). Dopo il
 * setter il chiamante deve richiedere un re-render (layout_content_width()
 * cambia) perch il documento sia riformattato col nuovo valore. */
int  layout_get_padding_x(void);
void layout_set_padding_x(int padding_x);

/* Ancora il punto documento sotto il cursore e ricalcola scroll/posizione.
 * Tiene conto di scroll_x (pan orizzontale). */
void layout_zoom_at(double new_zoom, int cursor_x, int cursor_y, int doc_h);

/* Fattore px schermo / px di layout usato per pan e limiti orizzontali.
 *   GDI : 1.0            (lo zoom e' cotto nel layout e nei font, quindi
 *                         scroll/scroll_x sono gia' in pixel schermo)
 *   D2D : g_zoom_d2d     (il layout resta a 1.0, scroll/scroll_x sono in
 *                         pixel di layout e il renderer li scala)
 * Va impostato dal chiamante ad ogni cambio zoom/dimensioni. */
void layout_set_view_scale(double scale);

/* Pan di (dx_screen, dy_screen) pixel SCHERMO (delta del mouse).
 * Sposta il contenuto aggiornando scroll_x (orizzontale) e scroll
 * (verticale) in coordinate di layout: nessun re-layout, clip, scrollbar
 * e ancoraggio dello zoom restano coerenti.
 * Convenzione: trascinando verso destra (dx>0) il contenuto segue il mouse.
 * I delta sono accumulati con il resto frazionario (pan_rem_*) perche' la
 * conversione schermo->layout divide per view_scale: senza accumulatore,
 * con zoom D2D frazionario (es. 1.5) l'arrotondamento per evento farebbe
 * muovere il contenuto piu' velocemente del cursore. */
void layout_pan(int dx_screen, int dy_screen, int doc_h);

/* Riallinea scroll_x ai limiti di pagina (px di layout). */
void layout_clamp_scroll_x(void);

/* Compensa il cambio di zoom del renderer: quando la scala passa da z_old a
 * z_new il disegno e' ancorato all'origine (screen = layout * z), quindi
 * senza compensazione la pagina (centrata) trasla verso destra ad ogni
 * zoom. Qui si spostano scroll/scroll_x, cosi' che:
 *   - orizzontalmente resta fermo il CENTRO della pagina;
 *   - verticalmente resta fermo il contenuto al centro della vista.
 * Nessun re-layout: si toccano solo le coordinate di scorrimento, e la
 * mappatura resta quella di layout (clip, scrollbar e culling coerenti).
 * Va chiamata DOPO layout_set_view_scale(zoom nuovo). */
void layout_zoom_view(double z_old, double z_new, int doc_h);

int  layout_content_width(void);
int  layout_page_top(void);
int  layout_max_scroll(int doc_h);
/* Variante per il ramo D2D (scroll in px di layout): limita col viewport
 * espresso in unita' di layout (ch / view_scale). */
int  layout_max_scroll_view(int doc_h);
void layout_update_scrollbars(HWND hwnd, int doc_h);

void layout_page_rect(int doc_h, RECT *page, RECT *shadow);
void layout_content_rect(int doc_h, RECT *content);
void layout_paint_rects(int doc_h, RECT *page, RECT *shadow, RECT *content, RECT *clip);

/* Varianti parametriche: usano una DocView esplicita invece di Layout
 * globale, cosi' la stessa geometria puo' disegnare la finestra principale
 * e una seconda finestra (anteprima) con scroll e dimensioni propri. */
void layout_view_from_global(DocView *view);
void layout_view_page_rect(const DocView *view, int doc_h, RECT *page, RECT *shadow);
void layout_view_content_rect(const DocView *view, int doc_h, RECT *content);
void layout_view_paint_rects(const DocView *view, int doc_h,
                             RECT *page, RECT *shadow, RECT *content, RECT *clip);

#endif /* LAYOUT_H */
