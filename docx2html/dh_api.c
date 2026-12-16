/*
 * dh_api.c - wrapper C ABI attorno al convertitore Sistema 1
 * (main_include/docx.c e soci), compilato in docx2html.dll.
 *
 * Nessuna modifica all'algoritmo: questo file si limita a tradurre
 * parametri scalari <-> docx_html_opts/docx_html, aprire/chiudere i file
 * e copiare gli errori, cosi' l'HTML prodotto resta byte-identico a
 * quello del percorso statico usato dal menu "Esporta HTML".
 */
#include "docx2html_c.h"
#include "../main_include/docx.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <windows.h>

static void set_err(char *errbuf, int errcap, const char *msg)
{
    if (!errbuf || errcap <= 0)
        return;
    snprintf(errbuf, (size_t)errcap, "%s", msg ? msg : "errore sconosciuto");
}

static void clear_err(char *errbuf, int errcap)
{
    if (errbuf && errcap > 0)
        errbuf[0] = '\0';
}

/* Scrive il buffer in binario su un FILE gia' aperto. 1 = ok. */
static int write_all(FILE *fp, const char *data, size_t len)
{
    return fp && (!len || fwrite(data, 1, len, fp) == len);
}

const char *dh_version(void)
{
    return "docx2html 1.0";
}

void dh_free(unsigned char *p)
{
    free(p);
}

int dh_convert_mem(const unsigned char *data, size_t size,
                   const char *title_utf8, const char *extra_css_utf8,
                   int font_px, int full_document,
                   unsigned char **out_data, size_t *out_len,
                   char *errbuf, int errcap)
{
    docx_html_opts opts;
    docx_html h;
    int ok;

    clear_err(errbuf, errcap);
    if (out_data)
        *out_data = NULL;
    if (out_len)
        *out_len = 0;
    if (!data || !out_data || !out_len)
    {
        set_err(errbuf, errcap, "parametri non validi");
        return 0;
    }

    memset(&h, 0, sizeof(h));
    opts.title = title_utf8;
    opts.extra_css = extra_css_utf8;
    opts.font_px = font_px;
    opts.full_document = full_document;

    ok = docx_mem_to_html(data, size, &opts, &h);
    if (!ok)
    {
        set_err(errbuf, errcap, h.error[0] ? h.error : "conversione non riuscita");
        docx_html_free(&h);
        return 0;
    }
    *out_data = (unsigned char *)h.data; /* proprieta' trasferita all'host (dh_free) */
    *out_len = h.len;
    return 1;
}

int dh_convert_file_a(const char *src, const char *dst,
                      const char *title_utf8, const char *extra_css_utf8,
                      int font_px, int full_document,
                      char *errbuf, int errcap)
{
    docx_html_opts opts;
    docx_html h;
    FILE *fp;
    int ok;

    clear_err(errbuf, errcap);
    if (!src || !src[0])
    {
        set_err(errbuf, errcap, "percorso vuoto");
        return 0;
    }
    if (!dst || !dst[0])
    {
        set_err(errbuf, errcap, "percorso di destinazione vuoto");
        return 0;
    }

    memset(&h, 0, sizeof(h));
    opts.title = title_utf8;
    opts.extra_css = extra_css_utf8;
    opts.font_px = font_px;
    opts.full_document = full_document;

    ok = docx_file_to_html(src, &opts, &h);
    if (!ok)
    {
        set_err(errbuf, errcap, h.error[0] ? h.error : "conversione non riuscita");
        docx_html_free(&h);
        return 0;
    }

    fp = fopen(dst, "wb");
    if (!write_all(fp, h.data, h.len))
    {
        if (fp)
            fclose(fp);
        set_err(errbuf, errcap, "impossibile scrivere il file HTML");
        docx_html_free(&h);
        return 0;
    }
    fclose(fp);
    docx_html_free(&h);
    return 1;
}

