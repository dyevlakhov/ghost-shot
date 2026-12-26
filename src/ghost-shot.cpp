// ghost-shot.asi: F8 screenshots without freezing the game.
// The game thread only copies the frame; PNG, disk and clipboard work happens on a background thread.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d9.h>
#include <shlobj.h>
#include <wincodec.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef HRESULT(WINAPI *PresentFn)(IDirect3DDevice9 *, const RECT *, const RECT *, HWND, const RGNDATA *);
typedef HRESULT(WINAPI *ResetFn)(IDirect3DDevice9 *, D3DPRESENT_PARAMETERS *);

static const int VT_RESET = 16, VT_PRESENT = 17;
static const DWORD TOAST_MS = 2000;
static const LONG QUEUE_MAX = 3;      // shots waiting to be written (32-bit process memory)
static const int WAIT_FRAMES_MAX = 8; // never wait for the GPU longer than this

static HMODULE g_self;
static PresentFn o_present;
static ResetFn o_reset;

// ---------- time and log ----------

static double now_ms() {
    static LARGE_INTEGER f;
    LARGE_INTEGER t;
    if (!f.QuadPart) QueryPerformanceFrequency(&f);
    QueryPerformanceCounter(&t);
    return t.QuadPart * 1000.0 / f.QuadPart;
}

// Written next to the plugin, restarted on every launch. Never call from the game thread: it hits the disk.
static void log_line(const char *fmt, ...) {
    static wchar_t path[MAX_PATH];
    static bool started;
    if (!path[0]) {
        GetModuleFileNameW(g_self, path, MAX_PATH);
        wchar_t *dot = wcsrchr(path, L'.');
        if (!dot || dot - path > MAX_PATH - 5) { path[0] = 0; return; }
        wcscpy(dot, L".log");
    }
    FILE *f = _wfopen(path, started ? L"ab" : L"wb");
    if (!f) return;
    started = true;
    SYSTEMTIME t;
    GetLocalTime(&t);
    fprintf(f, "%02d:%02d:%02d ", t.wHour, t.wMinute, t.wSecond);
    va_list a;
    va_start(a, fmt);
    vfprintf(f, fmt, a);
    va_end(a);
    fputs("\r\n", f);
    fclose(f);
}

// ---------- background thread ----------

struct Job {
    enum Kind { SHOT, REPORT } kind;
    Job *next;
    // SHOT: memory of the surface locked by the game thread
    IDirect3DSurface9 *surf;
    const BYTE *bits;
    int pitch, w, h;
    D3DFORMAT fmt;
    SYSTEMTIME time;
    double copy_ms, read_ms;
    int waited;
    // REPORT
    char text[160];
};

static CRITICAL_SECTION g_cs;
static HANDLE g_wake;
static Job *g_head, *g_tail;
static volatile LONG g_queued;                  // shots queued or being written
static IDirect3DSurface9 *volatile g_done_surf; // pixels consumed, the game thread may release the surface

static CRITICAL_SECTION g_toast_cs;
static wchar_t g_toast_text[128];
static bool g_toast_new;

static void toast(const wchar_t *text) {
    EnterCriticalSection(&g_toast_cs);
    lstrcpynW(g_toast_text, text, 128);
    g_toast_new = true;
    LeaveCriticalSection(&g_toast_cs);
}

static void push(Job *j) {
    j->next = NULL;
    EnterCriticalSection(&g_cs);
    if (g_tail) g_tail->next = j; else g_head = j;
    g_tail = j;
    LeaveCriticalSection(&g_cs);
    SetEvent(g_wake);
}

static void report(const char *fmt, ...) {
    Job *j = (Job *)calloc(1, sizeof(Job));
    if (!j) return;
    j->kind = Job::REPORT;
    va_list a;
    va_start(a, fmt);
    vsnprintf(j->text, sizeof j->text, fmt, a);
    va_end(a);
    push(j);
}

static bool is_10bit(D3DFORMAT f) { return f == D3DFMT_A2R10G10B10 || f == D3DFMT_A2B10G10R10; }

