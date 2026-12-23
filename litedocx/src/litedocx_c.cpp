/*
 * litedocx_c.cpp - implementation of the litedocx C ABI.
 *
 * The whole OOXML -> litehtml conversion happens here and in the other
 * litedocx translation units.  The C caller only receives an opaque handle.
 * No HTML string is ever created.
 */

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include <windows.h>
#include <wincodec.h>

#include <litehtml.h>
#include <render_item.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <map>
#include <memory>
#include <new>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "docx_builder.h"
#include "docx_model.h"
#include "docx_package.h"
#include "litedocx_c.h"
#include "xml_dom.h"
#include "debug_log.h"

/* Legacy names kept as aliases of the single build switch. */
#ifndef LITEDOCX_DEBUG
#define LITEDOCX_DEBUG D2D_DEBUG_LOGS
#endif
#define LDBG(msg)  DLOGSTR(msg)
#define LDLOG(fmt, ...) DLOG("[LITEDOCX] " fmt "\n", ##__VA_ARGS__)

namespace
{
    std::string& last_error()
    {
        static thread_local std::string err;
        return err;
    }

    void set_error(const std::string& e)
    {
        last_error() = e;
    }

    unsigned to_cref(const litehtml::web_color& c)
    {
        return static_cast<unsigned>(c.red) | (static_cast<unsigned>(c.green) << 8) |
               (static_cast<unsigned>(c.blue) << 16);
    }

    /* Convert a UTF-8 null-terminated string to a heap-allocated UTF-16LE buffer.
     * The caller must free() the returned pointer.  Returns NULL on invalid input.
     * Length is in WCHAR characters, not bytes. */
    static WCHAR* u8_to_w16(const char* s, size_t* out_len)
    {
        if (!s) s = "";
        size_t n = strlen(s);
        size_t cap = n + 1;          /* worst-case: 1 source byte → 1 WCHAR */
        WCHAR* out = (WCHAR*)malloc(cap * sizeof(WCHAR));
        if (!out) return NULL;
        size_t i = 0, o = 0;
        while (i < n) {
            unsigned cp;
            unsigned char c = (unsigned char)s[i++];
            if (c < 0x80) {
                cp = c;
            } else if ((c & 0xE0) == 0xC0 && i < n) {
                cp = ((c & 0x1F) << 6) | ((unsigned char)s[i++] & 0x3F);
            } else if ((c & 0xF0) == 0xE0 && i + 1 < n) {
                cp = ((c & 0x0F) << 12) | ((unsigned char)s[i++] & 0x3F) << 6 |
                     ((unsigned char)s[i++] & 0x3F);
            } else if ((c & 0xF8) == 0xF0 && i + 2 < n) {
                cp = ((c & 0x07) << 18) | ((unsigned char)s[i++] & 0x3F) << 12 |
                     ((unsigned char)s[i++] & 0x3F) << 6 |
                     ((unsigned char)s[i++] & 0x3F);
            } else {
                cp = '?';
            }
            if (o + 2 > cap) {
                /* should never happen with the pre-allocated buffer, but guard anyway */
                free(out);
                return NULL;
            }
            if (cp >= 0x10000) {
                cp -= 0x10000;
                out[o++] = (WCHAR)(0xD800 + (cp >> 10));
                out[o++] = (WCHAR)(0xDC00 + (cp & 0x3FF));
            } else {
                out[o++] = (WCHAR)cp;
            }
        }
        out[o] = 0;
        if (out_len) *out_len = o;
        return out;
    }

    /* LRU Cache for UTF-8 to UTF-16 conversion. */
    class Utf8ToUtf16Cache
    {
    public:
        explicit Utf8ToUtf16Cache(size_t max_entries = 256) : m_max_entries(max_entries) {}

        // Get cached or convert and cache. Returns owned WCHAR* that must be freed by caller,
        // or nullptr on failure. The cache owns the memory and will free it on eviction.
        const WCHAR* get_or_convert(const char* s, size_t* out_len)
        {
            if (!s) s = "";
            std::string key(s);

            auto it = m_map.find(key);
            if (it != m_map.end()) {
                // Move to front (most recently used)
                m_list.splice(m_list.begin(), m_list, it->second);
                if (out_len) *out_len = it->second->second.second;
                return it->second->second.first;
            }

            // Convert
            size_t len = 0;
            WCHAR* w = u8_to_w16(s, &len);
            if (!w) return nullptr;

            // Evict if needed
            if (m_list.size() >= m_max_entries) {
                auto& last = m_list.back();
                m_map.erase(last.first);
                free(last.second.first);
                m_list.pop_back();
            }

            // Add to front
            m_list.emplace_front(std::move(key), std::make_pair(w, len));
            m_map[m_list.front().first] = m_list.begin();
            if (out_len) *out_len = len;
            return w;
        }

        void clear()
        {
            for (auto& entry : m_list) {
                free(entry.second.first);
            }
            m_list.clear();
            m_map.clear();
        }

    private:
        size_t m_max_entries;
        // list of (key, (wchar_ptr, length)) - front = MRU, back = LRU
        std::list<std::pair<std::string, std::pair<WCHAR*, size_t>>> m_list;
        std::unordered_map<std::string, decltype(m_list)::iterator> m_map;
    };

    /* Cache per-thread: il rendering può avvenire sul worker mentre il thread
     * UI disegna il documento precedente. Una cache globale non sincronizzata
     * sarebbe una data race. */
    static Utf8ToUtf16Cache& utf_cache()
    {
        static thread_local Utf8ToUtf16Cache cache;
        return cache;
    }

    struct CachedImage
    {
        int     w   = 0;
        int     h   = 0;
        HBITMAP bmp = nullptr;
        void*   host = nullptr;

        ~CachedImage()
        {
            if(bmp)
            {
                DeleteObject(bmp);
            }
        }
    };

    /* Table cell info for custom rendering callbacks. */
    struct TableCellInfo
    {
        int         table_index = 0;
        int         row_index = 0;
        int         col_index = 0;
        int         row_span = 1;
        int         col_span = 1;
        int         is_header = 0;
        int         x = 0, y = 0, w = 0, h = 0;
        unsigned    bg_color = 0;
        int         border_left_w = 0, border_top_w = 0, border_right_w = 0, border_bottom_w = 0;
        unsigned    border_left_c = 0, border_top_c = 0, border_right_c = 0, border_bottom_c = 0;
        int         padding_left = 0, padding_top = 0, padding_right = 0, padding_bottom = 0;
        std::string valign;
        
        /* Check if a point/rect overlaps this cell */
        bool contains(int px, int py, int pw, int ph) const
        {
            return px < x + w && px + pw > x && py < y + h && py + ph > y;
        }
    };

    bool wic_decode_image(IWICImagingFactory* factory, const void* data, size_t size, CachedImage& out)
    {
        if(!factory || !data || size == 0)
        {
            return false;
        }

        IWICStream* stream = nullptr;
        if(FAILED(factory->CreateStream(&stream)) || !stream)
        {
            return false;
        }

        bool ok = false;
        IWICBitmapDecoder*      decoder  = nullptr;
        IWICBitmapFrameDecode*  frame    = nullptr;
        IWICFormatConverter*    converter = nullptr;

        do
        {
            if(FAILED(stream->InitializeFromMemory(static_cast<BYTE*>(const_cast<void*>(data)),
                                                   static_cast<DWORD>(size))))
            {
                break;
            }
            if(FAILED(factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder)) ||
               !decoder)
            {
                break;
            }
            if(FAILED(decoder->GetFrame(0, &frame)) || !frame)
            {
                break;
            }

            UINT w = 0;
            UINT h = 0;
            if(FAILED(frame->GetSize(&w, &h)) || w == 0 || h == 0 || w > 16384 || h > 16384)
            {
                break;
            }

            if(FAILED(factory->CreateFormatConverter(&converter)) || !converter)
            {
                break;
            }
            if(FAILED(converter->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                            WICBitmapPaletteTypeCustom)))
            {
                break;
            }

            BITMAPINFO bi = {};
            bi.bmiHeader.biSize        = sizeof(BITMAPINFOHEADER);
            bi.bmiHeader.biWidth       = static_cast<LONG>(w);
            bi.bmiHeader.biHeight      = -static_cast<LONG>(h);
            bi.bmiHeader.biPlanes      = 1;
            bi.bmiHeader.biBitCount    = 32;
            bi.bmiHeader.biCompression = BI_RGB;

            HDC     screen = GetDC(nullptr);
            void*   bits   = nullptr;
            HBITMAP bmp    = CreateDIBSection(screen, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
            if(screen)
            {
                ReleaseDC(nullptr, screen);
            }
            if(!bmp || !bits)
            {
                if(bmp)
                {
                    DeleteObject(bmp);
                }
                break;
            }

            const UINT stride = w * 4;
            if(FAILED(converter->CopyPixels(nullptr, stride, stride * h, static_cast<BYTE*>(bits))))
            {
                DeleteObject(bmp);
                break;
            }

            out.w   = static_cast<int>(w);
            out.h   = static_cast<int>(h);
            out.bmp = bmp;
            ok      = true;
        } while(false);

