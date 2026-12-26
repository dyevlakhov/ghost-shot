// Direct3D 9 test window: loads the plugin, presses F8, checks files, clipboard and Reset.
#include <windows.h>
#include <d3d9.h>
#include <stdio.h>
static int f8_seen, late_seen;
static WNDPROC prev;
static LRESULT CALLBACK late(HWND h, UINT m, WPARAM w, LPARAM l) { // like SA-MP: a handler on top of the plugin
    if (m == WM_KEYDOWN && w == VK_F8) late_seen++;
    return CallWindowProcA(prev, h, m, w, l);
}
static LRESULT CALLBACK wp(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_KEYDOWN && w == VK_F8) f8_seen++;
    return DefWindowProcA(h, m, w, l);
}
int main(int c, char **v) {
    int W = atoi(v[2]), H = atoi(v[3]), ms = atoi(v[4]);
    if (!LoadLibraryA(v[1])) { printf("load failed %lu\n", GetLastError()); return 1; }
    Sleep(1500);
    WNDCLASSA wc = {}; wc.lpfnWndProc = wp; wc.lpszClassName = "T"; RegisterClassA(&wc);
    HWND w = CreateWindowA("T", "T", WS_POPUP | WS_VISIBLE, 0, 0, W, H, 0, 0, 0, 0);
    IDirect3D9 *d = Direct3DCreate9(D3D_SDK_VERSION);
    D3DPRESENT_PARAMETERS pp = {}; pp.Windowed = 1; pp.SwapEffect = D3DSWAPEFFECT_DISCARD; pp.hDeviceWindow = w;
    pp.BackBufferWidth = W; pp.BackBufferHeight = H; pp.BackBufferFormat = c > 5 ? (D3DFORMAT)atoi(v[5]) : D3DFMT_X8R8G8B8; pp.EnableAutoDepthStencil = 1;
    pp.AutoDepthStencilFormat = D3DFMT_D24S8; pp.MultiSampleType = (D3DMULTISAMPLE_TYPE)ms;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_ONE;
    IDirect3DDevice9 *dev = 0;
    HRESULT hr = d->CreateDevice(0, D3DDEVTYPE_HAL, w, D3DCREATE_HARDWARE_VERTEXPROCESSING, &pp, &dev);
    if (FAILED(hr)) { printf("device %08lx\n", hr); return 1; }
    int resets = 0, bad = 0;
    for (int i = 0; i < 260; i++) {
        MSG m; while (PeekMessageA(&m, 0, 0, 0, PM_REMOVE | PM_NOYIELD)) DispatchMessageA(&m);
        if (i == 20) prev = (WNDPROC)SetWindowLongA(w, GWL_WNDPROC, (LONG)late);
        // 60: plain; 90: while the notification is visible; 120: Reset right after the capture starts; 150-152: burst
        if (i == 60 || i == 90 || i == 120 || (i >= 150 && i < 153)) {
            // sixth argument: bypass the queue, straight to the window handler
            if (c > 6) { SendMessageA(w, WM_KEYDOWN, VK_F8, 1); SendMessageA(w, WM_KEYUP, VK_F8, 1); }
            else { PostMessageA(w, WM_KEYDOWN, VK_F8, 1); PostMessageA(w, WM_KEYUP, VK_F8, 1); }
        }
        dev->Clear(0, 0, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, 0xFF204060, 1, 0);
        D3DRECT r = { 0, 0, W / 4, H / 4 }; dev->Clear(1, &r, D3DCLEAR_TARGET, 0xFFFF8000, 1, 0);
        dev->BeginScene(); dev->EndScene();
        DWORD before; dev->SetRenderState(D3DRS_ALPHAREF, 77);
        hr = dev->Present(0, 0, 0, 0); if (FAILED(hr)) bad++;
        dev->GetRenderState(D3DRS_ALPHAREF, &before); if (before != 77) bad++;
        if (i == 121 || i == 200) { hr = dev->Reset(&pp); printf("reset at %d: %08lx\n", i, hr); if (hr == D3D_OK) resets++; }
        Sleep(16);
    }
    Sleep(1500);
    int dib = 0;
    if (OpenClipboard(w)) { HANDLE g = GetClipboardData(CF_DIB); if (g) { BITMAPINFOHEADER *b = (BITMAPINFOHEADER *)GlobalLock(g); dib = b->biWidth == W && b->biHeight == H; GlobalUnlock(g); } CloseClipboard(); }
    printf("resets %d/2, bad frames %d, F8 leaked %d/%d, clipboard %s\n", resets, bad, f8_seen, late_seen, dib ? "ok" : "EMPTY");
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), 0);
}