// Frame -> BGR24, bottom-up rows aligned to 4 bytes (the CF_DIB layout).
static BYTE *to_dib24(const Job *j, int stride) {
    BYTE *out = (BYTE *)malloc((size_t)stride * j->h);
    if (!out) return NULL;
    for (int y = 0; y < j->h; y++) {
        const BYTE *s = j->bits + (size_t)j->pitch * y;
        BYTE *d = out + (size_t)stride * (j->h - 1 - y);
        if (j->fmt == D3DFMT_R5G6B5) {
            for (int x = 0; x < j->w; x++, s += 2, d += 3) {
                unsigned v = s[0] | s[1] << 8;
                d[0] = (BYTE)((v & 31) * 255 / 31);
                d[1] = (BYTE)((v >> 5 & 63) * 255 / 63);
                d[2] = (BYTE)((v >> 11) * 255 / 31);
            }
        } else if (is_10bit(j->fmt)) {
            int r = j->fmt == D3DFMT_A2R10G10B10 ? 2 : 0; // channel order
            for (int x = 0; x < j->w; x++, s += 4, d += 3) {
                DWORD v = *(const DWORD *)s;
                d[2 - r] = (BYTE)(v >> 2);
                d[1] = (BYTE)(v >> 12);
                d[r] = (BYTE)(v >> 22);
            }
        } else {
            for (int x = 0; x < j->w; x++, s += 4, d += 3) { d[0] = s[0]; d[1] = s[1]; d[2] = s[2]; }
        }
    }
    return out;
}

static bool copy_to_clipboard(const BYTE *dib, int w, int h, int stride) {
    size_t size = (size_t)stride * h;
    HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + size);
    if (!mem) return false;
    BITMAPINFOHEADER *bi = (BITMAPINFOHEADER *)GlobalLock(mem);
    memset(bi, 0, sizeof *bi);
    bi->biSize = sizeof *bi;
    bi->biWidth = w;
    bi->biHeight = h;
    bi->biPlanes = 1;
    bi->biBitCount = 24;
    bi->biSizeImage = (DWORD)size;
    memcpy(bi + 1, dib, size);
    GlobalUnlock(mem);

    // The owner window lives only here: otherwise other programs would wait on a thread that pumps no messages.
    HWND owner = CreateWindowExW(0, L"STATIC", L"", 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, g_self, NULL);
    bool ok = false;
    for (int i = 0; i < 10 && !ok; i++) {
        if (OpenClipboard(owner)) {
            EmptyClipboard();
            ok = SetClipboardData(CF_DIB, mem) != NULL;
            CloseClipboard();
            break;
        }
        Sleep(20); // clipboard is held by another program
    }
    if (!ok) GlobalFree(mem);
    if (owner) DestroyWindow(owner);
    return ok;
}

static HRESULT write_png(IWICImagingFactory *wic, const wchar_t *path, BYTE *dib, int w, int h, int stride) {
    IWICStream *stream = NULL;
    IWICBitmapEncoder *enc = NULL;
    IWICBitmapFrameEncode *frame = NULL;
    WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR;
    HRESULT hr = wic->CreateStream(&stream);
    if (SUCCEEDED(hr)) hr = stream->InitializeFromFilename(path, GENERIC_WRITE);
    if (SUCCEEDED(hr)) hr = wic->CreateEncoder(GUID_ContainerFormatPng, NULL, &enc);
    if (SUCCEEDED(hr)) hr = enc->Initialize(stream, WICBitmapEncoderNoCache);
    if (SUCCEEDED(hr)) hr = enc->CreateNewFrame(&frame, NULL);
    if (SUCCEEDED(hr)) hr = frame->Initialize(NULL);
    if (SUCCEEDED(hr)) hr = frame->SetSize(w, h);
    if (SUCCEEDED(hr)) hr = frame->SetPixelFormat(&fmt);
    if (SUCCEEDED(hr) && !IsEqualGUID(fmt, GUID_WICPixelFormat24bppBGR)) hr = E_FAIL;
    for (int y = h - 1; y >= 0 && SUCCEEDED(hr); y--) hr = frame->WritePixels(1, stride, stride, dib + (size_t)stride * y);
    if (SUCCEEDED(hr)) hr = frame->Commit();
    if (SUCCEEDED(hr)) hr = enc->Commit();
    if (frame) frame->Release();
    if (enc) enc->Release();
    if (stream) stream->Release();
    return hr;
}