        if(converter)
        {
            converter->Release();
        }
        if(frame)
        {
            frame->Release();
        }
        if(decoder)
        {
            decoder->Release();
        }
        if(stream)
        {
            stream->Release();
        }
        return ok;
    }

    /* Fixed-size 4-way set-associative cache for text width measurements.
     * Keyed by (text, stable font_key) so entries survive document rebuilds
     * where DwFontHandle* pointers are reallocated, with zero heap allocation
     * on cache hits. */
    class TextWidthCache
    {
    public:
        static constexpr size_t TABLE_SIZE = 65536;

        TextWidthCache() : m_table(TABLE_SIZE) {}

        int get(const char* text, uint64_t font_key) const
        {
            if (!text) return -1;
            const uint64_t h = compute_hash(text, font_key);
            const size_t base = static_cast<size_t>(h) & (TABLE_SIZE - 4);
            for (size_t i = 0; i < 4; ++i)
            {
                const Entry& e = m_table[base + i];
                if (e.hash == 0) break;
                if (e.hash == h && e.font_key == font_key && e.text == text)
                {
                    ++m_hits;
                    return e.width;
                }
            }
            ++m_misses;
            return -1;
        }

        void put(const char* text, uint64_t font_key, int width)
        {
            if (!text) return;
            const uint64_t h = compute_hash(text, font_key);
            const size_t base = static_cast<size_t>(h) & (TABLE_SIZE - 4);
            for (size_t i = 0; i < 4; ++i)
            {
                Entry& e = m_table[base + i];
                if (e.hash == 0 || (e.hash == h && e.font_key == font_key && e.text == text))
                {
                    e.hash = h;
                    e.font_key = font_key;
                    e.width = width;
                    e.text = text;
                    return;
                }
            }
            Entry& victim = m_table[base + ((h >> 16) & 3)];
            victim.hash = h;
            victim.font_key = font_key;
            victim.width = width;
            victim.text = text;
        }

        void clear()
        {
            for (auto& e : m_table)
            {
                e.hash = 0;
                e.text.clear();
            }
            reset_stats();
        }

        void reset_stats() { m_hits = 0; m_misses = 0; }
        size_t hits() const { return m_hits; }
        size_t misses() const { return m_misses; }

    private:
        struct Entry
        {
            uint64_t    hash = 0;
            uint64_t    font_key = 0;
            int         width = 0;
            std::string text;
        };

        static uint64_t compute_hash(const char* text, uint64_t font_key)
        {
            uint64_t h = 14695981039346656037ULL ^ font_key;
            for (const unsigned char* p = reinterpret_cast<const unsigned char*>(text); *p; ++p)
            {
                h ^= *p;
                h *= 1099511628211ULL;
            }
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return h == 0 ? 1 : h;
        }

        std::vector<Entry> m_table;
        mutable size_t     m_hits = 0;
        mutable size_t     m_misses = 0;
    };

    // Helper: log start pixel of each text line to startpix.txt (for justified text alignment debugging)
    // Only logs the first word of each line (detected by y position change)
    // DISABLED: logging suspended
    static void log_start_pixel(int x_px, int y_px, int w_px, int h_px, const char* txt)
    {
        (void)x_px; (void)y_px; (void)w_px; (void)h_px; (void)txt;
        // Logging disabled
    }

    class ld_container : public litehtml::document_container
    {
      public:
        litedocx::DocxModel* model = nullptr;
        bool                 is_html = false; /* opened via the HTML pipeline: model is null */
        bool                 is_markdown = false; /* Markdown input converted to HTML */
        std::string          base_dir;         /* directory of the HTML file, for relative images */
        ld_callbacks         cb{};
        int                  viewport_w = 800;
        int                  viewport_h = 600;
        int                  visual_padding_x = 0;  // Visual horizontal padding (margins) for paint
        int                  visual_padding_y = 0;  // Visual vertical padding (margins) for paint
        int                  layout_width = 0;      // Layout width (for wrapping) = max_width from ld_render
        int                  justification_width = 0; // Justification width (fixed, independent of layout_padding)
        IWICImagingFactory*  wic        = nullptr;
        HDC                  m_measure_dc = nullptr;
        std::unique_ptr<litedocx::DocxModel> owned_model;
        std::map<std::string, std::unique_ptr<CachedImage>> images;
        std::vector<TableCellInfo> table_cells;
        litehtml::document::ptr doc;
        TextWidthCache       text_width_cache;

        /* Layout cache extraction callbacks (set by ld_set_layout_cache_callbacks) */
        const ld_layout_cache_ops* layout_cache_ops = nullptr;
        void*                    layout_cache_user = nullptr;

        /* Paragraph tracking for layout cache.
         * extract_paras holds the REAL data-ld-paragraph-index values together
         * with their post-layout boxes, collected before the extraction draw
         * pass.  The old Y-based synthetic IDs are kept only as fallback. */
        std::vector<std::pair<int, litehtml::position>> extract_paras;
        int                    last_para_y = -10000;
        int                    last_para_id = -1;
        int                    para_counter = 0;

        /* Layout extraction mode - only fire cache callbacks during extraction */
        bool                     in_layout_extraction = false;

        /* Renderer mode: the host owns the draw target.  In this mode the DLL
         * must not assume an HDC: text is measured/drawn through the host
         * callbacks and list markers are delegated when possible. */
        bool has_renderer() const { return cb.renderer != nullptr; }

        void rebuild_table_cells()
        {
            table_cells.clear();
            if(!doc)
                return;
            
            /* Find all tables in the document */
            auto tables = doc->root()->select_all("table");
            int ti = 0;
            for(auto& table : tables)
            {
                if(!table)
                {
                    ++ti;
                    continue;
                }
                
                /* Find all rows in this table */
                auto rows = table->select_all("tr");
                int row_idx = 0;
                for(auto& row : rows)
                {
                    if(!row)
                    {
                        ++row_idx;
                        continue;
                    }
                    
                    /* Find all cells (td/th) in this row - comma selector doesn't work, use separate calls */
                    auto cells = row->select_all("td");
                    auto th_cells = row->select_all("th");
                    cells.insert(cells.end(), th_cells.begin(), th_cells.end());
                    int col_idx = 0;
                    for(auto& cell : cells)
                    {
                        if(!cell)
                        {
                            ++col_idx;
                            continue;
                        }
                        
                        TableCellInfo info;
                        info.table_index = ti;
                        info.row_index = row_idx;
                        info.col_index = col_idx;
                        info.is_header = (cell->tag() == litehtml::_th_) ? 1 : 0;
                        
                        /* Get rowspan/colspan */
                        const char* rs = cell->get_attr("rowspan");
                        if(rs) info.row_span = std::atoi(rs);
                        const char* cs = cell->get_attr("colspan");
                        if(cs) info.col_span = std::atoi(cs);
                        
                        /* Get cell placement */
                        litehtml::position pos = cell->get_placement();
                        info.x = static_cast<int>(pos.x);
                        info.y = static_cast<int>(pos.y);
                        info.w = static_cast<int>(pos.width);
                        info.h = static_cast<int>(pos.height);
                        
                        /* Get computed background color from css_properties */
                        const auto& css = cell->css();
                        const auto& bg = css.get_bg();
                        if(bg.m_color.alpha != 0)
                        {
                            info.bg_color = to_cref(bg.m_color);
                        }
                        
                        /* Get borders from css_properties */
                        const auto& borders = css.get_borders();
                        auto get_border = [&](const litehtml::css_border& cb, int& w, unsigned& c) {
                            w = static_cast<int>(cb.width.calc_percent(96)); // approximate
                            if(w < 1 && cb.style != litehtml::border_style_none) w = 1;
                            if(cb.style != litehtml::border_style_none)
                            {
                                c = to_cref(cb.color);
                            }
                        };
                        get_border(borders.left, info.border_left_w, info.border_left_c);
                        get_border(borders.top, info.border_top_w, info.border_top_c);
                        get_border(borders.right, info.border_right_w, info.border_right_c);
                        get_border(borders.bottom, info.border_bottom_w, info.border_bottom_c);
                        
                        /* Get padding */
                        const auto& padding = css.get_padding();
                        info.padding_left   = static_cast<int>(padding.left.calc_percent(96));
                        info.padding_top    = static_cast<int>(padding.top.calc_percent(96));
                        info.padding_right  = static_cast<int>(padding.right.calc_percent(96));
                        info.padding_bottom = static_cast<int>(padding.bottom.calc_percent(96));
                        
                        /* Get vertical-align */
                        switch(css.get_vertical_align())
                        {
                            case litehtml::va_top:          info.valign = "top"; break;
                            case litehtml::va_middle:       info.valign = "middle"; break;
                            case litehtml::va_bottom:       info.valign = "bottom"; break;
                            case litehtml::va_baseline:     info.valign = "baseline"; break;
                            case litehtml::va_sub:          info.valign = "sub"; break;
                            case litehtml::va_super:        info.valign = "super"; break;
                            case litehtml::va_text_top:     info.valign = "text-top"; break;
                            case litehtml::va_text_bottom:  info.valign = "text-bottom"; break;
                            default: break;
                        }
                        
                        table_cells.push_back(info);
                        ++col_idx;
                    }
                    ++row_idx;
                }
                ++ti;
            }
        }

        /* Find table cell at given position, returns pointer or nullptr */
        const TableCellInfo* find_table_cell(int x, int y, int w, int h) const
        {
            for(const auto& cell : table_cells)
            {
                if(cell.contains(x, y, w, h))
                    return &cell;
            }
            return nullptr;
        }

        /* Convert TableCellInfo to ld_table_cell_style for callbacks */
        static void to_cell_style(const TableCellInfo& src, ld_table_cell_style* dst)
        {
            dst->row_index = src.row_index;
            dst->col_index = src.col_index;
            dst->row_span = src.row_span;
            dst->col_span = src.col_span;
            dst->is_header = src.is_header;
            dst->bg_color = src.bg_color;
            dst->has_borders = (src.border_left_w | src.border_top_w | src.border_right_w | src.border_bottom_w) != 0;
            dst->border_left_w = src.border_left_w;
            dst->border_top_w = src.border_top_w;
            dst->border_right_w = src.border_right_w;
            dst->border_bottom_w = src.border_bottom_w;
            dst->border_left_c = src.border_left_c;
            dst->border_top_c = src.border_top_c;
            dst->border_right_c = src.border_right_c;
            dst->border_bottom_c = src.border_bottom_c;
            dst->padding_left = src.padding_left;
            dst->padding_top = src.padding_top;
            dst->padding_right = src.padding_right;
            dst->padding_bottom = src.padding_bottom;
            dst->valign = src.valign.empty() ? nullptr : src.valign.c_str();
        }


        /* Resolve an image src to raw bytes: DOCX media first, then (HTML
         * documents) a data: URI or a file path relative to base_dir. */
        bool fetch_image_bytes(const std::string& src, std::vector<unsigned char>& out)
        {
            if(model)
            {
                auto mi = model->media.find(src);
                if(mi == model->media.end())
                {
                    // Some documents reference "media/image1.png" directly.
                    std::string alt = "word/" + src;
                    mi              = model->media.find(alt);
                }
                if(mi != model->media.end())
                {
                    out = mi->second.data;
                    return true;
                }
            }
            if(src.rfind("data:", 0) == 0)
            {
                size_t comma = src.find(',');
                if(comma == std::string::npos) return false;
                if(src.find(";base64", 0) == std::string::npos ||
                   src.find(";base64", 0) > comma) return false;
                return base64_decode(src.substr(comma + 1), out);
            }
            if(src.rfind("http://", 0) == 0 || src.rfind("https://", 0) == 0)
            {
                return false; /* no network loading */
            }
            std::string path = src;
            if(path.rfind("file:///", 0) == 0) path = path.substr(8);
            else if(path.rfind("file://", 0) == 0) path = path.substr(7);
            /* Strip query/fragment and a leading slash on drive-less paths. */
            size_t cut = path.find_first_of("?#");
            if(cut != std::string::npos) path.resize(cut);
            if(path.size() > 1 && path[0] == '/' && path[2] == ':') path.erase(0, 1);
            if(!base_dir.empty() && path.find(':') == std::string::npos)
            {
                path = base_dir + (base_dir.back() == '/' || base_dir.back() == '\\' ? "" : "/") + path;
            }
            for(char& c : path) if(c == '/') c = '\\';
            return litedocx::read_file_bytes(path, out);
        }

        static bool base64_decode(const std::string& in, std::vector<unsigned char>& out)
        {
            static const std::string tbl = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
            out.clear();
            int val = 0, valb = -8;
            for(char c : in)
            {
                if(c == '=') break;
                size_t p = tbl.find(c);
                if(p == std::string::npos) continue;
                val = (val << 6) | static_cast<int>(p);
                valb += 6;
                if(valb >= 0)
                {
                    out.push_back(static_cast<unsigned char>((val >> valb) & 0xFF));
                    valb -= 8;
                }
            }
            return !out.empty();
        }

        CachedImage* get_image(const std::string& src, bool allow_load)
        {
            auto it = images.find(src);
            if(it != images.end())
            {
                return it->second.get();
            }
            if(!allow_load)
            {
                return nullptr;
            }

            std::vector<unsigned char> bytes;
            if(!fetch_image_bytes(src, bytes))
            {
                return nullptr;
            }

            auto img = std::make_unique<CachedImage>();
            if(cb.load_image_data)
            {
                img->host = cb.load_image_data(src.c_str(), bytes.data(),
                                               static_cast<int>(bytes.size()));
            }
            if(!wic_decode_image(wic, bytes.data(), bytes.size(), *img))
            {
                if(!img->host)
                {
                    return nullptr;
                }
            }

            CachedImage* raw = img.get();
            images[src]      = std::move(img);
            return raw;
        }

        std::unordered_map<litehtml::uint_ptr, uint64_t> font_key_map;

        static uint64_t make_font_key(const char* family, float size, int bold, int italic)
        {
            uint64_t h = 14695981039346656037ULL;
            if (family)
            {
                for (const unsigned char* p = reinterpret_cast<const unsigned char*>(family); *p; ++p)
                {
                    h ^= *p;
                    h *= 1099511628211ULL;
                }
            }
            /* Size is fractional: hash it in centipixels so 18.67 and 19 differ. */
            h ^= static_cast<uint64_t>(size * 100.0f + 0.5f) * 0x9e3779b97f4a7c15ULL;
            h ^= static_cast<uint64_t>((bold ? 1 : 0) | (italic ? 2 : 0)) << 32;
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return h == 0 ? 1 : h;
        }

        uint64_t resolve_font_key(litehtml::uint_ptr hFont) const
        {
            auto it = font_key_map.find(hFont);
            return it != font_key_map.end() ? it->second : static_cast<uint64_t>(hFont);
        }

        litehtml::uint_ptr create_font(const litehtml::font_description& descr, const litehtml::document*,
                                       litehtml::font_metrics* fm) override
        {
            lh_font_metrics m = {};
            void*           f = nullptr;
            int             bold = 0;
            int             italic = 0;
            /* CRITICAL: the fractional size (e.g. 14pt -> 18.67px) must reach
             * the host unrounded. Rounding to 19px widened glyph advances
             * ~1.8% and pushed borderline words (621px of 624px usable) to
             * the next line. See also css_properties.cpp (litehtml), where
             * descr.size must not be rounded either. */
            const float size = descr.size.value() > 0.0f ? descr.size.value() : 1.0f;
            if(cb.lh.create_font)
            {
                bold                = descr.weight >= 700 ? 1 : 0;
                italic              = descr.style == litehtml::font_style_italic ? 1 : 0;
                const int underline = (descr.decoration_line & litehtml::text_decoration_line_underline) ? 1 : 0;
                const int strike    = (descr.decoration_line & litehtml::text_decoration_line_line_through) ? 1 : 0;
                f = cb.lh.create_font(descr.family.c_str(), size, bold, italic, underline, strike, &m);
            }
            if(f)
            {
                font_key_map[reinterpret_cast<litehtml::uint_ptr>(f)] =
                    make_font_key(descr.family.c_str(), size, bold, italic);
            }

            if(fm)
            {
                fm->font_size   = litehtml::pixel_t(m.font_size ? m.font_size : size);
                // setta altezza riga NON APPLICATO
                fm->height      = litehtml::pixel_t(m.height ? m.height : static_cast<int>(size * 1.35));
                //
                fm->ascent      = litehtml::pixel_t(m.ascent ? m.ascent : size);
                fm->descent     = litehtml::pixel_t(m.descent ? m.descent : size / 4);
                fm->x_height    = litehtml::pixel_t(m.x_height ? m.x_height : size / 2);
                fm->ch_width    = litehtml::pixel_t(m.ch_width ? m.ch_width : size / 2);
                fm->draw_spaces = m.draw_spaces != 0;
                fm->sub_shift   = litehtml::pixel_t(m.sub_shift ? m.sub_shift : size / 5);
                fm->super_shift = litehtml::pixel_t(m.super_shift ? m.super_shift : size / 3);
            }
            return reinterpret_cast<litehtml::uint_ptr>(f);
        }

        void delete_font(litehtml::uint_ptr hFont) override
        {
            if(hFont)
            {
                font_key_map.erase(hFont);
            }
            if(cb.lh.delete_font && hFont)
            {
                cb.lh.delete_font(reinterpret_cast<void*>(hFont));
            }
        }

        litehtml::pixel_t text_width(const char* text, litehtml::uint_ptr hFont) override
        {
            const uint64_t font_key = resolve_font_key(hFont);
            // Check cache first
            int cached = text_width_cache.get(text, font_key);
            if (cached >= 0) {
                return static_cast<litehtml::pixel_t>(cached);
            }

            /* Renderer mode: the host measures through its own engine so that
             * layout and painting share the same metrics (D7).  No GDI DC is
             * used here, which also keeps this call thread-safe on the worker. */
            if(has_renderer())
            {
                if(cb.lh.text_width)
                {
                    int width = cb.lh.text_width(text ? text : "", reinterpret_cast<void*>(hFont));
                    text_width_cache.put(text, font_key, width);
                    return static_cast<litehtml::pixel_t>(width);
                }
                int fallback = static_cast<int>(std::strlen(text ? text : "") * 7 / 2);
                text_width_cache.put(text, font_key, fallback);
                return litehtml::pixel_t(fallback);
            }

            if(cb.lh.text_width)
            {
                if(!m_measure_dc)
                {
                    return 0;
                }
                size_t wlen = 0;
                const WCHAR* w = utf_cache().get_or_convert(text, &wlen);
                if(!w || w[0] == 0)
                {
                    return 0;
                }
                // Ensure consistent map mode with draw DC
                SetMapMode(m_measure_dc, MM_TEXT);
                SIZE sz = {};
                HGDIOBJ old = SelectObject(m_measure_dc, reinterpret_cast<HFONT>(hFont));
                GetTextExtentPoint32W(m_measure_dc, w, static_cast<int>(wlen), &sz);
                SelectObject(m_measure_dc, old);
                int width = static_cast<int>(sz.cx);
                text_width_cache.put(text, font_key, width);
                return static_cast<litehtml::pixel_t>(width);
            }
            // Rough fallback: 0.5 em per byte.  Only used when the host does
            // not provide text metrics.
            int fallback = static_cast<int>(std::strlen(text ? text : "") * 7 / 2);
            text_width_cache.put(text, font_key, fallback);
            return litehtml::pixel_t(fallback);
        }

        void draw_text(litehtml::uint_ptr hdc, const char* text, litehtml::uint_ptr hFont, litehtml::web_color color,
                       const litehtml::position& pos) override
        {
            LDBG((std::string("[LITEDOCX_DRAW_TEXT] text='") + (text ? text : "NULL") + "' at (" + std::to_string(static_cast<int>(pos.x)) + "," + std::to_string(static_cast<int>(pos.y)) + ")\n").c_str());
            
            // Log start pixel for alignment debugging (justified text indent bug)
            log_start_pixel(static_cast<int>(pos.x), static_cast<int>(pos.y), static_cast<int>(pos.width), static_cast<int>(pos.height), text);

            /* Consistent rounding with the legacy measure DC (MM_TEXT uses
             * integer coordinates).  Computed before both branches so the
             * renderer and the GDI path receive identical geometry. */
            int x = static_cast<int>(floor(pos.x + 0.5f));
            int y = static_cast<int>(floor(pos.y + 0.5f));
            int w_px = static_cast<int>(floor(pos.width + 0.5f));
            int h_px = static_cast<int>(floor(pos.height + 0.5f));

            /* Layout cache extraction: track REAL paragraphs and emit text runs.
             * Using data-ld-paragraph-index (instead of a Y heuristic) keeps
             * cache paragraph IDs consistent with ld_paragraph_get_text() and
             * makes caret editing possible. */
            if (in_layout_extraction && layout_cache_ops && layout_cache_ops->on_text_run) {
                int para_id = -1;
                litehtml::position para_pos;
                int best_dist = 2000000000;
                int best_overlap = 0;
                for (const auto& ep : extract_paras) {
                    const litehtml::position& pp = ep.second;
                    int px = static_cast<int>(pp.x);
                    int py = static_cast<int>(pp.y);
                    int pw = static_cast<int>(pp.width);
                    int ph = static_cast<int>(pp.height);
                    /* Il testo viene disegnato all'altezza della baseline,
                     * che puo' cadere pochi pixel FUORI dal box del
                     * paragrafo (es. prima riga a y=95 con box a y=96).
                     * Il vecchio fallback considerava solo dy > 0 e
                     * perdeva tutti i run della prima riga. */
                    int dx = x < px ? px - x : (x > px + pw ? x - (px + pw) : 0);
                    int dy = y < py ? py - y : (y > py + ph ? y - (py + ph) : 0);
                    int dist = dx * dx + dy * dy;
                    /* Sovrapposizione verticale run/box: un run puo'
                     * sporgere di 1-2 px sopra il box del paragrafo (box
                     * della baseline), e il box del paragrafo PRECEDENTE
                     * che lo tocca per 1 px non deve catturarlo. Prima il
                     * primo box contenente il punto vinceva subito: il run
                     * della prima riga del paragrafo N finiva nel
                     * paragrafo N-1, che restava senza entry in cache e
                     * quindi non editabile col caret. */
                    int vtop = y > py ? y : py;
                    int vbottom = (y + h_px) < (py + ph) ? (y + h_px) : (py + ph);
                    int overlap = vbottom - vtop;
                    if (overlap < 0) overlap = 0;
                    if (overlap > best_overlap ||
                        (overlap == best_overlap && overlap > 0 && dist < best_dist) ||
                        (best_overlap == 0 && overlap == 0 && dist < best_dist)) {
                        best_overlap = overlap;
                        best_dist = dist;
                        para_id = ep.first;
                        para_pos = pp;
                    }
                }
                if (para_id >= 0) {
                    if (para_id != last_para_id) {
                        last_para_id = para_id;
                        last_para_y = y;
#if REL_MEASURE_LOGS
                        /* Diagnostica: se per lo stesso id esistono piu' box,
                         * mostra quale frammento e' stato scelto per il run
                         * rispetto a quello che ld_paragraph_box usa (primo). */
                        {
                            litehtml::position first_pos;
                            bool have_first = false;
                            int n = 0;
                            for (const auto& ep : extract_paras) {
                                if (ep.first != para_id)
                                    continue;
                                ++n;
                                if (!have_first) {
                                    first_pos = ep.second;
                                    have_first = true;
                                }
                            }
                            if (n > 1 && have_first &&
                                (static_cast<int>(first_pos.y) != static_cast<int>(para_pos.y) ||
                                 static_cast<int>(first_pos.height) != static_cast<int>(para_pos.height)))
                                RLOG("[REL_PICK] id=%d n=%d run=(%d,%d %dx%d) first=(%d,%d %dx%d) chosen=(%d,%d %dx%d)\n",
                                     para_id, n, x, y, w_px, h_px,
                                     static_cast<int>(first_pos.x), static_cast<int>(first_pos.y),
                                     static_cast<int>(first_pos.width), static_cast<int>(first_pos.height),
                                     static_cast<int>(para_pos.x), static_cast<int>(para_pos.y),
                                     static_cast<int>(para_pos.width), static_cast<int>(para_pos.height));
                        }
#endif
                        if (layout_cache_ops->on_paragraph_start) {
                            layout_cache_ops->on_paragraph_start(layout_cache_user,
                                para_id,
                                static_cast<int>(para_pos.x), static_cast<int>(para_pos.y),
                                static_cast<int>(para_pos.width), static_cast<int>(para_pos.height),
                                LD_LAYOUT_ALIGN_LEFT, 0, 0, 0, 0, 0, 0);
                        }
                    }
                    int underline = 0, strike = 0;
                    // TODO: extract from font metrics
                    layout_cache_ops->on_text_run(layout_cache_user,
                        para_id, text ? text : "",
                        x, y, w_px, h_px,
                        reinterpret_cast<void*>(hFont),
                        to_cref(color), underline, strike);
                }
            }

            if(has_renderer())
            {
                /* Delegate the whole text drawing to the host.  No SelectObject
                 * or DrawTextW is performed here, so the host renderer (GDI
                 * today, Direct2D later) is the only text engine. */
                if(cb.lh.draw_text)
                {
                    cb.lh.draw_text(cb.renderer, text ? text : "",
                                    reinterpret_cast<void*>(hFont),
                                    to_cref(color), x, y, w_px, h_px);
                }
                return;
            }

            if(cb.lh.draw_text)
            {
                size_t wlen = 0;
                const WCHAR* w = utf_cache().get_or_convert(text, &wlen);
                if(!w || w[0] == 0)
                {
                    return;
                }
                RECT rc = {x, y, x + w_px, y + h_px};
                HDC dc = reinterpret_cast<HDC>(hdc);
                SetMapMode(dc, MM_TEXT);
                HGDIOBJ old = SelectObject(dc, reinterpret_cast<HFONT>(hFont));
                SetBkMode(dc, TRANSPARENT);
                SetTextColor(dc, (COLORREF)to_cref(color));
                DrawTextW(dc, w, static_cast<int>(wlen), &rc,
                          DT_SINGLELINE | DT_NOPREFIX | DT_NOCLIP);
                SelectObject(dc, old);
            }
            else
            {
                LDBG("[LITEDOCX_DRAW_TEXT] cb.lh.draw_text is NULL!\n");
            }
        }

        litehtml::pixel_t pt_to_px(float pt) const override
        {
            return pt * 96.0f / 72.0f;
        }

        litehtml::pixel_t get_default_font_size() const override
        {
            return 16;
        }

        const char* get_default_font_name() const override
        {
            return "Segoe UI";
        }

        void draw_list_marker(litehtml::uint_ptr hdc, const litehtml::list_marker& marker) override
        {
            const int x = static_cast<int>(marker.pos.x);
            const int y = static_cast<int>(marker.pos.y);
            const int w = static_cast<int>(marker.pos.width);
            const int h = static_cast<int>(marker.pos.height);
            if(w <= 0 || h <= 0)
            {
                return;
            }

            /* Layout cache extraction: list marker */
            if (in_layout_extraction && layout_cache_ops && layout_cache_ops->on_list_marker) {
                int type = LD_MARKER_OTHER;
                switch(marker.marker_type)
                {
                    case litehtml::list_style_type_circle: type = LD_MARKER_CIRCLE; break;
                    case litehtml::list_style_type_disc:   type = LD_MARKER_DISC;   break;
                    case litehtml::list_style_type_square: type = LD_MARKER_SQUARE; break;
                    case litehtml::list_style_type_none:   type = LD_MARKER_NONE;   break;
                    default:                               type = LD_MARKER_OTHER;  break;
                }
                if (!marker.image.empty()) type = LD_MARKER_IMAGE;
                layout_cache_ops->on_list_marker(layout_cache_user, x, y, w, h,
                    type, to_cref(marker.color), marker.image.empty() ? nullptr : marker.image.c_str());
            }

            /* Renderer mode: let the host draw the marker.  If the callback
             * declines (returns 0) we fall back to the legacy GDI code below,
             * which still works when the target happens to be an HDC. */
            if(has_renderer() && cb.draw_list_marker)
            {
                int type = LD_MARKER_OTHER;
                switch(marker.marker_type)
                {
                    case litehtml::list_style_type_circle: type = LD_MARKER_CIRCLE; break;
                    case litehtml::list_style_type_disc:   type = LD_MARKER_DISC;   break;
                    case litehtml::list_style_type_square: type = LD_MARKER_SQUARE; break;
                    case litehtml::list_style_type_none:   type = LD_MARKER_NONE;   break;
                    default:                               type = LD_MARKER_OTHER;  break;
                }
                if(!marker.image.empty())
                {
                    type = LD_MARKER_IMAGE;
                    CachedImage* img = get_image(marker.image, true);
                    if(img && img->bmp && cb.draw_image_bitmap)
                    {
                        cb.draw_image_bitmap(cb.renderer, img->bmp, img->w, img->h, x, y, w, h);
                        return;
                    }
                }
                if(cb.draw_list_marker(cb.renderer, x, y, w, h, type,
                                       to_cref(marker.color), marker.image.c_str()))
                {
                    return;
                }
            }

            HDC dc = reinterpret_cast<HDC>(hdc);
            if(!dc)
            {
                return;
            }

            if(!marker.image.empty())
            {
                CachedImage* img = get_image(marker.image, true);
                if(img && img->bmp)
                {
                    HDC     mem = CreateCompatibleDC(dc);
                    HGDIOBJ old = SelectObject(mem, img->bmp);
                    BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
                    AlphaBlend(dc, x, y, w, h, mem, 0, 0, img->w, img->h, bf);
                    SelectObject(mem, old);
                    DeleteDC(mem);
                    return;
                }
            }

            COLORREF col = static_cast<COLORREF>(to_cref(marker.color));
            HBRUSH   br  = CreateSolidBrush(col);
            HGDIOBJ  old = SelectObject(dc, br);

            if(marker.marker_type == litehtml::list_style_type_circle)
            {
                HGDIOBJ pen = SelectObject(dc, GetStockObject(NULL_PEN));
                Ellipse(dc, x, y, x + w, y + h);
                SelectObject(dc, pen);
            } else if(marker.marker_type == litehtml::list_style_type_square)
            {
                Rectangle(dc, x, y, x + w, y + h);
            } else if(marker.marker_type != litehtml::list_style_type_none)
            {
                HGDIOBJ pen = SelectObject(dc, GetStockObject(NULL_PEN));
                Ellipse(dc, x, y, x + w, y + h);
                SelectObject(dc, pen);
            }

            SelectObject(dc, old);
            DeleteObject(br);
        }

        void load_image(const char* src, const char*, bool) override
        {
            if(src && src[0])
            {
                get_image(src, true);
            }
        }

        void get_image_size(const char* src, const char*, litehtml::size& sz) override
        {
            sz.width  = 0;
            sz.height = 0;
            if(!src || !src[0])
            {
                return;
            }
            CachedImage* img = get_image(src, true);
            if(img)
            {
                sz.width  = img->w;
                sz.height = img->h;
            }
        }

        void draw_image(litehtml::uint_ptr hdc, const litehtml::background_layer& layer, const std::string& url,
                        const std::string&) override
        {
            HDC dc = reinterpret_cast<HDC>(hdc);
            if(url.empty())
            {
                return;
            }

            CachedImage* img = get_image(url, true);
            if(!img)
            {
                return;
            }

            const int x = static_cast<int>(layer.border_box.x);
            const int y = static_cast<int>(layer.border_box.y);
            const int w = static_cast<int>(layer.border_box.width);
            const int h = static_cast<int>(layer.border_box.height);
            if(w <= 0 || h <= 0)
            {
                return;
            }

            /* Layout cache extraction: image */
            if (in_layout_extraction && layout_cache_ops && layout_cache_ops->on_image) {
                layout_cache_ops->on_image(layout_cache_user, x, y, w, h, url.c_str());
            }

            if(img->host && cb.draw_image_data)
            {
                /* In renderer mode the target is the opaque renderer, not an
                 * HDC.  The host owns both the image and the renderer. */
                void* target = has_renderer() ? cb.renderer : reinterpret_cast<void*>(hdc);
                cb.draw_image_data(target, img->host, x, y, w, h);
                return;
            }
            if(has_renderer())
            {
                /* No host image: hand the internally decoded bitmap to the
                 * renderer.  There is deliberately no AlphaBlend fallback in
                 * renderer mode: a non-GDI renderer must never touch an HDC. */
                if(cb.draw_image_bitmap && img->bmp)
                {
                    cb.draw_image_bitmap(cb.renderer, reinterpret_cast<void*>(img->bmp),
                                         img->w, img->h, x, y, w, h);
                }
                return;
            }
            /* Legacy GDI fallback: only possible when the draw target is a
             * real HDC. */
            if(!img->bmp || !dc)
            {
                return;
            }

            HDC      mem = CreateCompatibleDC(dc);
            HGDIOBJ  old = SelectObject(mem, img->bmp);
            SetStretchBltMode(dc, HALFTONE);
            SetBrushOrgEx(dc, 0, 0, nullptr);
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 255, AC_SRC_ALPHA};
            AlphaBlend(dc, x, y, w, h, mem, 0, 0, img->w, img->h, bf);
            SelectObject(mem, old);
            DeleteDC(mem);
        }

        void draw_solid_fill(litehtml::uint_ptr hdc, const litehtml::background_layer& layer,
                             const litehtml::web_color& color) override
        {
            const int x = static_cast<int>(layer.border_box.x);
            const int y = static_cast<int>(layer.border_box.y);
            const int w = static_cast<int>(layer.border_box.width);
            const int h = static_cast<int>(layer.border_box.height);
            LDBG((std::string("[LITEDOCX_DRAW_FILL] at (") + std::to_string(x) + "," + std::to_string(y) + ") " + std::to_string(w) + "x" + std::to_string(h) + "\n").c_str());
            
            /* Layout cache extraction: background */
            if (in_layout_extraction && layout_cache_ops && layout_cache_ops->on_background) {
                layout_cache_ops->on_background(layout_cache_user, x, y, w, h, to_cref(color));
            }
            
            /* Check if this is a table cell and call custom callback */
            if(cb.draw_table_cell_bg)
            {
                const TableCellInfo* cell = find_table_cell(x, y, w, h);
                if(cell)
                {
                    ld_table_cell_style style;
                    to_cell_style(*cell, &style);
                    void* target = has_renderer() ? cb.renderer : reinterpret_cast<void*>(hdc);
                    if(cb.draw_table_cell_bg(target, x, y, w, h, &style))
                    {
                        return; /* Custom drawing handled it */
                    }
                }
            }
            
            if(cb.lh.draw_solid_fill)
            {
                void* target = has_renderer() ? cb.renderer : reinterpret_cast<void*>(hdc);
                cb.lh.draw_solid_fill(target, x, y, w, h, to_cref(color));
                return;
            }

            HDC dc = reinterpret_cast<HDC>(hdc);
            if(!dc || w <= 0 || h <= 0)
            {
                return;
            }
            RECT   rc = {x, y, x + w, y + h};
            HBRUSH br = CreateSolidBrush(static_cast<COLORREF>(to_cref(color)));
            FillRect(dc, &rc, br);
            DeleteObject(br);
        }

        void draw_linear_gradient(litehtml::uint_ptr, const litehtml::background_layer&,
                                  const litehtml::background_layer::linear_gradient&) override
        {
        }
        void draw_radial_gradient(litehtml::uint_ptr, const litehtml::background_layer&,
                                  const litehtml::background_layer::radial_gradient&) override
        {
        }
        void draw_conic_gradient(litehtml::uint_ptr, const litehtml::background_layer&,
                                 const litehtml::background_layer::conic_gradient&) override
        {
        }

        void draw_borders(litehtml::uint_ptr hdc, const litehtml::borders& borders, const litehtml::position& pos,
                          bool) override
        {
            const int x = static_cast<int>(pos.x);
            const int y = static_cast<int>(pos.y);
            const int w = static_cast<int>(pos.width);
            const int h = static_cast<int>(pos.height);
            
            /* Layout cache extraction: borders */
            if (in_layout_extraction && layout_cache_ops && layout_cache_ops->on_border) {
                int left_w   = static_cast<int>(borders.left.width);
                int top_w    = static_cast<int>(borders.top.width);
                int right_w  = static_cast<int>(borders.right.width);
                int bottom_w = static_cast<int>(borders.bottom.width);
                if (left_w > 0)
                    layout_cache_ops->on_border(layout_cache_user, x, y, left_w, h, 0, left_w, to_cref(borders.left.color));
                if (top_w > 0)
                    layout_cache_ops->on_border(layout_cache_user, x, y, w, top_w, 1, top_w, to_cref(borders.top.color));
                if (right_w > 0)
                    layout_cache_ops->on_border(layout_cache_user, x + w - right_w, y, right_w, h, 2, right_w, to_cref(borders.right.color));
                if (bottom_w > 0)
                    layout_cache_ops->on_border(layout_cache_user, x, y + h - bottom_w, w, bottom_w, 3, bottom_w, to_cref(borders.bottom.color));
            }
            
            /* Check if this is a table cell and call custom callback */
            if(cb.draw_table_cell_borders)
            {
                const TableCellInfo* cell = find_table_cell(x, y, w, h);
                if(cell)
                {
                    ld_table_cell_style style;
                    to_cell_style(*cell, &style);
                    void* target = has_renderer() ? cb.renderer : reinterpret_cast<void*>(hdc);
                    if(cb.draw_table_cell_borders(target, x, y, w, h, &style))
                    {
                        return; /* Custom drawing handled it */
                    }
                }
            }
            
            if(cb.lh.draw_borders)
            {
                void* target = has_renderer() ? cb.renderer : reinterpret_cast<void*>(hdc);
                cb.lh.draw_borders(target, x, y, w, h,
                                static_cast<int>(borders.left.width), static_cast<int>(borders.top.width),
                                static_cast<int>(borders.right.width), static_cast<int>(borders.bottom.width),
                                to_cref(borders.left.color), to_cref(borders.top.color), to_cref(borders.right.color),
                                to_cref(borders.bottom.color));
                return;
            }

            HDC dc = reinterpret_cast<HDC>(hdc);
            if(!dc)
            {
                return;
            }
            auto fill = [&](int rx, int ry, int rw, int rh, const litehtml::border& b) {
                if(static_cast<int>(b.width) <= 0 || rw <= 0 || rh <= 0)
                {
                    return;
                }
                RECT   r  = {rx, ry, rx + rw, ry + rh};
                HBRUSH br = CreateSolidBrush(static_cast<COLORREF>(to_cref(b.color)));
                FillRect(dc, &r, br);
                DeleteObject(br);
            };
            fill(x, y, w, static_cast<int>(borders.top.width), borders.top);
            fill(x, y + h - static_cast<int>(borders.bottom.width), w, static_cast<int>(borders.bottom.width),
                 borders.bottom);
            fill(x, y, static_cast<int>(borders.left.width), h, borders.left);
            fill(x + w - static_cast<int>(borders.right.width), y, static_cast<int>(borders.right.width), h,
                 borders.right);
        }

        void set_caption(const char* caption) override
        {
            if(cb.lh.set_caption)
            {
                cb.lh.set_caption(caption ? caption : "");
            }
        }

        void set_base_url(const char*) override {}
        void link(const std::shared_ptr<litehtml::document>&, const litehtml::element::ptr&) override {}

        void on_anchor_click(const char* url, const litehtml::element::ptr&) override
        {
            if(cb.lh.on_anchor_click)
            {
                cb.lh.on_anchor_click(url ? url : "");
            }
        }

        void on_mouse_event(const litehtml::element::ptr&, litehtml::mouse_event) override {}

        void set_cursor(const char* cursor) override
        {
            if(cb.lh.set_cursor)
            {
                cb.lh.set_cursor(cursor ? cursor : "");
            }
        }

        void transform_text(std::string&, litehtml::text_transform) override {}
        void import_css(std::string&, const std::string&, std::string&) override {}
        void set_clip(const litehtml::position&, const litehtml::border_radiuses&) override {}
        void del_clip() override {}

        void get_viewport(litehtml::position& viewport) const override
        {
            if(cb.lh.get_viewport)
            {
                int x = 0, y = 0, w = 0, h = 0;
                cb.lh.get_viewport(&x, &y, &w, &h);
                viewport.x      = x;
                viewport.y      = y;
                viewport.width  = w;
                viewport.height = h;
            } else
            {
                viewport.x      = 0;
                viewport.y      = 0;
                viewport.width  = viewport_w;
                viewport.height = viewport_h;
            }
        }

        litehtml::element::ptr create_element(const char*, const litehtml::string_map&,
                                              const std::shared_ptr<litehtml::document>&) override
        {
            return nullptr;
        }

        void get_media_features(litehtml::media_features& media) const override
        {
            if(cb.lh.get_media_features)
            {
                lh_media_features m = {};
                cb.lh.get_media_features(&m);
                media.type          = static_cast<litehtml::media_type>(m.type);
                media.width         = m.width;
                media.height        = m.height;
                media.device_width  = m.device_width;
                media.device_height = m.device_height;
                media.color         = m.color;
                media.color_index   = m.color_index;
                media.monochrome    = m.monochrome;
                media.resolution    = m.resolution;
            } else
            {
                media.type          = litehtml::media_type_screen;
                media.width         = viewport_w;
                media.height        = viewport_h;
                media.device_width  = viewport_w;
                media.device_height = viewport_h;
                media.color         = 8;
                media.color_index   = 256;
                media.monochrome    = 0;
                media.resolution    = 96;
            }
        }

        int get_visual_padding_x() const override
        {
            return visual_padding_x;
        }
        int get_visual_padding_y() const override
        {
            return visual_padding_y;
        }
        int get_viewport_width() const override
        {
            return viewport_w;
        }
        int get_layout_width() const override
        {
            // layout_width = viewport_w - layout_padding_x (if set), else viewport_w
            // For now, we need to store layout_padding_x in the container
            // But we can compute it from the render call's max_width
            // The max_width passed to ld_render IS the layout width
            // We'll store it when ld_render is called
            return layout_width;
        }
        int get_justification_width() const override
        {
            // Return fixed justification width, or fall back to layout_width
            return justification_width > 0 ? justification_width : layout_width;
        }

        void get_language(std::string& language, std::string& culture) const override
        {
            language = "en";
            culture  = "";
        }
    };

    struct ld_doc
    {
        litehtml::document::ptr doc;
        ld_container*           container = nullptr;
        std::string             error;
        int                     page_w = 0;
        int                     page_h = 0;
        bool                    com_initialized = false;
        // Pagination state (Fase 2)
        int                     m_page_height_px = 0;       // CSS page height from DocxBuilder
        std::vector<int>        m_page_heights;             // Computed page heights (lazy)
        std::vector<int>        m_page_y_offsets;           // Y-offset of each page
        int                     m_last_rendered_page = -1;  // Highest page laid out (pagination)
        bool                    m_full_layout_done = false; // Full document::render completed
        bool                    m_fonts_invalidated = false; // Font cache invalidated, need render tree rebuild
        // Layout cache extraction (Fase 2)
        const ld_layout_cache_ops* layout_cache_ops = nullptr;
        void*                   layout_cache_user = nullptr;
    };

    void fire_redraw(void* user, const litehtml::position& pos)
    {
        auto* h = static_cast<ld_doc*>(user);
        if(h && h->container && h->container->cb.lh.redraw_box)
        {
            h->container->cb.lh.redraw_box(static_cast<int>(pos.x), static_cast<int>(pos.y), static_cast<int>(pos.width),
                                        static_cast<int>(pos.height));
        }
    }

