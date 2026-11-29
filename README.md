# c_docx_viewer — Native Win32/Direct2D DOCX Viewer with litedocx

A native `.docx` viewer for Windows written in pure C (GCC/MinGW compatible).
Uses **Direct2D/DirectWrite** for hardware-accelerated rendering.
The document is converted directly to a `litehtml` tree by `litedocx.dll`
and rendered via a modular Direct2D pipeline.

Current state: `main_full` — full-featured viewer with background rendering,
layout cache, inline caret editing, and OOXML paragraph editor.

## Architecture (current `main_full` branch)

```
maind2dv.c              → Win32 entry point, message loop (unity build), caret input routing
viewer_includes/        → Modular viewer components (included by maind2dv.c)
  ├─ viewer_state.c      → Configuration, types, global state (fonts, zoom, jobs, pagination, caret state)
  ├─ viewer_log.c        → File logging & console diagnostics
  ├─ viewer_fonts.c      → DirectWrite font cache & text callbacks
  ├─ viewer_callbacks.c  → litedocx → renderer callbacks (draw text, fill, borders, images)
  ├─ viewer_jobs.c       → Job queue & worker thread (load, render, range, relayout, destroy)
  ├─ viewer_render.c     → Render requests, async loading, pagination state
  ├─ viewer_lifecycle.c  → Window create/destroy (DWrite factory, D2D renderer, Win32 toolbar)
  ├─ viewer_paint.c      → WM_PAINT (D2D zoom transform, document_draw, Present)
  ├─ viewer_input.c      → Resize, pan, scroll, zoom, mouse events, caret hit-testing
  ├─ viewer_commands.c   → File menu commands (Open, Save, Reload, Exit, About)
  ├─ viewer_caret.c      → Inline caret: click-to-edit, keyboard input, overlay drawing, debounced commit
  ├─ viewer_editor_ui.c  → Modal OOXML editor window for paragraph markup
  └─ viewer_save.c       → DOCX save: extract updated document.xml + rebuild ZIP via miniz

func_gdi/               → Shared layout & rendering primitives
  ├─ layout.c/h          → Layout state, scroll, pan, zoom, content rect
  ├─ layout_cache.c/h    → Layout cache (paragraph/run boxes for caret + hit-testing, worker-populated)
  ├─ renderer_d2d.c/h    → Direct2D renderer implementation
  ├─ renderer_gdi.c      → GDI renderer (not linked in default build)
  ├─ renderer.h          → Renderer vtable (FillRect, DrawText, DrawImage, etc.)
  ├─ text_utf8.c/h       → UTF-8 ↔ UTF-16 conversion
  └─ document.c/h        → Document drawing, page geometry, scrollbars

litedocx/               → C++ DLL (C ABI): OOXML → litehtml document tree + editing API
  ├─ litedocx_c.cpp      → ABI: ld_open_file, ld_render, ld_render_range, ld_extract_layout,
  │                         ld_paragraph_hit_test / get_text / set_text / replace_text /
  │                         get_xml / set_xml / get_ooxml / set_ooxml, ld_get_document_xml...
  ├─ docx_builder.cpp    → WordprocessingML → litehtml elements conversion
  ├─ docx_package.cpp    → ZIP reading + XML parsing (document.xml, styles.xml, numbering.xml)
  └─ docx_model.cpp      → Intermediate data model (paragraphs, runs, tables, images, media)

miniz_zip/              → miniz ZIP writer (used by viewer_save.c to rebuild .docx on save)

main_include/           → Legacy/original source files (preserved)
  ├─ docxview_new.c      → Original GDI-based viewer (reference)
  ├─ docxview.c          → Earlier HTML-based viewer
  └─ ...                 → Other historical files (css, htmlbuf, wml, xmlbuf, zip, inflate)

bak/                    → Historical builds and notes
```

**Data flow:**
```
.docx → ld_open_file() [worker] → JOB_RENDER: ld_render() + worker_extract_layout() [worker]
          ↓
       UI thread: on_render_done → apply_loaded_doc() → re-anchor caret
          ↓
       WM_PAINT: document_draw() → D2D renderer → caret overlay → Present → screen

Edit flow: click → caret_begin_from_point() → keyboard input → debounced commit
            → JOB_RELAYOUT (ld_paragraph_replace_text) → JOB_RENDER → caret re-anchor
Save: File → Save → ld_get_document_xml() + ZIP rebuild (miniz) → write .docx
```

## Build

```bat
build_d2dview.bat
```

Generates `d2dview.exe` (and copies `litedocx.dll` + `liblitedocx.a` to working dir).

Diagnostic builds:

| Script | Purpose |
|---|---|
| `build_debug.bat` | Verbose D2D/console logs (`d2dview_debug.exe`) |
| `build_timing.bat` | Timing instrumentation (`d2dview_timing.exe`, `TIMING_LOGS=1`) |

Requires:
- `litehtml` (header-only, included in `litehtml/`)
- Windows SDK (Direct2D, DirectWrite, WIC for image decoding)
- MinGW-w64 GCC (tested with `C:\Users\pr30565\Nim_code\mingw64\bin\gcc.exe`)

## Usage

```bat
d2dview.exe [path/to/file.docx]
```

Without arguments opens `File → Open` dialog.

### Commands

