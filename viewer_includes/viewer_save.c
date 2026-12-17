/*
 * viewer_save.c - salvataggio DOCX: document.xml + ricostruzione ZIP con miniz.
 *
 * Modulo del viewer d2dview. Incluso da maind2dv.c (build unity):
 * condivide tipi, macro e stato globale definiti nel file principale.
 */

static void save_docx_file(const char *path)
{
    // fprintf(stderr, "[SAVE_DEBUG] 1. save_docx_file called with path='%s', g_doc=%p\n", path ? path : "NULL", g_doc);
    if (!path || !path[0] || !g_doc)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: Invalid path or NULL g_doc\n");
        MessageBoxA(g_hwnd, "Nessun documento da salvare.", "d2dview", MB_OK | MB_ICONINFORMATION);
        return;
    }

    /* Un documento HTML non ha un pacchetto OOXML dietro: niente salvataggio DOCX. */
    if (ld_is_html_doc(g_doc))
    {
        MessageBoxA(g_hwnd, "Il salvataggio e' disponibile solo per i documenti DOCX.",
                    "d2dview - Salva", MB_OK | MB_ICONINFORMATION);
        return;
    }

    /* Ottieni il word/document.xml completo e aggiornato dalla DLL.
     * Questo include la dichiarazione XML, il root <w:document> con tutti i
     * namespace, il <w:body> con tutti i paragrafi (inclusi gli eventuali
     * aggiornamenti via ld_paragraph_set_ooxml), e i tag di chiusura. */
    log_msg("[SAVE] Attempting to save document to: %s\n", path);

    char *document_xml = NULL;
    int got = ld_get_document_xml(g_doc, &document_xml);
    // fprintf(stderr, "[SAVE_DEBUG] 2. ld_get_document_xml returned %d, xml=%p\n", got, (void *)document_xml);

    if (!got || !document_xml)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: Failed to get document.xml: %s\n", ld_last_error());
        MessageBoxA(g_hwnd,
                    "Impossibile ottenere il contenuto del documento.",
                    "d2dview - Salva", MB_OK | MB_ICONERROR);
        if (document_xml) ld_free_string(document_xml);
        return;
    }

    size_t doc_xml_len = strlen(document_xml);
    // fprintf(stderr, "[SAVE_DEBUG] 3. document.xml length: %zu bytes\n", doc_xml_len);

    /* === Ricostruzione dell'archivio ZIP su file temporaneo === */
    // fprintf(stderr, "[SAVE_DEBUG] 4. Rebuilding DOCX archive with new document.xml\n");

    char *tmp_path = malloc(strlen(path) + 8);
    if (!tmp_path)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: malloc failed for tmp path\n");
        ld_free_string(document_xml);
        return;
    }
    strcpy(tmp_path, path);
    strcat(tmp_path, ".tmp");

    mz_zip_archive src, dst;
    mz_zip_zero_struct(&src);
    mz_zip_zero_struct(&dst);

    if (!mz_zip_reader_init_file(&src, path, 0))
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_reader_init_file failed\n");
        free(tmp_path);
        ld_free_string(document_xml);
        return;
    }

    /* Trova l'indice di word/document.xml nell'archivio originale */
    int doc_index = mz_zip_reader_locate_file(&src, "word/document.xml", NULL, 0);
    if (doc_index < 0)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: word/document.xml not found in archive\n");
        mz_zip_reader_end(&src);
        remove(tmp_path);
        free(tmp_path);
        ld_free_string(document_xml);
        return;
    }

    /* === Ricostruisci l'archivio su file temporaneo === */
    if (!mz_zip_writer_init_file(&dst, tmp_path, 0))
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_writer_init_file failed\n");
        mz_zip_reader_end(&src);
        remove(tmp_path);
        free(tmp_path);
        ld_free_string(document_xml);
        return;
    }

    int ok = MZ_TRUE;
    mz_uint nfiles = mz_zip_reader_get_num_files(&src);
    for (mz_uint f = 0; f < nfiles; f++)
    {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&src, f, &stat))
        {
            // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_reader_file_stat failed on %u\n", f);
            ok = MZ_FALSE;
            break;
        }

        /* word/document.xml viene sostituito col contenuto completo dalla DLL */
        if (f == doc_index)
        {
            if (!mz_zip_writer_add_mem(&dst, "word/document.xml", document_xml, doc_xml_len, MZ_BEST_COMPRESSION))
            {
                // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_writer_add_mem failed\n");
                ok = MZ_FALSE;
            }
            continue;
        }

        /* Copia tutti gli altri file come-sono (riutilizza i dati gia' compressi) */
        if (!mz_zip_writer_add_from_zip_reader(&dst, &src, f))
        {
            // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_writer_add_from_zip_reader failed on '%s'\n", stat.m_filename);
            ok = MZ_FALSE;
            break;
        }
    }

    if (ok && !mz_zip_writer_finalize_archive(&dst))
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: mz_zip_writer_finalize_archive failed\n");
        ok = MZ_FALSE;
    }

    mz_zip_writer_end(&dst);
    mz_zip_reader_end(&src);
    ld_free_string(document_xml);

    if (!ok)
    {
        remove(tmp_path);
        free(tmp_path);
        MessageBoxA(g_hwnd,
                    "Errore durante il salvataggio del documento.",
                    "d2dview - Salva", MB_OK | MB_ICONERROR);
        return;
    }

    /* Sostituisci l'archivio originale con quello ricostruito */
    if (remove(path) != 0)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: cannot delete old file '%s' (in uso?)\n", path);
        remove(tmp_path);
        free(tmp_path);
        MessageBoxA(g_hwnd,
                    "Impossibile sovrascrivere il file (aperto da un altro programma?).",
                    "d2dview - Salva", MB_OK | MB_ICONERROR);
        return;
    }

    if (rename(tmp_path, path) != 0)
    {
        // fprintf(stderr, "[SAVE_DEBUG] ERROR: rename tmp -> '%s' failed\n", path);
        remove(tmp_path);
        free(tmp_path);
        MessageBoxA(g_hwnd,
                    "Errore durante il salvataggio del documento.",
                    "d2dview - Salva", MB_OK | MB_ICONERROR);
        return;
    }
    free(tmp_path);

    // fprintf(stderr, "[SAVE_DEBUG] 5. DOCX rebuilt successfully with miniz\n");

    /* Forza un aggiornamento dell'interfaccia */
    g_layout_epoch++;
    InvalidateRect(g_hwnd, NULL, FALSE);

    // fprintf(stderr, "[SAVE_DEBUG] 6. Save completed\n");
    MessageBoxA(g_hwnd, "Documento salvato correttamente.", "d2dview - Salva", MB_OK | MB_ICONINFORMATION);
}