/* Style id of a w:p fragment, e.g. "Heading1" from <w:pStyle w:val="Heading1"/>. */
static std::string paragraph_style_id(const std::string& p_xml)
{
    size_t tag = p_xml.find("<w:pStyle");
    if(tag == std::string::npos) return std::string();
    size_t gt = p_xml.find('>', tag);
    if(gt == std::string::npos) return std::string();
    std::string attrs = p_xml.substr(tag, gt - tag);
    size_t v = attrs.find("w:val");
    if(v == std::string::npos) return std::string();
    size_t q = attrs.find_first_of("\"'", v);
    if(q == std::string::npos) return std::string();
    char quote = attrs[q];
    size_t end = attrs.find(quote, q + 1);
    if(end == std::string::npos) return std::string();
    return attrs.substr(q + 1, end - q - 1);
}

/* Estrae tutti i <w:p>...</w:p> da document_xml e li salva in model.paragraph_ooxml.
 * Necessario per ld_paragraph_get_ooxml() che serve all'editor in memoria.
 * Indice nel vettore corrisponde a data-ld-paragraph-index assegnato in DocxBuilder.
 * REGRESSION FIX: senza questo, ld_paragraph_get_ooxml restituiva 0 (vettore vuoto)
 * e l'editor non si apriva ("Paragrafo N senza OOXML"). */
/* Posizione p inizia davvero con il tag <w:p? Scarta i falsi match
 * (<w:pPr, <w:pict, <w:pgSz, <w:pStyle, ...). */
static bool is_wp_open_tag(const std::string& xml, size_t p)
{
    if (p + 4 >= xml.size()) return false;
    char c = xml[p + 4];
    return c == ' ' || c == '>' || c == '/' || c == '\t' || c == '\r' || c == '\n';
}

static size_t next_wp_open(const std::string& xml, size_t from)
{
    size_t p = from;
    while (true)
    {
        p = xml.find("<w:p", p);
        if (p == std::string::npos) return p;
        if (is_wp_open_tag(xml, p)) return p;
        p += 4;
    }
}

/* Span [start, end) dell'n-esimo paragrafo <w:p>. Consapevole dei
 * self-closing (<w:p .../>) e dei <w:p> annidati (es. textbox dentro un run):
 * il vecchio find("<w:p") + primo </w:p> faceva slittare tutti gli indici
 * dopo il primo paragrafo self-closing, disallineando paragraph_ooxml dal
 * DOM (edit applicati all'OOXML di un altro paragrafo). */
static bool find_nth_paragraph_span(const std::string& xml, int n,
                                    size_t* out_start, size_t* out_end)
{
    size_t pos = 0;
    int count = 0;
    while (true)
    {
        size_t start = next_wp_open(xml, pos);
        if (start == std::string::npos) return false;
        size_t gt = xml.find('>', start);
        if (gt == std::string::npos) return false;
        if (xml[gt - 1] == '/') /* <w:p .../> */
        {
            if (count == n) { *out_start = start; *out_end = gt + 1; return true; }
            pos = gt + 1;
            count++;
            if (count > 100000) return false;
            continue;
        }
        size_t scan = gt + 1;
        int depth = 0;
        size_t end = std::string::npos;
        while (scan < xml.size())
        {
            size_t open = next_wp_open(xml, scan);
            size_t close = xml.find("</w:p>", scan);
            if (open != std::string::npos && (close == std::string::npos || open < close))
            {
                size_t ogt = xml.find('>', open);
                if (ogt == std::string::npos) break;
                if (xml[ogt - 1] != '/') depth++;
                scan = ogt + 1;
            }
            else if (close != std::string::npos)
            {
                if (depth == 0) { end = close + 6; break; }
                depth--;
                scan = close + 6;
            }
            else break;
        }
        if (end == std::string::npos) return false;
        if (count == n) { *out_start = start; *out_end = end; return true; }
        pos = end;
        count++;
        if (count > 100000) return false;
    }
}

static void extract_paragraph_ooxml(litedocx::DocxModel& model)
{
    model.paragraph_ooxml.clear();
    const std::string& xml = model.document_xml;
    if (model.paragraph_ooxml.capacity() < 1024)
    {
        model.paragraph_ooxml.reserve(1024);
    }
    for (int count = 0; count <= 1000; count++) /* safety */
    {
        size_t start = 0, end = 0;
        if (!find_nth_paragraph_span(xml, count, &start, &end)) break;
        model.paragraph_ooxml.emplace_back(xml, start, end - start);

#if D2D_DEBUG_LOGS
        /* WRITE trace: one line per OOXML fragment stored for the editor. */
        const std::string& p_xml = model.paragraph_ooxml.back();
        std::string style = paragraph_style_id(p_xml);
        DLOG("[WRITE][OOXML] idx=%d style='%s' heading=%d pPr=%d len=%zu\n",
                count, style.c_str(), litedocx::style_is_heading(style) ? 1 : 0,
                p_xml.find("<w:pPr") != std::string::npos ? 1 : 0, p_xml.size());
#endif
    }
}

/* ------------------------------------------------------------------ */
/* Markdown -> HTML (port of md_render.nim's internal fallback        */
/* renderer: headings, paragraphs, lists, tables, quotes, code).     */
/* ------------------------------------------------------------------ */

static std::string md_trim(const std::string& s)
{
    size_t a = 0, b = s.size();
    while(a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) a++;
    while(b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) b--;
    return s.substr(a, b - a);
}

static bool md_starts(const std::string& s, const char* p)
{
    size_t n = std::strlen(p);
    return s.size() >= n && s.compare(0, n, p) == 0;
}

static std::string md_escape(const std::string& s)
{
    std::string r;
    r.reserve(s.size());
    for(char c : s)
    {
        if(c == '&') r += "&amp;";
        else if(c == '<') r += "&lt;";
        else if(c == '>') r += "&gt;";
        else r += c;
    }
    return r;
}

static bool md_trailing_break(const std::string& s)
{
    return s.size() >= 2 && s[s.size() - 1] == ' ' && s[s.size() - 2] == ' ';
}

static bool md_is_ordered_item(const std::string& t, size_t* content_at)
{
    size_t j = 0;
    while(j < t.size() && t[j] >= '0' && t[j] <= '9') j++;
    if(j == 0 || j + 1 >= t.size() || t[j] != '.' || t[j + 1] != ' ') return false;
    if(content_at) *content_at = j + 2;
    return true;
}

static bool md_starts_block(const std::string& t)
{
    return t.empty() || t[0] == '#' || md_starts(t, "```") || md_starts(t, "- ") ||
           md_starts(t, "* ") || md_is_ordered_item(t, nullptr) || md_starts(t, "|") ||
           md_starts(t, "> ") || t == "---" || t == "***" || t == "___";
}