| Key / Action | Effect |
|---|---|
| Mouse wheel / ↑ ↓ / PgUp PgDn / Home End | Vertical scroll |
| Middle-drag | Pan (horizontal + vertical, layout space) |
| `Shift` + wheel | Pan horizontal |
| `Ctrl` + wheel | **Pure renderer zoom** (0.9x–3.0x, no re-layout) |
| `Ctrl+O` | Open another `.docx` |
| `F5` | Reload current file |
| `Esc` / `File → Exit` | Close |
| Left click | **Inline caret**: edit text at that position (keyboard input, debounced commit) |
| Double click | **OOXML editor**: modal window to edit paragraph markup (preserves run formatting on commit) |
| File → Save | Save modified document (rebuilt ZIP with updated `word/document.xml`) |
| Click link | Shows link URL in message box |
| Window resize | Background re-layout (non-blocking UI) |

## Key Features (current)

- **Inline caret editing**: left-click places a caret on a text run; typing inserts,
  Backspace/Delete remove; on debounce the commit runs `ld_paragraph_replace_text`,
  which patches the OOXML in place and preserves run formatting (NBSP-safe diff).
- **OOXML paragraph editor**: double-click opens a modal editor showing the paragraph's
  WordprocessingML; edits commit via `ld_paragraph_set_ooxml`.
- **Layout cache**: `worker_extract_layout()` populates a paragraph/run box cache on the
  worker thread after each `ld_render`; caret hit-testing and overlay alignment read it,
  re-anchoring on `on_render_done` (epoch-based invalidation).
- **Pure Direct2D zoom**: Layout stays at 1.0; zoom is a D2D transform applied at draw
  time — no re-layout, no text duplication.
- **Background loading & rendering**: `ld_open_file` and all `ld_*` calls run on the
  worker thread; UI remains responsive.
- **On-demand pagination**: First render does full layout; subsequent scrolls only render
  missing page ranges.
- **Viewport-clipped painting**: Only visible content drawn; constant frame time on
  long documents.
- **Font caching**: DirectWrite `IDWriteTextFormat` deduplicated by family/size/style.
- **DOCX save**: `ld_get_document_xml` + miniz ZIP rebuild preserves the original
  document structure, writing back only the updated `word/document.xml`.
- **Native Win32 toolbar** (Open / Save / Reload / About / Exit) with correct
  `TB_BUTTONSTRUCTSIZE` / `TB_SETBITMAPSIZE` initialization (see Win32 notes below).

## Dev Tools (in `dev/`)

| Tool | Purpose |
|---|---|
| `check_justify.exe` | Test justified text layout in litehtml |
| `check_litehtml.exe file.docx` | Convert DOCX → HTML → litehtml layout metrics |
| `dump_html.exe file.docx [out.html]` | Export generated HTML for inspection |
| `zip_test.exe file.docx` | Extract and print `word/document.xml` |

Build with:
```bat
cd dev
..\build_dev_tools.bat   # (or compile manually with -Imain_include)
```

## Diagnostic Logging

- **File** (`logs.txt` next to exe): `ENABLE_FILE_LOGGING=1` in `viewer_state.c`
- **Console** (`stderr`): `CONSOLE_LOGGING=1` + `TABLE_DEBUG=1` for table layout traces
- **Timing** (`stderr`): `TIMING_LOGS=1` at build time (see `build_timing.bat`)
- **litedocx DLL**: `LITEDOCX_CONSOLE_LOG` in `litedocx_c.cpp`

```c
// viewer_state.c
#define CONSOLE_LOGGING 0      // set 1 for stderr logs
#define ENABLE_FILE_LOGGING 0  // set 1 for logs.txt
#define TABLE_DEBUG 0          // 1 = full table-layout trace
```

## Known Limitations

- **Lists** (`numbering.xml`): basic bullet/numbered support, limited nesting
- **Complex tables**: `colspan`/`rowspan` OK, custom borders via optional callback
- **Images**: WIC decode (PNG/JPEG/BMP/GIF/TIFF), per-thread LRU cache
- **Float/positioned CSS**: standard `litehtml` support
- **Pagination**: based on `<div data-page-break>` injected by builder; not Word-perfect
- **Inline caret**: formatting preservation works on simple/structured runs via OOXML
  patching; deeply nested structures may fall back to plain-text replacement
- **No GDI fallback**: Direct2D only; requires Win7+ with Platform Update / Win8+

## Win32 Notes: Toolbar Initialization & Bitmaps

When creating a native Win32 toolbar (`TOOLBARCLASSNAMEW`), standard system bitmaps (such
as `IDB_STD_SMALL_COLOR` with `HINST_COMMCTRL`) may appear as a blank white strip without
button icons if not initialized correctly. To fix this:
1. Send `TB_BUTTONSTRUCTSIZE` with `sizeof(TBBUTTON)` immediately after creation.
2. Set `TB_SETBITMAPSIZE` before adding buttons/bitmaps.
3. Pass `0` as `wParam` to `TB_ADDBITMAP` when loading `IDB_STD_SMALL_COLOR`
   (specifying `1` or other non-zero counts can cause standard button indices like
   `STD_FILEOPEN` to be out of bounds).

```c
SendMessage(g_toolbar, TB_BUTTONSTRUCTSIZE, (WPARAM)sizeof(TBBUTTON), 0);
SendMessage(g_toolbar, TB_SETBITMAPSIZE, 0, (LPARAM)MAKELONG(24, 24));
TBADDBITMAP tbab = { HINST_COMMCTRL, IDB_STD_SMALL_COLOR };
SendMessage(g_toolbar, TB_ADDBITMAP, 0, (LPARAM)&tbab);
```

Note: scroll/invalidate paths invalidate only the document area
(rect `{0, TOOLBAR_HEIGHT, cw, ch}`) to avoid toolbar flicker.

## License

Source code: MIT (see `LICENSE`).
`litehtml`: BSD-2-Clause.
`puff.c` (inflate) / miniz: zlib / MIT license.
