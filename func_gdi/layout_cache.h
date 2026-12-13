/*
 * layout_cache.h - Cache in memoria del layout documento.
 *
 * Separazione calcolo layout (salvato qui) da rendering (legge da qui).
 * Così zoom/pan/resize non richiedono ricalcolo: basta trasformare le coordinate.
 */
#ifndef LAYOUT_CACHE_H
#define LAYOUT_CACHE_H

#include <windows.h>

/* Tipi di elemento layout */
typedef enum LayoutElementType {
    LAYOUT_EL_NONE         = 0,
    LAYOUT_EL_PARAGRAPH    = 1,  /* <p>, <div>, blocchi di testo */
    LAYOUT_EL_TEXT_RUN     = 2,  /* run di testo dentro paragrafo */
    LAYOUT_EL_TABLE        = 3,
    LAYOUT_EL_TABLE_ROW    = 4,
    LAYOUT_EL_TABLE_CELL   = 5,
    LAYOUT_EL_IMAGE        = 6,
    LAYOUT_EL_LIST_MARKER  = 7,
    LAYOUT_EL_BORDER       = 8,
    LAYOUT_EL_BACKGROUND   = 9,
} LayoutElementType;

/* Allineamento paragrafo */
typedef enum LayoutAlignment {
    LAYOUT_ALIGN_LEFT   = 0,
    LAYOUT_ALIGN_CENTER = 1,
    LAYOUT_ALIGN_RIGHT  = 2,
    LAYOUT_ALIGN_JUSTIFY = 3,
} LayoutAlignment;

/* Dipendenze di impaginazione di un blocco.
 * Un blocco che propaga una dipendenza costringe a ricalcolare, non solo a
 * traslare, i blocchi successivi finche' la dipendenza non si esaurisce. */
typedef enum BlockDep {
    DEP_NONE       = 0,
    DEP_CONTENT    = 1u << 0,  /* testo/stile del blocco modificato */
    DEP_WIDTH      = 1u << 1,  /* larghezza disponibile cambiata */
    DEP_TABLE      = 1u << 2,  /* dentro/fuori tabella */
    DEP_FLOAT      = 1u << 3,  /* float/immagini nel flusso */
    DEP_PAGE_BREAK = 1u << 4,  /* break-before/after, keep-with-next */
    DEP_LIST       = 1u << 5,  /* numerazione/marcatori */
} BlockDep;

/* Stato di un blocco nella cache incrementale. */
#define BLK_DIRTY      (1u << 0)  /* geometria da ricalcolare */
#define BLK_SHIFT_ONLY (1u << 1)  /* basta traslare, non ricalcolare */
#define BLK_NEED_FULL  (1u << 2)  /* ricalcolo locale non sicuro */

/* Forward declaration */
struct LayoutParagraph;

/* Singolo run di testo (porzione omogenea: stesso font, colore, stile) */
typedef struct TextRun {
    char                *text;           /* UTF-8, owned dalla cache */
    int                  x;              /* Posizione X in coordinate documento (px layout) */
    /* Y RELATIVA a LayoutParagraph::layout_base_y. Usare layout_run_abs_y()
     * per la coordinata assoluta: cosi' lo shift di un blocco non deve
     * toccare ogni run (vedi incremental_plan.md). */
    int                  y;
    int                  w, h;           /* Dimensioni */
    void                *font_handle;    /* Handle font (opaco per il viewer, da litedocx) */
    COLORREF             color;          /* Colore testo */
    int                  underline;      /* 1 = sottolineato */
    int                  strike;         /* 1 = barrato */
    /* Identita' del font e offset nel testo del paragrafo: usati dal caret
     * inline per misurare i caratteri e collegare il run al testo modificabile. */
    int                  char_start;     /* offset byte inizio nel paragrafo, -1 = sconosciuto */
    int                  char_end;       /* offset byte fine (esclusivo), -1 = sconosciuto */
    int                  font_size;
    int                  bold;
    int                  italic;
    char                 family[64];
    struct TextRun      *next;           /* Linked list per paragrafo */
} TextRun;

