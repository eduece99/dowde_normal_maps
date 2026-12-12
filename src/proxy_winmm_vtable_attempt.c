/* proxy_winmm.c — capture the real D3D9 device via CreateDeviceEx and hook
 * IDirect3DDevice9::SetTextureStageState (vtable index 67).
 *
 * Facts (verified from the official d3d9.h):
 *   IDirect3D9::CreateDevice        = slot 16
 *   IDirect3D9Ex::CreateDeviceEx    = slot 20
 *   IDirect3DDevice9::GetTexture    = slot 64
 *   IDirect3DDevice9::SetTexture    = slot 65
 *   IDirect3DDevice9::GetTextureStageState = slot 66
 *   IDirect3DDevice9::SetTextureStageState = slot 67
 *
 * spDx9.dll resolves Direct3DCreate9 dynamically (it does not import d3d9),
 * and W40k.exe statically imports WINMM, so this proxy is loaded for free.
 * Under Wine, Direct3DCreate9 returns an object whose vtable is the
 * IDirect3D9Ex vtable, so the game calls CreateDeviceEx (slot 20) — which is
 * why hooking slot 16 alone never fired. The earlier broad vtable scan was
 * removed: it patched unrelated function-pointer tables and corrupted the
 * 3D output. We now only ever touch the IDirect3D9(Ex) vtable and the
 * captured device's own vtable.
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>

static void append_file(const char *name, const char *content)
{
    char path[MAX_PATH], exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (len && len < MAX_PATH) { char *s = strrchr(exe, '\\'); if (s) { *s='\0'; snprintf(path,MAX_PATH,"%s\\%s",exe,name);} else snprintf(path,MAX_PATH,"%s",name);}
    else snprintf(path,MAX_PATH,"%s",name);
    HANDLE hf = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(hf, content, (DWORD)strlen(content), &w, NULL); CloseHandle(hf); }
}

static void write_file(const char *name, const char *content)
{
    char path[MAX_PATH], exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (len && len < MAX_PATH) { char *s = strrchr(exe, '\\'); if (s) { *s='\0'; snprintf(path,MAX_PATH,"%s\\%s",exe,name);} else snprintf(path,MAX_PATH,"%s",name);}
    else snprintf(path,MAX_PATH,"%s",name);
    HANDLE hf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) { DWORD w; WriteFile(hf, content, (DWORD)strlen(content), &w, NULL); CloseHandle(hf); }
}

static void plog(const char *fmt, ...)
{
    char b[512];
    va_list ap; va_start(ap, fmt);
    vsnprintf(b, sizeof(b), fmt, ap);
    va_end(ap);
    append_file("proxy_winmm_loaded.txt", b);
}

static void guid_str(const GUID *g, char *out, size_t n)
{
    if (!g) { snprintf(out, n, "(null)"); return; }
    snprintf(out, n, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             (unsigned long)g->Data1, g->Data2, g->Data3,
             g->Data4[0], g->Data4[1], g->Data4[2], g->Data4[3],
             g->Data4[4], g->Data4[5], g->Data4[6], g->Data4[7]);
}

static FARPROC (WINAPI *real_GetProcAddress)(HMODULE, LPCSTR) = NULL;

/* ---------- d3d9 module range cache ---------- */
static unsigned char *g_d3d9_base = NULL;
static DWORD          g_d3d9_size = 0;
static int            g_d3d9_ok = 0;

static void cache_d3d9(void)
{
    HMODULE m = GetModuleHandleA("d3d9.dll");
    if (!m) return;
    unsigned char *b = (unsigned char*)m;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER*)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS*)(b + dos->e_lfanew);
    g_d3d9_base = b;
    g_d3d9_size = nt->OptionalHeader.SizeOfImage;
    g_d3d9_ok = 1;
}

static int in_d3d9(void *p)
{
    return g_d3d9_ok && (unsigned char*)p >= g_d3d9_base &&
           (unsigned char*)p < g_d3d9_base + g_d3d9_size;
}