static std::vector<std::string> md_split(const std::string& s, char sep)
{
    std::vector<std::string> out;
    size_t start = 0;
    while(true)
    {
        size_t p = s.find(sep, start);
        if(p == std::string::npos) { out.push_back(s.substr(start)); break; }
        out.push_back(s.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

static std::string md_render_inline(const std::string& s_in)
{
    /* 1) Protect code spans with placeholders (as md_render.nim does). */
    std::string s = s_in;
    std::vector<std::string> codes;
    {
        std::string out;
        size_t pos = 0;
        while(true)
        {
            size_t open = s.find('`', pos);
            if(open == std::string::npos) { out += s.substr(pos); break; }
            size_t close = s.find('`', open + 1);
            if(close == std::string::npos) { out += s.substr(pos); break; }
            out += s.substr(pos, open - pos);
            char marker[32];
            std::snprintf(marker, sizeof(marker), "\x01CODE%zu\x01", codes.size());
            codes.push_back(s.substr(open + 1, close - open - 1));
            out += marker;
            pos = close + 1;
        }
        s = out;
    }

    /* Escape everything, then re-enable the markup we generate below:
     * link text / URLs are taken from the escaped string. */
    s = md_escape(s);

    /* 2) Images and links. */
    std::string out;
    for(size_t pos = 0; pos < s.size();)
    {
        bool image = pos + 1 < s.size() && s[pos] == '!' && s[pos + 1] == '[';
        if(image || s[pos] == '[')
        {
            size_t text_at = pos + (image ? 2 : 1);
            size_t bracket = s.find(']', text_at);
            if(bracket != std::string::npos && bracket + 1 < s.size() && s[bracket + 1] == '(')
            {
                size_t paren = s.find(')', bracket + 2);
                if(paren != std::string::npos)
                {
                    std::string url = s.substr(bracket + 2, paren - bracket - 2);
                    std::string text = s.substr(text_at, bracket - text_at);
                    if(image) out += "<img src=\"" + url + "\" alt=\"" + text + "\">";
                    else out += "<a href=\"" + url + "\">" + text + "</a>";
                    pos = paren + 1;
                    continue;
                }
            }
        }
        out += s[pos++];
    }
    s = out;

    auto wrap_between = [](const std::string& in, const std::string& delim, const std::string& open,
                           const std::string& close) {
        std::vector<std::string> parts = md_split(in, '\0'); /* placeholder, replaced below */
        (void)parts;
        std::string r;
        size_t pos = 0;
        bool inside = false;
        while(true)
        {
            size_t p = in.find(delim, pos);
            if(p == std::string::npos) { r += in.substr(pos); break; }
            r += in.substr(pos, p - pos);
            r += inside ? close : open;
            inside = !inside;
            pos = p + delim.size();
        }
        return r;
    };

    /* 3) Bold, then italic, then strikethrough. */
    s = wrap_between(s, "**", "<b>", "</b>");
    s = wrap_between(s, "*", "<i>", "</i>");
    s = wrap_between(s, "~~", "<s>", "</s>");

    /* 4) Restore code spans. */
    for(size_t i = 0; i < codes.size(); i++)
    {
        char marker[32];
        std::snprintf(marker, sizeof(marker), "\x01CODE%zu\x01", i);
        size_t p = s.find(marker);
        if(p != std::string::npos)
        {
            s.replace(p, std::strlen(marker), "<code>" + md_escape(codes[i]) + "</code>");
        }
    }
    return s;
}

static bool md_is_table_sep(const std::string& line)
{
    std::string s = md_trim(line);
    if(s.empty() || (s[0] != '|' && s.back() != '|')) return false;
    bool dash = false;
    for(char c : s)
    {
        if(c == '-') dash = true;
        else if(c != '|' && c != ':' && c != ' ') return false;
    }
    return dash;
}

static std::string md_table_row(const std::string& line, bool header)
{
    std::string s = md_trim(line);
    if(!s.empty() && s[0] == '|') s.erase(0, 1);
    if(!s.empty() && s.back() == '|') s.pop_back();
    std::string r = "<tr>";
    const char* tag = header ? "th" : "td";
    for(const std::string& cell : md_split(s, '|'))
    {
        r += "<"; r += tag; r += ">";
        r += md_render_inline(md_trim(cell)); /* md_render_inline escapes raw text itself */
        r += "</"; r += tag; r += ">\n";
    }
    r += "</tr>\n";
    return r;
}

static std::string md_to_html_body(const std::string& md)
{
    std::vector<std::string> lines;
    {
        std::string cur;
        for(char c : md)
        {
            if(c == '\n') { if(!cur.empty() && cur.back() == '\r') cur.pop_back(); lines.push_back(cur); cur.clear(); }
            else cur += c;
        }
        if(!cur.empty() || (!md.empty() && md.back() != '\n')) lines.push_back(cur);
    }

    std::string html;
    bool in_code = false, in_list = false, in_item = false;
    std::string list_type;
    size_t i = 0;

    auto close_list = [&]() {
        if(!in_list) return;
        if(in_item) { html += "</li>\n"; in_item = false; }
        html += (list_type == "ul" ? "</ul>\n" : "</ol>\n");
        in_list = false;
        list_type.clear();
    };

    while(i < lines.size())
    {
        const std::string& line = lines[i];
        std::string t = md_trim(line);

        if(md_starts(line, "```") || md_starts(t, "```"))
        {
            close_list();
            if(in_code) { html += "</code></pre>\n"; in_code = false; }
            else { html += "<pre><code>"; in_code = true; }
            i++;
            continue;
        }
        if(in_code)
        {
            html += md_escape(line);
            html += "\n";
            i++;
            continue;
        }
        if(in_item && !line.empty() && line[0] == ' ')
        {
            html += "<br>";
            html += md_render_inline(t);
            i++;
            continue;
        }
        if(t.empty())
        {
            close_list();
            i++;
            continue;
        }

        /* Headings */
        int level = 0;
        if(md_starts(t, "###### ")) level = 6;
        else if(md_starts(t, "##### ")) level = 5;
        else if(md_starts(t, "#### ")) level = 4;
        else if(md_starts(t, "### ")) level = 3;
        else if(md_starts(t, "## ")) level = 2;
        else if(md_starts(t, "# ")) level = 1;
        if(level)
        {
            close_list();
            std::string content = t.substr(static_cast<size_t>(level) + 1);
            html += "<h" + std::to_string(level) + ">";
            html += md_render_inline(md_trim(content));
            i++;
            if(md_trailing_break(line))
            {
                while(i < lines.size())
                {
                    std::string nt = md_trim(lines[i]);
                    if(md_starts_block(nt)) break;
                    html += "<br>";
                    html += md_render_inline(nt);
                    i++;
                }
            }
            html += "</h" + std::to_string(level) + ">\n";
            continue;
        }

        if(t == "---" || t == "***" || t == "___")
        {
            close_list();
            html += "<hr>\n";
            i++;
            continue;
        }

        if(md_starts(t, "- ") || md_starts(t, "* "))
        {
            if(!in_list || list_type != "ul")
            {
                close_list();
                html += "<ul>\n";
                in_list = true;
                list_type = "ul";
            }
            else if(in_item) html += "</li>\n";
            html += "<li>";
            html += md_render_inline(t.substr(2));
            in_item = true;
            i++;
            continue;
        }

        size_t content_at = 0;
        if(md_is_ordered_item(t, &content_at))
        {
            int num = 0;
            for(size_t j = 0; j < content_at - 2 && j < t.size(); j++)
                if(t[j] >= '0' && t[j] <= '9') num = num * 10 + (t[j] - '0');
            if(!in_list || list_type != "ol")
            {
                close_list();
                html += (num != 1) ? "<ol start=\"" + std::to_string(num) + "\">\n" : "<ol>\n";
                in_list = true;
                list_type = "ol";
            }
            else if(in_item) html += "</li>\n";
            html += "<li>";
            html += md_render_inline(t.substr(content_at));
            in_item = true;
            i++;
            continue;
        }

        if(md_starts(t, "|"))
        {
            close_list();
            std::vector<std::string> rows;
            while(i < lines.size() && md_starts(md_trim(lines[i]), "|"))
            {
                rows.push_back(lines[i]);
                i++;
            }
            if(rows.size() >= 2 && md_is_table_sep(rows[1]))
            {
                html += "<table>\n<thead>\n";
                html += md_table_row(rows[0], true);
                html += "</thead>\n<tbody>\n";
                for(size_t j = 2; j < rows.size(); j++) html += md_table_row(rows[j], false);
                html += "</tbody>\n</table>\n";
            }
            else
            {
                html += "<table>\n";
                for(const std::string& row : rows) html += md_table_row(row, false);
                html += "</table>\n";
            }
            continue;
        }

        close_list();

        if(md_starts(t, "> "))
        {
            html += "<blockquote>\n";
            bool first = true;
            while(i < lines.size())
            {
                std::string nt = md_trim(lines[i]);
                if(nt.empty() || !md_starts(nt, "> ")) break;
                if(!first) html += md_trailing_break(lines[i - 1]) ? "<br>\n" : "\n";
                html += md_render_inline(nt.substr(2));
                html += "\n";
                first = false;
                i++;
            }
            html += "</blockquote>\n";
            continue;
        }

        /* Paragraph: consecutive non-block lines. */
        html += "<p>";
        bool first = true;
        while(i < lines.size())
        {
            std::string nt = md_trim(lines[i]);
            if(!first && md_starts_block(nt)) break;
            if(!first) html += md_trailing_break(lines[i - 1]) ? "<br>\n" : "\n";
            html += md_render_inline(nt);
            first = false;
            i++;
        }
        html += "</p>\n";
    }

    if(in_code) html += "</code></pre>\n";
    close_list();
    return html;
}

/* Embedded stylesheet: md_render.nim's cssStr with CSS variables resolved
 * (litehtml has no var()/dark-scheme support). */
static const char* kMdCss =
    "body{font-family:'Segoe UI',Helvetica,Arial,sans-serif;font-size:16px;line-height:1.6;"
    "color:#1a1a1a;background:#ffffff;padding:32px;}"
    "h1,h2,h3,h4,h5,h6{color:#111111;margin-top:24px;margin-bottom:16px;font-weight:bold;line-height:1.25;}"
    "h1{font-size:2em;border-bottom:1px solid #d0d7de;padding-bottom:.3em;}"
    "h2{font-size:1.5em;border-bottom:1px solid #d0d7de;padding-bottom:.3em;}"
    "h3{font-size:1.25em;}h4{font-size:1em;}"
    "p{margin-bottom:16px;text-align:justify;}"
    "a{color:#0366d6;text-decoration:none;}a:hover{text-decoration:underline;}"
    "ul,ol{margin-bottom:16px;padding-left:2em;}li{margin:.25em 0;}"
    "code{font-family:Consolas,'Liberation Mono',monospace;font-size:85%;"
    "background:#f4f4f4;color:#333333;padding:.2em .4em;}"
    "pre{background:#f4f4f4;padding:16px;margin-bottom:16px;}"
    "pre code{background:none;padding:0;font-size:85%;line-height:1.45;}"
    "blockquote{margin:0 0 16px;padding:0 1em;border-left:.25em solid #d0d7de;"
    "background:#f6f8fa;color:#8b949e;}"
    "blockquote p{margin-bottom:0;}"
    "table{border-collapse:collapse;width:100%;margin-bottom:16px;}"
    "th,td{border:1px solid #d0d7de;padding:8px 12px;text-align:left;}"
    "th{background:#f6f8fa;font-weight:bold;}"
    "hr{border:none;border-top:1px solid #d0d7de;margin:24px 0;}"
    "img{max-width:100%;}";

static std::string markdown_to_full_html(const std::string& md, const std::string& base_dir)
{
    std::string extra_css;
    if(!base_dir.empty())
    {
        std::vector<unsigned char> css;
        std::string sep = (base_dir.back() == '/' || base_dir.back() == '\\') ? "" : "/";
        if(litedocx::read_file_bytes(base_dir + sep + "stile.css", css))
        {
            extra_css.assign(reinterpret_cast<const char*>(css.data()), css.size());
        }
    }
    std::string html = "<!DOCTYPE html><html><head><meta charset=\"utf-8\">";
    html += "<style>";
    html += kMdCss;
    html += "</style>";
    if(!extra_css.empty())
    {
        html += "<style>";
        html += extra_css;
        html += "</style>";
    }
    html += "</head><body>";
    html += md_to_html_body(md);
    html += "</body></html>";
    return html;
}

void* open_impl(const void* data, size_t size, const std::string& file_name, const ld_callbacks* cb,
                    int viewport_width, int viewport_height, bool html = false,
                    const std::string& base_dir = "", bool markdown = false)
{
    if(!data || size == 0)
    {
        set_error("dati vuoti");
        return nullptr;
    }

    auto* h = new (std::nothrow) ld_doc();
        if(!h)
        {
            set_error("memoria insufficiente");
            return nullptr;
        }

        HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        h->com_initialized = SUCCEEDED(hr);

        auto* container       = new (std::nothrow) ld_container();
        if(!container)
        {
            if(h->com_initialized)
            {
                CoUninitialize();
            }
            delete h;
            set_error("memoria insufficiente");
            return nullptr;
        }
        h->container = container;
        if(cb)
        {
            container->cb = *cb;
        }
        container->viewport_w = viewport_width > 0 ? viewport_width : 800;
        container->viewport_h = viewport_height > 0 ? viewport_height : 600;
        /* Renderer mode: text measurement is delegated to the host, so the
         * DLL never needs its own measure DC (and never touches GDI from the
         * layout worker on the host's behalf). */
        if(!container->cb.renderer)
        {
            container->m_measure_dc = GetDC(nullptr);
        }

        if(h->com_initialized)
        {
            CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_IWICImagingFactory,
                             reinterpret_cast<void**>(&container->wic));
        }

        try
        {
            if(html)
            {
                /* HTML pipeline: litehtml parses the document itself (gumbo);
                 * no ZIP package, no OOXML model behind it. Markdown input is
                 * converted to a full HTML page first (md_render.nim port). */
                container->is_html = true;
                container->is_markdown = markdown;
                container->base_dir = base_dir;
                std::string html_text;
                if(markdown)
                {
                    html_text = markdown_to_full_html(
                        std::string(static_cast<const char*>(data), size), base_dir);
                }
                else
                {
                    html_text.assign(static_cast<const char*>(data), size);
                }
                litehtml::estring html_str(html_text);
                litehtml::document::ptr doc = litehtml::document::createFromString(html_str, container);
                if(!doc)
                {
                    set_error("apertura HTML fallita");
                    if(container->wic) container->wic->Release();
                    delete container;
                    if(h->com_initialized) CoUninitialize();
                    delete h;
                    return nullptr;
                }
                h->doc    = doc;
                h->page_w = container->viewport_w;
                h->page_h = container->viewport_h;
                h->m_page_height_px = container->viewport_h;
                container->doc = doc;
                set_error("");
                return h;
            }

            auto model = std::make_unique<litedocx::DocxModel>();
            std::string err;
            if(!litedocx::load_docx_package(data, size, file_name, *model, err))
            {
                set_error(err.empty() ? "apertura DOCX fallita" : err);
                if(container->wic)
                {
                    container->wic->Release();
                }
                delete container;
                if(h->com_initialized)
                {
                    CoUninitialize();
                }
                delete h;
                return nullptr;
            }

            container->model = model.get();
            container->text_width_cache.reset_stats();
            litedocx::DocxBuilder builder(*model, container);
            litehtml::document::ptr doc = builder.build();
            TLOG("TextWidthCache (open): hits=%zu misses=%zu\n",
                 container->text_width_cache.hits(), container->text_width_cache.misses());
            if(!doc)
            {
                DLOG("[LITEDOCX_OPEN] build failed\n");
                set_error(builder.error().empty() ? "conversione DOCX fallita" : builder.error());
                container->model = nullptr;
                if(container->wic)
                {
                    container->wic->Release();
                }
                delete container;
                if(h->com_initialized)
                {
                    CoUninitialize();
                }
                delete h;
                return nullptr;
            }

            h->doc    = doc;
            h->page_w = builder.page_width();
            h->page_h = builder.page_height();
            h->m_page_height_px = builder.page_height();  // Cache for pagination

            /* Extract paragraph OOXML for in-memory editing.
             * Popola model.paragraph_ooxml da document_xml per ld_paragraph_get_ooxml.
             * REGRESSION FIX: deve essere chiamato PRIMA di std::move(model) in container->owned_model.
             * Indice nel vettore = data-ld-paragraph-index assegnato in DocxBuilder. */
            extract_paragraph_ooxml(*model);

            // Transfer model ownership into the container so that media data
            // remains valid for the whole document lifetime.
            container->owned_model = std::move(model);
            container->doc = doc;
            set_error("");
            return h;
        } catch(const std::exception& ex)
        {
            set_error(ex.what());
        } catch(...)
        {
            set_error("eccezione durante la conversione DOCX");
        }

        if(container->wic)
        {
            container->wic->Release();
        }
        delete container;
        if(h->com_initialized)
        {
            CoUninitialize();
        }
        delete h;
        return nullptr;
    }
} // namespace

extern "C" {

/* A ZIP image (PK\x03\x04) is a DOCX package; anything else is HTML. */
static bool looks_like_zip(const void* data, size_t size)
{
    const unsigned char* p = static_cast<const unsigned char*>(data);
    return data && size >= 4 && p[0] == 'P' && p[1] == 'K' && p[2] == 3 && p[3] == 4;
}

static std::string dir_of(const std::string& path)
{
    size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? std::string() : path.substr(0, slash);
}

void* ld_open_file(const char* path, const ld_callbacks* cb, int viewport_width, int viewport_height)
{
    if(!path || !path[0])
    {
        set_error("percorso vuoto");
        return nullptr;
    }
    std::vector<unsigned char> data;
    if(!litedocx::read_file_bytes(path, data))
    {
        set_error("impossibile leggere il file");
        return nullptr;
    }
    if(!looks_like_zip(data.data(), data.size()))
    {
        std::string lower_path = path;
        for(char& c : lower_path) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool markdown = lower_path.size() >= 3 &&
                        (lower_path.compare(lower_path.size() - 3, 3, ".md") == 0 ||
                         (lower_path.size() >= 9 &&
                          lower_path.compare(lower_path.size() - 9, 9, ".markdown") == 0));
        return open_impl(data.data(), data.size(), litedocx::base_name(path), cb,
                         viewport_width, viewport_height, true, dir_of(path), markdown);
    }
    return open_impl(data.data(), data.size(), litedocx::base_name(path), cb, viewport_width, viewport_height);
}

void* ld_open_memory(const void* data, size_t size, const ld_callbacks* cb, int viewport_width, int viewport_height)
{
    if(!looks_like_zip(data, size))
    {
        /* No filename to sniff: HTML if it looks like markup, Markdown otherwise. */
        std::string head;
        if(data && size) head.assign(static_cast<const char*>(data), size < 512 ? size : 512);
        for(char& c : head) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        bool markdown = head.find("<html") == std::string::npos &&
                        head.find("<!doctype") == std::string::npos &&
                        head.find("<body") == std::string::npos;
        return open_impl(data, size, "", cb, viewport_width, viewport_height, true, "", markdown);
    }
    return open_impl(data, size, "", cb, viewport_width, viewport_height);
}

void* ld_open_html_file(const char* path, const ld_callbacks* cb, int viewport_width, int viewport_height)
{
    if(!path || !path[0])
    {
        set_error("percorso HTML vuoto");
        return nullptr;
    }
    std::vector<unsigned char> data;
    if(!litedocx::read_file_bytes(path, data))
    {
        set_error("impossibile leggere il file HTML");
        return nullptr;
    }
    return open_impl(data.data(), data.size(), litedocx::base_name(path), cb,
                     viewport_width, viewport_height, true, dir_of(path));
}

void* ld_open_html_memory(const void* data, size_t size, const char* base_dir, const ld_callbacks* cb,
                          int viewport_width, int viewport_height)
{
    return open_impl(data, size, "", cb, viewport_width, viewport_height, true,
                     base_dir ? base_dir : "");
}

int ld_is_html_doc(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->container || !h->container->is_html) return 0;
    return h->container->is_markdown ? 2 : 1;
}

char* ld_markdown_to_html(const char* md, size_t len, const char* base_dir)
{
    if(!md) return nullptr;
    std::string html = markdown_to_full_html(std::string(md, len), base_dir ? base_dir : "");
    char* out = static_cast<char*>(std::malloc(html.size() + 1));
    if(!out) return nullptr;
    std::memcpy(out, html.c_str(), html.size() + 1);
    return out;
}

int ld_render(void* doc, int max_width)
{
    LDLOG("ld_render called, max_width=%d", max_width);
    DLOG_W("[LITEDOCX] ld_render ENTRY\n");
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc)
    {
        DLOG_W("[LITEDOCX] ld_render NULL CHECK FAILED\n");
        return 0;
    }
    DLOG_W("[LITEDOCX] ld_render AFTER NULL CHECK\n");
    try
    {
        // CRITICAL: Font cache invalidation due to zoom change.
        // When the user changes zoom (Ctrl+mouse wheel), the viewer calls
        // ld_invalidate_font_cache() which sets m_fonts_invalidated flag.
        // We must clear the font cache AND rebuild the render tree so that
        // subsequent layout pass creates new HFONTs with size * g_zoom.
        // Without rebuild_render_tree(), the old render tree would reuse
        // stale font_metrics and text would not scale with zoom.
        // This runs on the worker thread to avoid race with UI thread.
        // IMPORTANT: Only do this if the document has already been rendered
        // (m_full_layout_done == true). If the document was just rebuilt
        // (e.g., after paragraph edit), there's no font cache to clear yet.
        if (h->m_fonts_invalidated)
        {
            DLOG_W("[LITEDOCX] ld_render: font cache invalidated START\n");
            DLOG_W("[LITEDOCX] ld_render: checking m_full_layout_done\n");
            if (h->m_full_layout_done && h->doc)
            {
                DLOG_W("[LITEDOCX] ld_render: calling clear_font_cache\n");
                try {
                    h->doc->clear_font_cache();
                    DLOG_W("[LITEDOCX] ld_render: clear_font_cache done\n");
                    h->doc->rebuild_render_tree();
                    DLOG_W("[LITEDOCX] ld_render: rebuild_render_tree done\n");
                } catch (...) {
                    DLOG_W("[LITEDOCX] ld_render: EXCEPTION\n");
                }
            }
            else
            {
                DLOG_W("[LITEDOCX] ld_render: SKIPPING clear_font_cache\n");
            }
            DLOG_W("[LITEDOCX] ld_render: after if/else\n");
            if (h->container)
            {
                h->container->text_width_cache.clear();
            }
            h->m_fonts_invalidated = false;
            DLOG_W("[LITEDOCX] ld_render: font cache handling DONE\n");
        }

        // DO NOT overwrite viewport_w here! viewport_w should remain the visual page width
        // (set by ld_open_file/ld_open_memory) for media queries.
        // max_width is the LAYOUT width (content width for wrapping/justification).
        if(h->container)
        {
            h->container->layout_width = max_width;
        }
        int w = static_cast<int>(h->doc->render(max_width));
        LDLOG("ld_render done, width=%d", w);

        if(h->container)
        {
            h->container->doc = h->doc;
            h->container->rebuild_table_cells();
        }
        // Full layout fatto: marca flag e invalida cache pagine per ricalcolo geometria reale
        h->m_full_layout_done = true;
        h->m_page_heights.clear();
        h->m_page_y_offsets.clear();
        h->m_last_rendered_page = -1; // extract_page_geometry ricalcolerà geometria REALE alla prossima chiamata
        return w;
    } catch(...)
    {
        set_error("errore durante il layout");
        return 0;
    }
}