/* Stesso algoritmo di titolo di export_html_file() (viewer_save.c:256-261),
 * su path wide: ultimo componente, poi taglio all'ultimo '.'. */
static char *title_from_wpath(const wchar_t *path)
{
    const wchar_t *name = path;
    const wchar_t *slash = wcsrchr(path, L'\\');
    const wchar_t *dot;
    size_t len;
    int need;
    char *out;

    if (!slash)
        slash = wcsrchr(path, L'/');
    if (slash)
        name = slash + 1;

    dot = wcsrchr(name, L'.');
    len = dot ? (size_t)(dot - name) : wcslen(name);

    need = WideCharToMultiByte(CP_UTF8, 0, name, (int)len, NULL, 0, NULL, NULL);
    if (need <= 0)
    {
        out = (char *)malloc(1);
        if (out)
            out[0] = '\0';
        return out;
    }
    out = (char *)malloc((size_t)need + 1);
    if (!out)
        return NULL;
    WideCharToMultiByte(CP_UTF8, 0, name, (int)len, out, need, NULL, NULL);
    out[need] = '\0';
    return out;
}

/* Lettura file wide con gli stessi limiti di read_file() in docx.c. */
static unsigned char *read_wfile(const wchar_t *path, size_t *out_len)
{
    FILE *f;
    long sz;
    unsigned char *buf;
    size_t got;

    *out_len = 0;
    f = _wfopen(path, L"rb");
    if (!f)
        return NULL;
    if (fseek(f, 0, SEEK_END) != 0)
    {
        fclose(f);
        return NULL;
    }
    sz = ftell(f);
    if (sz < 0 || sz > (long)(128u * 1024u * 1024u) ||
        fseek(f, 0, SEEK_SET) != 0)
    {
        fclose(f);
        return NULL;
    }
    buf = (unsigned char *)malloc((size_t)sz + 1);
    if (!buf)
    {
        fclose(f);
        return NULL;
    }
    got = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    if (got != (size_t)sz)
    {
        free(buf);
        return NULL;
    }
    buf[sz] = 0;
    *out_len = (size_t)sz;
    return buf;
}

int dh_convert_file_w(const wchar_t *src, const wchar_t *dst,
                      const char *title_utf8, const char *extra_css_utf8,
                      int font_px, int full_document,
                      char *errbuf, int errcap)
{
    unsigned char *buf;
    size_t size = 0;
    char *derived_title = NULL;
    docx_html_opts opts;
    docx_html h;
    FILE *fp;
    int ok;

    clear_err(errbuf, errcap);
    if (!src || !src[0])
    {
        set_err(errbuf, errcap, "percorso vuoto");
        return 0;
    }
    if (!dst || !dst[0])
    {
        set_err(errbuf, errcap, "percorso di destinazione vuoto");
        return 0;
    }

    buf = read_wfile(src, &size);
    if (!buf)
    {
        set_err(errbuf, errcap, "impossibile leggere il file");
        return 0;
    }

    if (!title_utf8 || !title_utf8[0])
    {
        derived_title = title_from_wpath(src);
        title_utf8 = derived_title; /* puo' essere ""/NULL: docx.c ricade su "Documento" */
    }

    memset(&h, 0, sizeof(h));
    opts.title = title_utf8;
    opts.extra_css = extra_css_utf8;
    opts.font_px = font_px;
    opts.full_document = full_document;

    ok = docx_mem_to_html(buf, size, &opts, &h);
    free(buf);
    free(derived_title);
    if (!ok)
    {
        set_err(errbuf, errcap, h.error[0] ? h.error : "conversione non riuscita");
        docx_html_free(&h);
        return 0;
    }

    fp = _wfopen(dst, L"wb");
    if (!write_all(fp, h.data, h.len))
    {
        if (fp)
            fclose(fp);
        set_err(errbuf, errcap, "impossibile scrivere il file HTML");
        docx_html_free(&h);
        return 0;
    }
    fclose(fp);
    docx_html_free(&h);
    return 1;
}
