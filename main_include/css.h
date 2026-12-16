#ifndef CSS_H
#define CSS_H

/* Built-in theme. No CSS custom properties: litehtml does not support
 * var(). font_px <= 0 falls back to 16. font is the document's default
 * font family (NULL/empty falls back to Aptos). */
const char *docx_default_css(int font_px, const char *font);

/* Impaginazione della pagina esportata: scrivania grigia, foglio bianco
 * centrato con i margini del DOCX come padding interno. Valori in px;
 * <= 0 usa i valori predefiniti (A4, margini da 1 pollice).
 * Ritorna un buffer statico valido fino alla chiamata successiva. */
const char *docx_page_css(int page_w, int page_h,
                          int margin_top, int margin_right,
                          int margin_bottom, int margin_left);

#endif /* CSS_H */