// Documents\GTA San Andreas User Files\SAMP\screens\2026-12-26\21-04-05.png
static bool shot_path(const SYSTEMTIME *t, wchar_t *path, size_t cap) {
    wchar_t docs[MAX_PATH], dir[MAX_PATH * 2];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_PERSONAL, NULL, 0, docs))) return false;
    _snwprintf(dir, MAX_PATH * 2, L"%ls\\GTA San Andreas User Files\\SAMP\\screens\\%04d-%02d-%02d", docs, t->wYear,
               t->wMonth, t->wDay);
    dir[MAX_PATH * 2 - 1] = 0;
    SHCreateDirectoryExW(NULL, dir, NULL);
    for (int i = 1; i < 100; i++) {
        wchar_t suffix[8] = L"";
        if (i > 1) _snwprintf(suffix, 8, L"-%d", i);
        _snwprintf(path, cap, L"%ls\\%02d-%02d-%02d%ls.png", dir, t->wHour, t->wMinute, t->wSecond, suffix);
        path[cap - 1] = 0;
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) return true;
    }
    return false;
}

static void do_shot(IWICImagingFactory *wic, Job *j) {
    double t0 = now_ms();
    int stride = (j->w * 3 + 3) & ~3;
    BYTE *dib = to_dib24(j, stride);
    InterlockedExchangePointer((void *volatile *)&g_done_surf, j->surf);
    if (!dib) {
        toast(L"Скриншот не сохранён: не хватило памяти");
        log_line("shot failed: out of memory");
        return;
    }
    bool clip = copy_to_clipboard(dib, j->w, j->h, stride);
    double t1 = now_ms();
    wchar_t path[MAX_PATH * 2 + 32];
    HRESULT hr = E_FAIL;
    if (wic && shot_path(&j->time, path, MAX_PATH * 2 + 32)) {
        hr = write_png(wic, path, dib, j->w, j->h, stride);
        if (FAILED(hr)) DeleteFileW(path); // partial file we have just created
    }
    free(dib);
    double t2 = now_ms();
    if (SUCCEEDED(hr)) toast(clip ? L"Скриншот сохранён и скопирован" : L"Скриншот сохранён, буфер обмена занят");
    else toast(clip ? L"Скриншот скопирован, но файл не записан" : L"Скриншот не сохранён");
    log_line("shot %dx%d: game thread copy %.1f ms, read %.1f ms (waited %d frames); background clipboard %.0f ms (%s), "
             "png %.0f ms (hr %08lx)",
             j->w, j->h, j->copy_ms, j->read_ms, j->waited, t1 - t0, clip ? "ok" : "busy", t2 - t1, (unsigned long)hr);
}

static DWORD WINAPI worker(void *) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IWICImagingFactory *wic = NULL;
    HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&wic));
    if (FAILED(hr)) log_line("WIC unavailable: %08lx", (unsigned long)hr);
    for (;;) {
        WaitForSingleObject(g_wake, INFINITE);
        for (;;) {
            EnterCriticalSection(&g_cs);
            Job *j = g_head;
            if (j) { g_head = j->next; if (!g_head) g_tail = NULL; }
            LeaveCriticalSection(&g_cs);
            if (!j) break;
            if (j->kind == Job::SHOT) { do_shot(wic, j); InterlockedDecrement(&g_queued); }
            else log_line("%s", j->text);
            free(j);
        }
    }
}

// ---------- capture (game thread) ----------

static volatile LONG g_request;      // F8 presses not captured yet
static IDirect3DSurface9 *g_rt;      // copy of the frame in video memory
static IDirect3DQuery9 *g_query;     // "the GPU has finished the copy"
static IDirect3DSurface9 *g_locked;  // handed over to the background thread
static int g_waited;
static double g_copy_ms;
static SYSTEMTIME g_time;

static void drop_gpu_copy() {
    if (g_query) { g_query->Release(); g_query = NULL; }
    if (g_rt) { g_rt->Release(); g_rt = NULL; }
}

static void shot_failed(const char *where, HRESULT hr) {
    drop_gpu_copy();
    toast(L"Не удалось сделать скриншот");
    report("capture failed at %s: %08lx", where, (unsigned long)hr);
}

