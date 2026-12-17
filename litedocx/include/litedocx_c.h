/*
 * litedocx_c.h - C ABI for litedocx.dll
 *
 * litedocx renders a .docx directly into the litehtml element tree.  No HTML
 * string is produced and the caller only sees opaque document handles.
 *
 * The callbacks are the same ones used by litehtml_c.dll (lh_callbacks).
 */
#ifndef LITEDOCX_C_H
#define LITEDOCX_C_H

#include <stddef.h>

#include "litehtml_c.h"

#ifdef __cplusplus
extern "C"
{
#endif

/*
 * Optional image hooks.  litedocx decodes PNG/JPEG itself through WIC, so the
 * host does not need to implement these.  They are declared for future hosts
 * that want to supply their own image cache/decoder.  When load_image_data is
 * NULL litedocx uses its internal decoder.
 */

/*
 * Optional table cell hooks.  When a table cell (td/th) is about to be drawn,
 * these callbacks are invoked before the standard draw_solid_fill/draw_borders.
 * Return 1 to suppress the default drawing for that aspect, 0 to proceed normally.
 * The cell_style parameter is an opaque pointer to internal style data (may be NULL).
 */
typedef struct ld_table_cell_style
{
    int         row_index;        /* 0-based row index in the table */
    int         col_index;        /* 0-based column index in the table */
    int         row_span;         /* rowspan attribute (>=1) */
    int         col_span;         /* colspan attribute (>=1) */
    int         is_header;        /* 1 if <th>, 0 if <td> */
    unsigned    bg_color;         /* resolved background color (0 if transparent) */
    int         has_borders;      /* 1 if any border is non-zero */
    int         border_left_w;    /* border widths in px */
    int         border_top_w;
    int         border_right_w;
    int         border_bottom_w;
    unsigned    border_left_c;    /* border colors */
    unsigned    border_top_c;
    unsigned    border_right_c;
    unsigned    border_bottom_c;
    int         padding_left;     /* cell padding in px */
    int         padding_top;
    int         padding_right;
    int         padding_bottom;
    const char* valign;           /* "top", "middle", "bottom", or NULL */
} ld_table_cell_style;

/* List marker shapes passed to draw_list_marker. */
typedef enum ld_list_marker_type
{
    LD_MARKER_NONE   = 0,  /* nothing to draw */
    LD_MARKER_CIRCLE = 1,  /* hollow circle */
    LD_MARKER_DISC   = 2,  /* filled disc (default bullet) */
    LD_MARKER_SQUARE = 3,  /* filled square */
    LD_MARKER_IMAGE  = 4,  /* image marker; 'image' is the media name */
    LD_MARKER_OTHER  = 5   /* numbered / alpha / roman: text is drawn separately */
} ld_list_marker_type;

typedef struct ld_callbacks
{
    lh_callbacks lh;

    /* name is the media path ("media/image1.png"). data/size is the raw file.
       Return an opaque host image, or NULL to let litedocx decode it. */
    void* (*load_image_data)(const char* name, const void* data, int size);
    void  (*draw_image_data)(void* hdc, void* image, int x, int y, int w, int h);
    void  (*delete_image_data)(void* image);

    /* Table cell rendering hooks (optional, NULL = default behavior).
     * Called for each td/th during drawing. Coordinates are in document space.
     * Return 1 to skip default drawing for that aspect, 0 to allow it. */
    int (*draw_table_cell_bg)(void* hdc, int x, int y, int w, int h,
                              const ld_table_cell_style* style);
    int (*draw_table_cell_borders)(void* hdc, int x, int y, int w, int h,
                                   const ld_table_cell_style* style);

    /* Opaque host renderer (added at the end to preserve the layout of the
     * previous fields).  When non-NULL, litedocx runs in "renderer mode":
     * text measurement/drawing and list markers are delegated to the host
     * callbacks instead of being done with GDI inside the DLL.
     * Pass NULL to keep the legacy GDI behaviour. */
    void* renderer;

    /* Optional list marker hook (renderer mode).  Coordinates are in
     * document space.  'image' is the marker image name, or NULL/empty.
     * Return 1 if the marker was drawn, 0 to let litedocx fall back to the
     * legacy GDI drawing for this marker. */
    int (*draw_list_marker)(void* target, int x, int y, int w, int h,
                            int marker_type, unsigned color, const char* image);

    /* Optional bitmap hook (renderer mode).  When load_image_data is NULL,
     * litedocx decodes the image itself and hands the native GDI bitmap to
     * this callback; the host draws it through its renderer.  When both this
     * and draw_image_data are NULL, images are skipped in renderer mode
     * (no AlphaBlend fallback). */
    void (*draw_image_bitmap)(void* target, void* native_bitmap,
                              int src_w, int src_h, int x, int y, int w, int h);
} ld_callbacks;

/* Open a .docx from disk or from a complete ZIP image in memory.
 * ld_open_file/ld_open_memory sniff the content: a ZIP image goes through
 * the DOCX pipeline, anything else is treated as an HTML document. */
void* ld_open_file(const char* path, const ld_callbacks* cb, int viewport_width, int viewport_height);
void* ld_open_memory(const void* data, size_t size, const ld_callbacks* cb, int viewport_width,
                     int viewport_height);

/* Open an HTML document directly (no ZIP/OOXML pipeline). Relative image
 * sources are resolved against base_dir ("" = current directory). */
void* ld_open_html_file(const char* path, const ld_callbacks* cb, int viewport_width, int viewport_height);
void* ld_open_html_memory(const void* data, size_t size, const char* base_dir, const ld_callbacks* cb,
                          int viewport_width, int viewport_height);

/* Document kind behind the handle: 0 = DOCX, 1 = HTML, 2 = Markdown
 * (converted to HTML internally, no OOXML model behind it). */
int ld_is_html_doc(void* doc);

/* Convert a Markdown source to a complete HTML page (same conversion the
 * .md open path applies internally). Caller frees with ld_free_string(). */
char* ld_markdown_to_html(const char* md, size_t len, const char* base_dir);

/* Layout for max_width; returns the natural width. */
int ld_render(void* doc, int max_width);

/* ------------------------------------------------------------------------- */
/* Incremental block relayout (Fase 3 - prototipo di misura)                 */
/* ------------------------------------------------------------------------- */

/* Dipendenze di impaginazione propagate da un blocco.
 * Specchia BlockDep in func_gdi/layout_cache.h. */
typedef enum ld_block_dep
{
    LD_BLOCK_DEP_NONE       = 0,
    LD_BLOCK_DEP_CONTENT    = 1u << 0, /* testo/stile del blocco modificato */
    LD_BLOCK_DEP_WIDTH      = 1u << 1, /* larghezza disponibile cambiata */
    LD_BLOCK_DEP_TABLE      = 1u << 2, /* dentro/fuori tabella */
    LD_BLOCK_DEP_FLOAT      = 1u << 3, /* float/immagini nel flusso */
    LD_BLOCK_DEP_PAGE_BREAK = 1u << 4, /* break-before/after, keep-with-next */
    LD_BLOCK_DEP_LIST       = 1u << 5, /* numerazione/marcatori */
} ld_block_dep;

/* Esito di ld_relayout_block().
 * - simple:   1 = paragrafo semplice (nessuna dipendenza strutturale).
 * - ok:       1 = misura locale attendibile E delta == 0: il blocco non si
 *             sposta e nulla dopo di lui deve essere ricalcolato.
 * - fallback: 1 = il chiamante DEVE eseguire il render completo.
 * Nella Fase 3 il fallback e' obbligatorio comunque: il documento
 * principale dopo un edit non e' ancora layoutato, quindi ok e' solo un
 * dato di misura (confronto full vs locale), non un'autorizzazione a
 * saltare ld_render(). */
typedef struct ld_block_layout
{
    int      para_index;
    int      simple;
    int      ok;
    int      fallback;
    unsigned deps;                        /* ld_block_dep */
    int      old_x, old_y, old_w, old_h;   /* geometria vecchia (cache/placement) */
    int      new_x, new_y, new_w, new_h;   /* misura locale nel mini-documento */
    int      delta;                       /* new_h - old_h */
    int      page_first, page_last;        /* -1 = sconosciute (prototipo) */
    int      local_us;                    /* durata della misura locale */
} ld_block_layout;

/* Prototipo Fase 3: misura localmente il paragrafo para_index costruendo un
 * mini-documento dal suo OOXML, con gli stessi stili e la stessa larghezza.
 * old_h e' l'altezza del blocco nella cache del viewer (0 se ignota).
 * Non modifica il documento principale: nessun layout parziale e' ancora
 * applicato all'albero. Ritorna 1 se la misura e' stata eseguita (anche
 * quando out->fallback == 1), 0 su parametri non validi. */
int ld_relayout_block(void* doc, int para_index, int max_width, int old_h,
                      ld_block_layout* out);

/* Set visual padding (margins) for paint. The layout box (width = max_width) will be centered
 * inside the visual box (width = max_width + 2 * visual_padding_x). */
void ld_set_visual_padding(void* doc, int visual_padding_x, int visual_padding_y);

/* Set justification width for root block. This fixes the justification layout width
 * independent of the layout width (max_width passed to ld_render).
 * If 0 (default), falls back to layout_width.
 * Use this to keep justified text stable when changing page margins. */
void ld_set_justification_width(void* doc, int justification_width);

/* Paint into hdc, offset by (x,y), clipped to the given rectangle. */
void ld_draw(void* doc, void* hdc, int x, int y, int clip_x, int clip_y, int clip_w, int clip_h);

int ld_width(void* doc);
int ld_height(void* doc);
/* Page-range / on-demand layout helpers */
int ld_get_page_count(void* doc);
int ld_get_page_height(void* doc, int page_idx);
int ld_render_range(void* doc, int page_idx, int viewport_h, int max_width);

/* Page size of the first/active section, in CSS pixels. 0 when unknown. */
int ld_page_width(void* doc);
int ld_page_height(void* doc);

/* Mouse handling.  x/y are document coordinates, client_x/client_y are the
 * draw-area coordinates (for position:fixed elements). Return 1 if a redraw
 * is needed. */
int ld_mouse_over(void* doc, int x, int y, int client_x, int client_y);
int ld_lbutton_down(void* doc, int x, int y, int client_x, int client_y);
int ld_lbutton_up(void* doc, int x, int y, int client_x, int client_y);
int ld_mouse_leave(void* doc);

/* Find an element by id / data-field.  Returns 1 and fills the box. */
int ld_find_box(void* doc, const char* id, int* x, int* y, int* w, int* h);

/* Table info: returns number of tables in document. */
int ld_table_count(void* doc);

/* Get table cell geometry for a specific table. Returns number of cells.
 * If cells array is NULL, only returns count. Each cell receives its bounds and style.
 * The caller owns the returned array and must free it with ld_free_table_cells(). */
typedef struct ld_table_cell_info
{
    int         table_index;      /* which table (0-based) */
    int         row_index;
    int         col_index;
    int         row_span;
    int         col_span;
    int         is_header;
    int         x, y, w, h;       /* cell bounds in document coordinates */
    unsigned    bg_color;
    int         border_left_w, border_top_w, border_right_w, border_bottom_w;
    unsigned    border_left_c, border_top_c, border_right_c, border_bottom_c;
    int         padding_left, padding_top, padding_right, padding_bottom;
    const char* valign;
} ld_table_cell_info;

int ld_get_table_cells(void* doc, int table_index, ld_table_cell_info** out_cells, int* out_count);
void ld_free_table_cells(ld_table_cell_info* cells);

const char* ld_last_error(void);
const char* ld_version(void);

/* Invalidate font cache (call when zoom factor changes).
 * Forces font recreation at next layout/render. */
void ld_invalidate_font_cache(void* doc);

void ld_destroy(void* doc);

/* ------------------------------------------------------------------------- */
/* Layout Cache Extraction                                                   */
/* ------------------------------------------------------------------------- */
/*
 * The layout cache allows the host to extract the computed layout
 * (paragraphs, text runs, positions, styles) after ld_render/ld_draw,
 * so that relayout is not needed for zoom/pan/transform operations.
 */

/* Layout element types */
typedef enum ld_layout_element_type
{
    LD_LAYOUT_EL_NONE        = 0,
    LD_LAYOUT_EL_PARAGRAPH   = 1,
    LD_LAYOUT_EL_TEXT_RUN    = 2,
    LD_LAYOUT_EL_TABLE       = 3,
    LD_LAYOUT_EL_TABLE_ROW   = 4,
    LD_LAYOUT_EL_TABLE_CELL  = 5,
    LD_LAYOUT_EL_IMAGE       = 6,
    LD_LAYOUT_EL_LIST_MARKER = 7,
    LD_LAYOUT_EL_BORDER      = 8,
    LD_LAYOUT_EL_BACKGROUND  = 9,
} ld_layout_element_type;

/* Paragraph alignment */
typedef enum ld_layout_alignment
{
    LD_LAYOUT_ALIGN_LEFT   = 0,
    LD_LAYOUT_ALIGN_CENTER = 1,
    LD_LAYOUT_ALIGN_RIGHT  = 2,
    LD_LAYOUT_ALIGN_JUSTIFY = 3,
} ld_layout_alignment;

/* Callback structure for layout extraction.
 * Register with ld_set_layout_cache_callbacks(), then call ld_extract_layout().
 * All coordinates are in document space (CSS pixels, unscaled).
 */
typedef struct ld_layout_cache_ops
{
    /* Called when a new paragraph/block starts.
     * id: paragraph index (data-ld-paragraph-index)
     * x,y,w,h: bounding box in document coordinates
     * alignment: text alignment
     * line_spacing: inter-line spacing in px
     * space_before/after: paragraph spacing
     * indent_left/right/first: indentation
     */
    void (*on_paragraph_start)(void* user,
                               int id, int x, int y, int w, int h,
                               int alignment, int line_spacing,
                               int space_before, int space_after,
                               int indent_left, int indent_right, int indent_first);

    /* Called for each text run within a paragraph.
     * para_id: id from on_paragraph_start
     * text: UTF-8 text (valid only during callback)
     * x,y,w,h: run position/size in document coordinates
     * font_handle: opaque font handle from litedocx
     * color: text color (RGB)
     * underline/strike: text decoration flags
     */
    void (*on_text_run)(void* user,
                        int para_id, const char* text, int x, int y, int w, int h,
                        void* font_handle, unsigned color, int underline, int strike);

    /* Called when paragraph ends (optional, for cleanup). */
    void (*on_paragraph_end)(void* user, int id);

    /* Called for background fills (paragraph, table cell, etc.)
     * x,y,w,h: rectangle in document coordinates
     * color: fill color (RGB)
     */
    void (*on_background)(void* user, int x, int y, int w, int h, unsigned color);

    /* Called for borders.
     * side: 0=left, 1=top, 2=right, 3=bottom
     * width: border width in px
     * color: border color (RGB)
     */
    void (*on_border)(void* user, int x, int y, int w, int h,
                      int side, int width, unsigned color);

    /* Called for images.
     * src: media path (e.g., "media/image1.png")
     */
    void (*on_image)(void* user, int x, int y, int w, int h, const char* src);

    /* Called for list markers.
     * type: ld_list_marker_type
     * color: marker color
     * image: image name if LD_MARKER_IMAGE, else NULL
     */
    void (*on_list_marker)(void* user, int x, int y, int w, int h,
                           int type, unsigned color, const char* image);

    /* Called for table cells.
     * Provides cell geometry and style for potential custom rendering.
     */
    void (*on_table_cell)(void* user,
                          int table_idx, int row, int col,
                          int x, int y, int w, int h,
                          int is_header, unsigned bg_color,
                          int border_left_w, int border_top_w,
                          int border_right_w, int border_bottom_w,
                          unsigned border_left_c, unsigned border_top_c,
                          unsigned border_right_c, unsigned border_bottom_c,
                          int padding_left, int padding_top,
                          int padding_right, int padding_bottom,
                          const char* valign);
} ld_layout_cache_ops;

/* Register callbacks for layout extraction.
 * Call before ld_extract_layout(). Pass NULL to disable.
 */
void ld_set_layout_cache_callbacks(void* doc, const ld_layout_cache_ops* ops, void* user);

/* Fase 4: come ld_relayout_block(), ma durante la misura esegue anche la
 * draw pass di estrazione sul mini-documento consegnando paragrafi e run ai
 * callback 'ops' (user = cache temporanea del chiamante). Il blocco cosi'
 * catturato e' pronto per essere spliced nella cache reale. Ritorna 1 se la
 * misura e' stata eseguita. */
int ld_relayout_block_capture(void* doc, int para_index, int max_width, int old_h,
                              ld_block_layout* out, const ld_layout_cache_ops* ops, void* user);

/* Fase 4 (strada 2): rilayout del solo paragrafo dentro l'albero reale, senza
 * ricostruire il documento ne' rilanciare il layout completo. Riesegue il
 * layout del render item del paragrafo con lo stesso containing block del
 * layout precedente, poi trasla i fratelli successivi del delta e propaga il
 * delta agli antenati (le posizioni in litehtml sono relative al genitore).
 * Riempie out->old_h/new_h/delta (altezze di flusso). Ritorna 1 se il rilayout
 * e' stato applicato, 0 su gate conservativi falliti: il chiamante DEVE allora
 * ricadere sul render completo. */
int ld_relayout_paragraph_tree(void* doc, int para_index, int max_width, ld_block_layout* out);

/* Extract layout by performing a draw pass with the registered callbacks.
 * Must be called after ld_render() has completed layout.
 * Does not produce visible output; only invokes the callbacks.
 */
void ld_extract_layout(void* doc);

/* ------------------------------------------------------------------------- */
/* Paragraph Hit-Test & XML Editing (in-memory only)                         */
/* ------------------------------------------------------------------------- */

/* Hit-test a point in document coordinates.
 * Returns 1 when a paragraph with valid post-layout geometry contains the
 * point and fills out_hit.  If out_text is not NULL it receives a
 * null-terminated UTF-8 copy of the paragraph text; the caller must free it
 * with ld_free_string() (it is set to NULL when nothing is hit).
 * Returns 0 when no editable paragraph is hit. */
typedef struct ld_paragraph_hit
{
    int index;      /* stable paragraph index (>= 0) */
    int x, y, w, h; /* paragraph box in document coordinates */
} ld_paragraph_hit;

int ld_paragraph_hit_test(void* doc, int x, int y,
                          ld_paragraph_hit* out_hit, char** out_text);

/* Diagnostic, read-only run hit-test.  Given a point in document coordinates
 * (the same space as ld_paragraph_hit_test), it reports which direct child
 * ("run slot") of the hit paragraph contains the point and where the click
 * falls in the paragraph's plain text.
 * litehtml splits text into word-level elements, so x/y/w/h is the box of
 * the hit text part (a word); a click in a gap between words falls back to
 * the nearest word on the same line.  Nothing is modified.
 * Returns 1 when a text part is resolved. */
typedef struct ld_run_hit
{
    int para_index;       /* hit paragraph index, -1 when nothing is hit */
    int run_index;        /* direct-child slot in DOM order, -1 when none */
    int char_offset;      /* click offset in the paragraph plain text, -1 */
    int run_char_start;   /* run start offset in the paragraph text, -1 */
    int run_char_end;     /* run end offset (exclusive) in that text, -1 */
    int run_char_offset;  /* click offset inside the run text, -1 */
    int x, y, w, h;       /* hit text-part box in document coordinates */
} ld_run_hit;

int ld_run_hit_test(void* doc, int x, int y, ld_run_hit* out);

/* Return a newly allocated UTF-8 copy of a paragraph's plain text.
 * The caller must free it with ld_free_string().  Returns NULL if the index
 * is invalid or the paragraph cache is not valid yet. */
char* ld_paragraph_get_text(void* doc, int index);

/* Replace the plain text of a paragraph.  text is UTF-8; '\n' becomes a
 * line break.  Only the paragraph's children are rebuilt: the element, its
 * class and its data-ld-paragraph-index attribute are preserved.
 * Character-level run formatting is flattened.
 * The change is in memory only and is NOT written to the DOCX file.
 * Returns 1 on success, 0 on invalid index or failure. */
int ld_paragraph_set_text(void* doc, int index, const char* text);

/* Replace paragraph plain text while preserving run formatting when possible.
 * Computes a diff between current and new plain text, then patches the
 * paragraph OOXML (<w:r>/<w:t>) so existing w:rPr formatting is kept.
 * Falls back to ld_paragraph_set_text semantics only on structural failure.
 * The change is in memory only and is NOT written to the DOCX file.
 * Returns 1 on success, 0 on invalid index or failure. */
int ld_paragraph_replace_text(void* doc, int index, const char* text);

/* Ritorna il box del paragrafo 'index' (coordinate documento/layout). 0 se non valido. */
int ld_paragraph_box(void* doc, int index, int* x, int* y, int* w, int* h);

/* Top-left della pagina (root) nello stesso spazio di ld_paragraph_box.
 * Permette al chiamante di ridisegnare SOLO il box del paragrafo usando la
 * formula ld_draw(doc, hdc, x, y, cx, cy, cw, ch): offset = top-left pagina,
 * clip = [box_x, box_y, box_w, box_h] in coordinate documento. */
int ld_page_top_left(void* doc, int* x, int* y);

/* Return the paragraph's inner HTML (litehtml DOM) as UTF-8 string.
 * The caller must free it with ld_free_string().  Returns NULL if the index
 * is invalid or the paragraph cache is not valid yet. */
int ld_paragraph_get_xml(void* doc, int index, char** out_xml);

/* Replace the paragraph's inner HTML with the given XML/HTML fragment.
 * xml is UTF-8; a subset of HTML is supported: <span class="sN">, <b>, <i>,
 * <u>, <strike>, <br>, and plain text.  The paragraph element, its class,
 * and data-ld-paragraph-index are preserved.  A representative run span is
 * kept to maintain dominant character formatting.  The change is in memory
 * only and is NOT written to the DOCX file.  Returns 1 on success. */
int ld_paragraph_set_xml(void* doc, int index, const char* xml);

/* Return the original OOXML <w:p>...</w:p> fragment of the paragraph, exactly
 * as captured from word/document.xml while loading (re-serialized from the
 * parsed XML DOM).  This is the real DOCX markup (w:p, w:r, w:t, w:pPr...),
 * NOT the litehtml serialization returned by ld_paragraph_get_xml().
 * The caller must free the string with ld_free_string().
 * Returns 1 on success, 0 if the index has no stored OOXML. */
int ld_paragraph_get_ooxml(void* doc, int index, char** out_xml);

/* Replace the paragraph's raw OOXML with the given <w:p>...</w:p> fragment.
 * The fragment must contain exactly one well-formed w:p.  Its original byte
 * range in word/document.xml is replaced in place and the whole render tree
 * is rebuilt, so styling/lists/tables continue to be resolved by the normal
 * DOCX pipeline.  The paragraph keeps its index as long as the fragment still
 * contains a single w:p that does not change document structure.
 * Caller must run a full ld_render() afterwards to get the new layout.
 * In-memory only: the DOCX file is not written.  Returns 1 on success. */
int ld_paragraph_set_ooxml(void* doc, int index, const char* ooxml);

/* Return the complete, up-to-date word/document.xml as UTF-8 string.
 * The returned string includes the XML declaration, root <w:document> with
 * all namespaces, the updated <w:body> with all paragraphs (including any
 * edits applied via ld_paragraph_set_ooxml), and the closing tags.
 * The caller owns the returned string and must free it with ld_free_string().
 * Returns 1 on success, 0 on failure (e.g., invalid document handle). */
int ld_get_document_xml(void* doc, char** out_xml);

/* Free a string returned by litedocx (ld_paragraph_get_text / hit-test). */
void ld_free_string(char* str);

const char* ld_last_error(void);
const char* ld_version(void);

/* Invalidate font cache (call when zoom factor changes).
 * Forces font recreation at next layout/render. */
void ld_invalidate_font_cache(void* doc);

/* Clear page cache (call after text edit to force repagination). */
void ld_clear_page_cache(void* doc);

void ld_destroy(void* doc);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LITEDOCX_C_H */