void ld_draw(void* doc, void* hdc, int x, int y, int clip_x, int clip_y, int clip_w, int clip_h)
{
    auto* h = static_cast<ld_doc*>(doc);
    int doc_w = h && h->doc ? (int)h->doc->width() : 0;
    int doc_h = h && h->doc ? (int)h->doc->height() : 0;
#if LITEDOCX_CONSOLE_LOG
    DLOG("[LD_DRAW] doc=%p x=%d y=%d clip=(%d,%d,%d,%d) doc_w=%d doc_h=%d\n",
            doc, x, y, clip_x, clip_y, clip_w, clip_h, doc_w, doc_h);
#endif
    LDBG((std::string("[LITEDOCX_DRAW] at (") + std::to_string(x) + "," + std::to_string(y) + ") clip=(" + std::to_string(clip_x) + "," + std::to_string(clip_y) + "," + std::to_string(clip_w) + "," + std::to_string(clip_h) + ")\n").c_str());
    if(!h || !h->doc)
    {
        return;
    }
    litehtml::position clip(clip_x, clip_y, clip_w, clip_h);
    try
    {
        h->doc->draw(reinterpret_cast<litehtml::uint_ptr>(hdc), x, y, &clip);
        LDBG("[LITEDOCX_DRAW] draw returned\n");
    } catch(...)
    {
        set_error("errore durante il disegno");
    }
}

void ld_set_visual_padding(void* doc, int visual_padding_x, int visual_padding_y)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(h && h->container)
    {
        h->container->visual_padding_x = visual_padding_x;
        h->container->visual_padding_y = visual_padding_y;
    }
}

void ld_set_justification_width(void* doc, int justification_width)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(h && h->container)
    {
        h->container->justification_width = justification_width;
    }
}

int ld_width(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    return h && h->doc ? static_cast<int>(h->doc->width()) : 0;
}

int ld_height(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    return h && h->doc ? static_cast<int>(h->doc->height()) : 0;
}

int ld_page_width(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    return h ? h->page_w : 0;
}

int ld_page_height(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    return h ? h->page_h : 0;
}

int ld_mouse_over(void* doc, int x, int y, int client_x, int client_y)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc)
    {
        return 0;
    }
    try
    {
        return h->doc->on_mouse_over(x, y, client_x, client_y,
                                     [h](const litehtml::position& p) { fire_redraw(h, p); })
                   ? 1
                   : 0;
    } catch(...)
    {
        return 0;
    }
}

int ld_lbutton_down(void* doc, int x, int y, int client_x, int client_y)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc)
    {
        return 0;
    }
    try
    {
        return h->doc->on_lbutton_down(x, y, client_x, client_y,
                                       [h](const litehtml::position& p) { fire_redraw(h, p); })
                   ? 1
                   : 0;
    } catch(...)
    {
        return 0;
    }
}

int ld_lbutton_up(void* doc, int x, int y, int client_x, int client_y)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc)
    {
        return 0;
    }
    try
    {
        return h->doc->on_lbutton_up(x, y, client_x, client_y,
                                     [h](const litehtml::position& p) { fire_redraw(h, p); })
                   ? 1
                   : 0;
    } catch(...)
    {
        return 0;
    }
}

int ld_mouse_leave(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc)
    {
        return 0;
    }
    try
    {
        return h->doc->on_mouse_leave([h](const litehtml::position& p) { fire_redraw(h, p); }) ? 1 : 0;
    } catch(...)
    {
        return 0;
    }
}

int ld_find_box(void* doc, const char* id, int* px, int* py, int* pw, int* ph)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc || !id || !id[0])
    {
        return 0;
    }
    try
    {
        auto fill = [&](const litehtml::element::ptr& el) {
            litehtml::position pos = el->get_placement();
            if(px)
                *px = static_cast<int>(pos.x);
            if(py)
                *py = static_cast<int>(pos.y);
            if(pw)
                *pw = static_cast<int>(pos.width);
            if(ph)
                *ph = static_cast<int>(pos.height);
        };

        auto list = h->doc->root()->select_all("[data-field]");
        for(auto& el : list)
        {
            if(!el)
                continue;
            const char* a = el->get_attr("data-field");
            if(a && std::strcmp(a, id) == 0)
            {
                fill(el);
                return 1;
            }
        }

        list = h->doc->root()->select_all("[id]");
        for(auto& el : list)
        {
            if(!el)
                continue;
            const char* a = el->get_attr("id");
            if(a && std::strcmp(a, id) == 0)
            {
                fill(el);
                return 1;
            }
        }
    } catch(...)
    {
    }
    return 0;
}

const char* ld_last_error(void)
{
    return last_error().c_str();
}

const char* ld_version(void)
{
    return "litedocx 0.1";
}

int ld_table_count(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc || !h->container)
    {
        return 0;
    }
    try
    {
        auto tables = h->doc->root()->select_all("table");
        return static_cast<int>(tables.size());
    } catch(...)
    {
        return 0;
    }
}

int ld_get_table_cells(void* doc, int table_index, ld_table_cell_info** out_cells, int* out_count)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h || !h->doc || !h->container)
    {
        if(out_count) *out_count = 0;
        if(out_cells) *out_cells = nullptr;
        return 0;
    }
    try
    {
        const auto& cells = h->container->table_cells;
        int count = 0;
        for(const auto& c : cells)
        {
            if(c.table_index == table_index)
                ++count;
        }
        
        if(out_count) *out_count = count;
        
        if(!out_cells || count == 0)
        {
            return count;
        }
        
        ld_table_cell_info* arr = (ld_table_cell_info*)malloc(count * sizeof(ld_table_cell_info));
        if(!arr)
        {
            if(out_count) *out_count = 0;
            return 0;
        }
        
        int idx = 0;
        for(const auto& c : cells)
        {
            if(c.table_index == table_index)
            {
                arr[idx].table_index = c.table_index;
                arr[idx].row_index = c.row_index;
                arr[idx].col_index = c.col_index;
                arr[idx].row_span = c.row_span;
                arr[idx].col_span = c.col_span;
                arr[idx].is_header = c.is_header;
                arr[idx].x = c.x;
                arr[idx].y = c.y;
                arr[idx].w = c.w;
                arr[idx].h = c.h;
                arr[idx].bg_color = c.bg_color;
                arr[idx].border_left_w = c.border_left_w;
                arr[idx].border_top_w = c.border_top_w;
                arr[idx].border_right_w = c.border_right_w;
                arr[idx].border_bottom_w = c.border_bottom_w;
                arr[idx].border_left_c = c.border_left_c;
                arr[idx].border_top_c = c.border_top_c;
                arr[idx].border_right_c = c.border_right_c;
                arr[idx].border_bottom_c = c.border_bottom_c;
                arr[idx].padding_left = c.padding_left;
                arr[idx].padding_top = c.padding_top;
                arr[idx].padding_right = c.padding_right;
                arr[idx].padding_bottom = c.padding_bottom;
                arr[idx].valign = c.valign.empty() ? nullptr : c.valign.c_str();
                ++idx;
            }
        }
        *out_cells = arr;
        return count;
    } catch(...)
    {
        if(out_count) *out_count = 0;
        if(out_cells) *out_cells = nullptr;
        return 0;
    }
}

void ld_free_table_cells(ld_table_cell_info* cells)
{
    if(cells)
    {
        free(cells);
    }
}

// ===== Paginated layout API (Fase 4) =====

static void extract_page_geometry(ld_doc* h)
{
    LDLOG("extract_page_geometry called, m_full_layout_done=%d, m_page_heights.size()=%zu", h ? h->m_full_layout_done : -99, h ? h->m_page_heights.size() : 99);
    if (!h || !h->doc || !h->doc->root())
        return;
    
    // Already extracted?
    if (!h->m_page_heights.empty())
    {
        LDLOG("extract_page_geometry: already extracted, returning cached");
        return;
    }
    
    // Se full layout NON fatto: restituisci stima (non triggerare render su UI thread)
    if (!h->m_full_layout_done)
    {
        LDLOG("extract_page_geometry: full layout not done, returning estimate (m_page_height_px=%d)", h->m_page_height_px);
        h->m_page_y_offsets.push_back(0);
        h->m_page_heights.push_back(h->m_page_height_px > 0 ? h->m_page_height_px : 1000);
        return;
    }
    
    LDLOG("extract_page_geometry: full layout done, computing real geometry from page-breaks");
    // Full layout fatto: calcola geometria REALE dai page-break
    auto page_breaks = h->doc->root()->select_all("[data-page-break]");
    
    int last_y = 0;
    for (const auto& el : page_breaks)
    {
        if (!el) continue;
        litehtml::position pos = el->get_placement();
        int page_h = static_cast<int>(pos.y - last_y);
        if (page_h > 0)
        {
            h->m_page_y_offsets.push_back(last_y);
            h->m_page_heights.push_back(page_h);
            last_y = static_cast<int>(pos.y);
        }
    }
    
    // Last page: from last page-break to end of document
    int doc_h = static_cast<int>(h->doc->height());
    if (doc_h > last_y)
    {
        h->m_page_y_offsets.push_back(last_y);
        h->m_page_heights.push_back(doc_h - last_y);
    }
    else if (h->m_page_heights.empty())
    {
        // No page breaks at all -> single page
        h->m_page_y_offsets.push_back(0);
        h->m_page_heights.push_back(doc_h > 0 ? doc_h : h->m_page_height_px);
    }
    
    h->m_last_rendered_page = static_cast<int>(h->m_page_heights.size()) - 1;
    LDLOG("extract_page_geometry: computed %d pages, m_last_rendered_page=%d", h->m_last_rendered_page + 1, h->m_last_rendered_page);
}

int ld_get_page_count(void* doc)
{
    LDLOG("ld_get_page_count called");
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc)
        return 0;
    
    extract_page_geometry(h);
    int count = static_cast<int>(h->m_page_heights.size());
    LDLOG("ld_get_page_count returning %d", count);
    return count;
}

int ld_get_page_height(void* doc, int page_idx)
{
    LDLOG("ld_get_page_height called, page_idx=%d", page_idx);
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || page_idx < 0)
        return 0;
    
    extract_page_geometry(h);
    if (page_idx >= static_cast<int>(h->m_page_heights.size()))
        return 0;
    
    int hgt = h->m_page_heights[page_idx];
    LDLOG("ld_get_page_height returning %d", hgt);
    return hgt;
}

int ld_render_range(void* doc, int page_idx, int viewport_h, int max_width)
{
    LDLOG("ld_render_range called, page_idx=%d, viewport_h=%d, max_width=%d", page_idx, viewport_h, max_width);
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc)
        return 0;
    
    // For now: ensure full layout on first call, then no-op
    if (h->m_last_rendered_page == -1)
    {
        LDLOG("ld_render_range: first call, doing full layout");
        int w = max_width > 0 ? max_width : (h->container ? h->container->viewport_w : 800);
        int rendered_w = static_cast<int>(h->doc->render(w));
        if (h->container)
        {
            h->container->doc = h->doc;
            h->container->rebuild_table_cells();
        }
        // Dopo il full layout, m_last_rendered_page viene settato da extract_page_geometry
        // quando verrà chiamato da ld_get_page_count/height
        extract_page_geometry(h);
        return rendered_w;
    }
    
    LDLOG("ld_render_range: already laid out, returning width");
    // Already laid out
    return ld_width(doc);
}

/* ------------------------------------------------------------------------- */
/* Fase 3: prototipo di rilayout locale a blocchi                             */
/* ------------------------------------------------------------------------- */
namespace
{
    /* True se el o un discendente e' fuori dal flusso normale (float,
     * absolute/fixed): il rilayout locale di un singolo blocco non e' sicuro. */
    bool block_has_out_of_flow(const litehtml::element::ptr& el)
    {
        if(!el)
            return false;
        if(el->css().get_float() != litehtml::float_none)
            return true;
        const litehtml::element_position pos = el->css().get_position();
        if(pos == litehtml::element_position_absolute || pos == litehtml::element_position_fixed)
            return true;
        for(const auto& child : el->children())
        {
            if(block_has_out_of_flow(child))
                return true;
        }
        return false;
    }

    /* Dipendenze strutturali riconoscibili direttamente nell'OOXML del
     * paragrafo. Conservativo: qualunque marcatore noto che richiede il
     * layout completo rende il blocco non semplice. */
    unsigned block_deps_from_ooxml(const std::string& p_xml, bool* single_paragraph)
    {
        unsigned deps = 0;
        if(p_xml.find("<w:tbl") != std::string::npos)
            deps |= LD_BLOCK_DEP_TABLE;
        if(p_xml.find("<w:drawing") != std::string::npos || p_xml.find("<w:pict") != std::string::npos ||
           p_xml.find("<w:object") != std::string::npos || p_xml.find("<w:txbxContent") != std::string::npos)
            deps |= LD_BLOCK_DEP_FLOAT;
        if(p_xml.find("w:type=\"page\"") != std::string::npos ||
           p_xml.find("<w:pageBreakBefore") != std::string::npos ||
           p_xml.find("<w:sectPr") != std::string::npos)
            deps |= LD_BLOCK_DEP_PAGE_BREAK;
        if(p_xml.find("<w:numPr") != std::string::npos)
            deps |= LD_BLOCK_DEP_LIST;
        if(single_paragraph)
        {
            const size_t first_end = p_xml.find("</w:p>");
            *single_paragraph    = first_end != std::string::npos &&
                                p_xml.find("</w:p>", first_end + 6) == std::string::npos;
        }
        return deps;
    }

    std::string wrap_single_paragraph_xml(const std::string& p_xml)
    {
        std::string xml;
        xml.reserve(p_xml.size() + 256);
        xml += "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>";
        xml += "<w:document xmlns:w=\"http://schemas.openxmlformats.org/wordprocessingml/2006/main\">";
        xml += "<w:body>";
        xml += p_xml;
        xml += "</w:body></w:document>";
        return xml;
    }

    /* Primo elemento con data-ld-paragraph-index == para_index.
     * DFS con uscita anticipata: evita la select_all O(documento) che
     * scandisce e colleziona tutti i paragrafi a ogni misura. L'attributo
     * e' assegnato solo ai <p>, quindi get_attr viene chiamato solo lì. */
    litehtml::element::ptr find_paragraph_element(const litehtml::element::ptr& root, int para_index)
    {
        if(!root)
            return nullptr;
        if(root->tag() == litehtml::_p_)
        {
            const char* idx_str = root->get_attr("data-ld-paragraph-index");
            if(idx_str && std::atoi(idx_str) == para_index)
                return root;
        }
        for(const auto& child : root->children())
        {
            auto found = find_paragraph_element(child, para_index);
            if(found)
                return found;
        }
        return nullptr;
    }

    /* Estrazione del layout di un mini-documento nei callback del chiamante
     * (Fase 4). Definita accanto a ld_extract_layout, che usa la stessa
     * tecnica sul documento principale. */
    void extract_mini_layout(ld_doc* h, const litehtml::document::ptr& mini_doc,
                             const ld_layout_cache_ops* ops, void* user);

    /* Costruisce e layouta un mini-documento con il solo paragrafo dato,
     * riusando stili, sezione e container del documento principale.
     * Ritorna 1 e riempie out_w/out_h con il box del paragrafo misurato.
     * Con ops != NULL esegue anche la draw pass di estrazione: la cache
     * del chiamante (user) riceve paragrafi e run del blocco ricalcolato. */
    int measure_paragraph_height(ld_doc* h, int para_index, int max_width,
                                 const ld_layout_cache_ops* ops, void* user,
                                 int* out_w, int* out_h)
    {
        if(!h || !h->container || !h->container->model)
            return 0;
        litedocx::DocxModel& model = *h->container->model;
        if(para_index < 0 || para_index >= static_cast<int>(model.paragraph_ooxml.size()))
            return 0;

        /* Copia leggera: niente media (i paragrafi semplici non hanno
         * immagini), niente OOXML per-paragrafo (non serve al builder). */
        litedocx::DocxModel mini;
#if REL_MEASURE_LOGS
        LARGE_INTEGER tf, ta, tb;
        QueryPerformanceFrequency(&tf);
        auto ms_since = [&](void) -> double {
            QueryPerformanceCounter(&tb);
            return (tb.QuadPart - ta.QuadPart) * 1000.0 /
                   (tf.QuadPart > 0 ? tf.QuadPart : 1);
        };
        double copy_ms, build_ms, render_ms, box_ms;
        QueryPerformanceCounter(&ta);
#endif
        mini.styles        = model.styles;
        mini.numbering     = model.numbering;
        mini.rels          = model.rels;
        mini.theme         = model.theme;
        mini.section       = model.section;
        mini.styles_xml    = model.styles_xml;
        mini.numbering_xml = model.numbering_xml;
        mini.theme_xml     = model.theme_xml;
        mini.rels_xml      = model.rels_xml;
        mini.file_name     = model.file_name;
        mini.document_xml  = wrap_single_paragraph_xml(model.paragraph_ooxml[para_index]);
#if REL_MEASURE_LOGS
        copy_ms = ms_since();
        QueryPerformanceCounter(&ta);
#endif

        litedocx::DocxBuilder builder(mini, h->container);
        litehtml::document::ptr mini_doc = builder.build();
        if(!mini_doc)
            return 0;
#if REL_MEASURE_LOGS
        build_ms = ms_since();
        QueryPerformanceCounter(&ta);
#endif
        mini_doc->render(max_width);
        if(!mini_doc->root())
            return 0;
#if REL_MEASURE_LOGS
        render_ms = ms_since();
        QueryPerformanceCounter(&ta);
#endif
        auto mini_paras = mini_doc->root()->select_all("[data-ld-paragraph-index]");
        if(mini_paras.empty())
            return 0;
        const litehtml::position p = mini_paras.front()->get_placement();
#if REL_MEASURE_LOGS
        box_ms = ms_since();
        RLOG("[REL_BREAK] para=%d copy=%.2f build=%.2f render=%.2f box=%.2f ms\n",
             para_index, copy_ms, build_ms, render_ms, box_ms);
#endif
        if(out_w)
            *out_w = static_cast<int>(p.width);
        if(out_h)
            *out_h = static_cast<int>(p.height);
        /* Fase 4: popola la cache del chiamante con il blocco ricalcolato.
         * Dopo il render, cosi' il draw pass non puo' alterare la misura. */
        if(ops)
            extract_mini_layout(h, mini_doc, ops, user);
        return 1;
    }
} // namespace