static void start_copy(IDirect3DDevice9 *dev) {
    double t0 = now_ms();
    IDirect3DSurface9 *bb = NULL;
    HRESULT hr = dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb);
    if (FAILED(hr)) { shot_failed("GetBackBuffer", hr); return; }
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    if (d.Format != D3DFMT_X8R8G8B8 && d.Format != D3DFMT_A8R8G8B8 && d.Format != D3DFMT_R5G6B5 &&
        !is_10bit(d.Format)) {
        bb->Release();
        shot_failed("format", (HRESULT)d.Format);
        return;
    }
    hr = dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_rt, NULL);
    if (SUCCEEDED(hr)) hr = dev->StretchRect(bb, NULL, g_rt, NULL, D3DTEXF_NONE); // also resolves MSAA
    bb->Release();
    if (FAILED(hr)) { shot_failed("StretchRect", hr); return; }
    if (SUCCEEDED(dev->CreateQuery(D3DQUERYTYPE_EVENT, &g_query))) {
        g_query->Issue(D3DISSUE_END);
        g_query->GetData(NULL, 0, D3DGETDATA_FLUSH);
    }
    GetLocalTime(&g_time);
    g_waited = 0;
    g_copy_ms = now_ms() - t0;
}

static void finish_copy(IDirect3DDevice9 *dev) {
    g_waited++;
    if (g_query && g_waited < WAIT_FRAMES_MAX && g_query->GetData(NULL, 0, D3DGETDATA_FLUSH) == S_FALSE) return;
    double t0 = now_ms();
    D3DSURFACE_DESC d;
    g_rt->GetDesc(&d);
    IDirect3DSurface9 *mem = NULL;
    D3DLOCKED_RECT lr;
    HRESULT hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &mem, NULL);
    if (SUCCEEDED(hr)) hr = dev->GetRenderTargetData(g_rt, mem);
    if (SUCCEEDED(hr)) hr = mem->LockRect(&lr, NULL, D3DLOCK_READONLY);
    Job *j = SUCCEEDED(hr) ? (Job *)calloc(1, sizeof(Job)) : NULL;
    if (!j) {
        if (SUCCEEDED(hr)) { mem->UnlockRect(); hr = E_OUTOFMEMORY; }
        if (mem) mem->Release();
        shot_failed("readback", hr);
        return;
    }
    drop_gpu_copy();
    g_locked = mem;
    j->kind = Job::SHOT;
    j->surf = mem;
    j->bits = (const BYTE *)lr.pBits;
    j->pitch = lr.Pitch;
    j->w = d.Width;
    j->h = d.Height;
    j->fmt = d.Format;
    j->time = g_time;
    j->copy_ms = g_copy_ms;
    j->waited = g_waited;
    j->read_ms = now_ms() - t0;
    InterlockedIncrement(&g_queued);
    push(j);
}

static void capture_tick(IDirect3DDevice9 *dev) {
    if (g_locked && InterlockedCompareExchangePointer((void *volatile *)&g_done_surf, NULL, g_locked) == g_locked) {
        g_locked->UnlockRect();
        g_locked->Release();
        g_locked = NULL;
    }
    if (g_rt) finish_copy(dev);
    else if (g_request > 0 && !g_locked && g_queued < QUEUE_MAX) {
        InterlockedDecrement(&g_request);
        start_copy(dev);
    }
}

// ---------- notification ----------

static IDirect3DTexture9 *g_toast_tex; // MANAGED, survives Reset
static int g_toast_w, g_toast_h;
static DWORD g_toast_since;

static void toast_build(IDirect3DDevice9 *dev, const wchar_t *text, int screen_h) {
    if (g_toast_tex) { g_toast_tex->Release(); g_toast_tex = NULL; }
    int px = screen_h / 60 < 14 ? 14 : screen_h / 60, pad = px * 2 / 3;
    HDC dc = CreateCompatibleDC(NULL);
    HFONT font = CreateFontW(-px, 0, 0, 0, FW_SEMIBOLD, 0, 0, 0, DEFAULT_CHARSET, 0, 0, ANTIALIASED_QUALITY, 0, L"Segoe UI");
    HGDIOBJ old_font = SelectObject(dc, font);
    SIZE sz = { 0, 0 };
    GetTextExtentPoint32W(dc, text, lstrlenW(text), &sz);
    int w = sz.cx + pad * 2, h = sz.cy + pad;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    DWORD *px32 = NULL;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)&px32, NULL, 0);
    if (bmp) {
        HGDIOBJ old_bmp = SelectObject(dc, bmp);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        TextOutW(dc, pad, pad / 2, text, lstrlenW(text));
        GdiFlush();
        IDirect3DTexture9 *tex = NULL;
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(dev->CreateTexture(w, h, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &tex, NULL))) {
            if (SUCCEEDED(tex->LockRect(0, &lr, NULL, 0))) {
                for (int y = 0; y < h; y++) {
                    DWORD *d = (DWORD *)((BYTE *)lr.pBits + lr.Pitch * y);
                    for (int x = 0; x < w; x++) {
                        DWORD g = px32[y * w + x] >> 8 & 255; // white text on a 75% dark box
                        DWORD c = 18 + g * (255 - 18) / 255, a = 190 + g * (255 - 190) / 255;
                        d[x] = a << 24 | c << 16 | c << 8 | c;
                    }
                }
                tex->UnlockRect(0);
                g_toast_tex = tex;
                g_toast_w = w;
                g_toast_h = h;
                g_toast_since = GetTickCount();
            } else tex->Release();
        }
        SelectObject(dc, old_bmp);
        DeleteObject(bmp);
    }
    SelectObject(dc, old_font);
    DeleteObject(font);
    DeleteDC(dc);
}