/*
 * Esporta il documento aperto in un unico file HTML con il CSS incorporato.
 * Le immagini non sono incluse: il convertitore (docx2html.dll, sorgenti
 * main_include/wml.c) ignora w:drawing/w:pict, l'HTML resta autosufficiente.
 *
 * Per includere anche le modifiche non ancora salvate si ricostruisce in
 * memoria il DOCX con il word/document.xml aggiornato fornito dalla DLL
 * (stesso schema di save_docx_file) e si converte quello; se qualcosa
 * fallisce si ripiega sul file su disco.
 */
static int build_docx_image(const char *src_path, const char *document_xml,
                            void **out_buf, size_t *out_size)
{
    mz_zip_archive src, dst;
    int doc_index, ok = 1;
    mz_uint f, nfiles;

    *out_buf = NULL;
    *out_size = 0;
    mz_zip_zero_struct(&src);
    mz_zip_zero_struct(&dst);

    if (!mz_zip_reader_init_file(&src, src_path, 0))
        return 0;

    doc_index = mz_zip_reader_locate_file(&src, "word/document.xml", NULL, 0);
    if (doc_index < 0 || !mz_zip_writer_init_heap(&dst, 0, 64 * 1024))
    {
        mz_zip_reader_end(&src);
        return 0;
    }

    nfiles = mz_zip_reader_get_num_files(&src);
    for (f = 0; f < nfiles && ok; f++)
    {
        if ((int)f == doc_index)
            ok = mz_zip_writer_add_mem(&dst, "word/document.xml",
                                      document_xml, strlen(document_xml),
                                      MZ_BEST_COMPRESSION);
        else
            ok = mz_zip_writer_add_from_zip_reader(&dst, &src, f);
    }

    if (ok)
    {
        void *buf = NULL;
        size_t size = 0;
        if (mz_zip_writer_finalize_heap_archive(&dst, &buf, &size))
        {
            *out_buf = buf;
            *out_size = size;
        }
        else
        {
            ok = 0;
        }
    }

    mz_zip_writer_end(&dst);
    mz_zip_reader_end(&src);
    return ok;
}

