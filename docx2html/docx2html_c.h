/*
 * docx2html_c.h - ABI pubblica di docx2html.dll (Sistema 1, C puro).
 *
 * La DLL incapsula il convertitore DOCX -> HTML in main_include/
 * (docx.c, wml.c, htmlbuf.c, xmlbuf.c, css.c, zip.c, inflate.c) senza
 * modifiche all'algoritmo: l'output e' byte-identico a quello prodotto
 * da docx_file_to_html()/docx_mem_to_html() linkati staticamente, a
 * parita' di opzioni (title, extra_css, font_px, full_document).
 *
 * Convenzioni:
 *  - i ritorni sono 1 (successo) / 0 (fallimento);
 *  - errbuf (se non NULL) viene sempre terminato con NUL e contiene il
 *    messaggio di errore oppure "" in caso di successo;
 *  - title_utf8 / extra_css_utf8 sono stringhe UTF-8, possono essere NULL;
 *  - *out_data (dh_convert_mem) e' memoria allocata dentro la DLL e va
 *    liberata SOLO con dh_free();
 *  - NON thread-safe: il convertitore usa buffer statici (css.c), le
 *    chiamate vanno serializzate dall'host.
 */
#ifndef DOCX2HTML_C_H
#define DOCX2HTML_C_H

#include <stddef.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#ifdef DOCX2HTML_BUILD_DLL
#define DH_API __declspec(dllexport)
#elif defined(DOCX2HTML_DLLIMPORT)
#define DH_API __declspec(dllimport)
#else
#define DH_API
#endif

/* "docx2html 1.0" - stringa statica, non liberare. */
DH_API const char *dh_version(void);

/*
 * Converte il file DOCX indicato (path ANSI) e scrive l'HTML binario su dst.
 * Se title_utf8 e' NULL/vuoto il titolo viene derivato dal nome file
 * (stesso comportamento di docx_file_to_html). Per i path Unicode usare
 * dh_convert_file_w.
 */
DH_API int dh_convert_file_a(const char *src, const char *dst,
                             const char *title_utf8, const char *extra_css_utf8,
                             int font_px, int full_document,
                             char *errbuf, int errcap);

/*
 * Come dh_convert_file_a, ma con path wide (UTF-16) per interpreti/host
 * come Python/ctypes. Se title_utf8 e' NULL/vuoto, il titolo viene
 * derivato dal nome file con lo stesso algoritmo di export_html_file()
 * del viewer (ultimo componente del path, ultimo '.' escluso).
 */
DH_API int dh_convert_file_w(const wchar_t *src, const wchar_t *dst,
                             const char *title_utf8, const char *extra_css_utf8,
                             int font_px, int full_document,
                             char *errbuf, int errcap);

/*
 * Converte un'immagine .docx in memoria. In caso di successo *out_data
 * punta alla stringa HTML NUL-terminata (di *out_len byte, senza il NUL)
 * allocata dalla DLL: liberarla con dh_free().
 */
DH_API int dh_convert_mem(const unsigned char *data, size_t size,
                          const char *title_utf8, const char *extra_css_utf8,
                          int font_px, int full_document,
                          unsigned char **out_data, size_t *out_len,
                          char *errbuf, int errcap);

/* Libera la memoria restituita da dh_convert_mem. Accetta NULL. */
DH_API void dh_free(unsigned char *p);

#ifdef __cplusplus
}
#endif

#endif /* DOCX2HTML_C_H */