static void toast_draw(IDirect3DDevice9 *dev, IDirect3DSurface9 *bb, int sw, int sh) {
    IDirect3DStateBlock9 *state = NULL;
    IDirect3DSurface9 *rt = NULL, *ds = NULL;
    if (FAILED(dev->CreateStateBlock(D3DSBT_ALL, &state))) return;
    dev->GetRenderTarget(0, &rt);
    dev->GetDepthStencilSurface(&ds);
    dev->SetDepthStencilSurface(NULL);
    dev->SetRenderTarget(0, bb);
    if (SUCCEEDED(dev->BeginScene())) {
        float m = sh / 45.0f, x = (float)(int)(sw - m - g_toast_w) - 0.5f, y = (float)(int)(sh - m - g_toast_h) - 0.5f;
        float r = x + g_toast_w, b = y + g_toast_h;
        struct V { float x, y, z, w, u, v; } q[4] = {
            { x, y, 0, 1, 0, 0 }, { r, y, 0, 1, 1, 0 }, { x, b, 0, 1, 0, 1 }, { r, b, 0, 1, 1, 1 } };
        dev->SetVertexShader(NULL);
        dev->SetPixelShader(NULL);
        dev->SetFVF(D3DFVF_XYZRHW | D3DFVF_TEX1);
        dev->SetTexture(0, g_toast_tex);
        dev->SetRenderState(D3DRS_ZENABLE, FALSE);
        dev->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
        dev->SetRenderState(D3DRS_FILLMODE, D3DFILL_SOLID);
        dev->SetRenderState(D3DRS_LIGHTING, FALSE);
        dev->SetRenderState(D3DRS_FOGENABLE, FALSE);
        dev->SetRenderState(D3DRS_STENCILENABLE, FALSE);
        dev->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
        dev->SetRenderState(D3DRS_SRGBWRITEENABLE, FALSE);
        dev->SetRenderState(D3DRS_COLORWRITEENABLE, 7);
        dev->SetRenderState(D3DRS_ALPHABLENDENABLE, TRUE);
        dev->SetRenderState(D3DRS_SEPARATEALPHABLENDENABLE, FALSE);
        dev->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
        dev->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
        dev->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
        dev->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_SELECTARG1);
        dev->SetTextureStageState(0, D3DTSS_ALPHAARG1, D3DTA_TEXTURE);
        dev->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0);
        dev->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
        dev->SetTextureStageState(1, D3DTSS_ALPHAOP, D3DTOP_DISABLE);
        dev->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        dev->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        dev->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, 0);
        dev->DrawPrimitiveUP(D3DPT_TRIANGLESTRIP, 2, q, sizeof(V));
        dev->EndScene();
    }
    if (rt) { dev->SetRenderTarget(0, rt); rt->Release(); }
    dev->SetDepthStencilSurface(ds);
    if (ds) ds->Release();
    state->Apply();
    state->Release();
}

static void toast_tick(IDirect3DDevice9 *dev) {
    if (!g_toast_new && !g_toast_tex) return;
    IDirect3DSurface9 *bb = NULL;
    if (FAILED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb))) return;
    D3DSURFACE_DESC d;
    bb->GetDesc(&d);
    if (g_toast_new) {
        wchar_t text[128];
        EnterCriticalSection(&g_toast_cs);
        lstrcpynW(text, g_toast_text, 128);
        g_toast_new = false;
        LeaveCriticalSection(&g_toast_cs);
        toast_build(dev, text, d.Height);
    }
    if (g_toast_tex) {
        if (GetTickCount() - g_toast_since < TOAST_MS) toast_draw(dev, bb, d.Width, d.Height);
        else { g_toast_tex->Release(); g_toast_tex = NULL; }
    }
    bb->Release();
}