namespace {
int relayout_block_impl(ld_doc* h, int para_index, int max_width, int old_h,
                        const ld_layout_cache_ops* ops, void* user,
                        ld_block_layout* out)
{
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);

    if(!h || !h->doc || !h->container || !h->container->model || !out)
        return 0;

    std::memset(out, 0, sizeof(*out));
    out->para_index = para_index;
    out->page_first = -1;
    out->page_last  = -1;
    out->fallback   = 1;
    out->old_h      = old_h > 0 ? old_h : 0;

    auto finish = [&](int rc) -> int {
        QueryPerformanceCounter(&t1);
        out->local_us = static_cast<int>(((t1.QuadPart - t0.QuadPart) * 1000000) /
                                        (freq.QuadPart > 0 ? freq.QuadPart : 1));
        return rc;
    };

    if(max_width <= 0)
        max_width = h->container->layout_width > 0 ? h->container->layout_width : h->container->viewport_w;

    unsigned deps = 0;
    bool     simple = true;
    try
    {
#if REL_MEASURE_LOGS
        LARGE_INTEGER cf, ca, cb;
        QueryPerformanceFrequency(&cf);
        QueryPerformanceCounter(&ca);
#endif
        litehtml::element::ptr pel;
        if(h->doc->root())
            pel = find_paragraph_element(h->doc->root(), para_index);
        if(!pel)
        {
            out->deps = LD_BLOCK_DEP_CONTENT;
            return finish(1);
        }

        if(pel->tag() != litehtml::_p_)
            simple = false;
        for(auto a = pel->parent(); a; a = a->parent())
        {
            if(a->tag() == litehtml::_table_ || a->tag() == litehtml::_td_ || a->tag() == litehtml::_th_ ||
               a->tag() == litehtml::_tr_)
            {
                deps |= LD_BLOCK_DEP_TABLE;
                simple = false;
                break;
            }
        }
        if(pel->css().get_display() == litehtml::display_list_item)
        {
            deps |= LD_BLOCK_DEP_LIST;
            simple = false;
        }
        if(block_has_out_of_flow(pel))
        {
            deps |= LD_BLOCK_DEP_FLOAT;
            simple = false;
        }
        if(!pel->select_all("table").empty())
        {
            deps |= LD_BLOCK_DEP_TABLE;
            simple = false;
        }
        if(!pel->select_all("img").empty())
        {
            deps |= LD_BLOCK_DEP_FLOAT;
            simple = false;
        }

        /* Geometria vecchia: dal parametro (cache viewer) o, se il documento
         * e' gia' layoutato, dal placement corrente. */
        if(out->old_h <= 0 && h->m_full_layout_done)
        {
            const litehtml::position op = pel->get_placement();
            out->old_x = static_cast<int>(op.x);
            out->old_y = static_cast<int>(op.y);
            out->old_w = static_cast<int>(op.width);
            out->old_h = static_cast<int>(op.height);
        }

        const auto& para_ooxml = h->container->model->paragraph_ooxml;
        if(para_index < 0 || para_index >= static_cast<int>(para_ooxml.size()))
        {
            out->deps = deps | LD_BLOCK_DEP_CONTENT;
            return finish(1);
        }
        bool single_paragraph = false;
        deps |= block_deps_from_ooxml(para_ooxml[para_index], &single_paragraph);
        if(!single_paragraph)
            simple = false;
        /* Il blocco e' stato editato: la dipendenza contenuto e' sempre vera. */
        deps |= LD_BLOCK_DEP_CONTENT;

#if REL_MEASURE_LOGS
        QueryPerformanceCounter(&cb);
        RLOG("[REL_CLASS] para=%d classify=%.2f ms\n", para_index,
             (cb.QuadPart - ca.QuadPart) * 1000.0 / (cf.QuadPart > 0 ? cf.QuadPart : 1));
#endif
        out->deps   = deps;
        out->simple = simple ? 1 : 0;
        if(!simple)
            return finish(1);

        int new_w = 0, new_h = 0;
        if(!measure_paragraph_height(h, para_index, max_width, ops, user, &new_w, &new_h))
            return finish(1);
        out->new_x = 0;
        out->new_y = 0;
        out->new_w = new_w;
        out->new_h = new_h;
        if(out->old_h > 0)
            out->delta = out->new_h - out->old_h;
        /* ok solo se il documento principale e' layoutato e il blocco non
         * cambia altezza: nessuno shift da propagare. In Fase 3 questo dato
         * e' di misura: il chiamante fa comunque il render completo perche'
         * dopo un edit l'albero principale non e' layoutato. */
        out->ok       = (h->m_full_layout_done && out->old_h > 0 && out->delta == 0) ? 1 : 0;
        out->fallback = out->ok ? 0 : 1;
        return finish(1);
    }
    catch(...)
    {
        out->deps   = deps | LD_BLOCK_DEP_CONTENT;
        out->simple = 0;
        return finish(0);
    }
}

/* Fase 4 (strada 2): rilayout del solo paragrafo dentro l'albero reale.
 *
 * In litehtml le posizioni dei render item sono relative al content box del
 * genitore: se il paragrafo cambia altezza basta rieseguire il layout del suo
 * render item (con lo stesso containing block del layout precedente), poi
 * traslare del delta i fratelli successivi e propagare il delta alle altezze
 * degli antenati. I sottoalberi traslati non vanno ri-layoutati: le loro
 * posizioni interne restano valide rispetto al genitore.
 *
 * Gate conservativi (ogni fallimento -> 0, il chiamante ricade sul render
 * completo): niente float/posizionati nel sottoalbero, nessun antenato con
 * altezza fissa (il delta non si propagherebbe ai fratelli). */
static int relayout_paragraph_in_tree(ld_doc* h, int para_index, int max_width,
                                     ld_block_layout* out)
{
    (void)max_width; /* il containing block e' gia' memorizzato nel render item */
    if(!h || !h->doc || !h->doc->root() || !out)
        return 0;

    out->simple   = 0;
    out->ok       = 0;
    out->fallback = 1;

    litehtml::element::ptr pel = find_paragraph_element(h->doc->root(), para_index);
    if(!pel)
        return 0;
    auto ri = pel->get_render_item();
    if(!ri)
        return 0;
    auto parent = ri->parent();
    if(!parent)
        return 0;
    if(block_has_out_of_flow(pel))
        return 0;
    /* Float/posizionati nei fratelli PRECEDENTI: il formato del genitore
     * potrebbe ancora essere attivo e restringere le righe del paragrafo.
     * La scansione dei sottoalberi precedenti e' O(documento) in nodi ma non
     * fa layout: costo trascurabile rispetto all'edit. */
    for(auto cur = pel; cur && cur->parent(); cur = cur->parent())
    {
        for(const auto& sib : cur->parent()->children())
        {
            if(sib == cur)
                break;
            if(block_has_out_of_flow(sib))
                return 0;
        }
    }
    for(auto a = parent; a && !a->is_root(); a = a->parent())
    {
        if(!a->css().get_height().is_predefined())
            return 0;
    }

    const litehtml::position old_place = pel->get_placement();
    const litehtml::pixel_t  old_h     = ri->pos().height;
    /* Geometria valida solo se il documento e' gia' stato layoutato almeno
     * una volta (dopo un rebuild completo tutte le posizioni sono azzerate e
     * il containing block memorizzato e' vuoto). */
    if(old_h.value() <= 0.0f || ri->last_containing_block().render_width.value.value() <= 0.0f)
        return 0;

    /* Stessa chiamata del genitore durante il layout completo: il contesto
     * memorizzato e' quello di allora, il formato e' locale (nessun float). */
    ri->render(ri->left(), ri->top(), ri->last_containing_block(), nullptr);

    const litehtml::pixel_t new_h = ri->pos().height;
    /* Shift ESATTO (float) dei fratelli: le altezze litehtml sono
     * frazionarie, troncare accumulerebbe errore a ogni edit. Il delta
     * intero esposto al chiamante e' invece la differenza delle altezze
     * troncate, la stessa grandezza che usa la cache a blocchi. */
    const litehtml::pixel_t shift = new_h - old_h;
    const int               delta = static_cast<int>(new_h) - static_cast<int>(old_h);

    if(shift.value() != 0.0f)
    {
        bool found = false;
        for(auto& sib : parent->children())
        {
            if(sib == ri)
            {
                found = true;
                continue;
            }
            if(found && sib)
                sib->pos().y += shift;
        }
        /* Antenati: cresce l'altezza e si spostano i loro fratelli successivi. */
        for(auto a = parent; a; a = a->parent())
        {
            a->pos().height += shift;
            auto up = a->parent();
            if(!up)
                break;
            bool seen = false;
            for(auto& sib : up->children())
            {
                if(sib == a)
                {
                    seen = true;
                    continue;
                }
                if(seen && sib)
                    sib->pos().y += shift;
            }
        }
        h->doc->adjust_document_height(shift);
    }

    /* La geometria delle pagine dipende dalle y dei page-break: da rifare.
     * L'albero resta comunque layoutato per intero (solo il paragrafo e i
     * successivi sono cambiati), quindi il full layout e' di nuovo valido. */
    h->m_page_heights.clear();
    h->m_page_y_offsets.clear();
    h->m_last_rendered_page = -1;
    h->m_full_layout_done  = true;

    const litehtml::position new_place = pel->get_placement();
    out->para_index = para_index;
    out->old_x      = static_cast<int>(old_place.x);
    out->old_y      = static_cast<int>(old_place.y);
    out->old_w      = static_cast<int>(old_place.width);
    out->old_h      = static_cast<int>(old_h);
    out->new_x      = static_cast<int>(new_place.x);
    out->new_y      = static_cast<int>(new_place.y);
    out->new_w      = static_cast<int>(new_place.width);
    out->new_h      = static_cast<int>(new_h);
    out->delta      = delta;
    out->simple     = 1;
    out->ok         = 1;
    out->fallback   = 0;
    return 1;
}

} // namespace

int ld_relayout_block(void* doc, int para_index, int max_width, int old_h, ld_block_layout* out)
{
    return relayout_block_impl(static_cast<ld_doc*>(doc), para_index, max_width, old_h,
                               nullptr, nullptr, out);
}

int ld_relayout_block_capture(void* doc, int para_index, int max_width, int old_h,
                              ld_block_layout* out, const ld_layout_cache_ops* ops, void* user)
{
    return relayout_block_impl(static_cast<ld_doc*>(doc), para_index, max_width, old_h,
                               ops, user, out);
}

int ld_relayout_paragraph_tree(void* doc, int para_index, int max_width, ld_block_layout* out)
{
    try
    {
        return relayout_paragraph_in_tree(static_cast<ld_doc*>(doc), para_index, max_width, out);
    }
    catch(...)
    {
        return 0;
    }
}

void ld_invalidate_font_cache(void* doc)
{
    // Mark font cache as invalidated; actual clearing and render tree rebuild
    // happens on the worker thread at the start of the next ld_render call.
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc)
        return;
    h->m_fonts_invalidated = true;
}

void ld_clear_page_cache(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h)
        return;
    h->m_page_heights.clear();
    h->m_page_y_offsets.clear();
    h->m_last_rendered_page = -1;
    h->m_full_layout_done = false; // Reset anche flag full layout
    // Nota: non resettiamo m_page_height_px (stima CSS) per evitare di perderla
}

void ld_set_layout_cache_callbacks(void* doc, const ld_layout_cache_ops* ops, void* user)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->container)
        return;
    h->layout_cache_ops = ops;
    h->layout_cache_user = user;
    h->container->layout_cache_ops = ops;
    h->container->layout_cache_user = user;
    // Reset paragraph tracking
    h->container->last_para_y = -10000;
    h->container->last_para_id = -1;
    h->container->para_counter = 0;
    h->container->extract_paras.clear();
    h->container->in_layout_extraction = false;
}

namespace {
    // No-op callbacks for layout extraction - only fire ld_layout_cache_ops, don't actually draw.
    // Font creation/deletion and text measurement stay REAL so cache runs carry
    // a valid font handle: the caret needs it to map a click to a character.
    void null_draw_text(void*, const char*, void*, unsigned, int, int, int, int) {}
    void null_draw_solid_fill(void*, int, int, int, int, unsigned) {}
    void null_draw_borders(void*, int, int, int, int, int, int, int, int, unsigned, unsigned, unsigned, unsigned) {}
    void null_set_caption(const char*) {}
    void null_on_anchor_click(const char*) {}
    void null_set_cursor(const char*) {}
    void null_get_viewport(int* x, int* y, int* w, int* h) { if(x)*x=0; if(y)*y=0; if(w)*w=800; if(h)*h=600; }
    void null_get_media_features(lh_media_features* m) { if(m) { m->type=0; m->width=800; m->height=600; m->device_width=800; m->device_height=600; m->color=8; m->color_index=256; m->monochrome=0; m->resolution=96; } }
    void null_redraw_box(int, int, int, int) {}

    /* Fase 4: estrazione del layout del mini-documento di misura. Riusa la
     * tecnica di ld_extract_layout (draw pass con callback no-op e renderer
     * disabilitato), ma sul documento di misura, cosi' la cache temporanea
     * del chiamante riceve paragrafi e run del blocco ricalcolato con gli
     * stessi callback della cache reale. */
    void extract_mini_layout(ld_doc* h, const litehtml::document::ptr& mini_doc,
                             const ld_layout_cache_ops* ops, void* user)
    {
        if(!h || !h->container || !mini_doc || !mini_doc->root() || !ops)
            return;
        auto* c = h->container;
        c->layout_cache_ops = ops;
        c->layout_cache_user = user;
        c->last_para_y = -10000;
        c->last_para_id = -1;
        c->para_counter = 0;
        c->extract_paras.clear();
        for(auto& pel : mini_doc->root()->select_all("[data-ld-paragraph-index]"))
        {
            if(!pel)
                continue;
            const char* idx_str = pel->get_attr("data-ld-paragraph-index");
            if(!idx_str)
                continue;
            c->extract_paras.push_back(
                std::make_pair(std::atoi(idx_str), pel->get_placement()));
        }
        c->in_layout_extraction = true;
        lh_callbacks saved_lh = c->cb.lh;
        void* saved_renderer = c->cb.renderer;
        c->cb.lh.draw_text = null_draw_text;
        c->cb.lh.draw_solid_fill = null_draw_solid_fill;
        c->cb.lh.draw_borders = null_draw_borders;
        c->cb.lh.set_caption = null_set_caption;
        c->cb.lh.on_anchor_click = null_on_anchor_click;
        c->cb.lh.set_cursor = null_set_cursor;
        c->cb.lh.get_viewport = null_get_viewport;
        c->cb.lh.get_media_features = null_get_media_features;
        c->cb.lh.redraw_box = null_redraw_box;
        c->cb.renderer = nullptr;
        litehtml::position clip(0, 0, static_cast<int>(mini_doc->width()),
                               static_cast<int>(mini_doc->height()));
        try
        {
            mini_doc->draw(0, 0, 0, &clip);
        }
        catch(...)
        {
        }
        c->cb.lh = saved_lh;
        c->cb.renderer = saved_renderer;
        c->in_layout_extraction = false;
    }
}

void ld_extract_layout(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->container)
        return;
    
    // Reset paragraph tracking for fresh extraction
    h->container->last_para_y = -10000;
    h->container->last_para_id = -1;
    h->container->para_counter = 0;
    h->container->extract_paras.clear();

    /* Collect the real paragraph indices and their post-layout boxes.  The
     * draw_text callback below uses them to emit stable cache IDs. */
    if (h->doc && h->doc->root()) {
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        for (auto& pel : paras) {
            if (!pel) continue;
            const char* idx_str = pel->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            h->container->extract_paras.push_back(
                std::make_pair(std::atoi(idx_str), pel->get_placement()));
#if REL_MEASURE_LOGS
            {
                const litehtml::position& pp = h->container->extract_paras.back().second;
                RLOG("[REL_COLL] id=%d el=%p y=%.3f h=%.3f\n", std::atoi(idx_str),
                     (void*)pel.get(), (double)pp.y, (double)pp.height);
            }
#endif
        }
#if REL_MEASURE_LOGS
        /* Diagnostica: piu' elementi con lo stesso indice (paragrafo spezzato
         * su piu' pagine o annidato) fanno divergere l'h che la cache riceve
         * (dal frammento che contiene il run) da quella di ld_paragraph_box
         * (primo match). */
        {
            std::map<int, std::vector<litehtml::position>> by_id;
            for (const auto& ep : h->container->extract_paras)
                by_id[ep.first].push_back(ep.second);
            for (const auto& kv : by_id) {
                if (kv.second.size() < 2)
                    continue;
                RLOG("[REL_DUPID] id=%d n=%zu", kv.first, kv.second.size());
                for (const auto& pp : kv.second)
                    RLOG(" (%d,%d %dx%d)", static_cast<int>(pp.x), static_cast<int>(pp.y),
                         static_cast<int>(pp.width), static_cast<int>(pp.height));
                RLOG("\n");
            }
        }
#endif
    }

    // Enable extraction mode
    h->container->in_layout_extraction = true;
    
    // Save original callbacks AND renderer, install no-op callbacks + null renderer
    // to completely prevent any drawing during extraction
    lh_callbacks saved_lh = h->container->cb.lh;
    void* saved_renderer = h->container->cb.renderer;
    
    h->container->cb.lh.draw_text = null_draw_text;
    h->container->cb.lh.draw_solid_fill = null_draw_solid_fill;
    h->container->cb.lh.draw_borders = null_draw_borders;
    h->container->cb.lh.set_caption = null_set_caption;
    h->container->cb.lh.on_anchor_click = null_on_anchor_click;
    h->container->cb.lh.set_cursor = null_set_cursor;
    h->container->cb.lh.get_viewport = null_get_viewport;
    h->container->cb.lh.get_media_features = null_get_media_features;
    h->container->cb.lh.redraw_box = null_redraw_box;
    h->container->cb.renderer = nullptr;  // Disable renderer completely
    
    // Perform a draw pass with clip covering entire document to trigger all callbacks
    // The callbacks will populate the layout cache via ld_layout_cache_ops
    int doc_w = static_cast<int>(h->doc->width());
    int doc_h = static_cast<int>(h->doc->height());
    litehtml::position clip(0, 0, doc_w, doc_h);
    
    try
    {
        h->doc->draw(0, 0, 0, &clip);
    }
    catch(...)
    {
        // Ignore errors during extraction
    }
    
    // Restore original callbacks AND renderer
    h->container->cb.lh = saved_lh;
    h->container->cb.renderer = saved_renderer;
    
    // Disable extraction mode
    h->container->in_layout_extraction = false;
}

void ld_destroy(void* doc)
{
    auto* h = static_cast<ld_doc*>(doc);
    if(!h)
    {
        return;
    }
    h->doc.reset();
    if(h->container)
    {
        if(h->container->wic)
        {
            h->container->wic->Release();
        }
        if(h->container->m_measure_dc)
        {
            ReleaseDC(nullptr, h->container->m_measure_dc);
        }
        h->container->model = nullptr;
        h->container->images.clear();
        h->container->text_width_cache.clear();
        delete h->container;
    }
    // Clear UTF-8 to UTF-16 cache to free memory
    utf_cache().clear();
    if(h->com_initialized)
    {
        CoUninitialize();
    }
    delete h;
}

/* ------------------------------------------------------------------------- */
/* Paragraph Hit-Test & XML Editing (in-memory only)                         */
/* ------------------------------------------------------------------------- */