/* Paragrafo / blocco di layout */
typedef struct LayoutParagraph {
    int                      id;              /* ID univoco (puntatore elemento litehtml) */
    LayoutElementType        type;            /* LAYOUT_EL_PARAGRAPH */
    int                      x, y;            /* Posizione top-left in coordinate documento */
    int                      w, h;            /* Dimensioni bounding box */
    int                      content_x, content_y;  /* Offset contenuto (padding) */
    int                      content_w, content_h;
    TextRun                 *runs;            /* Lista run di testo (head) */
    TextRun                 *runs_tail;       /* Tail per append O(1) */
    int                      run_count;
    /* Stile paragrafo */
    LayoutAlignment          alignment;       /* Allineamento */
    int                      line_spacing;    /* Interlinea in px */
    int                      space_before;    /* Spazio prima */
    int                      space_after;     /* Spazio dopo */
    int                      indent_left;     /* Rientro sinistro */
    int                      indent_right;    /* Rientro destro */
    int                      indent_first;    /* Rientro prima riga */
    /* Gerarchia */
    struct LayoutParagraph  *parent;          /* Contenitore (es. cella tabella, document) */
    struct LayoutParagraph  *first_child;     /* Primo figlio */
    struct LayoutParagraph  *next_sibling;    /* Fratello successivo */
    struct LayoutParagraph  *prev_sibling;    /* Fratello precedente (per rimozione facile) */
    /* ---- metadati per il layout incrementale (Fase 1) ---- */
    int                      order;          /* indice in ordine documento */
    int                      measured_width; /* larghezza usata per misurare w/h */
    int                      layout_base_y;  /* base delle y relative dei TextRun */
    unsigned                 content_rev;    /* revisione contenuto */
    unsigned                 layout_rev;     /* revisione layout */
    unsigned                 deps;           /* BlockDep propagate da questo blocco */
    unsigned                 flags;          /* BLK_* */
    int                      page_first;     /* prima pagina occupata, -1 = ignota */
    int                      page_last;      /* ultima pagina occupata, -1 = ignota */
} LayoutParagraph;

/* Informazioni pagina per paginazione */
typedef struct LayoutPageInfo {
    int page_index;        /* 0-based */
    int y_offset;          /* Offset Y dall'inizio documento */
    int height;            /* Altezza pagina */
    int content_top;       /* Top area contenuto (escl. header/footer) */
    int content_bottom;    /* Bottom area contenuto */
} LayoutPageInfo;

/* Cache completa del layout documento */
typedef struct LayoutCache {
    /* Albero paragrafi */
    LayoutParagraph         *root;                /* Radice (documento) */
    int                      paragraph_count;     /* Totale paragrafi (contatore) */
    int                      total_width;         /* Larghezza layout */
    int                      total_height;        /* Altezza layout */
    /* Paginazione */
    int                      page_count;          /* Numero pagine */
    LayoutPageInfo          *pages;               /* Array info pagine [page_count] */
    /* Metadati layout */
    int                      layout_width;        /* Larghezza usata per ld_render (max_width) */
    int                      justification_width; /* Larghezza giustificazione */
    int                      visual_padding_x;    /* Padding visuale orizzontale */
    int                      visual_padding_y;    /* Padding visuale verticale */
    /* Validità e versioning */
    int                      valid;               /* 1 = cache popolata e valida */
    int                      generation;          /* Incrementa a ogni invalidate/populate */
    /* Font cache reference (per evitare ricreazione font) */
    void                    *font_cache_ref;      /* Riferimento opaco a font cache interna */
    /* ---- indice dei blocchi per il layout incrementale (Fase 1) ---- */
    LayoutParagraph        **blocks;              /* blocchi in ordine documento */
    int                      block_count;
    int                      block_capacity;
    int                      dirty_first, dirty_last; /* range sporco, -1 = nessuno */
    unsigned                 doc_rev;             /* revisione documento */
    int                      page_height;         /* altezza pagina per repage, 0 = ignota */
} LayoutCache;

/* Callback per enumerazione paragrafi */
typedef void (*LayoutCacheEnumCallback)(const LayoutParagraph *para, void *ctx);

/* ------------------------------------------------------------------------- */
/* API Pubblica                                                              */
/* ------------------------------------------------------------------------- */

/* Crea una nuova cache vuota. Restituisce NULL se OOM. */
LayoutCache* layout_cache_create(void);

/* Distrugge la cache e libera tutta la memoria (paragrafi, run, testo, pagine). */
void layout_cache_destroy(LayoutCache *cache);

/* Invalida la cache: marca come non valida, mantiene struttura per riutilizzo.
 * Libera i run di testo e paragrafi ma non la struttura LayoutCache stessa. */
void layout_cache_invalidate(LayoutCache *cache);

/* Popola la cache estraendo il layout da litedocx.
 * Deve essere chiamata DOPO che ld_render ha completato e ld_draw ha visitato l'albero.
 * Restituisce 1 se successo, 0 se errore (cache non valida). */
int layout_cache_populate(LayoutCache *cache, void *doc_handle);

/* Trova il paragrafo che contiene il punto (x,y) in coordinate documento.
 * Restituisce NULL se nessun paragrafo sotto quel punto. */
const LayoutParagraph* layout_cache_find_paragraph_at(LayoutCache *cache, int x, int y);

/* Trova il run di testo che contiene il punto (x,y). Se il punto cade
 * nello spazio tra due parole (o tra due righe), restituisce il run piu'
 * vicino: il caret verra' ancorato al bordo di quel run.
 * Se para_out non NULL, imposta al paragrafo contenitore. */
const TextRun* layout_cache_find_run_at(LayoutCache *cache, int x, int y, const LayoutParagraph **para_out);

/* Enumera tutti i paragrafi in ordine (depth-first, top-down).
 * Utile per rendering da cache, hit-testing batch, export. */