// ---------- hotkey ----------

static HWND g_hwnd;

// true: this is F8, keep it from the game, or it takes its own screenshot and freezes.
static bool take_key(UINT m, WPARAM w, LPARAM l) {
    if (w != VK_F8 || (m != WM_KEYDOWN && m != WM_KEYUP)) return false;
    if (m == WM_KEYDOWN && !(l & (1 << 30)) && g_request < QUEUE_MAX) InterlockedIncrement(&g_request);
    return true;
}

// Message queue: runs before any window handler, including the SA-MP one installed after ours.
static LRESULT CALLBACK on_message(int code, WPARAM removed, LPARAM l) {
    MSG *m = (MSG *)l;
    if (code == HC_ACTION && (removed & PM_REMOVE) && m->hwnd == g_hwnd && take_key(m->message, m->wParam, m->lParam))
        m->message = WM_NULL;
    return CallNextHookEx(NULL, code, removed, l);
}

// Fallback: the window handler. SA-MP and others install theirs on top of ours and would see F8 first,
// so once covered we go on top again. Each layer is a separate function, otherwise the chain would loop.
static const int LAYERS = 4;
static WNDPROC o_wndproc[LAYERS];
static bool g_unicode[LAYERS];
static int g_layers;

template <int N> static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (take_key(m, w, l)) return 0;
    return g_unicode[N] ? CallWindowProcW(o_wndproc[N], h, m, w, l) : CallWindowProcA(o_wndproc[N], h, m, w, l);
}
static const WNDPROC g_layer_fn[LAYERS] = { wndproc<0>, wndproc<1>, wndproc<2>, wndproc<3> };

static void stay_on_top() {
    if (!g_hwnd || g_layers >= LAYERS) return;
    bool uni = IsWindowUnicode(g_hwnd) != 0;
    WNDPROC cur = (WNDPROC)(uni ? GetWindowLongW(g_hwnd, GWL_WNDPROC) : GetWindowLongA(g_hwnd, GWL_WNDPROC));
    if (!cur || (g_layers && cur == g_layer_fn[g_layers - 1])) return;
    int n = g_layers;
    o_wndproc[n] = cur;
    g_unicode[n] = uni;
    LONG fn = (LONG)g_layer_fn[n];
    if (!(uni ? SetWindowLongW(g_hwnd, GWL_WNDPROC, fn) : SetWindowLongA(g_hwnd, GWL_WNDPROC, fn))) return;
    g_layers = n + 1;
    report("window handler layer %d", g_layers);
}

static void hook_window(IDirect3DDevice9 *dev) {
    D3DDEVICE_CREATION_PARAMETERS cp;
    if (FAILED(dev->GetCreationParameters(&cp)) || !cp.hFocusWindow) return;
    g_hwnd = cp.hFocusWindow;
    stay_on_top();
    if (!SetWindowsHookExW(WH_GETMESSAGE, on_message, NULL, GetWindowThreadProcessId(g_hwnd, NULL)))
        report("message hook failed: %lu", GetLastError());
}

// ---------- Direct3D hooks ----------

static HRESULT WINAPI hk_reset(IDirect3DDevice9 *dev, D3DPRESENT_PARAMETERS *pp) {
    if (g_rt || g_query) { // an unfinished shot must not break Reset (Alt+Tab)
        drop_gpu_copy();
        InterlockedIncrement(&g_request); // retake after Reset
    }
    return o_reset(dev, pp);
}

static bool patch_vtable(IDirect3DDevice9 *dev, int slot, void *hook, void **orig) {
    void **vt = *(void ***)dev;
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(void *), PAGE_EXECUTE_READWRITE, &old)) return false;
    *orig = vt[slot];
    InterlockedExchangePointer(&vt[slot], hook);
    VirtualProtect(&vt[slot], sizeof(void *), old, &old);
    return true;
}

