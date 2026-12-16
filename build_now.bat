@echo off
if not exist ".\libdocx2html.a" call ".\docx2html\build_docx2html.bat"
"C:\Users\pr30565\Nim_code\mingw64\bin\gcc.exe" -Wall -Os -s -ffunction-sections -fdata-sections -Wl,--gc-sections -mwindows -I. -Ifunc_gdi -Iviewer_includes -Ilitedocx/include -DD2D_DEBUG_LOGS=0 -DDOCX2HTML_DLLIMPORT -o d2dview.exe maind2dv.c miniz_zip\miniz.c func_gdi\layout.c func_gdi\layout_cache.c func_gdi\renderer_d2d.c func_gdi\text_utf8.c func_gdi\document.c icon.o -L. -llitedocx -ldocx2html -lgdi32 -luser32 -lkernel32 -lcomdlg32 -lole32 -lwindowscodecs -lmsimg32 -ld2d1 -ldwrite -lcomctl32