/* Hit-test paragrafo: x,y sono coordinate in spazio pagina litedocx (layout a zoom 1.0).
 * Include visual padding (18,6) come impostato via ld_set_visual_padding.
 * Cerca elementi con attributo data-ld-paragraph-index (assegnato in DocxBuilder).
 * Confronta punto con get_placement() dell'elemento (coordinate relative a pagina).
 * REGRESSION FIX: senza data-ld-paragraph-index, select_all restituiva 0 elementi.
 * Coordinate: litedocx usa coordinate pagina INCLUSO visual padding. */
int ld_paragraph_hit_test(void* doc, int x, int y,
                          ld_paragraph_hit* out_hit, char** out_text)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root()) {
        DLOG("[LITEDOCX_HIT] early return: h=%p doc=%p root=%p\n",
                h, h ? h->doc : nullptr, h && h->doc ? h->doc->root() : nullptr);
        return 0;
    }
    if (out_text) *out_text = nullptr;
    if (!out_hit)
        return 0;
    DLOG("[LITEDOCX_HIT] ld_paragraph_hit_test x=%d y=%d\n", x, y);
    try
    {
        // Get all paragraphs with data-ld-paragraph-index attribute
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        DLOG("[LITEDOCX_HIT] select_all returned %zu elements\n", paras.size());
        for (auto& el : paras)
        {
            if (!el) continue;
            const char* idx_str = el->get_attr("data-ld-paragraph-index");
            DLOG("[LITEDOCX_HIT] element idx_str=%s\n", idx_str ? idx_str : "NULL");
            if (!idx_str) continue;
            int idx = std::atoi(idx_str);
            litehtml::position pos = el->get_placement();
            DLOG("[LITEDOCX_HIT] para idx=%d pos=(%.0f,%.0f %.0fx%.0f)\n",
                    idx, pos.x, pos.y, pos.width, pos.height);
            if (x >= static_cast<int>(pos.x) && x < static_cast<int>(pos.x + pos.width) &&
                y >= static_cast<int>(pos.y) && y < static_cast<int>(pos.y + pos.height))
            {
                out_hit->index = idx;
                out_hit->x = static_cast<int>(pos.x);
                out_hit->y = static_cast<int>(pos.y);
                out_hit->w = static_cast<int>(pos.width);
                out_hit->h = static_cast<int>(pos.height);
                if (out_text)
                {
                    // Get plain text of paragraph
                    std::string text;
                    el->get_text(text);
                    if (!text.empty())
                    {
                        *out_text = (char*)malloc(text.size() + 1);
                        if (*out_text)
                            std::strcpy(*out_text, text.c_str());
                    }
                }
                return 1;
            }
        }
    }
    catch (...)
    {
    }
    return 0;
}

int ld_paragraph_box(void* doc, int index, int* x, int* y, int* w, int* ph)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root()) {
        return 0;
    }
    if (!x || !y || !w || !ph) return 0;
    *x = *y = *w = *ph = 0;
    try
    {
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        int found = 0;
#if REL_MEASURE_LOGS
        int match_n = 0;
#endif
        for (auto& el : paras)
        {
            if (!el) continue;
            const char* idx_str = el->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            int idx = std::atoi(idx_str);
            if (idx != index) continue;
            litehtml::position pos = el->get_placement();
#if REL_MEASURE_LOGS
            /* Diagnostica: elenca TUTTI gli elementi con lo stesso indice.
             * Il box pubblico resta il primo match (comportamento storico),
             * ma cosi' si vede se la cache ne usa un altro. */
            RLOG("[REL_BOX] id=%d match=%d el=%p box=(%d,%d %dx%d) hf=%.3f%s\n", index, ++match_n,
                 (void*)el.get(), static_cast<int>(pos.x), static_cast<int>(pos.y),
                 static_cast<int>(pos.width), static_cast<int>(pos.height),
                 (double)pos.height,
                 found ? " (ignorato: vince il primo)" : "");
            if (found)
                continue;
#endif
            found = 1;
            *x = static_cast<int>(pos.x);
            *y = static_cast<int>(pos.y);
            *w = static_cast<int>(pos.width);
            *ph = static_cast<int>(pos.height);
        }
        if (found)
            return (*w > 0 && *ph > 0) ? 1 : 0;
    }
    catch (...) {}
    return 0;
}

int ld_page_top_left(void* doc, int* x, int* y)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc) return 0;
    if (!x || !y) return 0;
    *x = *y = 0;
    try
    {
        /* Stesso spazio del layout corrente: come ld_paragraph_box, il
         * contenitore richiama render() e restituisce il top-left della
         * root (pagina). Se la root non e' ancora layoutata ritorna (0,0). */
        if (h->container) {
            h->container->doc->render(h->container->layout_width);
        }
        litehtml::element::ptr root = h->doc->root();
        if (root) {
            const litehtml::position& p = root->get_placement();
            *x = static_cast<int>(p.x);
            *y = static_cast<int>(p.y);
        }
        return 1;
    }
    catch (...) {}
    return 0;
}

int ld_run_hit_test(void* doc, int x, int y, ld_run_hit* out)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root())
        return 0;
    if (!out)
        return 0;
    try
    {
        // First find the paragraph
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        for (auto& pel : paras)
        {
            if (!pel) continue;
            const char* idx_str = pel->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            int para_idx = std::atoi(idx_str);
            litehtml::position ppos = pel->get_placement();
            if (x >= static_cast<int>(ppos.x) && x < static_cast<int>(ppos.x + ppos.width) &&
                y >= static_cast<int>(ppos.y) && y < static_cast<int>(ppos.y + ppos.height))
            {
                // Found paragraph, now find the run/text part
                std::string para_text;
                pel->get_text(para_text);
                // Get direct text children (run slots)
                auto runs = pel->select_all("text");
                // Also check for span/b/i/u etc which contain text
                auto spans = pel->select_all("span");
                runs.insert(runs.end(), spans.begin(), spans.end());
                
                int best_run = -1;
                int best_dist = INT_MAX;
                litehtml::position best_pos;
                int ri = 0;
                
                for (auto& rel : runs)
                {
                    if (!rel) { ++ri; continue; }
                    litehtml::position rpos = rel->get_placement();
                    if (static_cast<int>(rpos.width) <= 0 || static_cast<int>(rpos.height) <= 0) { ++ri; continue; }
                    // Check if point is inside or closest
                    int dx = x - static_cast<int>(rpos.x + rpos.width / 2);
                    int dy = y - static_cast<int>(rpos.y + rpos.height / 2);
                    int dist = dx * dx + dy * dy;
                    if (dist < best_dist)
                    {
                        best_dist = dist;
                        best_run = ri;
                        best_pos = rpos;
                    }
                    ++ri;
                }
                
                if (best_run >= 0)
                {
                    out->para_index = para_idx;
                    out->run_index = best_run;
                    out->x = static_cast<int>(best_pos.x);
                    out->y = static_cast<int>(best_pos.y);
                    out->w = static_cast<int>(best_pos.width);
                    out->h = static_cast<int>(best_pos.height);
                    
                    // Calculate character offsets (simplified)
                    // In a real implementation, this would use the text content
                    out->char_offset = -1;
                    out->run_char_start = -1;
                    out->run_char_end = -1;
                    out->run_char_offset = -1;
                    
                    return 1;
                }
            }
        }
    }
    catch (...)
    {
    }
    return 0;
}

char* ld_paragraph_get_text(void* doc, int index)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root())
        return nullptr;
    try
    {
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        for (auto& el : paras)
        {
            if (!el) continue;
            const char* idx_str = el->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            if (std::atoi(idx_str) == index)
            {
                std::string text;
                el->get_text(text);
                if (!text.empty())
                {
                    char* out = (char*)malloc(text.size() + 1);
                    if (out) std::strcpy(out, text.c_str());
                    return out;
                }
                return nullptr;
            }
        }
    }
    catch (...)
    {
    }
    return nullptr;
}

static std::string xml_escape_text(const std::string& in)
{
    std::string out;
    out.reserve(in.size() + 8);
    for(size_t i = 0; i < in.size(); ++i)
    {
        unsigned char c = static_cast<unsigned char>(in[i]);
        switch(c)
        {
        case '&': out += "&amp;"; break;
        case '<': out += "&lt;"; break;
        case '>': out += "&gt;"; break;
        case '"': out += "&quot;"; break;
        case '\'': out += "&apos;"; break;
        default:
            if(c < 0x20 && c != '\n' && c != '\r' && c != '\t')
            {
                char buf[16];
                std::snprintf(buf, sizeof(buf), "&#x%02X;", c);
                out += buf;
            }
            else
            {
                out.push_back(static_cast<char>(c));
            }
            break;
        }
    }
    return out;
}

static bool utf8_next(const std::string& s, size_t& i, std::string& ch)
{
    if(i >= s.size()) return false;
    unsigned char c = static_cast<unsigned char>(s[i]);
    size_t len = 1;
    if(c < 0x80) len = 1;
    else if((c & 0xE0) == 0xC0) len = 2;
    else if((c & 0xF0) == 0xE0) len = 3;
    else if((c & 0xF8) == 0xF0) len = 4;
    if(i + len > s.size()) len = 1;
    ch.assign(s, i, len);
    i += len;
    return true;
}

static std::vector<std::string> utf8_chars(const std::string& s)
{
    std::vector<std::string> out;
    out.reserve(s.size());
    size_t i = 0;
    std::string ch;
    while(utf8_next(s, i, ch)) out.push_back(ch);
    return out;
}

static std::string utf8_join(const std::vector<std::string>& chars, size_t from, size_t to)
{
    std::string out;
    if(from > to) from = to;
    if(to > chars.size()) to = chars.size();
    for(size_t i = from; i < to; ++i) out += chars[i];
    return out;
}

static void xml_serialize_node(const litedocx::XmlNode* n, std::string& out)
{
    if(!n) return;
    out += "<";
    out.append(n->name.data(), n->name.size());
    for(const auto& a : n->attrs)
    {
        out += " ";
        out.append(a.first.data(), a.first.size());
        out += "=\"";
        out += xml_escape_text(a.second);
        out += "\"";
    }
    if(n->children.empty() && n->text.empty())
    {
        out += "/>";
        return;
    }
    out += ">";
    if(!n->text.empty())
        out += xml_escape_text(n->text);
    for(const auto& c : n->children)
        xml_serialize_node(c.get(), out);
    out += "</";
    out.append(n->name.data(), n->name.size());
    out += ">";
}

static std::string xml_serialize_node_str(const litedocx::XmlNode* n)
{
    std::string out;
    xml_serialize_node(n, out);
    return out;
}

struct OoxmlTextUnit
{
    litedocx::XmlNode* node = nullptr; // w:t or w:br
    std::string text;                  // one UTF-8 char or "\n"
    bool br = false;
};

static void collect_ooxml_text_units(litedocx::XmlNode* node, std::vector<OoxmlTextUnit>& units)
{
    if(!node) return;
    if(node->is("t"))
    {
        std::vector<std::string> chars = utf8_chars(node->text);
        for(size_t i = 0; i < chars.size(); ++i)
        {
            OoxmlTextUnit u;
            u.node = node;
            u.text = chars[i];
            u.br = false;
            units.push_back(u);
        }
        return;
    }
    if(node->is("br") || node->is("cr"))
    {
        OoxmlTextUnit u;
        u.node = node;
        u.text = "\n";
        u.br = true;
        units.push_back(u);
        return;
    }
    if(node->is("tab"))
    {
        OoxmlTextUnit u;
        u.node = node;
        u.text = "\t";
        u.br = true; // non-editable as text node
        units.push_back(u);
        return;
    }
    for(auto& c : node->children)
        collect_ooxml_text_units(c.get(), units);
}

static std::string units_to_plain(const std::vector<OoxmlTextUnit>& units)
{
    std::string out;
    for(size_t i = 0; i < units.size(); ++i) out += units[i].text;
    return out;
}

/* The caret edits plain text coming from the litehtml DOM, where
 * DocxBuilder::append_text() turns repeated/edge spaces into U+00A0 (NBSP)
 * to preserve them during layout.  The OOXML units still hold plain spaces.
 * Treat the two as equal ONLY while computing the diff: the replacement
 * itself is still taken from new_chars, so genuine NBSP characters in the
 * document are not rewritten.  Without this, every NBSP/space mismatch
 * widens [start,end) and rebuilds untouched runs with the first run's rPr,
 * losing bold/italic on other words of the same paragraph. */
static bool ooxml_chars_equal_for_diff(const std::string& a, const std::string& b)
{
    if(a == b) return true;
    static const std::string nbsp("\xC2\xA0", 2);
    static const std::string space(" ", 1);
    return (a == nbsp && b == space) || (a == space && b == nbsp);
}

static bool replace_paragraph_ooxml_text(std::string& p_xml, const std::string& old_text, const std::string& new_text)
{
    if(old_text == new_text) return true;
    auto root = litedocx::xml_parse(p_xml.c_str(), p_xml.size());
    if(!root || !root->is("p")) return false;

    std::vector<OoxmlTextUnit> units;
    collect_ooxml_text_units(root.get(), units);
    std::string plain = units_to_plain(units);
    if(plain != old_text)
    {
        // Plain text from litehtml can differ from OOXML (fields/revisions/entities).
        // Be conservative: fall back to the flattening setter rather than patch wrong offsets.
        return false;
    }

    std::vector<std::string> old_chars = utf8_chars(old_text);
    std::vector<std::string> new_chars = utf8_chars(new_text);

    size_t prefix = 0;
    while(prefix < old_chars.size() && prefix < new_chars.size() &&
          ooxml_chars_equal_for_diff(old_chars[prefix], new_chars[prefix])) prefix++;
    size_t old_suffix = old_chars.size();
    size_t new_suffix = new_chars.size();
    while(old_suffix > prefix && new_suffix > prefix &&
          ooxml_chars_equal_for_diff(old_chars[old_suffix - 1], new_chars[new_suffix - 1]))
    {
        --old_suffix;
        --new_suffix;
    }

    size_t start = prefix;
    size_t end = old_suffix;
    if(start > end || end > units.size())
        return false;

    std::string replacement = utf8_join(new_chars, prefix, new_suffix);
    bool has_nl = replacement.find('\n') != std::string::npos;

    std::map<litedocx::XmlNode*, std::string> t_updates;
    std::vector<litedocx::XmlNode*> touched;
    for(size_t i = 0; i < units.size(); ++i)
    {
        if(units[i].br || !units[i].node || !units[i].node->is("t")) continue;
        if(t_updates.find(units[i].node) == t_updates.end())
        {
            t_updates[units[i].node] = std::string();
            touched.push_back(units[i].node);
        }
    }

    bool inserted = false;
    for(size_t i = 0; i < units.size(); ++i)
    {
        OoxmlTextUnit& u = units[i];
        bool in_range = (i >= start && i < end);
        if(i == start && !inserted)
        {
            if(!has_nl)
            {
                litedocx::XmlNode* target = nullptr;
                for(size_t k = start; k < units.size(); ++k) { if(!units[k].br && units[k].node && units[k].node->is("t")) { target = units[k].node; break; } }
                if(!target) for(size_t k = start; k > 0; --k) { if(!units[k-1].br && units[k-1].node && units[k-1].node->is("t")) { target = units[k-1].node; break; } }
                if(!target)
                {
                    litedocx::XmlNode* run = nullptr;
                    for(auto& c : root->children) { if(c && c->is("r")) { run = c.get(); break; } }
                    if(!run) return false;
                    auto tn = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
                    tn->name = std::string_view("w:t");
                    tn->text = replacement;
                    tn->attrs[std::string_view("xml:space")] = "preserve";
                    run->children.push_back(std::move(tn));
                    p_xml = xml_serialize_node_str(root.get());
                    return true;
                }
                t_updates[target] += replacement;
            }
            inserted = true;
        }
        if(in_range)
            continue;
        if(!u.br && u.node && u.node->is("t"))
            t_updates[u.node] += u.text;
    }
    if(!inserted && !has_nl)
    {
        litedocx::XmlNode* target = nullptr;
        for(size_t k = units.size(); k > 0; --k) { if(!units[k-1].br && units[k-1].node && units[k-1].node->is("t")) { target = units[k-1].node; break; } }
        if(target) t_updates[target] += replacement;
        inserted = true;
    }

    if(has_nl)
    {
        // Newlines/tabs: rebuild text-bearing children while preserving first run rPr.
        litedocx::XmlNode* firstRun = nullptr;
        for(auto& c : root->children) { if(c && c->is("r")) { firstRun = c.get(); break; } }
        if(!firstRun) return false;
        for(auto& rc : root->children)
        {
            if(!rc || !rc->is("r")) continue;
            std::vector<std::unique_ptr<litedocx::XmlNode>> kept;
            for(auto& ch : rc->children)
            {
                if(ch && (ch->is("t") || ch->is("br") || ch->is("cr") || ch->is("tab"))) continue;
                kept.push_back(std::move(ch));
            }
            rc->children.swap(kept);
        }
        std::string cur;
        for(size_t i = 0; i < new_chars.size(); ++i)
        {
            if(new_chars[i] == "\n")
            {
                if(!cur.empty())
                {
                    auto tn = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
                    tn->name = std::string_view("w:t");
                    tn->attrs[std::string_view("xml:space")] = "preserve";
                    tn->text = cur;
                    firstRun->children.push_back(std::move(tn));
                    cur.clear();
                }
                auto br = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
                br->name = std::string_view("w:br");
                firstRun->children.push_back(std::move(br));
            }
            else if(new_chars[i] == "\t")
            {
                if(!cur.empty())
                {
                    auto tn = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
                    tn->name = std::string_view("w:t");
                    tn->attrs[std::string_view("xml:space")] = "preserve";
                    tn->text = cur;
                    firstRun->children.push_back(std::move(tn));
                    cur.clear();
                }
                auto tb = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
                tb->name = std::string_view("w:tab");
                firstRun->children.push_back(std::move(tb));
            }
            else cur += new_chars[i];
        }
        if(!cur.empty() || new_chars.empty())
        {
            auto tn = std::unique_ptr<litedocx::XmlNode>(new litedocx::XmlNode());
            tn->name = std::string_view("w:t");
            tn->attrs[std::string_view("xml:space")] = "preserve";
            tn->text = cur;
            firstRun->children.push_back(std::move(tn));
        }
        p_xml = xml_serialize_node_str(root.get());
        return true;
    }

    for(auto* tn : touched)
    {
        auto it = t_updates.find(tn);
        if(it == t_updates.end()) continue;
        tn->text = it->second;
        if(!tn->text.empty())
            tn->attrs[std::string_view("xml:space")] = "preserve";
        else
            tn->attrs.erase(std::string_view("xml:space"));
    }

    p_xml = xml_serialize_node_str(root.get());
    return true;
}

static bool rebuild_doc_from_model(ld_doc* h)
{
    if(!h || !h->container || !h->container->model) return false;
    std::string new_doc_xml = litedocx::serialize_document_xml(*h->container->model);
    if(new_doc_xml.empty()) return false;
    h->container->model->document_xml = std::move(new_doc_xml);
    litedocx::DocxBuilder builder(*h->container->model, h->container);
    litehtml::document::ptr new_doc = builder.build();
    if(!new_doc) return false;
    h->doc = new_doc;
    h->container->doc = new_doc;
    extract_paragraph_ooxml(*h->container->model);
    h->m_page_heights.clear();
    h->m_page_y_offsets.clear();
    h->m_last_rendered_page = -1;
    h->m_full_layout_done = false;
    return true;
}

/* Testo normalizzato per confrontare OOXML e DOM: NBSP -> spazio, whitespace
 * collassato e trim. Il builder trasforma spazi ripetuti/di bordo e tab in
 * NBSP/spazi, quindi il confronto grezzo darebbe falsi negativi. */
static std::string normalize_paragraph_text(const std::string& s)
{
    std::string out;
    out.reserve(s.size());
    bool last_space = true;
    for(size_t i = 0; i < s.size(); ++i)
    {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if(c == ' ' || c == '\t' || c == '\r' || c == '\n')
        {
            if(!last_space)
                out += ' ';
            last_space = true;
        }
        else if(c == 0xC2 && i + 1 < s.size() && static_cast<unsigned char>(s[i + 1]) == 0xA0)
        {
            if(!last_space)
                out += ' ';
            last_space = true;
            ++i;
        }
        else
        {
            out += static_cast<char>(c);
            last_space = false;
        }
    }
    if(!out.empty() && out.back() == ' ')
        out.pop_back();
    return out;
}

