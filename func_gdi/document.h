/*
 * document.h - geometria di paint e accessori del documento.
 *
 * Fase 3a del refactoring: il viewer non calcola piu' a mano i rettangoli
 * pagina/ombra/contenuto ne' chiama direttamente ld_draw.  Il documento resta
 * un handle opaco (void*) e il threading non viene toccato: load/render/job
 * continuano a vivere in docxview_new.c.
 */
#ifndef DOCUMENT_H
#define DOCUMENT_H

#include <windows.h>

#include "layout.h"
#include "renderer.h"

/* Altezza del layout in pixel documento (0 se il documento non e' valido). */
int document_height(void *doc);

/* Larghezza di layout corrente (coerente con layout_content_width()). */
int document_content_width(void);

/* Disegna sfondo pagina + contenuto sul renderer.
 *   doc          handle opaco restituito da ld_open_file/ld_open_memory
 *   r            renderer di destinazione
 *   doc_h        altezza layout memorizzata lato UI
 *   render_busy  1 = layout in corso, mostra solo la pagina bianca
 *   clip_scale   1.0 = clip in coordinate schermo (GDI, invariato).
 *                Il renderer D2D applica lo zoom al momento del disegno:
 *                passando 1/zoom si espande l'area logica da disegnare a
 *                quella che, scalata, copre il viewport (evita di lasciare
 *                il fondo pagina bianco quando si zooma out).
 * Lascia intatto lo sfondo scrivania: lo riempie il chiamante. */
void document_draw(void *doc, Renderer *r, int doc_h, int render_busy, float clip_scale);

/* Variante con vista esplicita: usa la geometria di 'view' invece dello
 * stato globale Layout. Serve alla finestra di anteprima, che ha scroll e
 * dimensioni proprie ma disegna lo stesso documento. */
void document_draw_view(void *doc, Renderer *r, const DocView *view, int doc_h,
                        int render_busy, float clip_scale);

/* Come document_draw_view ma ridisegna SOLO il paragrafo 'para_index' (il suo
 * box completo, inclusivo) e NON il documento intero. 0 = comportamento di
 * document_draw_view (documento completo). Il paragrafo e' ridisegnato da zero
 * con ld_draw usando il suo box come clip e come offset: il contenuto viene
 * generato dall'alto in basso, quindi SOLO il paragrafo richiesto appare e va
 * usato in una finestra a parte (anteprima), mai sovrapposto a una vista che
 * mostra gia' lo stesso documento. */
void document_draw_view_para(void *doc, Renderer *r, const DocView *view, int doc_h,
                        int render_busy, float clip_scale, int para_index);

/* Variante dirty-rect: come document_draw_view ma la clip del documento e'
 * ristretta a 'clip_override' (coordinate documento, NULL = intera vista).
 * Usata da WM_PAINT per ridisegnare solo ps.rcPaint. */
void document_draw_view_clip(void *doc, Renderer *r, const DocView *view, int doc_h,
                             int render_busy, float clip_scale,
                             const RECT *clip_override);

/* Come document_draw_clip ma usa la vista globale corrente. */
void document_draw_clip(void *doc, Renderer *r, int doc_h, int render_busy,
                        float clip_scale, const RECT *clip_override);

/* Renderer attivo durante l'ultima ld_draw(). Le callback litedocx lo usano
 * per indirizzare il disegno al renderer della finestra corrente (principale
 * o anteprima) invece del solo g_renderer globale. */
Renderer *document_active_renderer(void);

#endif /* DOCUMENT_H */