static HRESULT WINAPI hk_present(IDirect3DDevice9 *dev, const RECT *s, const RECT *d, HWND wnd, const RGNDATA *r) {
    static IDirect3DDevice9 *main_dev;
    if (!main_dev) {
        main_dev = dev;
        if (!o_reset && !patch_vtable(dev, VT_RESET, (void *)hk_reset, (void **)&o_reset)) report("Reset not hooked");
        hook_window(dev);
        report("ready, window %p", (void *)g_hwnd);
    }
    if (dev == main_dev) {
        static int frame;
        if (++frame % 60 == 0) stay_on_top();
        capture_tick(dev); // before the notification, so it never appears in the shot
        toast_tick(dev);
    }
    return o_present(dev, s, d, wnd, r);
}

// Hook at function entry: the standard system DLL prologue (mov edi,edi; push ebp; mov ebp,esp)
// or a jmp someone else has already placed. Any other prologue is left alone.
static bool hook_code(void *target, void *hook, void **orig) {
    BYTE *t = (BYTE *)target;
    static const BYTE prologue[5] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
    bool jmp = t[0] == 0xE9;
    if (!jmp && memcmp(t, prologue, 5)) return false;
    BYTE *tr = (BYTE *)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!tr) return false;
    BYTE *dest = t + 5, *from = tr;
    if (jmp) dest = t + 5 + *(INT32 *)(t + 1);
    else { memcpy(tr, t, 5); from += 5; }
    from[0] = 0xE9;
    *(INT32 *)(from + 1) = (INT32)(dest - (from + 5));
    *orig = tr;
    DWORD old;
    if (!VirtualProtect(t, 8, PAGE_EXECUTE_READWRITE, &old)) { *orig = NULL; return false; }
    LONG64 was, now;
    do { // 8 bytes in one operation: the game thread never sees half an instruction
        memcpy(&was, t, 8);
        now = was;
        ((BYTE *)&now)[0] = 0xE9;
        INT32 rel = (INT32)((BYTE *)hook - (t + 5));
        memcpy((BYTE *)&now + 1, &rel, 4);
    } while (InterlockedCompareExchange64((LONG64 volatile *)t, now, was) != was);
    VirtualProtect(t, 8, old, &old);
    FlushInstructionCache(GetCurrentProcess(), t, 8);
    return true;
}

static DWORD WINAPI init(void *) {
    typedef IDirect3D9 *(WINAPI *CreateFn)(UINT);
    HMODULE lib = LoadLibraryW(L"d3d9.dll");
    CreateFn create = lib ? (CreateFn)GetProcAddress(lib, "Direct3DCreate9") : NULL;
    IDirect3D9 *d3d = create ? create(D3D_SDK_VERSION) : NULL;
    if (!d3d) { report("Direct3D 9 unavailable"); return 0; }
    HWND w = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 8, 8, NULL, NULL, g_self, NULL);
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.hDeviceWindow = w;
    pp.BackBufferWidth = pp.BackBufferHeight = 8;
    IDirect3DDevice9 *dev = NULL;
    const DWORD flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    HRESULT hr = d3d->CreateDevice(0, D3DDEVTYPE_NULLREF, w, flags, &pp, &dev);
    if (FAILED(hr)) hr = d3d->CreateDevice(0, D3DDEVTYPE_HAL, w, flags, &pp, &dev);
    if (FAILED(hr)) report("probe device failed: %08lx", (unsigned long)hr);
    else {
        void **vt = *(void ***)dev;
        void *present = vt[VT_PRESENT], *reset = vt[VT_RESET];
        BYTE b[5];
        memcpy(b, present, 5);
        dev->Release();
        if (!hook_code(reset, (void *)hk_reset, (void **)&o_reset)) o_reset = NULL; // hooked through the vtable later
        bool ok = hook_code(present, (void *)hk_present, (void **)&o_present);
        report("Present %s, Reset %s, prologue %02X %02X %02X %02X %02X", ok ? "hooked" : "NOT hooked",
               o_reset ? "hooked" : "later", b[0], b[1], b[2], b[3], b[4]);
    }
    d3d->Release();
    DestroyWindow(w);
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE self, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        g_self = self;
        DisableThreadLibraryCalls(self);
        InitializeCriticalSection(&g_cs);
        InitializeCriticalSection(&g_toast_cs);
        g_wake = CreateEventW(NULL, FALSE, FALSE, NULL);
        CloseHandle(CreateThread(NULL, 0, worker, NULL, 0, NULL));
        CloseHandle(CreateThread(NULL, 0, init, NULL, 0, NULL));
    }
    return TRUE;
}