static int vt_len_in_d3d9(void **vt)
{
    int n = 0;
    while (n < 300 && in_d3d9(vt[n])) n++;
    return n;
}

/* ---------- device registry / SetTextureStageState hook ---------- */
#define MAXDEV 8
static void   *g_dev[MAXDEV];
static void   *g_dev_orig_sts[MAXDEV];
static int     g_ndev = 0;
static long    g_sts_hits = 0;

static HRESULT WINAPI HookedSTS(void *s, DWORD a, DWORD b, DWORD c)
{
    long n = InterlockedIncrement(&g_sts_hits);
    if (n <= 40 || (n % 2000) == 0)
        plog("SetTextureStageState #%ld: dev=%p stage=%lu type=%lu value=0x%lx\n",
             n, s, a, b, c);
    for (int i = 0; i < g_ndev; i++)
        if (g_dev[i] == s) {
            typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD,DWORD);
            return ((f)g_dev_orig_sts[i])(s, a, b, c);
        }
    return 0;
}

static void OnDeviceCaptured(const char *how, void *dev)
{
    if (!dev) { plog("%s: device is NULL\n", how); return; }
    plog("%s: DEVICE=%p\n", how, dev);
    void **vt = *(void***)dev;
    int len = vt_len_in_d3d9(vt);
    plog("  device vtable=%p len_in_d3d9=%d\n", vt, len);
    if (!in_d3d9(vt)) { plog("  vtable not in d3d9 range - not hooking\n"); return; }
    if (len <= 67)   { plog("  vtable too short for slot 67 - not hooking\n"); return; }
    for (int i = 0; i < g_ndev; i++)
        if (g_dev[i] == dev) { plog("  device already known\n"); return; }
    if (g_ndev >= MAXDEV) return;

    void **slot = &vt[67];
    DWORD op;
    if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &op)) {
        void *orig = slot[0];
        if (orig != (void*)HookedSTS) {
            g_dev[g_ndev] = dev;
            g_dev_orig_sts[g_ndev] = orig;
            slot[0] = (void*)HookedSTS;
            VirtualProtect(slot, sizeof(void*), op, &op);
            FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
            plog("  hooked vtable[67] SetTextureStageState orig=%p\n", orig);
            g_ndev++;
        }
    }
}

/* ---------- IDirect3D9(Ex) interception ---------- */
static void *WINAPI HookedDirect3DCreate9(UINT SDKVersion);
static HRESULT WINAPI HookedDirect3DCreate9Ex(UINT SDKVersion, void **ppD3D);
static void *orig_CreateDevice = NULL;
static void *orig_CreateDeviceEx = NULL;
static void *orig_QueryInterface = NULL;

typedef HRESULT (WINAPI *cd_fn)(void*, UINT, DWORD, HWND, DWORD, void*, void**);
typedef HRESULT (WINAPI *cdex_fn)(void*, UINT, DWORD, HWND, DWORD, void*, void*, void**);
typedef HRESULT (WINAPI *qi_fn)(void*, const void*, void**);

static HRESULT WINAPI HookedCreateDevice(void *self, UINT Adapter, DWORD DeviceType, HWND hFocusWindow,
                                         DWORD BehaviorFlags, void *pPresentationParameters,
                                         void **ppReturnedDeviceInterface)
{
    HRESULT hr = ((cd_fn)orig_CreateDevice)(self, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                            pPresentationParameters, ppReturnedDeviceInterface);
    plog("CreateDevice called: hr=0x%lx\n", (unsigned long)hr);
    if (SUCCEEDED(hr) && ppReturnedDeviceInterface)
        OnDeviceCaptured("CreateDevice", *ppReturnedDeviceInterface);
    return hr;
}