void layout_cache_enum_paragraphs(LayoutCache *cache, LayoutCacheEnumCallback cb, void *ctx);

/* Enumera i run di un paragrafo in ordine. */
void layout_cache_enum_runs(const LayoutParagraph *para, void (*cb)(const TextRun*, void*), void *ctx);

/* Funzioni di costruzione cache (usate dai callback litedocx) */
LayoutParagraph* layout_cache_add_paragraph(LayoutCache *cache,
                                            LayoutParagraph *parent,
                                            int id, int x, int y, int w, int h,
                                            LayoutAlignment alignment,
                                            int line_spacing,
                                            int space_before, int space_after,
                                            int indent_left, int indent_right, int indent_first);

int layout_cache_add_run(LayoutParagraph *para,
                         const char *text, int x, int y, int w, int h,
                         void *font_handle, COLORREF color,
                         int underline, int strike);

/* Ottiene info pagina per indice. Restituisce NULL se indice non valido. */
const LayoutPageInfo* layout_cache_get_page(LayoutCache *cache, int page_index);

/* Trova l'indice della pagina che contiene la coordinata Y documento. */
int layout_cache_find_page_at_y(LayoutCache *cache, int y);

/* Imposta metadati layout (chiamato prima di populate o dopo invalidate). */
void layout_cache_set_layout_params(LayoutCache *cache,
                                    int layout_width,
                                    int justification_width,
                                    int visual_padding_x,
                                    int visual_padding_y);

/* Ricalcola total_width/total_height dai paragrafi presenti.
 * Va chiamato dopo l'estrazione dei run (worker_extract_layout). */
void layout_cache_update_bounds(LayoutCache *cache);

/* Debug: stampa statistiche cache su stderr. */
void layout_cache_dump_stats(const LayoutCache *cache);

/* ------------------------------------------------------------------------- */
/* API incrementale (Fase 1)                                                 */
/* ------------------------------------------------------------------------- */

/* Y assoluta di un run: LayoutParagraph::layout_base_y + TextRun::y. */
int layout_run_abs_y(const LayoutParagraph *para, const TextRun *run);

/* Blocco in ordine documento (0-based). NULL se indice non valido. */
LayoutParagraph *layout_cache_block_at(LayoutCache *cache, int index);

/* Blocco con id litedocx (data-ld-paragraph-index). NULL se assente.
 * Usato dal viewer per ritrovare il paragrafo modificato dopo un render,
 * quando la cache e' stata ricostruita dal worker. O(blocchi). */
LayoutParagraph *layout_cache_find_block(LayoutCache *cache, int id);

/* Indice in blocks[] del blocco con id dato, -1 se assente. */
int layout_cache_find_block_index(LayoutCache *cache, int id);

/* Sgancia il blocco 'index' dall'albero e dall'indice: il chiamante ne
 * diventa proprietario (vedi layout_cache_free_block). */
LayoutParagraph *layout_cache_take_block(LayoutCache *cache, int index);

/* Libera un blocco detached (run + struttura). NON libera i font. */
void layout_cache_free_block(LayoutParagraph *para);

/* Sostituisce il blocco 'index' con 'fresh' (detached, runs inclusi) e
 * restituisce in *out_delta la variazione di altezza (new_h - old_h).
 * Il blocco fresh mantiene la y di flusso del blocco sostituito.
 * I font_handle di 'fresh' vengono riagganciati a handle vivi della cache
 * con la stessa identita' (quelli del mini-documento muoiono con lui):
 * se non c'e' corrispondenza la funzione fallisce senza modifiche.
 * Incrementa cache->generation. Restituisce 1 se OK. */
int layout_cache_splice_block(LayoutCache *cache, int index,
                              LayoutParagraph *fresh, int *out_delta);

/* Trasla di 'delta' tutti i blocchi dopo 'index' (y, content_y,
 * layout_base_y) e aggiorna total_height. O(blocchi), non O(run). */
void layout_cache_shift_after(LayoutCache *cache, int index, int delta);

/* Imposta l'altezza pagina usata dal repage incrementale. */
void layout_cache_set_page_height(LayoutCache *cache, int page_height);

/* Trasla gli offset delle pagine dopo first_page di 'delta'. */
void layout_cache_shift_pages_from(LayoutCache *cache, int first_page, int delta);

/* Ricostruisce la mappa pagine da first_page in poi usando page_height.
 * Restituisce il nuovo page_count (0 se non e' possibile). */
int layout_cache_repage_from(LayoutCache *cache, int first_page);

/* Range di blocchi che intersecano [y0, y1) in coordinate documento.
 * Restituisce -1/-1 se nessun blocco. O(log n) sull'indice ordinato. */
void layout_cache_visible_range(LayoutCache *cache, int y0, int y1,
                                int *first, int *last);

/* Paginazione esplicita (usata dal viewer quando conosce le pagine reali). */
void layout_cache_set_pages(LayoutCache *cache, int page_count,
                            const int *page_heights, const int *page_y_offsets);

#endif /* LAYOUT_CACHE_H */