/* Fase 4c: sostituzione in-place del paragrafo nell'albero litehtml.
 * Evita il rebuild completo del documento (parse dell'intero document.xml +
 * DocxBuilder su tutti i blocchi): costruisce un mini-documento per il solo
 * paragrafo, ne adotta i figli nel <p> corrispondente del documento principale
 * e ricostruisce l'albero di render. Ritorna 1 se l'albero e' stato aggiornato;
 * 0 se il chiamante deve ricadere sul rebuild completo. */
/* Testo del sottoalbero DOM: come get_text(), ma <br> diventa '\n' per
 * restare allineato al plain OOXML (w:br -> a capo). */
static void collect_dom_text(const litehtml::element::ptr& el, std::string& out)
{
    if(!el)
        return;
    if(el->is_text())
    {
        el->get_text(out);
        return;
    }
    if(el->is_break())
    {
        out += '\n';
        return;
    }
    for(const auto& child : el->children())
        collect_dom_text(child, out);
}

/* Chiave semantica dello stile di un paragrafo OOXML: la stessa usata da
 * StyleCache per generare la classe CSS. Il confronto testuale del w:pPr non
 * e' affidabile (il patch OOXML puo' riserializzarlo diversamente a stile
 * identico), mentre la chiave normalizza tutto. */
static std::string paragraph_style_key(const litedocx::DocxModel& model, const std::string& p_xml)
{
    auto root = litedocx::xml_parse(p_xml.c_str(), p_xml.size());
    if(!root || !root->is("p"))
        return std::string();
    litedocx::ParaProps direct;
    litedocx::parse_para_props(root->child("pPr"), direct);
    const litedocx::ParaProps props = litedocx::resolve_para(model, direct);
    return litedocx::StyleCache::para_style_key(props);
}

/* Restyle e ricostruzione dei render item limitati al sottoalbero di un
 * elemento. Equivale a rebuild_render_tree() ma in O(paragrafo):
 * refresh_styles() rivaluta i selettori gia' applicati nel nuovo contesto,
 * compute_styles() ricalcola il CSS con i font del documento principale e i
 * render item del sottoalbero vengono ricreati come in
 * document::append_children_from_string(). La geometria viene poi rifatta dal
 * layout completo successivo. */
static void restyle_subtree(const litehtml::element::ptr& el)
{
    if(!el)
        return;
    el->refresh_styles();
    el->compute_styles();

    auto parent_render = el->get_render_item();
    if(!parent_render)
        return;
    parent_render->children().clear();
    for(const auto& child : el->children())
    {
        auto child_render = child->create_render_item(parent_render);
        if(child_render)
        {
            child_render = child_render->init();
            parent_render->add_child(child_render);
        }
    }
}

static int replace_paragraph_inplace_impl(ld_doc* h, int index, const std::string& old_plain,
                                          const std::string& old_p_xml)
{
    /* Diagnostica: ogni uscita anticipata logga il motivo (REL_MEASURE_LOGS),
     * cosi' un fallback inatteso non resta muto. */
    auto fail = [&](const char* why) -> int
    {
#if REL_MEASURE_LOGS
        RLOG("[REL_INPLACE] para=%d skip=%s\n", index, why);
#else
        (void)why;
#endif
        return 0;
    };

    if(!h || !h->doc || !h->doc->root() || !h->container || !h->container->model)
        return fail("no-doc");
    litedocx::DocxModel& model = *h->container->model;
    if(index < 0 || index >= static_cast<int>(model.paragraph_ooxml.size()))
        return fail("bad-index");

    /* Solo paragrafi semplici: niente tabelle, float, page-break o liste.
     * Per questi casi la struttura nel documento principale puo' differire
     * dal mini-documento e l'adozione dei figli non sarebbe equivalente. */
    bool single_paragraph = false;
    const unsigned deps = block_deps_from_ooxml(model.paragraph_ooxml[index], &single_paragraph);
    if(deps != 0 || !single_paragraph)
        return fail("deps");

    litehtml::element::ptr pel = find_paragraph_element(h->doc->root(), index);
    if(!pel)
        return fail("no-el");
    if(pel->tag() != litehtml::_p_)
        return fail("not-p");
    /* Il genitore non deve essere per forza <body>: lo stile finale viene
     * ricalcolato nel contesto reale del documento principale. Tabelle, liste
     * e float sono gia' esclusi dalle dipendenze. */

    /* Verifica di identita': l'indice del builder include i segnaposto delle
     * liste annidate, quindi l'elemento con questo indice potrebbe non essere
     * il paragrafo OOXML omonimo. Se il testo corrente non coincide con quello
     * vecchio del modello (normalizzato) si ricade sul rebuild completo. */
    {
        std::string el_text;
        collect_dom_text(pel, el_text);
        const std::string el_norm = normalize_paragraph_text(el_text);
        const std::string ox_norm = normalize_paragraph_text(old_plain);
        if(el_norm != ox_norm)
        {
#if REL_MEASURE_LOGS
            RLOG("[REL_INPLACE] para=%d text-mismatch el='%.60s' ooxml='%.60s'\n",
                 index, el_norm.c_str(), ox_norm.c_str());
#endif
            return fail("text");
        }
    }

#if REL_MEASURE_LOGS
    LARGE_INTEGER tf, ta, tb;
    QueryPerformanceFrequency(&tf);
    QueryPerformanceCounter(&ta);
#endif
    /* Stessa copia leggera di measure_paragraph_height: il builder ha bisogno
     * di stili, sezione, rel e theme del documento principale. */
    litedocx::DocxModel mini;
    mini.styles        = model.styles;
    mini.numbering     = model.numbering;
    mini.rels          = model.rels;
    mini.theme         = model.theme;
    mini.section       = model.section;
    mini.styles_xml    = model.styles_xml;
    mini.numbering_xml = model.numbering_xml;
    mini.theme_xml     = model.theme_xml;
    mini.rels_xml      = model.rels_xml;
    mini.file_name     = model.file_name;
    mini.document_xml  = wrap_single_paragraph_xml(model.paragraph_ooxml[index]);

    litedocx::DocxBuilder builder(mini, h->container);
    litehtml::document::ptr mini_doc = builder.build();
    if(!mini_doc || !mini_doc->root())
        return fail("mini-build");
    litehtml::element::ptr mini_par = find_paragraph_element(mini_doc->root(), 0);
    if(!mini_par || mini_par->tag() != litehtml::_p_)
        return fail("mini-p");

    /* Il <p> principale conserva la sua classe: lo stile del paragrafo deve
     * essere lo stesso. I nomi di classe non sono confrontabili tra documenti
     * (StyleCache li numera per build), quindi si confrontano le chiavi
     * semantiche del w:pPr risolto. */
    if(paragraph_style_key(model, old_p_xml) != paragraph_style_key(model, model.paragraph_ooxml[index]))
        return fail("ppr");
#if REL_MEASURE_LOGS
    QueryPerformanceCounter(&tb);
    double build_ms = (tb.QuadPart - ta.QuadPart) * 1000.0 / (tf.QuadPart > 0 ? tf.QuadPart : 1);
    QueryPerformanceCounter(&ta);
#endif
    /* Il mini-documento resta vivo fino alla fine: i font handle dei figli
     * adottati appartengono al suo font map e vengono riassegnati da
     * restyle_subtree (compute_styles sul documento principale). */
    h->doc->adopt_children(*pel, *mini_par);
#if REL_MEASURE_LOGS
    QueryPerformanceCounter(&tb);
    double adopt_ms = (tb.QuadPart - ta.QuadPart) * 1000.0 / (tf.QuadPart > 0 ? tf.QuadPart : 1);
    QueryPerformanceCounter(&ta);
#endif
    restyle_subtree(pel);
#if REL_MEASURE_LOGS
    QueryPerformanceCounter(&tb);
    double rebuild_ms = (tb.QuadPart - ta.QuadPart) * 1000.0 / (tf.QuadPart > 0 ? tf.QuadPart : 1);
    RLOG("[REL_INPLACE] para=%d mini_build=%.2f adopt=%.2f rebuild_tree=%.2f ms\n",
         index, build_ms, adopt_ms, rebuild_ms);
#endif

    h->container->doc = h->doc;
    h->m_page_heights.clear();
    h->m_page_y_offsets.clear();
    h->m_last_rendered_page = -1;
    h->m_full_layout_done = false;
    return 1;
}

/* Un'eccezione a meta' mutazione lascia l'albero in stato incerto: si torna 0
 * cosi' il chiamante ricostruisce il documento dal modello. */
static int replace_paragraph_inplace(ld_doc* h, int index, const std::string& old_plain,
                                     const std::string& old_p_xml)
{
    try
    {
        return replace_paragraph_inplace_impl(h, index, old_plain, old_p_xml);
    }
    catch(...)
    {
#if REL_MEASURE_LOGS
        RLOG("[REL_INPLACE] para=%d skip=exception\n", index);
#endif
        return 0;
    }
}

int ld_paragraph_set_text(void* doc, int index, const char* text)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root() || !text)
        return 0;
    try
    {
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        for (auto& el : paras)
        {
            if (!el) continue;
            const char* idx_str = el->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            if (std::atoi(idx_str) == index)
            {
                // Use append_children_from_string to replace content
                h->doc->append_children_from_string(*el, text, true);
                h->doc->rebuild_render_tree();
                return 1;
            }
        }
    }
    catch (...)
    {
    }
    return 0;
}

static bool replace_nth_paragraph(std::string& xml, int n, const std::string& replacement);

int ld_paragraph_replace_text(void* doc, int index, const char* text)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->container || !h->container->model || !text)
        return 0;
    try
    {
        auto& para_ooxml = h->container->model->paragraph_ooxml;
        if(index < 0 || index >= (int)para_ooxml.size())
            return 0;

        std::string p_xml          = para_ooxml[index];
        const std::string old_p_xml = p_xml;
        std::string old_plain;
        {
            auto root = litedocx::xml_parse(p_xml.c_str(), p_xml.size());
            if(root && root->is("p"))
            {
                std::vector<OoxmlTextUnit> units;
                collect_ooxml_text_units(root.get(), units);
                old_plain = units_to_plain(units);
            }
        }
        if(!replace_paragraph_ooxml_text(p_xml, old_plain, text))
        {
#if REL_MEASURE_LOGS
            RLOG("[REL_INPLACE] para=%d skip=nopatch\n", index);
#endif
            DLOG("[ld_paragraph_replace_text] OOXML patch failed, falling back to set_text\n");
            return ld_paragraph_set_text(doc, index, text);
        }

        para_ooxml[index] = p_xml;
        if (!replace_nth_paragraph(h->container->model->document_xml, index, p_xml))
        {
#if REL_MEASURE_LOGS
            RLOG("[REL_INPLACE] para=%d skip=nth\n", index);
#endif
            DLOG("[ld_paragraph_replace_text] replace_nth_paragraph failed, falling back to set_text\n");
            return ld_paragraph_set_text(doc, index, text);
        }
        h->container->model->dirty = false;

        // In-place: aggiorna il solo paragrafo nell'albero esistente.
        if(replace_paragraph_inplace(h, index, old_plain, old_p_xml))
            return 1;

        // Rebuild litehtml document from updated XML
        h->container->text_width_cache.reset_stats();
        litedocx::DocxBuilder builder(*h->container->model, h->container);
        litehtml::document::ptr new_doc = builder.build();
        if (!new_doc)
        {
            DLOG("[ld_paragraph_replace_text] build failed, falling back to set_text\n");
            return ld_paragraph_set_text(doc, index, text);
        }
        h->doc = new_doc;
        h->container->doc = new_doc;
        extract_paragraph_ooxml(*h->container->model);
        h->m_page_heights.clear();
        h->m_page_y_offsets.clear();
        h->m_last_rendered_page = -1;
        h->m_full_layout_done = false;
        return 1;
    }
    catch(const std::exception& ex)
    {
        DLOG("[ld_paragraph_replace_text] exception: %s\n", ex.what());
    }
    catch(...)
    {
    }
    return 0;
}

int ld_paragraph_get_xml(void* doc, int index, char** out_xml)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->doc || !h->doc->root() || !out_xml)
        return 0;
    *out_xml = nullptr;
    try
    {
        auto paras = h->doc->root()->select_all("[data-ld-paragraph-index]");
        for (auto& el : paras)
        {
            if (!el) continue;
            const char* idx_str = el->get_attr("data-ld-paragraph-index");
            if (!idx_str) continue;
            if (std::atoi(idx_str) == index)
            {
                // Use document dumper to serialize to HTML
                struct html_dumper : public litehtml::dumper
                {
                    std::string result;
                    virtual void begin_node(const std::string& descr) override
                    {
                        if (descr != "html" && descr != "head" && descr != "body")
                        {
                            result += "<";
                            result += descr;
                            result += ">";
                        }
                    }
                    virtual void end_node() override
                    {
                    }
                    virtual void begin_attrs_group(const std::string&) override {}
                    virtual void end_attrs_group() override {}
                    virtual void add_attr(const std::string& name, const std::string& value) override
                    {
                        result += " ";
                        result += name;
                        result += "=\"";
                        result += value;
                        result += "\"";
                    }
                } dumper;
                h->doc->dump(dumper);
                std::string html = dumper.result;
                if (!html.empty())
                {
                    *out_xml = (char*)malloc(html.size() + 1);
                    if (*out_xml) std::strcpy(*out_xml, html.c_str());
                    return 1;
                }
                return 0;
            }
        }
    }
    catch (...)
    {
    }
    return 0;
}

int ld_paragraph_set_xml(void* doc, int index, const char* xml)
{
    (void)doc; (void)index; (void)xml;
    // TODO: Parse XML and replace paragraph inner HTML
    // Requires litehtml DOM manipulation
    return 0;
}

/* Restituisce OOXML del paragrafo all'indice dato (popolato da extract_paragraph_ooxml).
 * Indice corrisponde a data-ld-paragraph-index assegnato in DocxBuilder.
 * Chiamato da begin_paragraph_edit_at_index per aprire editor XML modale.
 * REGRESSION FIX: senza extract_paragraph_ooxml in open_impl, vettore era vuoto
 * e questa funzione restituiva sempre 0 ("Paragrafo N senza OOXML"). */
int ld_paragraph_get_ooxml(void* doc, int index, char** out_xml)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->container || !h->container->model || !out_xml)
        return 0;
    *out_xml = nullptr;
    try
    {
        const auto& para_ooxml = h->container->model->paragraph_ooxml;
        if (index >= 0 && index < (int)para_ooxml.size())
        {
            const std::string& xml = para_ooxml[index];
            *out_xml = (char*)malloc(xml.size() + 1);
            if (*out_xml) std::strcpy(*out_xml, xml.c_str());
            return 1;
        }
    }
    catch (...)
    {
    }
    return 0;
}

static bool replace_nth_paragraph(std::string& xml, int n, const std::string& replacement)
{
    size_t start = 0, end = 0;
    if (!find_nth_paragraph_span(xml, n, &start, &end)) return false;
    xml.replace(start, end - start, replacement);
    return true;
}

int ld_paragraph_set_ooxml(void* doc, int index, const char* ooxml)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->container || !h->container->model || !ooxml)
        return 0;
    LARGE_INTEGER t0, t1, freq;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    try
    {
        auto& para_ooxml = h->container->model->paragraph_ooxml;
        if (index >= 0 && index < (int)para_ooxml.size())
        {
            /* Testo del paragrafo prima dell'edit: serve alla verifica di
             * identita' del percorso in-place. */
            std::string old_plain;
            const std::string old_xml_copy = para_ooxml[index];
            {
                const std::string& old_xml = old_xml_copy;
                auto root = litedocx::xml_parse(old_xml.c_str(), old_xml.size());
                if (root && root->is("p"))
                {
                    std::vector<OoxmlTextUnit> units;
                    collect_ooxml_text_units(root.get(), units);
                    old_plain = units_to_plain(units);
                }
            }
            para_ooxml[index] = ooxml;
            if (!replace_nth_paragraph(h->container->model->document_xml, index, ooxml))
            {
                DLOG("[ld_paragraph_set_ooxml] replace_nth_paragraph failed for idx=%d\n", index);
                return 0;
            }
            h->container->model->dirty = false;

            // 2b. In-place: aggiorna il solo paragrafo nell'albero esistente.
            if(replace_paragraph_inplace(h, index, old_plain, old_xml_copy))
                return 1;

            // 3. Rebuild litehtml document from updated XML
            LARGE_INTEGER tb0, tb1;
            QueryPerformanceCounter(&tb0);
            h->container->text_width_cache.reset_stats();
            litedocx::DocxBuilder builder(*h->container->model, h->container);
            litehtml::document::ptr new_doc = builder.build();
            QueryPerformanceCounter(&tb1);
            double build_ms = (double)(tb1.QuadPart - tb0.QuadPart) * 1000.0 / (double)freq.QuadPart;
            TLOG("ld_paragraph_set_ooxml build() took %.2f ms\n", build_ms);
            TLOG("TextWidthCache (edit): hits=%zu misses=%zu\n",
                 h->container->text_width_cache.hits(), h->container->text_width_cache.misses());
            if (!new_doc)
            {
                DLOG("[ld_paragraph_set_ooxml] DocxBuilder::build() failed: %s\n", builder.error().c_str());
                return 0;
            }
            
            // 4. Replace old document with new one
            LARGE_INTEGER td0, td1;
            QueryPerformanceCounter(&td0);
            h->doc = new_doc;
            h->container->doc = new_doc;
            QueryPerformanceCounter(&td1);
            TLOG("ld_paragraph_set_ooxml old_doc_release took %.2f ms\n",
                 (double)(td1.QuadPart - td0.QuadPart) * 1000.0 / (double)freq.QuadPart);
            
            // 5. Refresh paragraph OOXML cache (indices may have shifted).
            LARGE_INTEGER te0, te1;
            QueryPerformanceCounter(&te0);
            extract_paragraph_ooxml(*h->container->model);
            QueryPerformanceCounter(&te1);
            TLOG("ld_paragraph_set_ooxml extract took %.2f ms\n",
                 (double)(te1.QuadPart - te0.QuadPart) * 1000.0 / (double)freq.QuadPart);
            
            // 6. Clear page cache and mark for full re-layout
            h->m_page_heights.clear();
            h->m_page_y_offsets.clear();
            h->m_last_rendered_page = -1;
            h->m_full_layout_done = false;
            
            QueryPerformanceCounter(&t1);
            double total_ms = (double)(t1.QuadPart - t0.QuadPart) * 1000.0 / (double)freq.QuadPart;
            TLOG("ld_paragraph_set_ooxml total took %.2f ms\n", total_ms);
            DLOG("[ld_paragraph_set_ooxml] Document rebuilt successfully for paragraph %d\n", index);
            return 1;
        }
    }
    catch (const std::exception& ex)
    {
        DLOG("[ld_paragraph_set_ooxml] exception: %s\n", ex.what());
    }
    catch (...)
    {
        DLOG("[ld_paragraph_set_ooxml] unknown exception\n");
    }
    return 0;
}

int ld_get_document_xml(void* doc, char** out_xml)
{
    auto* h = static_cast<ld_doc*>(doc);
    if (!h || !h->container || !h->container->model || !out_xml)
        return 0;
    *out_xml = nullptr;
    try
    {
        // Return the authoritative document.xml (edited in place), preserving
        // tables and all original blocks. Do not regenerate it from the flat
        // paragraph list.
        std::string xml = h->container->model->document_xml;
        if (xml.compare(0, 5, "<?xml") != 0)
        {
            static const char kXmlDecl[] = "<?xml version=\"1.0\" encoding=\"UTF-8\" standalone=\"yes\"?>";
            xml = std::string(kXmlDecl) + xml;
        }
        if (!xml.empty())
        {
            *out_xml = (char*)malloc(xml.size() + 1);
            if (*out_xml) std::strcpy(*out_xml, xml.c_str());
            return 1;
        }
    }
    catch (...)
    {
    }
    return 0;
}

void ld_free_string(char* str)
{
    if (str)
        free(str);
}

} // extern "C"