static HRESULT WINAPI HookedCreateDeviceEx(void *self, UINT Adapter, DWORD DeviceType, HWND hFocusWindow,
                                           DWORD BehaviorFlags, void *pPresentationParameters,
                                           void *pFullscreenDisplayMode, void **ppReturnedDeviceInterface)
{
    HRESULT hr = ((cdex_fn)orig_CreateDeviceEx)(self, Adapter, DeviceType, hFocusWindow, BehaviorFlags,
                                                pPresentationParameters, pFullscreenDisplayMode,
                                                ppReturnedDeviceInterface);
    plog("CreateDeviceEx called: hr=0x%lx\n", (unsigned long)hr);
    if (SUCCEEDED(hr) && ppReturnedDeviceInterface)
        OnDeviceCaptured("CreateDeviceEx", *ppReturnedDeviceInterface);
    return hr;
}

static void try_patch_create(void **vt, const char *tag)
{
    DWORD op;

    if (in_d3d9(vt[16]) && vt[16] != (void*)HookedCreateDevice) {
        if (VirtualProtect(&vt[16], sizeof(void*), PAGE_READWRITE, &op)) {
            orig_CreateDevice = vt[16];
            vt[16] = (void*)HookedCreateDevice;
            VirtualProtect(&vt[16], sizeof(void*), op, &op);
            FlushInstructionCache(GetCurrentProcess(), &vt[16], sizeof(void*));
            plog("%s: patched vt[16] CreateDevice orig=%p\n", tag, orig_CreateDevice);
        }
    }

    /* IDirect3D9Ex appends slots 17..21 after the 17 IDirect3D9 methods; slot 20 is
       CreateDeviceEx. Do NOT rely on a slot-0-based length count here, because vt[0]
       may already have been replaced by our own QueryInterface hook. Instead verify
       that the Ex slots are real d3d9 code pointers. */
    int ex_ok = in_d3d9(vt[17]) && in_d3d9(vt[18]) && in_d3d9(vt[19]) && in_d3d9(vt[20]);
    if (ex_ok && vt[20] != (void*)HookedCreateDeviceEx) {
        if (VirtualProtect(&vt[20], sizeof(void*), PAGE_READWRITE, &op)) {
            orig_CreateDeviceEx = vt[20];
            vt[20] = (void*)HookedCreateDeviceEx;
            VirtualProtect(&vt[20], sizeof(void*), op, &op);
            FlushInstructionCache(GetCurrentProcess(), &vt[20], sizeof(void*));
            plog("%s: patched vt[20] CreateDeviceEx orig=%p\n", tag, orig_CreateDeviceEx);
        }
    } else if (!ex_ok) {
        plog("%s: no CreateDeviceEx slot (vt[17..20]=%p %p %p %p)\n",
             tag, vt[17], vt[18], vt[19], vt[20]);
    }
}

static HRESULT WINAPI HookedQueryInterface(void *self, const void *riid, void **ppv)
{
    HRESULT hr = ((qi_fn)orig_QueryInterface)(self, riid, ppv);
    char gs[64];
    guid_str((const GUID*)riid, gs, sizeof(gs));
    void *obj = (ppv && *ppv) ? *ppv : NULL;
    void **vt = obj ? *(void***)obj : NULL;
    plog("QI(%p): iid=%s hr=0x%lx -> obj=%p vt=%p\n", self, gs, (unsigned long)hr, obj, vt);
    if (SUCCEEDED(hr) && vt && in_d3d9(vt)) {
        try_patch_create(vt, "QI");
    }
    return hr;
}

static void hook_d3d9_object(void *d3d, const char *tag)
{
    if (!d3d) return;
    if (!g_d3d9_ok) cache_d3d9();
    void **vt = *(void***)d3d;
    int len = vt_len_in_d3d9(vt);
    plog("%s: obj=%p vtable=%p len_in_d3d9=%d\n", tag, d3d, vt, len);

    DWORD op;
    if (in_d3d9(vt[0]) && vt[0] != (void*)HookedQueryInterface &&
        VirtualProtect(&vt[0], sizeof(void*), PAGE_READWRITE, &op)) {
        orig_QueryInterface = vt[0];
        vt[0] = (void*)HookedQueryInterface;
        VirtualProtect(&vt[0], sizeof(void*), op, &op);
        FlushInstructionCache(GetCurrentProcess(), &vt[0], sizeof(void*));
        plog("  patched vt[0] QueryInterface orig=%p\n", orig_QueryInterface);
    }
    try_patch_create(vt, tag);
}