static void export_html_file(const char *path)
{
    OPENFILENAMEA ofn;
    char out_path[MAX_PATH] = "";
    char title[260];
    const char *name, *dot;
    char errbuf[192];
    unsigned char *html = NULL;
    size_t html_len = 0;
    int ok = 0;
    int file_written = 0; /* dh_convert_file_a scrive gia' il file di destinazione */

    if (!path || !path[0] || !g_doc)
    {
        MessageBoxA(g_hwnd, "Nessun documento da esportare.",
                    "d2dview - Esporta HTML", MB_OK | MB_ICONINFORMATION);
        return;
    }

    /* Nome proposta: stesso nome del DOCX, estensione .html. */
    name = strrchr(path, '\\');
    if (!name) name = strrchr(path, '/');
    name = name ? name + 1 : path;
    lstrcpynA(title, name, sizeof(title));
    dot = strrchr(title, '.');
    if (dot) title[dot - title] = '\0';

    /* Stessa cartella del DOCX, stesso nome con estensione .html. */
    lstrcpynA(out_path, path, sizeof(out_path));
    {
        char *slash = strrchr(out_path, '\\');
        char *slash2 = strrchr(out_path, '/');
        if (slash2 && (!slash || slash2 > slash)) slash = slash2;
        if (slash) slash[1] = '\0';
        else out_path[0] = '\0';
    }
    strncat(out_path, title, sizeof(out_path) - strlen(out_path) - 1);
    strncat(out_path, ".html", sizeof(out_path) - strlen(out_path) - 1);

    ZeroMemory(&ofn, sizeof(ofn));
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_hwnd;
    ofn.hInstance = GetModuleHandle(NULL);
    ofn.lpstrFilter = "HTML (*.html)\0*.html\0Tutti i file (*.*)\0*.*\0";
    ofn.lpstrFile = out_path;
    ofn.nMaxFile = sizeof(out_path);
    ofn.lpstrDefExt = "html";
    ofn.Flags = OFN_PATHMUSTEXIST | OFN_OVERWRITEPROMPT | OFN_HIDEREADONLY;
    if (!GetSaveFileNameA(&ofn))
        return;

    /* Documento Markdown: esporta l'HTML generato dalla DLL. */
    if (ld_is_html_doc(g_doc) == 2)
    {
        FILE *src = fopen(path, "rb");
        char *md = NULL;
        size_t md_len = 0;
        int copied = 0;
        if (src)
        {
            fseek(src, 0, SEEK_END);
            long sz = ftell(src);
            fseek(src, 0, SEEK_SET);
            if (sz > 0)
            {
                md = malloc((size_t)sz);
                if (md && fread(md, 1, (size_t)sz, src) == (size_t)sz) md_len = (size_t)sz;
            }
            fclose(src);
        }
        if (md)
        {
            char src_dir[MAX_PATH] = "";
            const char *slash = strrchr(path, '\\');
            const char *slash2 = strrchr(path, '/');
            if (slash2 && (!slash || slash2 > slash)) slash = slash2;
            if (slash)
            {
                size_t n = (size_t)(slash - path);
                if (n >= sizeof(src_dir)) n = sizeof(src_dir) - 1;
                memcpy(src_dir, path, n);
                src_dir[n] = '\0';
            }
            char *html = ld_markdown_to_html(md, md_len, src_dir[0] ? src_dir : NULL);
            free(md);
            if (html)
            {
                FILE *dst = fopen(out_path, "wb");
                if (dst)
                {
                    copied = fwrite(html, 1, strlen(html), dst) == strlen(html);
                    fclose(dst);
                }
                ld_free_string(html);
            }
        }
        if (!copied)
        {
            MessageBoxA(g_hwnd, "Impossibile scrivere il file HTML.",
                        "d2dview - Esporta HTML", MB_OK | MB_ICONERROR);
            return;
        }
        {
            char msg[MAX_PATH + 80];
            snprintf(msg, sizeof(msg), "HTML esportato:\n%s", out_path);
            MessageBoxA(g_hwnd, msg, "d2dview - Esporta HTML", MB_OK | MB_ICONINFORMATION);
        }
        return;
    }

    /* Documento gia' HTML: l'esportazione e' una copia del file sorgente. */
    if (ld_is_html_doc(g_doc) == 1)
    {
        FILE *src = fopen(path, "rb");
        FILE *dst = src ? fopen(out_path, "wb") : NULL;
        int copied = 0;
        if (src && dst)
        {
            unsigned char buf[8192];
            size_t n;
            copied = 1;
            while ((n = fread(buf, 1, sizeof(buf), src)) > 0)
            {
                if (fwrite(buf, 1, n, dst) != n) { copied = 0; break; }
            }
        }
        if (src) fclose(src);
        if (dst) fclose(dst);
        if (!copied)
        {
            MessageBoxA(g_hwnd, "Impossibile scrivere il file HTML.",
                        "d2dview - Esporta HTML", MB_OK | MB_ICONERROR);
            return;
        }
        {
            char msg[MAX_PATH + 80];
            snprintf(msg, sizeof(msg), "HTML esportato:\n%s", out_path);
            MessageBoxA(g_hwnd, msg, "d2dview - Esporta HTML", MB_OK | MB_ICONINFORMATION);
        }
        return;
    }

    errbuf[0] = '\0';

    /* Prima scelta: DOCX in memoria con le modifiche correnti (docx2html.dll). */
    {
        char *document_xml = NULL;
        if (ld_get_document_xml(g_doc, &document_xml) && document_xml)
        {
            void *img = NULL;
            size_t img_size = 0;
            if (build_docx_image(path, document_xml, &img, &img_size))
            {
                ok = dh_convert_mem((const unsigned char *)img, img_size,
                                    title, NULL, 0, 1,
                                    &html, &html_len, errbuf, sizeof(errbuf));
                mz_free(img);
            }
            ld_free_string(document_xml);
        }
    }
    if (!ok)
    {
        ok = dh_convert_file_a(path, out_path, title, NULL, 0, 1,
                               errbuf, sizeof(errbuf));
        file_written = ok ? 1 : 0;
    }

    if (!ok)
    {
        MessageBoxA(g_hwnd, errbuf[0] ? errbuf : "Esportazione non riuscita.",
                    "d2dview - Esporta HTML", MB_OK | MB_ICONERROR);
        if (html) dh_free(html);
        return;
    }

    if (!file_written)
    {
        FILE *fp = fopen(out_path, "wb");
        int wok = fp && (!html_len || fwrite(html, 1, html_len, fp) == html_len);
        if (fp) fclose(fp);
        dh_free(html);
        html = NULL;
        if (!wok)
        {
            MessageBoxA(g_hwnd, "Impossibile scrivere il file HTML.",
                        "d2dview - Esporta HTML", MB_OK | MB_ICONERROR);
            return;
        }
    }

    {
        char msg[MAX_PATH + 80];
        snprintf(msg, sizeof(msg), "HTML esportato:\n%s", out_path);
        MessageBoxA(g_hwnd, msg, "d2dview - Esporta HTML", MB_OK | MB_ICONINFORMATION);
    }
}