static FARPROC WINAPI hook_GetProcAddress(HMODULE hModule, LPCSTR lpProcName)
{
    if (lpProcName && strcmp(lpProcName, "Direct3DCreate9") == 0) {
        plog("GetProcAddress intercepted Direct3DCreate9\n");
        return (FARPROC)HookedDirect3DCreate9;
    }
    if (lpProcName && strcmp(lpProcName, "Direct3DCreate9Ex") == 0) {
        plog("GetProcAddress intercepted Direct3DCreate9Ex\n");
        return (FARPROC)HookedDirect3DCreate9Ex;
    }
    return real_GetProcAddress(hModule, lpProcName);
}

static void *WINAPI HookedDirect3DCreate9(UINT SDKVersion)
{
    static void *real_fn = NULL;
    if (!real_fn) {
        HMODULE d3d = GetModuleHandleA("d3d9.dll");
        if (!d3d) d3d = LoadLibraryA("d3d9.dll");
        real_fn = (void*)real_GetProcAddress(d3d, "Direct3DCreate9");
        cache_d3d9();
        plog("real Direct3DCreate9=%p  d3d9 base=%p size=%lu\n",
             real_fn, g_d3d9_base, (unsigned long)g_d3d9_size);
    }
    typedef void* (WINAPI *fn_t)(UINT);
    void *d3d = ((fn_t)real_fn)(SDKVersion);
    if (!d3d) { plog("Direct3DCreate9 returned NULL\n"); return d3d; }
    hook_d3d9_object(d3d, "Create9");
    return d3d;
}

static HRESULT WINAPI HookedDirect3DCreate9Ex(UINT SDKVersion, void **ppD3D)
{
    static void *real_fn = NULL;
    if (!real_fn) {
        HMODULE d3d = GetModuleHandleA("d3d9.dll");
        if (!d3d) d3d = LoadLibraryA("d3d9.dll");
        real_fn = (void*)real_GetProcAddress(d3d, "Direct3DCreate9Ex");
        plog("real Direct3DCreate9Ex=%p\n", real_fn);
    }
    typedef HRESULT (WINAPI *fn_t)(UINT, void**);
    HRESULT hr = ((fn_t)real_fn)(SDKVersion, ppD3D);
    plog("Direct3DCreate9Ex: hr=0x%lx obj=%p\n", (unsigned long)hr, ppD3D ? *ppD3D : NULL);
    if (SUCCEEDED(hr) && ppD3D && *ppD3D) hook_d3d9_object(*ppD3D, "Create9Ex");
    return hr;
}

/* ---------- IAT patch thread ---------- */
static DWORD WINAPI PatchThread(LPVOID param)
{
    for (int i = 0; i < 300; i++) {
        Sleep(100);
        HMODULE sp = GetModuleHandleA("spDx9.dll");
        if (sp) {
            void **slot = (void**)((char*)sp + 0xda090);
            DWORD op;
            if (VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &op)) {
                *slot = (void*)hook_GetProcAddress;
                VirtualProtect(slot, sizeof(void*), op, &op);
                FlushInstructionCache(GetCurrentProcess(), slot, sizeof(void*));
            }
            plog("spDx9 IAT GetProcAddress patched (%p)\n", slot);
            return 0;
        }
    }
    plog("spDx9 never loaded (timeout)\n");
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        real_GetProcAddress = (FARPROC (WINAPI *)(HMODULE, LPCSTR))GetProcAddress(k32, "GetProcAddress");
        write_file("proxy_winmm_loaded.txt", "proxy_winmm.dll loaded OK\n");
        HANDLE h = CreateThread(NULL, 0, PatchThread, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
    return TRUE;
}
