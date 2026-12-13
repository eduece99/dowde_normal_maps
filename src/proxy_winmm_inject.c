/* proxy_winmm.c — capture the real D3D9 device, then trace the *material
 * state* the engine uses, deduplicated by state signature.
 *
 * History
 * -------
 * v1 patched the IDirect3D9(Ex) vtable for CreateDevice(16)/CreateDeviceEx(20):
 *    never fired, because spDx9 caches its factory ~60 ms before the patch
 *    lands and creates the device through the cached object.
 * v2 inline-hooked the real CreateDevice/CreateDeviceEx implementations inside
 *    d3d9.dll: works (device captured, vtable[67] patched).
 * v3 (this file) keeps the inline hooks for device capture, but replaces the
 *    per-call SetTextureStageState spam (1.8 MB for 39.5M calls) with:
 *
 *      - cheap per-call recording of stage state / render state / textures
 *      - a state-signature computed lazily at draw time
 *      - a full human-readable dump emitted only when the signature *changes*
 *        (i.e. once per distinct material configuration)
 *      - a texture catalogue (first sighting only: type/format/size)
 *
 * so the log shows "what the material looked like when a draw happened",
 * which is exactly what a DOTPRODUCT3 injection has to reason about.
 *
 * Slot numbers (d3d9.h, IDirect3DDevice9):
 *   18 IDirect3DTexture9::GetLevelDesc      44 SetTransform
 *   57 SetRenderState                       59/60/61 state-block calls
 *   65 SetTexture                           67 SetTextureStageState
 *   81 DrawPrimitive                        82 DrawIndexedPrimitive
 *   89 SetFVF                              92 SetVertexShader  108 SetPixelShader
 */
#include <windows.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>

#define LOGNAME "proxy_winmm_loaded.txt"
#define D3D_SDK_VERSION_32 32

#define NSTAGE   8
#define NSTS     33            /* D3DTEXTURESTAGESTATETYPE 1..32           */
/* (stage scan width is runtime: g_scan_stages, config scan_stages=N) */
#define NRS      224           /* D3DRENDERSTATETYPE 0..223                */
#define NTEXCAT  4096          /* texture catalogue size                   */
#define NSIG     4096          /* distinct material states we remember     */

/* ------------------------------------------------------------------ logging */

static CRITICAL_SECTION g_loglock;
static int g_loglock_ready = 0;
static int g_log_enabled = 1; /* normalmap_test.txt: log=0 disables file logging */

/* Gate hot-path stat counters when no diagnostics are enabled. */
#define STAT_INC(ctr) do { if (g_trace || g_log_enabled || g_hashlog) InterlockedIncrement(&(ctr)); } while(0)
#define STAT_ADD(ctr, val) do { if (g_trace || g_log_enabled || g_hashlog) InterlockedExchangeAdd(&(ctr), (val)); } while(0)

static void log_path(char *path, size_t n)
{
    char exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (len && len < MAX_PATH) {
        char *s = strrchr(exe, '\\');
        if (s) { *s = '\0'; snprintf(path, n, "%s\\%s", exe, LOGNAME); return; }
    }
    snprintf(path, n, "%s", LOGNAME);
}

static void emit(const char *s, size_t len)
{
    char path[MAX_PATH];
    log_path(path, sizeof(path));
    HANDLE hf = CreateFileA(path, FILE_APPEND_DATA, FILE_SHARE_READ, NULL,
                            OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD w;
        WriteFile(hf, s, (DWORD)len, &w, NULL);
        CloseHandle(hf);
    }
}

static void plog(const char *fmt, ...)
{
    if (!g_log_enabled) return;
    char b[1024];
    int n = snprintf(b, sizeof(b), "[%lu] ", (unsigned long)GetTickCount());
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(b + n, sizeof(b) - n, fmt, ap);
    va_end(ap);
    if (g_loglock_ready) EnterCriticalSection(&g_loglock);
    emit(b, strlen(b));
    if (g_loglock_ready) LeaveCriticalSection(&g_loglock);
}

static void bigdump(const char *b, size_t len)
{
    if (!g_log_enabled) return;
    if (g_loglock_ready) EnterCriticalSection(&g_loglock);
    emit(b, len);
    if (g_loglock_ready) LeaveCriticalSection(&g_loglock);
}

/* ------------------------------------------------------------ d3d9 range */

static unsigned char *g_d3d9_base = NULL;
static DWORD          g_d3d9_size = 0;

static void cache_d3d9(HMODULE m)
{
    unsigned char *b = (unsigned char*)m;
    IMAGE_DOS_HEADER *dos = (IMAGE_DOS_HEADER*)b;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return;
    IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS*)(b + dos->e_lfanew);
    g_d3d9_base = b;
    g_d3d9_size = nt->OptionalHeader.SizeOfImage;
}

static int in_d3d9(const void *p)
{
    return g_d3d9_base && (const unsigned char*)p >= g_d3d9_base &&
           (const unsigned char*)p < g_d3d9_base + g_d3d9_size;
}

/* --------------------------------------------------------- inline hooks */

typedef HRESULT (WINAPI *cd_fn)(void*, UINT, DWORD, HWND, DWORD, void*, void**);
typedef HRESULT (WINAPI *cdex_fn)(void*, UINT, DWORD, HWND, DWORD, void*, void*, void**);

static cd_fn   g_real_cd;
static cdex_fn g_real_cdex;
static volatile LONG g_cd_hits, g_cdex_hits;

static void *install_inline(void *target, void *detour, const char *tag)
{
    static const unsigned char lea_rsp[8] = {0x48,0x8d,0xa4,0x24,0,0,0,0};
    unsigned char *p = (unsigned char*)target;

    if (!p || !in_d3d9(p)) {
        plog("inline %s: target %p not in d3d9 - skipped\n", tag, p);
        return NULL;
    }
    if (memcmp(p, lea_rsp, 8) != 0) {
        plog("inline %s: unexpected prologue at %p (%02x %02x %02x %02x %02x %02x %02x %02x) - skipped\n",
             tag, p, p[0], p[1], p[2], p[3], p[4], p[5], p[6], p[7]);
        return NULL;
    }
    int64_t delta = (int64_t)((unsigned char*)detour - (p + 5));
    if (delta < INT32_MIN || delta > INT32_MAX) {
        plog("inline %s: detour %p out of rel32 range from %p - skipped\n", tag, detour, p);
        return NULL;
    }
    unsigned char *t = (unsigned char*)VirtualAlloc(NULL, 64,
                        MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE);
    if (!t) { plog("inline %s: VirtualAlloc failed\n", tag); return NULL; }

    memcpy(t, lea_rsp, 8);                       /* replay original prologue   */
    t[8]  = 0x48; t[9] = 0xB8;                   /* mov rax, imm64             */
    *(void**)(t + 10) = (void*)(p + 8);          /*   -> target+8              */
    t[18] = 0xFF; t[19] = 0xE0;                  /* jmp rax                    */

    DWORD op;
    if (!VirtualProtect(p, 8, PAGE_EXECUTE_READWRITE, &op)) {
        plog("inline %s: VirtualProtect failed (%lu)\n", tag, (unsigned long)GetLastError());
        VirtualFree(t, 0, MEM_RELEASE);
        return NULL;
    }
    p[0] = 0xE9;
    *(int32_t*)(p + 1) = (int32_t)delta;
    p[5] = p[6] = p[7] = 0x90;
    VirtualProtect(p, 8, op, &op);
    FlushInstructionCache(GetCurrentProcess(), p, 8);

    plog("inline %s: hooked rva 0x%lx (%p) -> detour %p, trampoline %p\n",
         tag, (unsigned long)(p - g_d3d9_base), p, detour, t);
    return t;
}

/* ------------------------------------------------------------ state model */

typedef struct {
    DWORD sts[NSTAGE][NSTS];
    void *tex[NSTAGE];
    DWORD rs[NRS];
    DWORD fvf;
    void *vs, *ps;
    float world[16];
    float view[16];
    float proj[16];
    DWORD world_dirty;
} matstate_t;

static matstate_t g_st;                 /* the game has one device; if more
                                           appear we log it and keep using
                                           this block (state is per-device
                                           but our dump is diagnostic only) */
static void  *g_dev0 = NULL;
static void  *g_vt0 = NULL;
static void  *g_orig[119];
static void **g_hook_vt = NULL;
static int    g_hook_slots[32];
static void  *g_hook_fns[32];
static int    g_hook_n = 0;
static int    g_heavy_hooks_installed = 0;
static volatile LONG g_rs_hits, g_tex_hits, g_sts_hits, g_draws, g_drawprim,
                     g_drawidx, g_sb_hits, g_fvf_hits, g_shader_hits;
static volatile LONG g_draw_verts = 0;   /* vertices in the current draw call */
static volatile LONG g_dirty = 1;
static volatile DWORD g_cur_sig = 0;
static volatile LONG g_cur_count = 0;
static int   g_cur_id = -1;

/* Open-addressing hash: the linear scan over up to NSIG entries on every
 * state change was the main cause of the slowdown (≈1.6 billion compares). */
#define NSIGBITS 13
#define NSIGTAB  (1u << NSIGBITS)
static struct { unsigned used; DWORD sig; int id; } g_sigtab[NSIGTAB];
static int   g_nsig = 0;
static LONG  g_sig_counts[NSIG];
static unsigned char g_sig_dumped[NSIG];
static int   g_trace = 0;      /* 0 = only count draws, do not dump states */

static struct { void *p; int type; DWORD fmt, pool; UINT w, h; DWORD levels; } g_texcat[NTEXCAT];
static int   g_ntexcat = 0;
static volatile LONG g_texcat_full = 0;

/* Per-texture descriptor + content hash cache.  Keyed by the D3D texture
 * pointer (stable for the lifetime of the texture), so stage-0 lookups at
 * SetTexture time cost a hash-table probe rather than a D3D call. */
typedef struct {
    void  *p;
    DWORD  fmt, pool, crc;
    UINT   w, h;
    DWORD  levels;
    int    type;
    LONG   draws;                    /* draws with this texture bound at stage 0 */
    LONG   verts;                    /* approx. vertices in injected draws */
    unsigned seen_stage_mask;        /* bit s set once TEXBIND for stage s was logged */
    unsigned char have_desc, have_crc, logged, dumped;
} texinfo_t;
#define NTEXINFO 4096
static texinfo_t g_texinfo[NTEXINFO];
static texinfo_t *g_stage0 = NULL;          /* descriptor of the bound stage 0 */
static texinfo_t *g_target_tex = NULL;      /* descriptor matched for this draw */
static int   g_target_stage = -1;           /* stage it was found on, -1 = none */
static texinfo_t *g_cand[256];              /* large DXT textures seen in draws */
static int   g_ncand = 0;
static int   g_sel = -1;                    /* -1 = all candidates, else index */
static volatile LONG g_sel_toggles = 0;
static int   g_hashlog = 0;                 /* log every texture hash we compute */

static DWORD g_fvf_seen[64];   static int g_nfvf = 0;
static void *g_vs_seen[16];    static int g_nvs = 0;
static void *g_ps_seen[16];    static int g_nps = 0;

/* ---- optional hot-path profiler (profile=1) ---------------------------
 * RDTSC around the mode-5 decision/apply work.  Totals are appended to
 * proxy_profile.txt every heartbeat, so a session can be measured without
 * turning file logging on (log=0 keeps the normal fast path untouched).
 * Zero cost when profile=0. */
enum { PROF_SCAN, PROF_REFRESH, PROF_APPLY, PROF_REMOVE, PROF_CRC,
       PROF_DRAW, PROF_STS, PROF_TEX, PROF_RS, PROF_FVF, PROF_NB };
static int g_profile = 0;
static unsigned long long g_tsc_hz = 3000000000ULL;
static unsigned long long g_prof_ticks[PROF_NB];
static long g_prof_calls[PROF_NB];
static long g_prof_draws, g_prof_memo_hit, g_prof_memo_miss, g_prof_picks;
static long g_prof_crc_calls, g_prof_crc_computes, g_prof_sts6;
static const char *g_prof_name[PROF_NB] = { "scan", "refresh", "apply", "remove", "crc",
                                            "draw", "sts", "tex", "rs", "fvf" };

/* ---- frame rate accounting (always on; a few ops per presented frame) --
 * The proxy measures FPS itself so mode comparisons do not depend on an
 * external tool.  Frames are attributed to the mode active during the
 * interval, so F9 through 0..5 in one session yields an FPS table. */
#define NMODEFPS 6
static volatile LONG g_frames = 0;
static unsigned long long g_fps_frames[NMODEFPS], g_fps_ms[NMODEFPS];
static double g_fps_last = 0.0;

static unsigned long long prof_now(void)
{
    unsigned lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((unsigned long long)hi << 32) | lo;
}
static unsigned long long prof_begin(void) { return g_profile ? prof_now() : 0; }
static void prof_end(int i, unsigned long long t0)
{
    if (!t0) return;
    g_prof_ticks[i] += prof_now() - t0;
    g_prof_calls[i]++;
}

#define PROTO_VER "v44"   /* shown in the banner, the window title and PROF lines */

/* ---------------------------------------------------------------- naming */

static const char *d3dtop_name(DWORD v)
{
    switch (v) {
    case 1: return "DISABLE";            case 2: return "SELECTARG1";
    case 3: return "SELECTARG2";         case 4: return "MODULATE";
    case 5: return "MODULATE2X";         case 6: return "MODULATE4X";
    case 7: return "ADD";                case 8: return "ADDSIGNED";
    case 9: return "ADDSIGNED2X";        case 10: return "SUBTRACT";
    case 11: return "ADDSMOOTH";         case 12: return "BLENDDIFFUSEALPHA";
    case 13: return "BLENDTEXTUREALPHA"; case 14: return "BLENDFACTORALPHA";
    case 15: return "BLENDTEXTUREALPHAPM"; case 16: return "BLENDCURRENTALPHA";
    case 17: return "PREMODULATE";       case 18: return "MODULATEALPHA_ADDCOLOR";
    case 19: return "MODULATECOLOR_ADDALPHA"; case 20: return "MODULATEINVALPHA_ADDCOLOR";
    case 21: return "MODULATEINVCOLOR_ADDALPHA"; case 22: return "BUMPENVMAP";
    case 23: return "BUMPENVMAPLUMINANCE"; case 24: return "DOTPRODUCT3";
    case 25: return "MULTIPLYADD";       case 26: return "LERP";
    default: break;
    }
    return NULL;
}

static void d3dta_name(DWORD v, char *out, size_t n)
{
    const char *base;
    switch (v & 0x0F) {
    case 0: base = "DIFFUSE";  break;
    case 1: base = "CURRENT";  break;
    case 2: base = "TEXTURE";  break;
    case 3: base = "TFACTOR";  break;
    case 4: base = "SPECULAR"; break;
    case 5: base = "TEMP";     break;
    case 6: base = "CONSTANT"; break;
    default: base = "?";       break;
    }
    snprintf(out, n, "%s%s%s", base,
             (v & 0x10) ? "+COMPL" : "", (v & 0x20) ? "+ALPHAREP" : "");
    if (v & ~0x3F) { size_t l = strlen(out); snprintf(out + l, n - l, "/0x%lx", (unsigned long)v); }
}

static void fmt_name(DWORD f, char *out, size_t n)
{
    switch (f) {
    case 20: snprintf(out, n, "R8G8B8"); return;
    case 21: snprintf(out, n, "A8R8G8B8"); return;
    case 22: snprintf(out, n, "X8R8G8B8"); return;
    case 23: snprintf(out, n, "R5G6B5"); return;
    case 24: snprintf(out, n, "X1R5G5B5"); return;
    case 25: snprintf(out, n, "A1R5G5B5"); return;
    case 26: snprintf(out, n, "A4R4G4B4"); return;
    case 27: snprintf(out, n, "R3G3B2"); return;
    case 28: snprintf(out, n, "A8"); return;
    case 29: snprintf(out, n, "A8R3G3B2"); return;
    case 31: snprintf(out, n, "A2B10G10R10"); return;
    case 32: snprintf(out, n, "A8B8G8R8"); return;
    case 34: snprintf(out, n, "G16R16"); return;
    case 36: snprintf(out, n, "A16B16G16R16"); return;
    case 40: snprintf(out, n, "A8P8"); return;
    case 41: snprintf(out, n, "P8"); return;
    case 50: snprintf(out, n, "L8"); return;
    case 51: snprintf(out, n, "A8L8"); return;
    case 52: snprintf(out, n, "A4L4"); return;
    case 60: snprintf(out, n, "V8U8"); return;
    case 61: snprintf(out, n, "L6V5U5"); return;
    case 62: snprintf(out, n, "X8L8V8U8"); return;
    case 63: snprintf(out, n, "Q8W8V8U8"); return;
    case 64: snprintf(out, n, "V16U16"); return;
    case 80: snprintf(out, n, "D16"); return;
    case 0x31545844: snprintf(out, n, "DXT1"); return;
    case 0x32545844: snprintf(out, n, "DXT2"); return;
    case 0x33545844: snprintf(out, n, "DXT3"); return;
    case 0x34545844: snprintf(out, n, "DXT4"); return;
    case 0x35545844: snprintf(out, n, "DXT5"); return;
    default: break;
    }
    snprintf(out, n, "fmt%lu", (unsigned long)f);
}

static void tex_desc(void *p, int *type, DWORD *fmt, UINT *w, UINT *h, DWORD *lv,
                     DWORD *pool)
{
    *type = -1; *fmt = 0; *w = *h = 0; *lv = 0; if (pool) *pool = 0;
    if (!p) return;
    void **vt = *(void***)p;
    if (!vt || IsBadReadPtr(vt, sizeof(void*) * 19)) return;
    typedef DWORD (WINAPI *gettype_fn)(void*);
    typedef HRESULT (WINAPI *getdesc_fn)(void*, UINT, void*);
    typedef DWORD (WINAPI *getlevels_fn)(void*);
    DWORD t = ((gettype_fn)vt[10])(p);           /* IDirect3DBaseTexture9::GetType */
    *type = (int)t;
    *lv = ((getlevels_fn)vt[13])(p);             /* GetLevelCount */
    if (t == 3) {                                /* D3DRTYPE_TEXTURE */
        DWORD desc[8] = {0};                     /* D3DSURFACE_DESC is 32 bytes  */
        /* IDirect3DTexture9 vtable: GetLevelDesc is slot 17 (18 = GetSurfaceLevel,
           which is what an earlier build called - it returned a surface pointer,
           hence the garbage formats) */
        if (SUCCEEDED(((getdesc_fn)vt[17])(p, 0, desc))) {  /* GetLevelDesc(0,&desc) */
            *fmt = desc[0]; *w = desc[6]; *h = desc[7];
            if (pool) *pool = desc[3];
        }
    }
}

static void texcat_note(void *p)
{
    static void *seen[16384];       /* open-addressed set; pointers are unique */
    if (!p) return;

    size_t i = (((uintptr_t)p) >> 4) & 16383u;
    for (int k = 0; k < 64; k++) {
        void *q = seen[(i + k) & 16383u];
        if (q == p) return;                       /* already catalogued        */
        if (!q) { seen[(i + k) & 16383u] = p; break; }
        if (k == 63) return;                      /* set saturated: give up    */
    }

    if (g_ntexcat >= NTEXCAT) { STAT_INC(g_texcat_full); return; }
    int n = g_ntexcat++;
    g_texcat[n].p = p;
    tex_desc(p, &g_texcat[n].type, &g_texcat[n].fmt, &g_texcat[n].w, &g_texcat[n].h,
             &g_texcat[n].levels, &g_texcat[n].pool);
    char f[32];
    fmt_name(g_texcat[n].fmt, f, sizeof(f));
    plog("TEXNEW #%d %p type=%d %s %ux%u levels=%lu pool=%lu\n", n, p, g_texcat[n].type, f,
         g_texcat[n].w, g_texcat[n].h, (unsigned long)g_texcat[n].levels,
         (unsigned long)g_texcat[n].pool);
}

static const char *texcat_lookup(void *p, char *out, size_t n)
{
    if (!p) { snprintf(out, n, "-"); return out; }
    for (int i = 0; i < g_ntexcat; i++) {
        if (g_texcat[i].p == p) {
            char f[32];
            fmt_name(g_texcat[i].fmt, f, sizeof(f));
            snprintf(out, n, "#%d/%s/%ux%u", i, f, g_texcat[i].w, g_texcat[i].h);
            return out;
        }
    }
    snprintf(out, n, "%p", p);
    return out;
}

/* ------------------------------------------------- texture content hash */

struct lockrect { INT pitch; void *bits; };

static DWORD g_crc_table[256];
static int   g_crc_ready = 0;

static DWORD crc32_update(DWORD crc, const unsigned char *p, size_t n)
{
    if (!g_crc_ready) {
        for (DWORD i = 0; i < 256; i++) {
            DWORD c = i;
            for (int k = 0; k < 8; k++)
                c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : (c >> 1);
            g_crc_table[i] = c;
        }
        g_crc_ready = 1;
    }
    crc = ~crc;
    while (n--) crc = g_crc_table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}

/* Bytes in mip level 0 for the formats we care about, or 0 if unknown. */
static size_t mip0_size(DWORD fmt, UINT w, UINT h)
{
    switch (fmt) {
    case 0x31545844: /* DXT1 */ return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 8;
    case 0x32545844: /* DXT2 */
    case 0x33545844: /* DXT3 */
    case 0x34545844: /* DXT4 */
    case 0x35545844: /* DXT5 */ return (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16;
    case 21:  /* A8R8G8B8  */
    case 22:  /* X8R8G8B8  */ return (size_t)w * h * 4;
    default: return 0;
    }
}

static texinfo_t *texinfo_get(void *p)
{
    if (!p) return NULL;
    uintptr_t k = ((uintptr_t)p >> 4) & (NTEXINFO - 1);
    for (int i = 0; i < 64; i++) {
        texinfo_t *t = &g_texinfo[(k + i) & (NTEXINFO - 1)];
        if (t->p == p) return t;
        if (!t->p) {
            memset(t, 0, sizeof(*t));
            t->p = p;
            tex_desc(p, &t->type, &t->fmt, &t->w, &t->h, &t->levels, &t->pool);
            t->have_desc = 1;
            return t;
        }
    }
    return NULL;
}

/* Read mip 0 once and hash it.  Only D3DPOOL_MANAGED textures are lockable in
 * Wine; for DEFAULT textures we log a single note and fall back to descriptor
 * matching.  The hash is deliberately over the *stored* bytes, so it matches
 * the CRC of the source DDS mip 0 computed offline. */
static DWORD texinfo_crc(texinfo_t *t)
{
    if (!t || !t->p) return 0;
    if (t->have_desc && t->have_crc) return t->crc;
    if (!t->have_desc) {
        tex_desc(t->p, &t->type, &t->fmt, &t->w, &t->h, &t->levels, &t->pool);
        t->have_desc = 1;
    }
    t->have_crc = 1;
    t->crc = 0;
    if (g_profile) g_prof_crc_calls++;

    size_t sz = mip0_size(t->fmt, t->w, t->h);
    if (!sz) return 0;
    if (t->pool != 1) {                     /* not MANAGED: not lockable here */
        if (!t->logged) {
            t->logged = 1;
            plog("TEXHASH skip %p fmt=0x%lx %ux%u pool=%lu (not MANAGED)\n",
                 t->p, (unsigned long)t->fmt, t->w, t->h, (unsigned long)t->pool);
        }
        return 0;
    }

    void **vt = *(void***)t->p;
    if (!vt || IsBadReadPtr(vt, sizeof(void*) * 21)) return 0;
    typedef HRESULT (WINAPI *lr_fn)(void*,UINT,struct lockrect*,void*,DWORD);
    typedef HRESULT (WINAPI *ul_fn)(void*,UINT);
    struct lockrect lr = {0, NULL};
    if (FAILED(((lr_fn)vt[19])(t->p, 0, &lr, NULL, 0x10 /* D3DLOCK_READONLY */))
        || !lr.bits) {
        if (!t->logged) {
            t->logged = 1;
            plog("TEXHASH LockRect failed %p fmt=0x%lx %ux%u pool=%lu\n",
                 t->p, (unsigned long)t->fmt, t->w, t->h, (unsigned long)t->pool);
        }
        return 0;
    }
    if (g_profile) g_prof_crc_computes++;
    unsigned long long _pcrc = prof_begin();
    /* Hash the texel data, skipping any row padding the driver added.  Wine's
     * LockRect pitch for compressed textures is not always the tightly packed
     * size, and hashing the padding would stop runtime CRCs from matching the
     * offline CRC of the source DDS. */
    DWORD blockrows = (t->h + 3) / 4;
    size_t rowbytes = sz / blockrows;
    if (lr.pitch > 0 && (size_t)lr.pitch >= rowbytes) {
        DWORD crc = 0;
        for (DWORD r = 0; r < blockrows; r++)
            crc = crc32_update(crc, (const unsigned char*)lr.bits + (size_t)r * lr.pitch,
                               rowbytes);
        t->crc = crc;
    } else {
        t->crc = crc32_update(0, (const unsigned char*)lr.bits, sz);
    }
    ((ul_fn)vt[20])(t->p, 0);
    prof_end(PROF_CRC, _pcrc);
    if (g_hashlog && !t->logged) {
        t->logged = 1;
        char f[32];
        fmt_name(t->fmt, f, sizeof(f));
        plog("TEXHASH %p %s %ux%u pool=%lu pitch=%ld crc=0x%08lx\n", t->p, f, t->w,
             t->h, (unsigned long)t->pool, (long)lr.pitch, (unsigned long)t->crc);
    }
    return t->crc;
}

/* Write a candidate's mip 0 to a standalone DDS file in the game directory so
 * the texture can be identified offline (the engine hides filenames from us).
 * Only the compressed formats we care about are dumped, and only once each. */
static void game_path(char *path, size_t n, const char *name);
static volatile LONG g_ndumps = 0;

static int fmt_is_dxt(DWORD f)
{
    return f == 0x31545844u || f == 0x32545844u || f == 0x33545844u ||
           f == 0x34545844u || f == 0x35545844u;
}

static void dump_tex_dds(texinfo_t *t)
{
    if (!t || !t->p || t->dumped) return;
    int dxt = fmt_is_dxt(t->fmt);
    int rgb = (t->fmt == 21 || t->fmt == 22);      /* A8R8G8B8 / X8R8G8B8 */
    if (!dxt && !rgb) return;
    if (dxt && (t->w < 256 || t->h < 256)) return;
    if (rgb && (t->w < 512 || t->h < 512)) return;
    if (InterlockedIncrement(&g_ndumps) > 200) return; /* keep cap even when stats disabled */
    t->dumped = 1;

    size_t sz = mip0_size(t->fmt, t->w, t->h);
    if (!sz || t->pool != 1) return;

    DWORD crc = texinfo_crc(t);      /* must happen before we hold the lock */

    void **vt = *(void***)t->p;
    if (!vt || IsBadReadPtr(vt, sizeof(void*) * 21)) return;
    typedef HRESULT (WINAPI *lr_fn)(void*,UINT,struct lockrect*,void*,DWORD);
    typedef HRESULT (WINAPI *ul_fn)(void*,UINT);
    struct lockrect lr = {0, NULL};
    if (FAILED(((lr_fn)vt[19])(t->p, 0, &lr, NULL, 0x10)) || !lr.bits) return;

    char f[32];
    fmt_name(t->fmt, f, sizeof(f));
    char name[96];
    snprintf(name, sizeof(name), "texdump_%08lx_%s_%ux%u.dds",
             (unsigned long)crc, f, t->w, t->h);
    char path[MAX_PATH];
    game_path(path, sizeof(path), name);

    FILE *fp = fopen(path, "wb");
    if (fp) {
        unsigned char h[128];
        memset(h, 0, sizeof(h));
        memcpy(h, "DDS ", 4);
        *(uint32_t*)(h + 4)  = 124;
        *(uint32_t*)(h + 8)  = 0x00081007;      /* caps|height|width|pf|linearsize */
        *(uint32_t*)(h + 12) = t->h;
        *(uint32_t*)(h + 16) = t->w;
        *(uint32_t*)(h + 20) = (uint32_t)sz;
        *(uint32_t*)(h + 28) = 1;               /* one mip level */
        *(uint32_t*)(h + 76) = 32;              /* pixelformat size */
        if (dxt) {
            *(uint32_t*)(h + 80) = 0x4;             /* DDPF_FOURCC */
            memcpy(h + 84, &t->fmt, 4);
        } else {
            *(uint32_t*)(h + 80)  = 0x41;           /* DDPF_RGB|ALPHAPIXELS */
            *(uint32_t*)(h + 84)  = 0;
            *(uint32_t*)(h + 88)  = 32;             /* 32bpp */
            *(uint32_t*)(h + 92)  = 0x00ff0000;     /* R */
            *(uint32_t*)(h + 96)  = 0x0000ff00;     /* G */
            *(uint32_t*)(h + 100) = 0x000000ff;     /* B */
            *(uint32_t*)(h + 104) = 0xff000000;     /* A */
        }
        *(uint32_t*)(h + 108) = 0x1000;         /* DDSCAPS_TEXTURE */
        fwrite(h, 1, sizeof(h), fp);
        DWORD rows = dxt ? (t->h + 3) / 4 : t->h;
        size_t rowbytes = sz / rows;
        for (DWORD r = 0; r < rows; r++)
            fwrite((const unsigned char*)lr.bits + (size_t)r * lr.pitch,
                   rowbytes, 1, fp);
        fclose(fp);
        plog("TEXDUMP %s %ux%u crc=0x%08lx bytes=%lu\n", name, t->w, t->h,
             (unsigned long)crc, (unsigned long)sz);
    }
    ((ul_fn)vt[20])(t->p, 0);
}

/* Register textures that actually get injected so they can be selected (F10)
 * and colour-coded (tag mode).  Restricted to large textures: the bike
 * body/wheel are 1024x1024, and keeping the list small keeps the colour legend
 * readable.  In mode 5 the matched diffuse may sit on any stage, not just 0. */
static void note_candidate(texinfo_t *t)
{
    if (!t || !t->have_desc) return;
    if (t->w < 512 || t->h < 512 || t->type != 3) return;
    for (int i = 0; i < g_ncand; i++)
        if (g_cand[i] == t) return;
    if (g_ncand < (int)(sizeof(g_cand)/sizeof(g_cand[0]))) {
        g_cand[g_ncand] = t;
        g_ncand++;
    }
}

static int cand_index(const texinfo_t *t)
{
    if (!t) return -1;
    for (int i = 0; i < g_ncand; i++)
        if (g_cand[i] == t) return i;
    return -1;
}

/* Distinct, easy-to-name colours so a screenshot-free report like
 * "the hull is green, the tyre is red" identifies the textures. */
static const DWORD g_cand_colour[] = {
    0xFFFF0000u, /* red     */
    0xFF00FF00u, /* green   */
    0xFF0000FFu, /* blue    */
    0xFFFFFF00u, /* yellow  */
    0xFF00FFFFu, /* cyan    */
    0xFFFF00FFu, /* magenta */
    0xFFFF8000u, /* orange  */
    0xFF8000FFu, /* purple  */
    0xFF80FF00u, /* lime    */
    0xFF008080u, /* teal    */
    0xFFFF80C0u, /* pink    */
    0xFFFFFFFFu, /* white   */
};
static const char *g_cand_colour_name[] = {
    "red", "green", "blue", "yellow", "cyan", "magenta",
    "orange", "purple", "lime", "teal", "pink", "white"
};
#define NCANDCOLOUR (int)(sizeof(g_cand_colour)/sizeof(g_cand_colour[0]))

/* render states that matter for "how was this material rendered"          */
static const DWORD g_rs_of_interest[] = {
    7, 15, 19, 20, 22, 27, 28, 29, 60, 137, 139, 141, 142, 143,
    145, 146, 147, 148, 168, 171, 206
};
#define NRSI (int)(sizeof(g_rs_of_interest)/sizeof(g_rs_of_interest[0]))

static const char *rs_name(DWORD s)
{
    switch (s) {
    case 7: return "ZENABLE";        case 15: return "ALPHATESTEN";
    case 19: return "SRCBLEND";      case 20: return "DESTBLEND";
    case 22: return "CULLMODE";      case 27: return "ALPHABLEND";
    case 28: return "FOGENABLE";     case 29: return "SPECULAREN";
    case 60: return "TEXTUREFACTOR"; case 137: return "LIGHTING";
    case 139: return "AMBIENT";      case 141: return "COLORVERTEX";
    case 142: return "LOCALVIEWER";  case 143: return "NORMALIZENORMALS";
    case 145: return "DIFFUSESRC";   case 146: return "SPECULARSRC";
    case 147: return "AMBIENTSRC";   case 148: return "EMISSIVESRC";
    case 168: return "COLORWRITE";   case 171: return "BLENDOP";
    case 206: return "SEPALPHABLEND";
    default: break;
    }
    return "?";
}

/* ---- incremental signature ------------------------------------------------
 * Recomputing a hash over the whole state block at every draw would cost a
 * kilobyte of hashing per draw. Instead every recorded change XORs its old and
 * new contribution out of / into a 64-bit accumulator, so a change costs O(1)
 * and the draw hook only compares one word.
 */
static uint64_t g_acc;

static inline uint64_t mix64(uint64_t x)
{
    x ^= x >> 33; x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33; x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return x;
}

static inline uint64_t eh(int cat, int idx, uint64_t value)
{
    return mix64(((uint64_t)cat << 40) ^ ((uint64_t)idx << 8) ^ mix64(value));
}

#define CAT_STS 1
#define CAT_TEX 2
#define CAT_RS  3
#define CAT_MISC 4

static void acc_change(int cat, int idx, uint64_t oldv, uint64_t newv)
{
    if (!g_trace) return;
    g_acc ^= eh(cat, idx, oldv);
    g_acc ^= eh(cat, idx, newv);
    InterlockedExchange(&g_dirty, 1);
}

static void acc_seed(void)            /* seed from the live table */
{
    g_acc = 0;
    for (int s = 0; s < NSTAGE; s++)
        for (int t = 0; t < NSTS; t++) g_acc ^= eh(CAT_STS, s * NSTS + t, g_st.sts[s][t]);
    for (int s = 0; s < NSTAGE; s++) g_acc ^= eh(CAT_TEX, s, (uintptr_t)g_st.tex[s]);
    for (int r = 0; r < NRS; r++)    g_acc ^= eh(CAT_RS, r, g_st.rs[r]);
    g_acc ^= eh(CAT_MISC, 0, g_st.fvf);
    g_acc ^= eh(CAT_MISC, 1, (uintptr_t)g_st.vs);
    g_acc ^= eh(CAT_MISC, 2, (uintptr_t)g_st.ps);
}

static DWORD compute_sig(void)
{
    return (DWORD)(g_acc ^ (g_acc >> 32));
}

/* ------------------------------------------------------------ the dump */

static char  g_buf[16384];

typedef struct { char *p; size_t left; } out_t;

static void out_fmt(out_t *o, const char *fmt, ...)
{
    if (o->left < 2) return;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(o->p, o->left, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n >= o->left) { o->p += o->left - 1; o->left = 1; return; }
    o->p += n; o->left -= (size_t)n;
}

static void argstr(DWORD v, char *out, size_t n)
{
    d3dta_name(v, out, n);
}

static void dump_state(int id, DWORD sig, LONG drawcount,
                       DWORD pt, INT v0, UINT primcount)
{
    out_t o = { g_buf, sizeof(g_buf) };
    out_fmt(&o, "\n===== MATERIAL SIGNATURE #%d  hash=%08lx  draws_so_far=%ld  t=%lu =====\n",
            id, (unsigned long)sig, drawcount, (unsigned long)GetTickCount());
    out_fmt(&o, "draw: type=%lu v0=%ld count=%u\n",
            (unsigned long)pt, (long)v0, primcount);

    out_fmt(&o, "tex :");
    for (int s = 0; s < NSTAGE; s++) {
        char d[64];
        texcat_lookup(g_st.tex[s], d, sizeof(d));
        out_fmt(&o, " s%d=%s", s, d);
    }
    out_fmt(&o, "\n");

    for (int s = 0; s < NSTAGE; s++) {
        DWORD *v = g_st.sts[s];
        const char *cop = d3dtop_name(v[1]);
        const char *aop = d3dtop_name(v[4]);
        char c1[48], c2[48], a1[48], a2[48], c0[48], a0[48];
        argstr(v[2], c1, sizeof(c1));
        argstr(v[3], c2, sizeof(c2));
        argstr(v[5], a1, sizeof(a1));
        argstr(v[6], a2, sizeof(a2));
        argstr(v[26], c0, sizeof(c0));
        argstr(v[27], a0, sizeof(a0));
        out_fmt(&o, "st%d : C=%s(%s,%s) A=%s(%s,%s)",
                s,
                cop ? cop : "?", c1, c2,
                aop ? aop : "?", a1, a2);
        if (v[26] || v[27] || v[28])
            out_fmt(&o, " ARG0(c=%s,a=%s) RES=%s", c0, a0,
                    (v[28] == 1) ? "CURRENT" : (v[28] == 5) ? "TEMP" : "?");
        out_fmt(&o, " TCI=0x%lx TTF=%lu CONST=%08lx\n",
                (unsigned long)v[11], (unsigned long)v[24], (unsigned long)v[32]);
    }

    out_fmt(&o, "rs  :");
    for (int i = 0; i < NRSI; i++) {
        DWORD s = g_rs_of_interest[i];
        out_fmt(&o, " %s=%lu", rs_name(s), (unsigned long)g_st.rs[s]);
    }
    out_fmt(&o, "\n");
    out_fmt(&o, "rsx : AMBIENT=0x%08lx TEXTUREFACTOR=0x%08lx FVF=0x%lx vs=%p ps=%p\n",
            (unsigned long)g_st.rs[139], (unsigned long)g_st.rs[60],
            (unsigned long)g_st.fvf, g_st.vs, g_st.ps);
    out_fmt(&o, "world: %+.4f %+.4f %+.4f %+.4f | %+.4f %+.4f %+.4f %+.4f | "
                "%+.4f %+.4f %+.4f %+.4f\n",
            g_st.world[0], g_st.world[1], g_st.world[2], g_st.world[3],
            g_st.world[4], g_st.world[5], g_st.world[6], g_st.world[7],
            g_st.world[8], g_st.world[9], g_st.world[10], g_st.world[11]);
    out_fmt(&o, "=====\n");

    bigdump(g_buf, (size_t)(o.p - g_buf));
}

/* counts per signature: how often does this material get drawn?           */
static void sig_count_bump(void)
{
    if (g_cur_id >= 0) STAT_INC(g_sig_counts[g_cur_id]);
}

/* ------------------------------------------------------- device functions */

static int find_dev(void *self)
{
    return g_dev0 && (self == g_dev0);
}

static int g_dumps = 0;
static int g_overflow_logged = 0;
static LONG g_stateswaps = 0;

static void note_pre_draw(void)
{
    if (g_trace) STAT_INC(g_draws);
    if (g_cur_id >= 0) sig_count_bump();
}

/* Called immediately before every draw.  The engine re-sets its state between
 * draws only when the material changes, but it does alternate between two
 * materials in places (UI blit / 3D pass), so a "signature changed" test alone
 * would dump the same handful of states thousands of times.  Dump once per
 * *distinct* signature; everything else is only counted. */
static int sig_intern(DWORD sig)
{
    unsigned h = (unsigned)((sig * 2654435761u) >> (32 - NSIGBITS));
    for (unsigned n = 0; n < NSIGTAB; n++, h = (h + 1) & (NSIGTAB - 1)) {
        if (!g_sigtab[h].used) {
            if (g_nsig >= NSIG) return -1;
            g_sigtab[h].used = 1;
            g_sigtab[h].sig  = sig;
            g_sigtab[h].id   = g_nsig;
            return g_nsig++;
        }
        if (g_sigtab[h].sig == sig) return g_sigtab[h].id;
    }
    return -1;
}

static void note_draw_begin(DWORD pt, INT v0, UINT primcount)
{
    if (!g_trace) return;              /* counting only - no state dumps */
    if (!InterlockedExchange(&g_dirty, 0)) return;
    STAT_INC(g_stateswaps);

    DWORD sig = compute_sig();
    if (sig == g_cur_sig && g_cur_id >= 0) return;

    int id = sig_intern(sig);
    if (id < 0) {
        if (!g_overflow_logged) {
            g_overflow_logged = 1;
            plog("WARNING: signature table full (%d) - further new signatures are only counted\n", NSIG);
        }
        g_cur_sig = sig;
        g_cur_id  = -1;
        return;
    }
    g_cur_sig = sig;
    g_cur_id  = id;

    if (g_sig_dumped[id]) return;
    g_sig_dumped[id] = 1;
    g_dumps++;
    dump_state(id, sig, g_draws, pt, v0, primcount);
}

/* ======================================================================
 * DOTPRODUCT3 injection prototype — object-space normal mapping
 *
 * On an opaque, textured draw whose stage 7 is DISABLE, we take over stage 6
 * (the engine's last stage) and add stage 7:
 *
 *   stage 6: COLOROP = DOTPRODUCT3
 *            COLORARG1 = TEXTURE  (our generated normal map, UV set 0)
 *            COLORARG2 = TFACTOR  (object-space light direction)
 *            RESULTARG = TEMP
 *   stage 7: COLOROP = MODULATE(CURRENT, TEMP), alpha passed through
 *
 * A flat normal map (128,128,255) with light +Z makes N.L == 1, so the result
 * is a multiply by white.  For materials whose stage 6 was already DISABLE
 * that is a pixel-identical no-op; for the dominant 7-stage material it drops
 * the engine's own stage-6 contribution (an L8 texture), which is the price of
 * borrowing the slot.  The bumpy map plus a tilted light makes the change
 * obvious.
 *
 * The engine re-sets material state on nearly every draw, so rather than
 * re-applying ~15 calls per draw we *substitute* its writes to stages 6/7 in
 * the hooks (g_st still records the engine's intent, so removal restores
 * exactly what the game wanted).
 *
 * F9 cycles off -> flat -> bump.  normalmap_test.txt sets the initial mode.
 * ====================================================================== */
#include <math.h>

#define D3DTSS_COLOROP_       1
#define D3DTSS_COLORARG1_     2
#define D3DTSS_COLORARG2_     3
#define D3DTSS_ALPHAOP_       4
#define D3DTSS_ALPHAARG1_     5
#define D3DTSS_ALPHAARG2_     6
#define D3DTSS_TEXCOORDINDEX_ 11
#define D3DTSS_MIPMAPLODBIAS_ 19
#define D3DTSS_MAXMIPLEVEL_   20
#define D3DTSS_MIPFILTER_     21
#define D3DTSS_TTRANSFLAGS_   24
#define D3DTSS_RESULTARG_     28
#define D3DTSS_CONSTANT_      32
#define D3DTOP_DISABLE_       1
#define D3DTOP_SELECTARG1_    2
#define D3DTOP_MODULATE_      4
#define D3DTOP_MODULATE2X_    5
#define D3DTOP_DOTPRODUCT3_   24
#define D3DTA_CURRENT_        1
#define D3DTA_TEXTURE_        2
#define D3DTA_TFACTOR_        3
#define D3DTA_TEMP_           5
#define D3DRS_ALPHABLEND_     27
#define D3DRS_TEXTUREFACTOR_  60

/* Light vectors as A8R8G8B8 texels (unsigned -> signed is 2x-1):
 *   flat: (0,0,1)          -> N.L == 1, so flat map == multiply by white
 *   tilt: (0.50,0.35,0.79) -> average 0.79, varies 0.1..1.0 with the bumps */
#define TFACTOR_FLAT 0xFF8080FFu
#define TFACTOR_TILT 0xFFBFACE4u

static int g_mode = 1;                 /* 0 off, 1 flat, 2 bump, 3 tag, 4 checker, 5 real */
static int g_chain = 2;   /* 2 = DOT3 -> TEMP, then MODULATE2X (default)
                           * 1 = DOT3 only (no stage 7 pass) - cheaper pixel
                           *     work, surface loses the diffuse texture
                           *     colour.  Diagnostic for pipeline cost. */
static HWND g_hwnd = NULL;
static void update_title(void);

static const char *mode_name(int m)
{
    switch (m) {
    case 0: return "OFF";
    case 1: return "FLAT";
    case 2: return "BUMP";
    case 3: return "TAG";
    case 4: return "CHECKER";
    case 5: return "REAL";
    default: return "?";
    }
}

static void *g_tex_flat = NULL, *g_tex_bump = NULL, *g_tex_check = NULL;

/* Normal maps are discovered automatically.  Each .nmap produced by
 * tools/prep_normalmap.py carries the CRC of the diffuse it was authored for
 * (header v2, see prep_normalmap.py), so no hash needs to be configured:
 *
 *   normal_dir = normalmaps          (scanned for *.nmap at startup)
 *   normal_file = a.nmap, b.nmap     (optional explicit list)
 *   normal_hash = 0x...,0x...        (optional, only needed for v1 files)
 *
 * One NMAP texture can match MANY diffuse CRCs (team-colour/WTP/rtx variants).
 * Extra CRCs are loaded from a sidecar '<name>.crcs' / '<name>.nmap.crcs' file
 * (hex values, whitespace/comma separated; lines may contain '0x...').  The
 * proxy registers each CRC as an alias to the same uploaded normal-map texture.
 *
 * In mode 5, each draw is matched against every bound stage; the map paired
 * with the matching diffuse CRC is used.  F8 forces one map (or auto). */
#define NMAXMAP 32
#define NMAXCRC 4096
static void *g_tex_real[NMAXMAP];      /* loaded from normal_dir / normal_file */
static char  g_normal_file[NMAXMAP][MAX_PATH];
static char  g_normal_dir[MAX_PATH] = "normalmaps";
static int   g_nmaps = 0;
static int   g_map_active = -1;        /* -1 = auto by hash, else forced index */
static void *g_tex_sel = NULL;         /* normal texture chosen for this draw */
static DWORD g_crc_val[NMAXCRC];       /* diffuse CRC -> map index (many-to-one) */
static int   g_crc_map[NMAXCRC];
static int   g_ncrc = 0;
static int   g_normal_flip_g = 0, g_normal_flip_v = 0;
static UINT  g_normal_w = 0, g_normal_h = 0;  /* optional descriptor filter */
static DWORD g_normal_fmt = 0;
static volatile LONG g_normal_loaded = 0;
static volatile LONG g_rej_hash = 0;
static int g_injected = 0;
static volatile LONG g_inject_draws = 0, g_mode_toggles = 0;
static volatile LONG g_applied = 0, g_removed = 0;
static volatile LONG g_rej_mode = 0, g_rej_tex = 0, g_rej_ab = 0, g_rej_s7 = 0;
static volatile LONG g_first_logged = 0;
static int   g_inj_map = -1;           /* map index currently bound at stage 6 */
static int   g_worldlight = 1;                 /* rotate light with world matrix */
static float g_light_world[3] = { 0.4f, -0.5f, 0.77f };
static float g_normal_ambient = 0.25f;         /* lifts dark side: L = normalize(L + ambient*Z) */
static float g_normal_gain = 1.0f;             /* 1.0 = neutral on flat normal; >1 brightens, <1 darkens (MODULATE2X) */
static int   g_normal_mips = 1;                /* generate mipmaps for uploaded normal maps */
/* Mip selection for the normal-map stage only.  D3D9 picks the level from the
 * screen-space footprint; these bias that choice so distant surfaces keep more
 * normal detail (the effect otherwise fades into the averaged normal). */
static float g_normal_lod_bias = 0.0f;         /* negative = sharper (more detail) */
static int   g_normal_maxmip  = -1;            /* -1 = leave as is, 0 = mip 0 only */
static int   g_allow_alpha = 0;                /* allow alpha-blended draws (off = faster/safer) */
static int   g_strict_fvf = 1;                 /* only inject XYZ|NORMAL|TEX draws */
static int   g_disable_hooks = 0;              /* normalmap_test.txt: disable_hooks=1 loads proxy only, no D3D hooks */
static int   g_minimal_hooks = 1;              /* draw-only hooks + Get* state on material change (fast path) */
static int   g_draw_hooks_only = 0;            /* alias/legacy: also draw-only + Get* state */
static DWORD g_normal_upload_fmt = 21;         /* D3DFMT_A8R8G8B8 default; or DXT1/DXT5/ATI2 */
static const char *g_normal_upload_fmt_name = "bgra8";
#define D3DFMT_DXT1_FOURCC 0x31545844u
#define D3DFMT_DXT5_FOURCC 0x35545844u
#define D3DFMT_ATI2_FOURCC 0x32495441u /* 'ATI2' (BC5) */
static DWORD g_tfactor = TFACTOR_FLAT;
static DWORD g_last_tf = 0xFFFFFFFFu;
static LONG  g_rej_fvf = 0;
static int   g_scan_stages = 4;                /* stages scanned for CRC matches (1..8) */

/* ---- material decision memo (per-draw fast path) ----------------------
 * The engine re-sends material state around every draw, so mode 5 used to
 * re-scan every bound stage (texinfo_get + CRC compare) on each cache miss.
 * The decision only depends on the bound stage textures plus a few states,
 * so memoise it: fingerprint those values once per draw and reuse a table
 * slot.  Cost per draw: one 64-bit hash + one cache line.  Flushed on any
 * hotkey (mode/map/selection) change. */
typedef struct {
    unsigned long long key;
    texinfo_t *tgt;
    int map, stage, want, valid;
} matmemo_t;
#define NMEMO 1024
static matmemo_t g_memo[NMEMO];
static void memo_flush(void) { memset(g_memo, 0, sizeof(g_memo)); }

static unsigned long long mat_key(void)
{
    unsigned long long h = 1469598103934665603ULL;
    for (int s = 0; s < NSTAGE; s++) {
        h ^= (unsigned long long)(uintptr_t)g_st.tex[s];
        h *= 1099511628211ULL;
    }
    h ^= (unsigned long long)g_st.fvf;                     h *= 1099511628211ULL;
    h ^= (unsigned long long)g_st.rs[D3DRS_ALPHABLEND_];   h *= 1099511628211ULL;
    h ^= (unsigned long long)g_st.sts[7][D3DTSS_COLOROP_]; h *= 1099511628211ULL;
    h ^= (unsigned long long)(g_mode * 4096 + g_map_active + 2); h *= 1099511628211ULL;
    h ^= (unsigned long long)(g_sel + 2);
    return h;
}


static void game_path(char *path, size_t n, const char *name)
{
    char exe[MAX_PATH];
    DWORD len = GetModuleFileNameA(NULL, exe, MAX_PATH);
    if (len && len < MAX_PATH) {
        char *s = strrchr(exe, '\\');
        if (s) { *s = '\0'; snprintf(path, n, "%s\\%s", exe, name); return; }
    }
    snprintf(path, n, "%s", name);
}

static void update_title(void)
{
    if (!g_hwnd) return;
    typedef BOOL (WINAPI *swt_fn)(HWND, LPCSTR);
    static swt_fn swt = NULL;
    static int tried = 0;
    if (!swt && !tried) {
        tried = 1;
        HMODULE u = GetModuleHandleA("user32.dll");
        if (!u) u = LoadLibraryA("user32.dll");
        if (u) swt = (swt_fn)GetProcAddress(u, "SetWindowTextA");
    }
    if (!swt) return;
    char buf[192];
    if (g_mode == 5) {
        if (g_map_active < 0)
            snprintf(buf, sizeof(buf), "DoW NormalMap " PROTO_VER " [F9] mode=5 REAL (auto, %d maps)  [F8 map F10 sel F11 dump]", g_nmaps);
        else
            snprintf(buf, sizeof(buf), "DoW NormalMap " PROTO_VER " [F9] mode=5 REAL map=%d/%d %s  [F8 map F10 sel F11 dump]",
                     g_map_active, g_nmaps, g_normal_file[g_map_active]);
    } else {
        snprintf(buf, sizeof(buf), "DoW NormalMap " PROTO_VER " [F9] mode=%d %s  [F8 map F10 sel F11 dump]", g_mode, mode_name(g_mode));
    }
    buf[sizeof(buf)-1] = '\0';
    if (g_fps_last > 0.0) {
        char buf2[224];
        snprintf(buf2, sizeof(buf2), "%s  %.0f fps", buf, g_fps_last);
        buf2[sizeof(buf2)-1] = '\0';
        swt(g_hwnd, buf2);
    } else {
        swt(g_hwnd, buf);
    }
}

static void add_crc_for_map(int map_idx, DWORD crc)
{
    if (!crc || map_idx < 0 || map_idx >= g_nmaps) return;
    for (int i = 0; i < g_ncrc; i++)
        if (g_crc_val[i] == crc) { g_crc_map[i] = map_idx; return; } /* last wins */
    if (g_ncrc >= NMAXCRC) {
        plog("INJECT WARNING: too many CRC aliases (max %d)\n", NMAXCRC);
        return;
    }
    g_crc_val[g_ncrc] = crc;
    g_crc_map[g_ncrc] = map_idx;
    g_ncrc++;
}

static void load_crc_sidecar_for_map(const char *nmap_path, int map_idx)
{
    /* Accept '<name>.crcs' and '<stem>.crcs' for a '.nmap' file. */
    char cand[2][MAX_PATH];
    int nc = 0;
    snprintf(cand[nc++], MAX_PATH, "%s.crcs", nmap_path);
    {
        size_t n = strlen(nmap_path);
        if (n > 5 && lstrcmpiA(nmap_path + n - 5, ".nmap") == 0)
            snprintf(cand[nc++], MAX_PATH, "%.*s.crcs", (int)(n - 5), nmap_path);
    }
    for (int c = 0; c < nc; c++) {
        FILE *f = fopen(cand[c], "r");
        if (!f) continue;
        char line[512];
        int added = 0;
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p) {
                while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n' || *p == ',' || *p == ';') p++;
                if (!*p || *p == '#') break;
                if ((p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) ||
                    ((p[0] >= '0' && p[0] <= '9') || (p[0] >= 'a' && p[0] <= 'f') || (p[0] >= 'A' && p[0] <= 'F'))) {
                    char *end = NULL;
                    unsigned long v = strtoul(p, &end, 16);
                    if (end && end != p) { add_crc_for_map(map_idx, (DWORD)v); added++; p = end; continue; }
                }
                p++;
            }
        }
        fclose(f);
        if (added) plog("INJECT crc sidecar '%s' -> %d CRC(s) for map %d\n", cand[c], added, map_idx);
        return;
    }
}

/* Register one .nmap.  Paths are kept as written so game_path() can resolve
 * them relative to W40K.exe. */
static void add_normal_entry(const char *file)
{
    for (int i = 0; i < g_nmaps; i++)
        if (!stricmp(g_normal_file[i], file)) return;
    if (g_nmaps >= NMAXMAP) {
        plog("INJECT too many normal maps (max %d), ignoring '%s'\n", NMAXMAP, file);
        return;
    }
    snprintf(g_normal_file[g_nmaps], sizeof(g_normal_file[0]), "%s", file);
    g_nmaps++;
}

/* Scan g_normal_dir (relative to the game folder) for *.nmap and append each
 * to the map list.  Every v2 file carries its own diffuse CRC, so no config
 * entry is needed to make it work. */
static void scan_normal_dir(void)
{
    if (!g_normal_dir[0]) return;
    char dir[MAX_PATH];
    game_path(dir, sizeof(dir), g_normal_dir);
    char pat[MAX_PATH];
    snprintf(pat, sizeof(pat), "%s\\*.nmap", dir);

    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        plog("INJECT normal_dir '%s' not found (looked for %s)\n", g_normal_dir, pat);
        return;
    }
    int before = g_nmaps, found = 0;
    do {
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
        found++;
        char rel[MAX_PATH];
        snprintf(rel, sizeof(rel), "%s\\%s", g_normal_dir, fd.cFileName);
        add_normal_entry(rel);
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    plog("INJECT normal_dir '%s': %d file(s) on disk, %d new map(s) (total %d)\n",
         g_normal_dir, found, g_nmaps - before, g_nmaps);
}

static void read_log_config_early(void)
{
    /* Read only the log= flag early so startup/banner logging can be suppressed. */
    char path[MAX_PATH];
    game_path(path, sizeof(path), "normalmap_test.txt");
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        int v;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || *p == '\0') continue;
        if (sscanf(p, "log = %d", &v) == 1 || sscanf(p, "log=%d", &v) == 1) {
            g_log_enabled = v ? 1 : 0;
        } else if (sscanf(p, "disable_hooks = %d", &v) == 1 || sscanf(p, "disable_hooks=%d", &v) == 1) {
            g_disable_hooks = v ? 1 : 0;
        } else if (sscanf(p, "minimal_hooks = %d", &v) == 1 || sscanf(p, "minimal_hooks=%d", &v) == 1) {
            g_minimal_hooks = v ? 1 : 0;
        } else if (sscanf(p, "draw_hooks_only = %d", &v) == 1 || sscanf(p, "draw_hooks_only=%d", &v) == 1) {
            g_draw_hooks_only = v ? 1 : 0;
        }
    }
    fclose(f);
}

static void read_config(void)
{
    char path[MAX_PATH];
    game_path(path, sizeof(path), "normalmap_test.txt");
    g_mode = 1;
    g_trace = 0;
    /* normal_hash entries are collected here and applied to the map list once
       every normal_file/normal_dir entry is known, so config order does not
       matter. */
    DWORD g_hash_cfg[NMAXMAP];
    int   g_nhashes = 0, i;
    FILE *f = fopen(path, "r");
    if (!f) {
        plog("INJECT config %s missing - using mode=1 trace=0\n", path);
        scan_normal_dir();
        return;
    }
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        int v;
        float fv = 0.0f;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\r' || *p == '\n' || *p == '\0') continue;
        if (sscanf(p, "mode = %d", &v) == 1 || sscanf(p, "mode=%d", &v) == 1)
            g_mode = (v < 0 || v > 5) ? 1 : v;
        else if (sscanf(p, "trace = %d", &v) == 1 || sscanf(p, "trace=%d", &v) == 1)
            g_trace = v ? 1 : 0;
        else if (sscanf(p, "worldlight = %d", &v) == 1 || sscanf(p, "worldlight=%d", &v) == 1)
            g_worldlight = v ? 1 : 0;
        else if (sscanf(p, "normal_flip_g = %d", &v) == 1 || sscanf(p, "normal_flip_g=%d", &v) == 1)
            g_normal_flip_g = v ? 1 : 0;
        else if (sscanf(p, "normal_flip_v = %d", &v) == 1 || sscanf(p, "normal_flip_v=%d", &v) == 1)
            g_normal_flip_v = v ? 1 : 0;
        else if (sscanf(p, "hashlog = %d", &v) == 1 || sscanf(p, "hashlog=%d", &v) == 1)
            g_hashlog = v ? 1 : 0;
        else if (sscanf(p, "log = %d", &v) == 1 || sscanf(p, "log=%d", &v) == 1)
            g_log_enabled = v ? 1 : 0;
        else if (sscanf(p, "normal_mips = %d", &v) == 1 || sscanf(p, "normal_mips=%d", &v) == 1)
            g_normal_mips = v ? 1 : 0;
        else if (sscanf(p, "normal_lod_bias = %f", &fv) == 1 || sscanf(p, "normal_lod_bias=%f", &fv) == 1)
            g_normal_lod_bias = (fv < -4.0f) ? -4.0f : (fv > 4.0f ? 4.0f : fv);
        else if (sscanf(p, "normal_maxmip = %d", &v) == 1 || sscanf(p, "normal_maxmip=%d", &v) == 1)
            g_normal_maxmip = (v < 0) ? -1 : (v > 12 ? 12 : v);
        else if (sscanf(p, "allow_alpha = %d", &v) == 1 || sscanf(p, "allow_alpha=%d", &v) == 1)
            g_allow_alpha = v ? 1 : 0;
        else if (sscanf(p, "strict_fvf = %d", &v) == 1 || sscanf(p, "strict_fvf=%d", &v) == 1)
            g_strict_fvf = v ? 1 : 0;
        else if (sscanf(p, "disable_hooks = %d", &v) == 1 || sscanf(p, "disable_hooks=%d", &v) == 1)
            g_disable_hooks = v ? 1 : 0;
        else if (sscanf(p, "minimal_hooks = %d", &v) == 1 || sscanf(p, "minimal_hooks=%d", &v) == 1)
            g_minimal_hooks = v ? 1 : 0;
        else if (sscanf(p, "draw_hooks_only = %d", &v) == 1 || sscanf(p, "draw_hooks_only=%d", &v) == 1)
            g_draw_hooks_only = v ? 1 : 0;
        else if (sscanf(p, "scan_stages = %d", &v) == 1 || sscanf(p, "scan_stages=%d", &v) == 1)
            g_scan_stages = (v < 1) ? 1 : (v > NSTAGE ? NSTAGE : v);
        else if (sscanf(p, "profile = %d", &v) == 1 || sscanf(p, "profile=%d", &v) == 1)
            g_profile = v ? 1 : 0;
        else if (sscanf(p, "chain = %d", &v) == 1 || sscanf(p, "chain=%d", &v) == 1)
            g_chain = (v == 1) ? 1 : 2;
        else if (!strncmp(p, "normal_format", 13)) {
            char *q = p + 13;
            while (*q == ' ' || *q == '\t' || *q == '=') q++;
            if (!strncasecmp(q, "bgra8", 5) || !strncasecmp(q, "a8r8g8b8", 8) || !strncasecmp(q, "uncompressed", 12)) {
                g_normal_upload_fmt = 21; g_normal_upload_fmt_name = "bgra8";
            } else if (!strncasecmp(q, "dxt1", 4) || !strncasecmp(q, "bc1", 3)) {
                g_normal_upload_fmt = D3DFMT_DXT1_FOURCC; g_normal_upload_fmt_name = "dxt1";
            } else if (!strncasecmp(q, "dxt5", 4) || !strncasecmp(q, "bc3", 3)) {
                g_normal_upload_fmt = D3DFMT_DXT5_FOURCC; g_normal_upload_fmt_name = "dxt5";
            } else if (!strncasecmp(q, "bc5", 3) || !strncasecmp(q, "ati2", 4) || !strncasecmp(q, "3dc", 3)) {
                /* Fixed-function DOT3 expects RGB signed normal; BC5/ATI2 is 2-channel and
                 * is not usable here without a pixel shader. Fall back to DXT5. */
                g_normal_upload_fmt = D3DFMT_DXT5_FOURCC; g_normal_upload_fmt_name = "dxt5(bc5-unsupported)";
            }
        }
        else if (sscanf(p, "normal_w = %u", &g_normal_w) == 1 || sscanf(p, "normal_w=%u", &g_normal_w) == 1) {}
        else if (sscanf(p, "normal_h = %u", &g_normal_h) == 1 || sscanf(p, "normal_h=%u", &g_normal_h) == 1) {}
        else if (!strncmp(p, "normal_hash", 11)) {
            char *q = strchr(p, '=');
            if (q) {
                char *tok = strtok(q + 1, ", \t\r\n");
                while (tok && g_nhashes < NMAXMAP) {
                    g_hash_cfg[g_nhashes++] = (DWORD)strtoul(tok, NULL, 0);
                    tok = strtok(NULL, ", \t\r\n");
                }
            }
        }
        else if (!strncmp(p, "normal_file", 11)) {
            char *q = strchr(p, '=');
            if (q) {
                char *tok = strtok(q + 1, ", \t\r\n");
                while (tok) {
                    add_normal_entry(tok);
                    tok = strtok(NULL, ", \t\r\n");
                }
            }
        }
        else if (!strncmp(p, "normal_dir", 10)) {
            char *q = strchr(p, '=');
            if (q) {
                q++;
                while (*q == ' ' || *q == '\t') q++;
                size_t n = strcspn(q, " \t\r\n");
                if (n && n < sizeof(g_normal_dir)) {
                    memcpy(g_normal_dir, q, n);
                    g_normal_dir[n] = '\0';
                } else if (n == 0) {
                    g_normal_dir[0] = '\0';          /* disable the scan */
                }
            }
        }
        else if (!strncmp(p, "normal_fmt", 10)) {
            char *q = strchr(p, '=');
            if (q) {
                q++;
                while (*q == ' ' || *q == '\t') q++;
                if (!strncmp(q, "DXT1", 4)) g_normal_fmt = 0x31545844u;
                else if (!strncmp(q, "DXT3", 4)) g_normal_fmt = 0x33545844u;
                else if (!strncmp(q, "DXT5", 4)) g_normal_fmt = 0x35545844u;
                else if (!strncmp(q, "A8R8G8B8", 8)) g_normal_fmt = 21;
                else g_normal_fmt = (DWORD)strtoul(q, NULL, 0);
            }
        }
        else if (!strncmp(p, "normal_ambient", 14)) {
            float a;
            if (sscanf(p + 14, " = %f", &a) == 1 || sscanf(p + 14, "=%f", &a) == 1) {
                if (a < 0.0f) a = 0.0f;
                if (a > 2.0f) a = 2.0f;
                g_normal_ambient = a;
            }
        }
        else if (!strncmp(p, "normal_gain", 11)) {
            float g;
            if (sscanf(p + 11, " = %f", &g) == 1 || sscanf(p + 11, "=%f", &g) == 1) {
                if (g < 0.0f) g = 0.0f;
                if (g > 4.0f) g = 4.0f;
                g_normal_gain = g;
            }
        }
        else if (!strncmp(p, "light", 5)) {
            float x, y, z;
            if (sscanf(p + 5, " = %f , %f , %f", &x, &y, &z) == 3 ||
                sscanf(p + 5, "=%f,%f,%f", &x, &y, &z) == 3) {
                g_light_world[0] = x; g_light_world[1] = y; g_light_world[2] = z;
            }
        }
    }
    fclose(f);

    /* v1 .nmap files have no CRC; their hash still comes from normal_hash,
       applied by position.  v2 files override it from their own header. */
    for (i = 0; i < g_nhashes && i < g_nmaps; i++)
        if (g_hash_cfg[i]) add_crc_for_map(i, g_hash_cfg[i]);

    scan_normal_dir();

    plog("INJECT config %s mode=%d trace=%d worldlight=%d light=(%.2f,%.2f,%.2f) ambient=%.2f gain=%.2f "
         "nmaps=%d ncrcs=%d filter=%ux%u fmt=0x%lx hashlog=%d log=%d mips=%d\n",
         path, g_mode, g_trace, g_worldlight,
         g_light_world[0], g_light_world[1], g_light_world[2], g_normal_ambient, g_normal_gain,
         g_nmaps, g_ncrc, g_normal_w, g_normal_h, (unsigned long)g_normal_fmt, g_hashlog, g_log_enabled, g_normal_mips, g_allow_alpha, g_strict_fvf);
    plog("INJECT perf knobs scan_stages=%d profile=%d chain=%d hookset=%s\n", g_scan_stages, g_profile,
         g_chain, g_draw_hooks_only ? "draw-only(experimental)" : g_minimal_hooks ? "minimal" : "all");
    if (g_normal_lod_bias != 0.0f || g_normal_maxmip >= 0)
        plog("INJECT normal-map mip selection: lod_bias=%.2f maxmip=%d (mips=%d)\n",
             g_normal_lod_bias, g_normal_maxmip, g_normal_mips);
    for (i = 0; i < g_nmaps; i++) {
        int ccount = 0; DWORD first = 0;
        for (int k = 0; k < g_ncrc; k++) if (g_crc_map[k] == i) { if (!ccount) first = g_crc_val[k]; ccount++; }
        plog("INJECT map[%d] file='%s' crcs=%d%s first=0x%08lx\n", i, g_normal_file[i],
             ccount, ccount ? "" : " (no CRC!)", (unsigned long)first);
    }
}

static const char *g_texkind[] = { "flat", "bump", "checker" };

static inline unsigned char clamp_u8f(float v) {
    if (v < 0.0f) v = 0.0f;
    if (v > 255.0f) v = 255.0f;
    return (unsigned char)(v + 0.5f);
}

static inline void rgb_to_565(const unsigned char *rgb, unsigned short *out) {
    *out = (unsigned short)(((rgb[0] >> 3) << 11) | ((rgb[1] >> 2) << 5) | (rgb[2] >> 3));
}
static inline void rgb565_to_rgb(unsigned short c, unsigned char *rgb) {
    rgb[0] = (unsigned char)(((c >> 11) & 0x1f) * 255 / 31);
    rgb[1] = (unsigned char)(((c >> 5) & 0x3f) * 255 / 63);
    rgb[2] = (unsigned char)((c & 0x1f) * 255 / 31);
}

static void encode_dxt1_block(const unsigned char *bgra, UINT w, UINT h, UINT bx, UINT by, unsigned char *out)
{
    unsigned char minc[3] = {255,255,255}, maxc[3] = {0,0,0};
    unsigned char cols[16][4];
    for (int py = 0; py < 4; py++) {
        for (int px = 0; px < 4; px++) {
            UINT sx = bx*4 + px; if (sx >= w) sx = w-1;
            UINT sy = by*4 + py; if (sy >= h) sy = h-1;
            const unsigned char *p = bgra + ((size_t)sy*w + sx)*4;
            /* BGRA -> RGB */
            unsigned char rgb[3] = {p[2], p[1], p[0]};
            unsigned char a = p[3];
            int idx = py*4+px;
            cols[idx][0]=rgb[0]; cols[idx][1]=rgb[1]; cols[idx][2]=rgb[2]; cols[idx][3]=a;
            for (int c=0;c<3;c++){ if(rgb[c]<minc[c]) minc[c]=rgb[c]; if(rgb[c]>maxc[c]) maxc[c]=rgb[c]; }
        }
    }
    /* inset endpoints slightly */
    unsigned char c0[3], c1[3];
    for (int c=0;c<3;c++) {
        c0[c] = maxc[c]; c1[c] = minc[c];
    }
    unsigned short e0, e1;
    rgb_to_565(c0, &e0); rgb_to_565(c1, &e1);
    if (e0 == e1) { /* solid color */
        unsigned short t=e0; e0=e1; e1=t; /* force 4-color mode not required; keep */
        if (e0 == e1) { if (e0 > 0) e0--; else e1++; }
    }
    if (e0 < e1) { unsigned short t=e0; e0=e1; e1=t; unsigned char tc[3]; memcpy(tc,c0,3); memcpy(c0,c1,3); memcpy(c1,tc,3); }
    rgb565_to_rgb(e0,c0); rgb565_to_rgb(e1,c1);
    unsigned char pal[4][3];
    for(int c=0;c<3;c++){ pal[0][c]=c0[c]; pal[1][c]=c1[c]; pal[2][c]=(unsigned char)((2*c0[c]+c1[c]+1)/3); pal[3][c]=(unsigned char)((c0[c]+2*c1[c]+1)/3); }
    out[0] = (unsigned char)(e0 & 0xff); out[1] = (unsigned char)(e0 >> 8);
    out[2] = (unsigned char)(e1 & 0xff); out[3] = (unsigned char)(e1 >> 8);
    unsigned int bits = 0;
    for (int i=0;i<16;i++) {
        int best=0, bestd=0x7fffffff;
        for (int pidx=0;pidx<4;pidx++) {
            int dr=(int)cols[i][0]-pal[pidx][0], dg=(int)cols[i][1]-pal[pidx][1], db=(int)cols[i][2]-pal[pidx][2];
            int d=dr*dr+dg*dg+db*db;
            if (d < bestd) { bestd=d; best=pidx; }
        }
        bits |= ((unsigned int)best & 3u) << (2*i);
    }
    out[4] = (unsigned char)(bits & 0xff);
    out[5] = (unsigned char)((bits >> 8) & 0xff);
    out[6] = (unsigned char)((bits >> 16) & 0xff);
    out[7] = (unsigned char)((bits >> 24) & 0xff);
}

static void encode_dxt5_block(const unsigned char *bgra, UINT w, UINT h, UINT bx, UINT by, unsigned char *out)
{
    /* Alpha block */
    unsigned char alpha[16];
    unsigned char amin=255, amax=0;
    for (int py=0; py<4; py++) for (int px=0; px<4; px++) {
        UINT sx = bx*4 + px; if (sx >= w) sx = w-1;
        UINT sy = by*4 + py; if (sy >= h) sy = h-1;
        unsigned char a = bgra[((size_t)sy*w + sx)*4 + 3];
        alpha[py*4+px]=a; if(a<amin) amin=a; if(a>amax) amax=a;
    }
    out[0]=amax; out[1]=amin;
    unsigned long long abits = 0;
    for (int i=0;i<16;i++) {
        unsigned char a = alpha[i];
        int idx;
        if (amax == amin) idx = 0;
        else {
            /* 8-alpha interpolation */
            int best=0; int bestd=1000000;
            unsigned char pal[8];
            pal[0]=amax; pal[1]=amin;
            for(int k=1;k<=6;k++) pal[1+k] = (unsigned char)(((7-k)*amax + k*amin + 3)/7);
            for(int k=0;k<8;k++){ int d=abs((int)a-(int)pal[k]); if(d<bestd){bestd=d; best=k;} }
            idx = best;
        }
        abits |= ((unsigned long long)idx & 7ull) << (3*i);
    }
    for (int i=0;i<6;i++) out[2+i] = (unsigned char)((abits >> (8*i)) & 0xff);
    /* Color block */
    encode_dxt1_block(bgra, w, h, bx, by, out + 8);
}

static int compress_bgra_to_blocks(const unsigned char *bgra, UINT w, UINT h, DWORD fmt,
                                   unsigned char **out_data, size_t *out_size, UINT *out_pitch)
{
    UINT bw = (w + 3) / 4;
    UINT bh = (h + 3) / 4;
    size_t bpb = (fmt == D3DFMT_DXT1_FOURCC) ? 8 : 16;
    size_t size = (size_t)bw * bh * bpb;
    unsigned char *out = (unsigned char*)malloc(size);
    if (!out) return 0;
    for (UINT by=0; by<bh; by++) {
        for (UINT bx=0; bx<bw; bx++) {
            unsigned char *dst = out + ((size_t)by*bw + bx) * bpb;
            if (fmt == D3DFMT_DXT1_FOURCC) encode_dxt1_block(bgra,w,h,bx,by,dst);
            else encode_dxt5_block(bgra,w,h,bx,by,dst);
        }
    }
    *out_data = out;
    *out_size = size;
    *out_pitch = bw * (UINT)bpb;
    return 1;
}

static void *make_normal_tex(void *dev, int kind)
{
    typedef HRESULT (WINAPI *ct_fn)(void*,UINT,UINT,UINT,DWORD,DWORD,DWORD,void**,void*);
    typedef HRESULT (WINAPI *lr_fn)(void*,UINT,struct lockrect*,void*,DWORD);
    typedef HRESULT (WINAPI *ul_fn)(void*,UINT);
    typedef ULONG (WINAPI *rel_fn)(void*);

    /* D3DPOOL_DEFAULT textures are not lockable in Wine (D3DERR_INVALIDCALL).
       Try MANAGED first, then SYSTEMMEM, then DEFAULT. */
    static const DWORD pools[] = { 1, 2, 0 };
    void *tex = NULL;

    for (unsigned p = 0; p < sizeof(pools)/sizeof(pools[0]) && !tex; p++) {
        HRESULT hr = ((ct_fn)g_orig[23])(dev, 64, 64, 1, 0, 21 /* A8R8G8B8 */,
                                         pools[p], &tex, NULL);
        plog("INJECT CreateTexture(%s,pool=%lu)=%p hr=0x%lx\n",
             g_texkind[kind], (unsigned long)pools[p], tex, (unsigned long)hr);
        if (FAILED(hr) || !tex) { tex = NULL; continue; }

        void **vt = *(void***)tex;
        struct lockrect lr = {0, NULL};
        hr = ((lr_fn)vt[19])(tex, 0, &lr, NULL, 0);
        if (FAILED(hr) || !lr.bits) {
            plog("INJECT   LockRect failed hr=0x%lx - retrying another pool\n", (unsigned long)hr);
            ((rel_fn)vt[2])(tex);
            tex = NULL;
            continue;
        }
        for (int y = 0; y < 64; y++) {
            DWORD *row = (DWORD*)((unsigned char*)lr.bits + (size_t)y * lr.pitch);
            for (int x = 0; x < 64; x++) {
                float nx = 0.0f, ny = 0.0f, nz = 1.0f;
                if (kind == 1) {                     /* sinusoidal bump */
                    double a = 6.283185307179586 * (x % 8) / 8.0;
                    double b = 6.283185307179586 * (y % 8) / 8.0;
                    nx = (float)(-1.00 * cos(a) * sin(b));
                    ny = (float)(-1.00 * sin(a) * cos(b));
                    float len = sqrtf(nx*nx + ny*ny + 1.0f);
                    nx /= len; ny /= len; nz = 1.0f / len;
                } else if (kind == 2) {              /* 4x4 checkerboard */
                    int cell = ((x / 16) + (y / 16)) & 1;
                    nx = cell ? -0.6f : 0.6f;
                    ny = cell ? -0.4f : 0.4f;
                    nz = 0.69f;
                    float len = sqrtf(nx*nx + ny*ny + nz*nz);
                    nx /= len; ny /= len; nz /= len;
                }
                DWORD r = (DWORD)(unsigned char)(128.0f + 127.0f * nx);
                DWORD g = (DWORD)(unsigned char)(128.0f + 127.0f * ny);
                DWORD bl = (DWORD)(unsigned char)(128.0f + 127.0f * nz);
                row[x] = 0xFF000000u | (r << 16) | (g << 8) | bl;
            }
        }
        ((ul_fn)vt[20])(tex, 0);
        plog("INJECT %s texture filled (pool=%lu pitch=%ld)\n",
             g_texkind[kind], (unsigned long)pools[p], (long)lr.pitch);
        return tex;
    }
    plog("INJECT WARNING: could not create a lockable normal map\n");
    return NULL;
}

/* Load the raw .nmap produced by tools/prep_normalmap.py and upload it as a
 * D3DFMT_A8R8G8B8 texture.  No DDS conversion is needed: the proxy reads the
 * file itself, independently of the engine's asset pipeline. */
static void *load_real_normal_tex(void *dev, const char *file, DWORD *out_crc)
{
    if (out_crc) *out_crc = 0;
    if (!file || !file[0]) return NULL;
    char path[MAX_PATH];
    game_path(path, sizeof(path), file);

    FILE *f = fopen(path, "rb");
    if (!f) { plog("INJECT normal_file %s missing\n", path); return NULL; }

    /* v1: 24-byte header.  v2: + uint32 diffuse CRC + uint32 reserved. */
    unsigned char hdr[32];
    if (fread(hdr, 1, 8, f) != 8 || memcmp(hdr, "NMAP", 4) != 0) {
        plog("INJECT %s: not an NMAP file\n", path);
        fclose(f);
        return NULL;
    }
    uint32_t ver, w, h, fmt, flags, crc = 0;
    memcpy(&ver, hdr + 4, 4);
    if (ver != 1 && ver != 2) {
        plog("INJECT %s: unsupported NMAP version %lu\n", path, (unsigned long)ver);
        fclose(f);
        return NULL;
    }
    size_t hdrsz = (ver >= 2) ? 32 : 24;
    if (fread(hdr + 8, 1, hdrsz - 8, f) != hdrsz - 8) {
        plog("INJECT %s: short NMAP header\n", path);
        fclose(f);
        return NULL;
    }
    memcpy(&w,     hdr + 8, 4);
    memcpy(&h,     hdr + 12, 4);
    memcpy(&fmt,   hdr + 16, 4);
    memcpy(&flags, hdr + 20, 4);
    if (ver >= 2) memcpy(&crc, hdr + 24, 4);
    if (fmt != 1 || !w || !h || w > 8192 || h > 8192) {
        plog("INJECT %s: bad NMAP header ver=%lu fmt=%lu %lux%lu\n", path,
             (unsigned long)ver, (unsigned long)fmt,
             (unsigned long)w, (unsigned long)h);
        fclose(f);
        return NULL;
    }

    size_t need = (size_t)w * h * 4;
    unsigned char *data = (unsigned char*)malloc(need);
    if (!data) { plog("INJECT %s: out of memory for %lu bytes\n", path, (unsigned long)need); fclose(f); return NULL; }
    if (fread(data, 1, need, f) != need) {
        plog("INJECT %s: short read (expected %lu bytes)\n", path, (unsigned long)need);
        free(data);
        fclose(f);
        return NULL;
    }
    fclose(f);

    typedef HRESULT (WINAPI *ct_fn)(void*,UINT,UINT,UINT,DWORD,DWORD,DWORD,void**,void*);
    typedef HRESULT (WINAPI *lr_fn)(void*,UINT,struct lockrect*,void*,DWORD);
    typedef HRESULT (WINAPI *ul_fn)(void*,UINT);
    typedef ULONG (WINAPI *rel_fn)(void*);

    static const DWORD pools[] = { 1, 2, 0 };
    void *tex = NULL;
    for (unsigned p = 0; p < sizeof(pools)/sizeof(pools[0]) && !tex; p++) {
        UINT levels = g_normal_mips ? 0 : 1; /* 0 = full mip chain */
        DWORD upload_fmt = g_normal_upload_fmt;
        /* BC5/ATI2 is not usable with fixed-function DOT3; keep it selectable but safe. */
        if (upload_fmt == D3DFMT_ATI2_FOURCC) upload_fmt = D3DFMT_DXT5_FOURCC;
        HRESULT hr = ((ct_fn)g_orig[23])(dev, w, h, levels, 0, upload_fmt,
                                         pools[p], &tex, NULL);
        if (FAILED(hr) || !tex) {
            /* Fallback to uncompressed if compressed format unsupported. */
            if (upload_fmt != 21) {
                upload_fmt = 21;
                hr = ((ct_fn)g_orig[23])(dev, w, h, levels, 0, upload_fmt, pools[p], &tex, NULL);
            }
        }
        if (FAILED(hr) || !tex) { tex = NULL; continue; }
        void **vt = *(void***)tex;

        /* Determine actual level count. */
        typedef DWORD (WINAPI *glc_fn)(void*);
        DWORD level_count = 1;
        if (levels == 0) {
            /* IDirect3DTexture9::GetLevelCount is vt[13] on D3D9. */
            level_count = ((glc_fn)vt[13])(tex);
            if (level_count < 1) level_count = 1;
        }

        /* Build mip 0 in a temporary buffer (apply flips once). */
        unsigned char *mip = (unsigned char*)malloc((size_t)w * h * 4);
        if (!mip) { ((rel_fn)vt[2])(tex); tex = NULL; continue; }
        for (UINT y = 0; y < h; y++) {
            const unsigned char *src = data + (size_t)(g_normal_flip_v ? (h - 1 - y) : y) * w * 4;
            unsigned char *dst = mip + (size_t)y * w * 4;
            if (g_normal_flip_g) {
                for (UINT x = 0; x < w; x++) {
                    dst[x*4+0] = src[x*4+0];
                    dst[x*4+1] = (unsigned char)(255 - src[x*4+1]);
                    dst[x*4+2] = src[x*4+2];
                    dst[x*4+3] = src[x*4+3];
                }
            } else {
                memcpy(dst, src, (size_t)w * 4);
            }
        }

        UINT mw = w, mh = h;
        unsigned char *cur = mip;
        unsigned char *next = NULL;
        int ok = 1;
        for (DWORD lev = 0; lev < level_count; lev++) {
            struct lockrect lr = {0, NULL};
            hr = ((lr_fn)vt[19])(tex, lev, &lr, NULL, 0);
            if (FAILED(hr) || !lr.bits) {
                plog("INJECT real normal map LockRect failed hr=0x%lx pool=%lu level=%lu\n",
                     (unsigned long)hr, (unsigned long)pools[p], (unsigned long)lev);
                ok = 0; break;
            }
            if (upload_fmt == 21) {
                for (UINT y = 0; y < mh; y++)
                    memcpy((unsigned char*)lr.bits + (size_t)y * lr.pitch, cur + (size_t)y * mw * 4, (size_t)mw * 4);
            } else {
                unsigned char *blocks = NULL; size_t bsz = 0; UINT bpitch = 0;
                if (!compress_bgra_to_blocks(cur, mw, mh, upload_fmt, &blocks, &bsz, &bpitch)) { ok = 0; ((ul_fn)vt[20])(tex, lev); break; }
                UINT bh = (mh + 3) / 4;
                if ((UINT)lr.pitch < bpitch) { free(blocks); ok = 0; ((ul_fn)vt[20])(tex, lev); break; }
                for (UINT row = 0; row < bh; row++)
                    memcpy((unsigned char*)lr.bits + (size_t)row * lr.pitch, blocks + (size_t)row * bpitch, bpitch);
                free(blocks);
            }
            ((ul_fn)vt[20])(tex, lev);

            if (lev + 1 >= level_count) break;
            UINT nw = mw > 1 ? mw / 2 : 1;
            UINT nh = mh > 1 ? mh / 2 : 1;
            next = (unsigned char*)malloc((size_t)nw * nh * 4);
            if (!next) { ok = 0; break; }
            /* Box-filter downsample; renormalize XYZ, average alpha. */
            for (UINT y = 0; y < nh; y++) {
                for (UINT x = 0; x < nw; x++) {
                    int sx = (int)(x * 2), sy = (int)(y * 2);
                    float ax=0, ay=0, az=0, aa=0; int cnt=0;
                    for (int oy=0; oy<2; oy++) for (int ox=0; ox<2; ox++) {
                        int px = sx+ox; if (px >= (int)mw) px = (int)mw-1;
                        int py = sy+oy; if (py >= (int)mh) py = (int)mh-1;
                        const unsigned char *smp = cur + ((size_t)py*mw + px)*4;
                        /* BGRA in memory: B=Z, G=Y, R=X, A */
                        ax += ((float)smp[2] / 255.0f) * 2.0f - 1.0f;
                        ay += ((float)smp[1] / 255.0f) * 2.0f - 1.0f;
                        az += ((float)smp[0] / 255.0f) * 2.0f - 1.0f;
                        aa += (float)smp[3];
                        cnt++;
                    }
                    if (cnt) { ax/=cnt; ay/=cnt; az/=cnt; aa/=cnt; }
                    float len = sqrtf(ax*ax+ay*ay+az*az);
                    if (len < 1e-6f) { ax=0; ay=0; az=1; len=1; }
                    ax/=len; ay/=len; az/=len;
                    unsigned char *d = next + ((size_t)y*nw + x)*4;
                    {
                        float rx = (ax*0.5f+0.5f)*255.0f;
                        float ry = (ay*0.5f+0.5f)*255.0f;
                        float rz = (az*0.5f+0.5f)*255.0f;
                        if (rx < 0.0f) rx = 0.0f;
                        if (rx > 255.0f) rx = 255.0f;
                        if (ry < 0.0f) ry = 0.0f;
                        if (ry > 255.0f) ry = 255.0f;
                        if (rz < 0.0f) rz = 0.0f;
                        if (rz > 255.0f) rz = 255.0f;
                        if (aa < 0.0f) aa = 0.0f;
                        if (aa > 255.0f) aa = 255.0f;
                        d[2] = (unsigned char)(rx + 0.5f);
                        d[1] = (unsigned char)(ry + 0.5f);
                        d[0] = (unsigned char)(rz + 0.5f);
                        d[3] = (unsigned char)(aa + 0.5f);
                    }
                }
            }
            if (cur != mip) free(cur);
            cur = next; next = NULL;
            mw = nw; mh = nh;
        }
        if (cur && cur != mip) free(cur);
        if (cur == mip) { /* only mip0 was used */ }
        free(mip);

        if (!ok) {
            ((rel_fn)vt[2])(tex);
            tex = NULL;
            continue;
        }

        plog("INJECT real normal map '%s' %lux%lu loaded as %p (pool=%lu levels=%lu fmt=%s "
             "flip_v=%d flip_g=%d crc=0x%08lx)\n", path, (unsigned long)w, (unsigned long)h,
             tex, (unsigned long)pools[p], (unsigned long)level_count, g_normal_upload_fmt_name,
             g_normal_flip_v, g_normal_flip_g, (unsigned long)crc);
        if (out_crc) *out_crc = crc;
        free(data);
        return tex;
    }

    plog("INJECT WARNING: could not upload real normal map %s\n", path);
    free(data);
    return NULL;
}

static void *current_normal(void)
{
    if (g_mode == 2) return g_tex_bump;
    if (g_mode == 4) return g_tex_check;
    if (g_mode == 5) {
        if (g_tex_sel) return g_tex_sel;
        return g_nmaps ? g_tex_real[0] : NULL;
    }
    return g_tex_flat;
}

static void raw_sts(DWORD stage, DWORD type, DWORD value)
{
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD,DWORD);
    if (g_dev0) ((f)g_orig[67])(g_dev0, stage, type, value);
}

static void raw_settex(DWORD stage, void *tex)
{
    typedef HRESULT (WINAPI *f)(void*,DWORD,void*);
    if (g_dev0) ((f)g_orig[65])(g_dev0, stage, tex);
}

static void raw_setrs(DWORD state, DWORD value)
{
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD);
    if (g_dev0) ((f)g_orig[57])(g_dev0, state, value);
}

static void remove_injection(void)
{
    static const DWORD tys[] = { 1, 2, 3, 4, 5, 6, 11, 24, 26, 27, 28, 32 };
    unsigned long long _prem = prof_begin();
    for (int s = 6; s <= 7; s++) {
        for (unsigned i = 0; i < sizeof(tys)/sizeof(tys[0]); i++)
            raw_sts((DWORD)s, tys[i], g_st.sts[s][tys[i]]);
        raw_settex((DWORD)s, g_st.tex[s]);
    }
    raw_setrs(D3DRS_TEXTUREFACTOR_, g_st.rs[D3DRS_TEXTUREFACTOR_]);
    g_injected = 0;
    g_inj_map = -1;
    prof_end(PROF_REMOVE, _prem);
}

static void install_heavy_hooks(void)
{
    if (!g_hook_vt || g_heavy_hooks_installed || g_disable_hooks) return;
    DWORD op;
    if (VirtualProtect(g_hook_vt, sizeof(void*) * 119, PAGE_READWRITE, &op)) {
        for (int i = 0; i < g_hook_n; i++) {
            if (g_hook_slots[i] == 17) continue; /* Present already installed */
            g_hook_vt[g_hook_slots[i]] = g_hook_fns[i];
        }
        VirtualProtect(g_hook_vt, sizeof(void*) * 119, op, &op);
        FlushInstructionCache(GetCurrentProcess(), g_hook_vt, sizeof(void*) * 119);
        g_heavy_hooks_installed = 1;
        plog("  heavy D3D hooks installed\n");
    }
}

static void remove_heavy_hooks(void)
{
    if (!g_hook_vt || !g_heavy_hooks_installed) return;
    if (g_injected) { remove_injection(); }
    DWORD op;
    if (VirtualProtect(g_hook_vt, sizeof(void*) * 119, PAGE_READWRITE, &op)) {
        for (int i = 0; i < g_hook_n; i++) {
            if (g_hook_slots[i] == 17) continue; /* keep Present */
            g_hook_vt[g_hook_slots[i]] = g_orig[g_hook_slots[i]];
        }
        VirtualProtect(g_hook_vt, sizeof(void*) * 119, op, &op);
        FlushInstructionCache(GetCurrentProcess(), g_hook_vt, sizeof(void*) * 119);
        g_heavy_hooks_installed = 0;
        plog("  heavy D3D hooks removed (mode=0)\n");
    }
}

/* Value the engine *should* have written, given that we currently own stages
 * 6 and 7.  Everything else is passed through untouched. */

static DWORD inj_sts_value(DWORD stage, DWORD type, DWORD orig)
{
    if (stage == 7 && g_chain == 1) {
        /* Single-stage chain: leave stage 7 doing nothing. */
        if (type == D3DTSS_COLOROP_ || type == D3DTSS_ALPHAOP_) return D3DTOP_DISABLE_;
        return orig;
    }
    if (stage == 6) {
        switch (type) {
        case D3DTSS_COLOROP_:       return g_mode == 3 ? D3DTOP_SELECTARG1_ : D3DTOP_DOTPRODUCT3_;
        case D3DTSS_COLORARG1_:     return g_mode == 3 ? D3DTA_TFACTOR_ : D3DTA_TEXTURE_; /* tag: solid colour */
        case D3DTSS_COLORARG2_:     return D3DTA_TFACTOR_;
        case D3DTSS_ALPHAOP_:       return D3DTOP_DISABLE_;
        case D3DTSS_ALPHAARG1_:     return D3DTA_CURRENT_;
        case D3DTSS_ALPHAARG2_:     return D3DTA_CURRENT_;
        case D3DTSS_TEXCOORDINDEX_: return 0;              /* vertex UV set 0 */
        case D3DTSS_MIPMAPLODBIAS_: {                      /* negative = sharper */
            union { float f; DWORD d; } u;
            u.f = g_normal_lod_bias;
            return u.d;
        }
        case D3DTSS_MAXMIPLEVEL_:   return (g_normal_maxmip >= 0) ? (DWORD)g_normal_maxmip : orig;
        case D3DTSS_TTRANSFLAGS_:   return 0;              /* no projection    */
        case D3DTSS_RESULTARG_:     return D3DTA_TEMP_;
        case D3DTSS_CONSTANT_:      return 0xFFFFFFFFu;
        default:                    return orig;
        }
    }
    if (stage == 7) {
        switch (type) {
        case D3DTSS_COLOROP_:       return D3DTOP_MODULATE2X_; /* allows brighten+darken around neutral */
        case D3DTSS_COLORARG1_:     return D3DTA_CURRENT_;
        case D3DTSS_COLORARG2_:     return D3DTA_TEMP_;
        case D3DTSS_ALPHAOP_:       return D3DTOP_SELECTARG1_;
        case D3DTSS_ALPHAARG1_:     return D3DTA_CURRENT_;
        case D3DTSS_ALPHAARG2_:     return D3DTA_CURRENT_;
        case D3DTSS_TEXCOORDINDEX_: return 0;
        case D3DTSS_TTRANSFLAGS_:   return 0;
        case D3DTSS_RESULTARG_:     return D3DTA_CURRENT_;
        case D3DTSS_CONSTANT_:      return 0xFFFFFFFFu;
        default:                    return orig;
        }
    }
    return orig;
}

/* The normal map is in object space, so the light must be too.  With D3D's
 * row-vector convention (n_world = n_obj * M3x3), dot(n_obj * M, L_world)
 * == dot(n_obj, M * L_world): transform the light by the upper-left 3x3 of the
 * current world matrix, then re-encode it as an 8-bit TFACTOR texel. */
static DWORD compute_tfactor(void)
{
    float l[3];
    if (g_mode == 3) {
        /* Tag mode: colour each candidate texture differently so its mesh
           identifies itself.  A single F10 selection overrides this. */
        int idx = g_sel >= 0 ? g_sel : cand_index(g_stage0);
        if (idx >= 0) return g_cand_colour[idx % NCANDCOLOUR];
        return TFACTOR_FLAT;           /* non-candidate geometry stays normal */
    }
    if (g_mode == 1 || g_mode == 0)
        return TFACTOR_FLAT;

    if (!g_worldlight) {
        /* Use configured light direction directly (object/static space). */
        l[0] = g_light_world[0]; l[1] = g_light_world[1]; l[2] = g_light_world[2];
    } else {
        const float *m = g_st.world;
        for (int i = 0; i < 3; i++)
            l[i] = m[i*4+0]*g_light_world[0] + m[i*4+1]*g_light_world[1]
                 + m[i*4+2]*g_light_world[2];
    }
    /* Ambient lift: bias the light toward the surface normal (+Z in object
     * space) so DOT3 never goes fully dark on back-facing slopes.  0 = harsh
     * (original), higher = softer/brighter. */
    l[2] += g_normal_ambient;
    float len = sqrtf(l[0]*l[0] + l[1]*l[1] + l[2]*l[2]);
    if (len < 1e-4f) {
        l[0] = g_light_world[0]; l[1] = g_light_world[1]; l[2] = g_light_world[2] + g_normal_ambient;
        len = sqrtf(l[0]*l[0] + l[1]*l[1] + l[2]*l[2]);
    }
    if (len < 1e-4f) { l[0]=0.0f; l[1]=0.0f; l[2]=1.0f; len=1.0f; }
    DWORD c[3];
    for (int i = 0; i < 3; i++) {
        /* Scale the light vector: MODULATE2X does 2*diffuse*dot(N,L), so a
         * flat normal (0,0,1) is neutral when dot == 0.5.  gain=1.0 -> neutral,
         * >1.0 brightens lit slopes, <1.0 darkens.  Clamped to representable. */
        float v = (l[i] / len) * (0.5f * g_normal_gain);
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        float biased = 127.5f * (v + 1.0f);
        int b = (int)(biased + 0.5f);
        c[i] = (DWORD)(b < 0 ? 0 : b > 255 ? 255 : b);
    }
    return 0xFF000000u | (c[0] << 16) | (c[1] << 8) | c[2];
}

static DWORD tfactor_now(void)
{
    return g_tfactor;
}

/* O(1) material cache: skip the stage-texture hash re-scan when the bound
 * stage set + FVF are unchanged for the same mode (mode 5 only).  Consecutive
 * draws of the same material reuse the previous pick_target() result. */
static int    g_pick_map    = -2;   /* cached map index */
static int    g_pick_mode   = -2;   /* mode the cache belongs to */
static DWORD g_pick_fvf    = 0;
static void *g_pick_tex[8];         /* bound stage textures at cache time */
static void *g_pick_tgt    = NULL; /* cached target texinfo */
static int    g_pick_stage = -1;    /* cached target stage */
static int    g_pick_sel    = -1;   /* F10 selection generation the cache was taken under */
static int    g_pick_map_active = -999;
static int    g_pick_ncrc   = -1;

static int pick_cache_valid(void)
{
    if (g_mode != 5) return 0;
    if (g_pick_mode != 5) return 0;
    if (g_pick_fvf != g_st.fvf) return 0;
    for (int s = 0; s < 8; s++)
        if (g_st.tex[s] != g_pick_tex[s]) return 0;
    if (g_pick_sel != g_sel) return 0;                 /* F10 override invalidates */
    if (g_pick_map_active != g_map_active) return 0;   /* F8 forced map invalidates */
    if (g_pick_ncrc != g_ncrc) return 0;
    return 1;
}

static void pick_cache_store(int m, void *t, int st)
{
    g_pick_map = m; g_pick_mode = 5; g_pick_stage = st; g_pick_tgt = t;
    g_pick_fvf = g_st.fvf;
    g_pick_sel = g_sel;
    g_pick_map_active = g_map_active;
    g_pick_ncrc = g_ncrc;
    for (int s = 0; s < 8; s++) g_pick_tex[s] = g_st.tex[s];
}

/* Look through every bound stage for one of the configured diffuse CRCs.
 * Returns the map index to use, or -1.  In auto mode a draw that binds both
 * the body and the wheel (stages 3/4/5) selects the lowest matching stage,
 * which is the base diffuse and uses UV set 0.  F8 forces a single map. */
static int pick_target(void)
{
    g_target_tex = NULL;
    g_target_stage = -1;
    if (g_mode != 5 || g_nmaps == 0) return -1;

    int lo = 0, hi = g_nmaps;
    if (g_map_active >= 0) { lo = g_map_active; hi = g_map_active + 1; }

    /* F10 candidate override (legacy): use the selected texture wherever bound. */
    if (g_sel >= 0 && g_cand[g_sel]) {
        for (int s = 0; s < NSTAGE; s++) {
            if (g_st.tex[s] && texinfo_get(g_st.tex[s]) == g_cand[g_sel]) {
                g_target_tex = g_cand[g_sel];
                g_target_stage = s;
                return lo;
            }
        }
        return -1;
    }

    if (pick_cache_valid()) {
        g_target_tex = g_pick_tgt;
        g_target_stage = g_pick_stage;
        return g_pick_map;
    }

    int any_hash = (g_ncrc > 0);

    if (!any_hash) {
        /* No CRCs configured: keep the old stage-0 behaviour. */
        if (g_stage0) { g_target_tex = g_stage0; g_target_stage = 0; return lo; }
        return -1;
    }

    /* Hash every distinct, MANAGED, reasonably sized texture we see bound and
       compare against the configured CRC alias list.  texinfo_crc caches, so
       each texture is only read back once. */
    for (int s = 0; s < g_scan_stages; s++) {
        void *tex = g_st.tex[s];
        if (!tex) continue;
        texinfo_t *bt = texinfo_get(tex);
        if (!bt || !bt->have_desc || bt->type != 3) continue;
        if (bt->pool != 1 || bt->w < 256 || bt->h < 256) continue;
        DWORD crc = texinfo_crc(bt);
        if (!crc) continue;
        for (int k = 0; k < g_ncrc; k++) {
            if (g_crc_val[k] != crc) continue;
            int m = g_crc_map[k];
            if (m < lo || m >= hi) continue;
            g_target_tex = bt;
            g_target_stage = s;
            pick_cache_store(m, bt, s);
            return m;
        }
    }
    pick_cache_store(-1, NULL, -1);
    return -1;
}

static void apply_injection(void)
{
    unsigned long long _papply = prof_begin();
    raw_settex(6, current_normal());

    raw_sts(6, D3DTSS_COLOROP_,       inj_sts_value(6, D3DTSS_COLOROP_, 0));
    raw_sts(6, D3DTSS_COLORARG1_,     inj_sts_value(6, D3DTSS_COLORARG1_, 0));
    raw_sts(6, D3DTSS_COLORARG2_,     inj_sts_value(6, D3DTSS_COLORARG2_, 0));
    raw_sts(6, D3DTSS_ALPHAOP_,       inj_sts_value(6, D3DTSS_ALPHAOP_, 0));
    raw_sts(6, D3DTSS_TEXCOORDINDEX_, inj_sts_value(6, D3DTSS_TEXCOORDINDEX_, 0));
    raw_sts(6, D3DTSS_TTRANSFLAGS_,   inj_sts_value(6, D3DTSS_TTRANSFLAGS_, 0));
    raw_sts(6, D3DTSS_MIPMAPLODBIAS_, inj_sts_value(6, D3DTSS_MIPMAPLODBIAS_, 0));
    raw_sts(6, D3DTSS_MAXMIPLEVEL_,   inj_sts_value(6, D3DTSS_MAXMIPLEVEL_, 0));
    raw_sts(6, D3DTSS_RESULTARG_,     inj_sts_value(6, D3DTSS_RESULTARG_, 0));

    raw_sts(7, D3DTSS_COLOROP_,       inj_sts_value(7, D3DTSS_COLOROP_, 0));
    raw_sts(7, D3DTSS_COLORARG1_,     inj_sts_value(7, D3DTSS_COLORARG1_, 0));
    raw_sts(7, D3DTSS_COLORARG2_,     inj_sts_value(7, D3DTSS_COLORARG2_, 0));
    raw_sts(7, D3DTSS_ALPHAOP_,       inj_sts_value(7, D3DTSS_ALPHAOP_, 0));
    raw_sts(7, D3DTSS_ALPHAARG1_,     inj_sts_value(7, D3DTSS_ALPHAARG1_, 0));
    raw_sts(7, D3DTSS_TEXCOORDINDEX_, inj_sts_value(7, D3DTSS_TEXCOORDINDEX_, 0));
    raw_sts(7, D3DTSS_TTRANSFLAGS_,   inj_sts_value(7, D3DTSS_TTRANSFLAGS_, 0));

    raw_setrs(D3DRS_TEXTUREFACTOR_, tfactor_now());
    g_last_tf = tfactor_now();
    g_injected = 1;
    prof_end(PROF_APPLY, _papply);
}

/* When a draw does bind a diffuse that has a normal map but we still skip it,
 * say why once per (texture, reason).  Without this the only evidence is a
 * rejection counter, which does not say which texture was affected. */
static void note_skip(const char *why)
{
    static struct { void *tex; const char *why; } seen[16];
    static int nseen = 0;
    if (!(g_log_enabled || g_trace)) return;
    if (!g_target_tex) return;
    for (int i = 0; i < nseen; i++)
        if (seen[i].tex == g_target_tex && seen[i].why == why) return;
    if (nseen < (int)(sizeof(seen)/sizeof(seen[0]))) {
        seen[nseen].tex = g_target_tex;
        seen[nseen].why = why;
        nseen++;
    }
    char f[32];
    fmt_name(g_target_tex->fmt, f, sizeof(f));
    plog("SKIP crc=0x%08lx %s %ux%u stage=%d reason=%s\n",
         (unsigned long)texinfo_crc(g_target_tex), f, g_target_tex->w,
         g_target_tex->h, g_target_stage, why);
}

static int want_injection(void)
{
    if (g_mode == 0 || !g_dev0) { g_rej_mode++; return 0; }
    if (!current_normal()) { g_rej_mode++; return 0; }
    if (g_mode != 5) {
        /* Modes 1-4 are global debug/visual modes.  Only inject on draws whose
         * bound texture is one we have a normal map for (any stage, not just 0).
         * This keeps the chaos-bike fix (diffuse bound on later stages) while
         * avoiding injection into every textured opaque draw. */
        int mapped = 0;
        for (int s = 0; s < g_scan_stages; s++) {
            void *tex = g_st.tex[s];
            if (!tex) continue;
            texinfo_t *bt = texinfo_get(tex);
            if (!bt || !bt->have_desc || bt->type != 3) continue;
            if (bt->pool != 1 || bt->w < 256 || bt->h < 256) continue;
            DWORD crc = texinfo_crc(bt);
            if (!crc) continue;
            for (int k = 0; k < g_ncrc; k++) {
                if (g_crc_val[k] == crc) { mapped = 1; break; }
            }
            if (mapped) break;
        }
        if (!mapped) { g_rej_tex++; return 0; }
    }
    /* Alpha-blended draws are expensive/usually not the target unit materials;
     * skip them by default.  Set allow_alpha=1 in normalmap_test.txt to re-enable. */
    if (g_st.rs[D3DRS_ALPHABLEND_] != 0) { g_rej_ab++; if (!g_allow_alpha) return 0; }
    if (g_st.sts[7][D3DTSS_COLOROP_] != D3DTOP_DISABLE_) { g_rej_s7++; note_skip("stage7-active"); return 0; }

    /* Narrow to likely unit/terrain fixed-function draws (position+normal+uv).
     * This avoids HUD/UI/particles/other odd FVF paths.  Disable with strict_fvf=0. */
    if (g_strict_fvf) {
        DWORD fvf = g_st.fvf;
        int has_xyz  = (fvf & 0x00Eu) == 0x002u; /* XYZ */
        int has_nrm  = (fvf & 0x010u) != 0;
        int has_tex  = (fvf & 0xF00u) != 0;
        if (!has_xyz || !has_nrm || !has_tex) { g_rej_fvf++; return 0; }
    }

    /* Mode 5 only shades the diffuse texture the normal map was authored for.
       pick_target() has already matched a configured CRC against every bound
       stage, so target_tex is authoritative here (not stage 0).  F10 selection
       (g_sel >= 0) overrides the descriptor filters. */
    if (g_mode == 5) {
        if (!g_target_tex) {
            g_rej_hash++;
            return 0;
        }
        if (g_sel >= 0) {
            if (g_target_tex != g_cand[g_sel]) { g_rej_hash++; return 0; }
        } else if (g_normal_w || g_normal_h || g_normal_fmt) {
            if (!g_target_tex->have_desc) { g_rej_hash++; return 0; }
            if ((g_normal_w && g_target_tex->w != g_normal_w) ||
                (g_normal_h && g_target_tex->h != g_normal_h) ||
                (g_normal_fmt && g_target_tex->fmt != g_normal_fmt)) {
                g_rej_hash++;
                return 0;
            }
        }
    }
    return 1;
}

static void dump_cand_report(void);

static void inj_cache_invalidate(void);
static void poll_mode_key(void)
{
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 120) return;
    last = now;                      /* gate on the poll, not on the press */
    if (!(GetAsyncKeyState(VK_F9) & 0x8000)) return;
    g_mode = (g_mode + 1) % 6;
    inj_cache_invalidate();
    /* Restart this mode's FPS average so the report compares like with like
     * (e.g. mode 0 in a battle vs mode 5 in a battle, not a menu sample). */
    {
        int m = (g_mode >= 0 && g_mode < NMODEFPS) ? g_mode : 0;
        g_fps_frames[m] = 0;
        g_fps_ms[m] = 0;
    }
    STAT_INC(g_mode_toggles);
    plog("INJECT MODE -> %d (%s) injected=%d draws=%ld applied=%ld\n", g_mode,
         g_mode == 0 ? "off" : g_mode == 1 ? "flat" : g_mode == 2 ? "bump" :
         g_mode == 3 ? "tag-colour" : g_mode == 4 ? "checker" : "real",
         g_injected, g_inject_draws, g_applied);
    update_title();
    if (g_mode == 3) dump_cand_report();   /* colour legend for tag mode */
    g_tfactor = compute_tfactor();
    if (g_mode == 0) {
        if (g_injected) { remove_injection(); STAT_INC(g_removed); }
    } else if (g_injected) {              /* re-issue stage state for the new mode */
        apply_injection();
        g_inj_map = -2;
    }
}

/* F10 walks through the distinct 1024x1024 DXT1 stage-0 textures: -1 (all),
 * then 0..n-1.  Watching which part of a model changes identifies the diffuse
 * texture without needing its filename. */
static void poll_select_key(void)
{
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 120) return;
    last = now;
    if (!(GetAsyncKeyState(VK_F10) & 0x8000)) return;
    if (g_ncand == 0) { plog("SEL no candidates yet\n"); return; }
    g_sel++;
    if (g_sel >= g_ncand) g_sel = -1;
    inj_cache_invalidate();
    STAT_INC(g_sel_toggles);
    if (g_sel < 0) {
        plog("SEL all (%d candidates)\n", g_ncand);
    } else {
        texinfo_t *t = g_cand[g_sel];
        DWORD crc = texinfo_crc(t);
        char f[32];
        fmt_name(t->fmt, f, sizeof(f));
        plog("SEL idx=%d/%d ptr=%p %s %ux%u crc=0x%08lx colour=%s\n",
             g_sel, g_ncand, t->p, f, t->w, t->h, (unsigned long)crc,
             g_cand_colour_name[g_sel % NCANDCOLOUR]);
    }
}

/* F8 cycles the active normal map: auto (match any configured hash) then each
 * configured file in turn.  Useful for A/B checking one part at a time. */
static void poll_map_key(void)
{
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 120) return;
    last = now;
    if (!(GetAsyncKeyState(VK_F8) & 0x8000)) return;
    g_map_active++;
    if (g_map_active >= g_nmaps) g_map_active = -1;
    inj_cache_invalidate();
    if (g_map_active < 0) {
        plog("MAP auto (%d configured)\n", g_nmaps);
    } else {
        {
            int ccount=0; DWORD first=0; for(int k=0;k<g_ncrc;k++) if(g_crc_map[k]==g_map_active){ if(!ccount) first=g_crc_val[k]; ccount++; }
            plog("MAP forced idx=%d/%d file='%s' crcs=%d first=0x%08lx\n", g_map_active, g_nmaps,
                 g_normal_file[g_map_active], ccount, (unsigned long)first);
        }
    }
    update_title();
    if (g_injected) { apply_injection(); g_inj_map = -2; }
}

/* Which vertex formats actually get injected - tells us whether we are hitting
 * the unit/terrain material (0x112/0x12, with normals) or only the rare
 * free-stage class (0x152). */
static volatile LONG g_inj_fvf[64];
static int g_ninj_fvf = 0;
static DWORD g_inj_fvf_id[64];

static void note_inj_fvf(DWORD fvf)
{
    for (int i = 0; i < g_ninj_fvf; i++)
        if (g_inj_fvf_id[i] == fvf) { g_inj_fvf[i]++; return; }
    if (g_ninj_fvf < 64) {
        g_inj_fvf_id[g_ninj_fvf] = fvf;
        g_inj_fvf[g_ninj_fvf] = 1;
        g_ninj_fvf++;
    }
}

/* Per-draw material signature table.  The engine hides material names from us,
 * but it does bind one or more textures per draw.  Grouping draws by
 * (stage0,stage1,stage2,fvf) shows which distinct materials exist and, via the
 * vertex-count range, which of them is the bulk of a model (body) and which is
 * a small part (wheel/shield).  This is how we find the body texture when it
 * is not the one we expect. */
typedef struct {
    uintptr_t t0, t1, t2;
    DWORD  fvf;
    LONG   draws, verts;
    UINT   minv, maxv;
} drawstat_t;
#define NDRAWSTAT 128
static drawstat_t g_dstat[NDRAWSTAT];
static int g_ndstat = 0;

static void note_drawstat(void)
{
    uintptr_t t0 = (uintptr_t)g_st.tex[0];
    uintptr_t t1 = (uintptr_t)g_st.tex[1];
    uintptr_t t2 = (uintptr_t)g_st.tex[2];
    UINT v = (UINT)(g_draw_verts > 0 ? g_draw_verts : 0);
    for (int i = 0; i < g_ndstat; i++) {
        drawstat_t *d = &g_dstat[i];
        if (d->t0 == t0 && d->t1 == t1 && d->t2 == t2 && d->fvf == g_st.fvf) {
            d->draws++;
            d->verts += (LONG)v;
            if (v < d->minv) d->minv = v;
            if (v > d->maxv) d->maxv = v;
            return;
        }
    }
    if (g_ndstat < NDRAWSTAT) {
        drawstat_t *d = &g_dstat[g_ndstat++];
        d->t0 = t0; d->t1 = t1; d->t2 = t2; d->fvf = g_st.fvf;
        d->draws = 1; d->verts = (LONG)v; d->minv = v; d->maxv = v;
    }
}

static void dump_draw_report(void)
{
    out_t o = { g_buf, sizeof(g_buf) };
    out_fmt(&o, "DRAWRPT n=%d:", g_ndstat);
    for (int i = 0; i < g_ndstat; i++) {
        drawstat_t *d = &g_dstat[i];
        texinfo_t *a = texinfo_get((void*)d->t0);
        texinfo_t *b = texinfo_get((void*)d->t1);
        if (o.left < 200) { bigdump(g_buf, (size_t)(o.p - g_buf)); o.p = g_buf; o.left = sizeof(g_buf); }
        out_fmt(&o, " [%d]fvf=%lx n=%ld verts=%ld vmin=%u vmax=%u"
                    " t0=%p(0x%08lx %ux%u) t1=%p(0x%08lx %ux%u)",
                i, (unsigned long)d->fvf, (long)d->draws, (long)d->verts,
                d->minv, d->maxv,
                (void*)d->t0, a ? (unsigned long)texinfo_crc(a) : 0UL, a ? a->w : 0, a ? a->h : 0,
                (void*)d->t1, b ? (unsigned long)texinfo_crc(b) : 0UL, b ? b->w : 0, b ? b->h : 0);
    }
    out_fmt(&o, "\n");
    bigdump(g_buf, (size_t)(o.p - g_buf));
}

static void dump_all_textures(void)
{
    /* Sweep known textures so never-stage0-bound textures (e.g. bound at stage 2)
     * still get DDS dumps. Safe to call from the render thread (F11) or heartbeat. */
    int n = 0;
    for (int i = 0; i < NTEXINFO && n < 256; i++) {
        texinfo_t *t = &g_texinfo[i];
        if (!t->p || !t->have_desc || t->dumped) continue;
        if (t->w < 256 || t->h < 256) continue;
        dump_tex_dds(t);
        n++;
    }
    if (n) plog("TEXSWEEP dumped=%d\n", n);
}
static void poll_report_key(void)
{
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (now - last < 120) return;
    last = now;
    if (!(GetAsyncKeyState(VK_F11) & 0x8000)) return;
    if (!(g_log_enabled || g_trace)) {
        /* F11 dumps are debug-only (CRC scans + DDS writes + report formatting). */
        return;
    }
    dump_all_textures();
    dump_draw_report();
}


/* The per-material decision now lives in the memo table (g_memo/mat_key).
 * This hook is kept for the hotkey paths: any mode/map/selection change must
 * drop every memoised decision. */
static void inj_cache_invalidate(void)
{
    memo_flush();
}

static void refresh_state_from_device(int full)
{
    /* Used when Set* hooks are not installed (minimal_hooks/draw_hooks_only).
     * full=0: light probe (stage0 tex + FVF + alphablend + stage7 colorop) to
     *         detect material changes; if changed, escalate to full refresh.
     * full=1: read textures (stages 0..scan_stages-1) + FVF/RS/stage7 op.
     * TFactor is refreshed separately only when needed. */
    typedef HRESULT (WINAPI *gt_fn)(void*,DWORD,void**);
    typedef HRESULT (WINAPI *grs_fn)(void*,DWORD,DWORD*);
    typedef HRESULT (WINAPI *gss_fn)(void*,DWORD,DWORD,DWORD*);
    typedef HRESULT (WINAPI *gfvf_fn)(void*,DWORD*);
    typedef ULONG   (WINAPI *rel_fn)(void*);
    if (!g_dev0) return;
    void **vt = *(void***)g_dev0;

    if (!full) {
        /* Cheap per-draw probe: detect material changes without full scan.
         * Check scanned texture slots + key states; escalate on any change. */
        for (DWORD s = 0; s < (DWORD)g_scan_stages && !full; s++) {
            void *tex = NULL;
            if (((gt_fn)vt[64])(g_dev0, s, &tex) == 0 && tex) {
                int changed = (g_st.tex[s] != tex);
                ((rel_fn)(*(void***)tex)[2])(tex);
                if (changed) full = 1;
            } else {
                if (g_st.tex[s] != NULL) full = 1;
            }
        }
        DWORD v = 0;
        if (!full && ((gfvf_fn)vt[90])(g_dev0, &v) == 0 && v != g_st.fvf) full = 1;
        if (!full && ((grs_fn)vt[58])(g_dev0, D3DRS_ALPHABLEND_, &v) == 0 && v != g_st.rs[D3DRS_ALPHABLEND_]) full = 1;
        if (!full && ((gss_fn)vt[68])(g_dev0, 7, D3DTSS_COLOROP_, &v) == 0 && v != g_st.sts[7][D3DTSS_COLOROP_]) full = 1;
        if (!full) return; /* same material: no full scan */
    }

    /* Full refresh (material change / cache miss). */
    for (DWORD s = 0; s < (DWORD)g_scan_stages; s++) {
        void *tex = NULL;
        if (((gt_fn)vt[64])(g_dev0, s, &tex) == 0 && tex) { /* 64 = GetTexture */
            if (g_st.tex[s] != tex) { g_st.tex[s] = tex; }
            ((rel_fn)(*(void***)tex)[2])(tex);
        } else {
            if (g_st.tex[s] != NULL) { g_st.tex[s] = NULL; }
        }
    }
    /* Clear unscanned stages so stale pointers don't confuse cache. */
    for (DWORD s = (DWORD)g_scan_stages; s < NSTAGE; s++) {
        if (g_st.tex[s] != NULL) { g_st.tex[s] = NULL; }
    }
    g_stage0 = texinfo_get(g_st.tex[0]);
    DWORD v = 0;
    if (((gfvf_fn)vt[90])(g_dev0, &v) == 0 && v != g_st.fvf) { g_st.fvf = v; } /* 90 = GetFVF */
    if (((grs_fn)vt[58])(g_dev0, D3DRS_ALPHABLEND_, &v) == 0) g_st.rs[D3DRS_ALPHABLEND_] = v; /* 58 = GetRenderState */
    if (((gss_fn)vt[68])(g_dev0, 7, D3DTSS_COLOROP_, &v) == 0) g_st.sts[7][D3DTSS_COLOROP_] = v; /* 68 = GetTextureStageState */
}

static void injection_on_draw(void)
{
    /* NOTHING in here may call user32 (GetAsyncKeyState & co.).  Hotkey polling
     * lives in Hook_Present: a GetAsyncKeyState is a server round trip under
     * Wine (~70 us), and doing it per draw cost ~206 us/draw, i.e. the entire
     * frame budget (v40 profile: draw=8.6 s per 10 s at 11 fps). */
    if (g_mode == 0) {
        if (g_injected) { remove_injection(); STAT_INC(g_removed); }
        return;
    }

    /* Experimental draw-only mode has no Set* hooks, so the state cache has to
     * be read back each draw (slow by design; normal maps do not persist in
     * this mode - kept for hook-overhead experiments only). */
    if (g_draw_hooks_only)
        refresh_state_from_device(1);

    /* Expensive debug stats only when tracing / draw-reporting is active. */
    if (g_trace || g_log_enabled) {
        note_drawstat();
        if (g_stage0) {
            STAT_INC(g_stage0->draws);
            if (g_stage0->have_desc && g_stage0->w >= 512 && g_stage0->h >= 512)
                STAT_ADD(g_stage0->verts, g_draw_verts);
        }
    }

    /* O(1) material decision: fingerprint the bound stages + the few states
     * the decision depends on, and reuse the answer for repeat materials. */
    unsigned long long mkey = mat_key();
    matmemo_t *me = &g_memo[mkey & (NMEMO - 1)];
    int memo_hit = (me->valid && me->key == mkey);
    if (g_profile) { g_prof_draws++; if (memo_hit) g_prof_memo_hit++; else g_prof_memo_miss++; }

    int tmap = -1;
    if (memo_hit) {
        tmap = me->map;
        g_target_tex = me->tgt;
        g_target_stage = me->stage;
        g_tex_sel = (tmap >= 0 && tmap < g_nmaps) ? g_tex_real[tmap] : NULL;
        if (!me->want) {
            if (g_injected) { remove_injection(); STAT_INC(g_removed); }
            return;
        }
    } else {
        unsigned long long _pscan = prof_begin();
        /* Choose which configured normal map (if any) belongs to this draw. */
        if (g_mode == 5) {
            if (g_profile) g_prof_picks++;
            tmap = pick_target();
            g_tex_sel = (tmap >= 0 && tmap < g_nmaps) ? g_tex_real[tmap] : NULL;
            if ((g_log_enabled || g_trace) && g_target_tex) {
                static int last_stage = -2;
                static DWORD last_crc = 0;
                static int last_map = -2;
                DWORD crc = texinfo_crc(g_target_tex);
                if (g_target_stage != last_stage || crc != last_crc || tmap != last_map) {
                    last_stage = g_target_stage; last_crc = crc; last_map = tmap;
                    plog("TARGET stage=%d crc=0x%08lx map=%d tex=%p fvf=%08lx\n",
                         g_target_stage, (unsigned long)crc, tmap, g_target_tex->p,
                         (unsigned long)g_st.fvf);
                }
            }
        } else {
            g_tex_sel = NULL;
            g_target_tex = NULL;
            g_target_stage = -1;
        }

        if (!want_injection()) {
            prof_end(PROF_SCAN, _pscan);
            me->valid = 1; me->key = mkey; me->want = 0; me->map = tmap;
            me->tgt = g_target_tex; me->stage = g_target_stage;
            if (g_injected) { remove_injection(); STAT_INC(g_removed); }
            return;
        }

        /* Only textures on injectable (opaque, 2-stage) materials become F10 /
           tag-mode candidates.  This is what the normal map can actually reach. */
        if (g_trace || g_log_enabled) note_candidate(g_mode == 5 ? g_target_tex : g_stage0);
        prof_end(PROF_SCAN, _pscan);
        me->valid = 1; me->key = mkey; me->want = 1; me->map = tmap;
        me->tgt = g_target_tex; me->stage = g_target_stage;
    }

    /* world matrix changes per object, so refresh the light every draw.
     * When worldlight is off (or mode gives constant colour), tfactor is constant. */
    if (g_worldlight || g_mode == 3 || !g_injected) {
        if (g_draw_hooks_only) {
            /* Only read TFactor when needed; full material probe happens above. */
            if (g_worldlight) {
                typedef HRESULT (WINAPI *grs_fn)(void*,DWORD,DWORD*);
                void **vt = *(void***)g_dev0; DWORD tf = 0;
                if (((grs_fn)vt[58])(g_dev0, D3DRS_TEXTUREFACTOR_, &tf) == 0) g_st.rs[D3DRS_TEXTUREFACTOR_] = tf;
            }
        }
        g_tfactor = compute_tfactor();
        if (g_tfactor != g_last_tf) {
            raw_setrs(D3DRS_TEXTUREFACTOR_, g_tfactor);
            g_last_tf = g_tfactor;
        }
    }

    if (!g_injected || g_inj_map != tmap) {
        apply_injection();
        g_inj_map = tmap;
        STAT_INC(g_applied);
        if (InterlockedExchange(&g_first_logged, 1) == 0 && (g_log_enabled || g_trace)) {
            plog("INJECT first material: stage=%d target_crc=0x%08lx stage6 was "
                 "op=%lu tex=%p, stage7 op=%lu, fvf=%08lx lighting=%lu ab=%lu\n",
                 g_target_stage,
                 (unsigned long)(g_target_tex ? texinfo_crc(g_target_tex) : 0),
                 (unsigned long)g_st.sts[6][D3DTSS_COLOROP_], g_st.tex[6],
                 (unsigned long)g_st.sts[7][D3DTSS_COLOROP_],
                 (unsigned long)g_st.fvf, (unsigned long)g_st.rs[137] /* LIGHTING */,
                 (unsigned long)g_st.rs[D3DRS_ALPHABLEND_]);
        }
    }
    STAT_INC(g_inject_draws);
    if (g_trace) note_inj_fvf(g_st.fvf);
}

/* --------------------------------------------------------------- hooks */

static HRESULT WINAPI Hook_SetTextureStageState(void *s, DWORD stage, DWORD type, DWORD value);
static HRESULT WINAPI Hook_SetRenderState(void *s, DWORD state, DWORD value);
static HRESULT WINAPI Hook_SetTexture(void *s, DWORD stage, void *tex);
static HRESULT WINAPI Hook_SetFVF(void *s, DWORD fvf);
static HRESULT WINAPI Hook_SetVertexShader(void *s, void *sh);
static HRESULT WINAPI Hook_SetPixelShader(void *s, void *sh);
static HRESULT WINAPI Hook_SetTransform(void *s, DWORD state, const void *m);
static HRESULT WINAPI Hook_CreateStateBlock(void *s, DWORD type, void **out);
static HRESULT WINAPI Hook_BeginStateBlock(void *s);
static HRESULT WINAPI Hook_EndStateBlock(void *s, void **out);
static HRESULT WINAPI Hook_DrawPrimitive(void *s, DWORD pt, UINT sv, UINT pc);
static HRESULT WINAPI Hook_Present(void *s, const void *src, const void *dst, void *wnd, const void *dirty);
static HRESULT WINAPI Hook_DrawIndexedPrimitive(void *s, DWORD pt, INT bv, UINT mv,
                                                UINT nv, UINT si, UINT pc);

#define ORIG(slot, T) ((T)g_orig[slot])

static HRESULT WINAPI Hook_SetTextureStageState(void *s, DWORD stage, DWORD type, DWORD value)
{
    unsigned long long _pst = prof_begin();
    if (g_trace) STAT_INC(g_sts_hits);
    if (find_dev(s) && stage < NSTAGE && type < NSTS) {
        DWORD old = g_st.sts[stage][type];
        if (old != value) {
            g_st.sts[stage][type] = value;
            if (g_trace) acc_change(CAT_STS, (int)(stage * NSTS + type), old, value);
        }
        if (g_injected && stage >= 6) {
            if (g_profile) g_prof_sts6++;
            value = inj_sts_value(stage, type, value);
        }
    }
    prof_end(PROF_STS, _pst);
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD,DWORD);
    return ((f)g_orig[67])(s, stage, type, value);
}

static HRESULT WINAPI Hook_SetRenderState(void *s, DWORD state, DWORD value)
{
    unsigned long long _prs = prof_begin();
    if (g_trace) STAT_INC(g_rs_hits);
    if (find_dev(s) && state < NRS) {
        DWORD old = g_st.rs[state];
        if (old != value) { g_st.rs[state] = value; if (g_trace) acc_change(CAT_RS, (int)state, old, value); }
        if (g_injected && state == D3DRS_TEXTUREFACTOR_)
            value = tfactor_now();
    }
    prof_end(PROF_RS, _prs);
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD);
    return ((f)g_orig[57])(s, state, value);
}

static HRESULT WINAPI Hook_SetTexture(void *s, DWORD stage, void *tex)
{
    unsigned long long _ptx = prof_begin();
    int mine = find_dev(s) && stage < NSTAGE;
    if (mine) {
        void *old = g_st.tex[stage];
        if (old != tex) {
            /* No memo flush here: mat_key() fingerprints g_st.tex[0..7], so a
             * texture change already misses the affected memo slots. */
            g_st.tex[stage] = tex;
        }
        if (stage == 0) g_stage0 = texinfo_get(tex);
        if (g_trace) {
            STAT_INC(g_tex_hits);
            if (old != tex) acc_change(CAT_TEX, (int)stage, (uintptr_t)old, (uintptr_t)tex);
            if (tex && (g_log_enabled || g_hashlog)) {
                texinfo_t *bt = texinfo_get(tex);
                if (bt && bt->have_desc && bt->w >= 512 && bt->h >= 512) {
                    unsigned bit = 1u << stage;
                    if (!(bt->seen_stage_mask & bit)) {
                        char f[32];
                        bt->seen_stage_mask |= bit;
                        fmt_name(bt->fmt, f, sizeof(f));
                        plog("TEXBIND stage=%lu %p %s %ux%u crc=0x%08lx\n",
                             (unsigned long)stage, tex, f, bt->w, bt->h,
                             (unsigned long)texinfo_crc(bt));
                    }
                }
            }
            if (stage == 0 && g_stage0 && g_hashlog) {
                if (g_stage0->have_desc && g_stage0->type == 3 && g_stage0->w >= 256 && g_stage0->h >= 256)
                    texinfo_crc(g_stage0);
            }
            if (tex) texcat_note(tex);
        }
    }
    prof_end(PROF_TEX, _ptx);
    typedef HRESULT (WINAPI *f)(void*,DWORD,void*);
    void *use = (mine && g_injected && stage == 6) ? current_normal() : tex;
    return ((f)g_orig[65])(s, stage, use);
}

static HRESULT WINAPI Hook_SetFVF(void *s, DWORD fvf)
{
    unsigned long long _pfv = prof_begin();
    if (find_dev(s)) {
        DWORD old = g_st.fvf;
        if (old != fvf) {
            g_st.fvf = fvf;
            if (g_trace) {
                STAT_INC(g_fvf_hits);
                acc_change(CAT_MISC, 0, old, fvf);
                int seen = 0;
                for (int i = 0; i < g_nfvf; i++) if (g_fvf_seen[i] == fvf) { seen = 1; break; }
                if (!seen && g_nfvf < 64) { g_fvf_seen[g_nfvf++] = fvf; plog("FVF seen: 0x%lx\n", (unsigned long)fvf); }
            }
        }
    }
    prof_end(PROF_FVF, _pfv);
    typedef HRESULT (WINAPI *f)(void*,DWORD);
    return ((f)g_orig[89])(s, fvf);
}

static HRESULT WINAPI Hook_SetVertexShader(void *s, void *sh)
{
    if (find_dev(s)) {
        void *old = g_st.vs;
        if (old != sh) {
            g_st.vs = sh;
            if (g_trace) {
                STAT_INC(g_shader_hits);
                acc_change(CAT_MISC, 1, (uintptr_t)old, (uintptr_t)sh);
                int seen = 0;
                for (int i = 0; i < g_nvs; i++) if (g_vs_seen[i] == sh) { seen = 1; break; }
                if (!seen && g_nvs < 16) { g_vs_seen[g_nvs++] = sh; plog("VS seen: %p\n", sh); }
            }
        }
    }
    typedef HRESULT (WINAPI *f)(void*,void*);
    return ((f)g_orig[92])(s, sh);
}

static HRESULT WINAPI Hook_SetPixelShader(void *s, void *sh)
{
    if (find_dev(s)) {
        void *old = g_st.ps;
        if (old != sh) {
            g_st.ps = sh;
            if (g_trace) {
                STAT_INC(g_shader_hits);
                acc_change(CAT_MISC, 2, (uintptr_t)old, (uintptr_t)sh);
                int seen = 0;
                for (int i = 0; i < g_nps; i++) if (g_ps_seen[i] == sh) { seen = 1; break; }
                if (!seen && g_nps < 16) { g_ps_seen[g_nps++] = sh; plog("PS seen: %p\n", sh); }
            }
        }
    }
    typedef HRESULT (WINAPI *f)(void*,void*);
    return ((f)g_orig[108])(s, sh);
}

/* Texture creation: dump the bitmap *now*, not only when it is later bound to
 * stage 0, so textures the engine loads but never draws (or binds through a
 * path we do not see) still end up in the folder for offline identification. */
static HRESULT WINAPI Hook_CreateTexture(void *s, UINT w, UINT h, UINT levels,
                                         DWORD usage, DWORD fmt, DWORD pool,
                                         void **out, void *shared)
{
    typedef HRESULT (WINAPI *f)(void*,UINT,UINT,UINT,DWORD,DWORD,DWORD,void**,void*);
    HRESULT hr = ((f)g_orig[23])(s, w, h, levels, usage, fmt, pool, out, shared);
    if (SUCCEEDED(hr) && out && *out) {
        texinfo_t *t = texinfo_get(*out);
        if (t && t->have_desc && w >= 256 && h >= 256) {
            char fn[32];
            fmt_name(fmt, fn, sizeof(fn));
            plog("TEXNEW %p %ux%u %s fmt=0x%lx pool=%lu lv=%u usage=0x%lx\n",
                 *out, w, h, fn, (unsigned long)fmt, (unsigned long)pool,
                 levels, (unsigned long)usage);
        }
        /* Do NOT dump here: the texture has no image data yet. Dumping happens
         * on stage-0 bind and in the F11/sweep path once data is uploaded. */
    }
    return hr;
}


static HRESULT WINAPI Hook_SetTransform(void *s, DWORD state, const void *m)
{
    if (find_dev(s) && m) {
        /* Only world matrix matters for object-space light; skip view/proj. */
        if (state == 256 || (state > 256 && state < 259)) {
            memcpy(g_st.world, m, 16 * sizeof(float));
            g_st.world_dirty = 1;
        } else if (g_trace) {
            float *dst = NULL;
            if (state == 2) dst = g_st.view;
            else if (state == 3) dst = g_st.proj;
            if (dst) { memcpy(dst, m, 16 * sizeof(float)); g_st.world_dirty = 1; }
        }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD,const void*);
    return ((f)g_orig[44])(s, state, m);
}

static HRESULT WINAPI Hook_CreateStateBlock(void *s, DWORD type, void **out)
{
    STAT_INC(g_sb_hits);
    plog("CreateStateBlock type=%lu\n", (unsigned long)type);
    typedef HRESULT (WINAPI *f)(void*,DWORD,void**);
    return ((f)g_orig[59])(s, type, out);
}

static HRESULT WINAPI Hook_BeginStateBlock(void *s)
{
    STAT_INC(g_sb_hits);
    plog("BeginStateBlock (state capture may go stale)\n");
    typedef HRESULT (WINAPI *f)(void*);
    return ((f)g_orig[60])(s);
}

static HRESULT WINAPI Hook_EndStateBlock(void *s, void **out)
{
    STAT_INC(g_sb_hits);
    plog("EndStateBlock\n");
    typedef HRESULT (WINAPI *f)(void*,void**);
    return ((f)g_orig[61])(s, out);
}

static HRESULT WINAPI Hook_DrawPrimitive(void *s, DWORD pt, UINT sv, UINT pc)
{
    /* no atomic counter in hot path */
    unsigned long long _pdr = prof_begin();
    if (find_dev(s)) {
        note_pre_draw();
        note_draw_begin(pt, (INT)sv, pc);
        g_draw_verts = (LONG)pc * ((pt == 4 /* D3DPT_TRIANGLELIST */) ? 3 : 1);
        injection_on_draw();
    }
    prof_end(PROF_DRAW, _pdr);
    typedef HRESULT (WINAPI *f)(void*,DWORD,UINT,UINT);
    return ((f)g_orig[81])(s, pt, sv, pc);
}

static HRESULT WINAPI Hook_DrawIndexedPrimitive(void *s, DWORD pt, INT bv, UINT mv,
                                                UINT nv, UINT si, UINT pc)
{
    /* no atomic counter in hot path */
    unsigned long long _pdr = prof_begin();
    if (find_dev(s)) {
        note_pre_draw();
        note_draw_begin(pt, mv, nv);
        g_draw_verts = (LONG)nv;
        injection_on_draw();
    }
    prof_end(PROF_DRAW, _pdr);
    typedef HRESULT (WINAPI *f)(void*,DWORD,INT,UINT,UINT,UINT,UINT);
    return ((f)g_orig[82])(s, pt, bv, mv, nv, si, pc);
}

static HRESULT WINAPI Hook_Present(void *s, const void *src, const void *dst, void *wnd, const void *dirty)
{
    static DWORD last = 0;
    static DWORD prev_ms = 0;
    static LONG prev_frames = 0;
    InterlockedIncrement(&g_frames);
    DWORD now = GetTickCount();

    /* Hotkeys: polled here, once per presented frame (each poll self-gates at
     * ~120 ms).  Never from the draw path - GetAsyncKeyState is a server round
     * trip under Wine and per-draw polling was the mode-5 bottleneck. */
    {
        int old_mode = g_mode;
        poll_mode_key();
        if (g_mode != old_mode) {
            if (g_mode == 0) remove_heavy_hooks();
            else install_heavy_hooks();
        }
        poll_select_key();
        poll_map_key();
        poll_report_key();
    }

    if (now - last >= 250) {
        last = now;
        /* FPS over the interval before this sample, attributed to the mode
         * that was active during it (toggles happen below, so a mode change
         * never contaminates the previous interval). */
        if (prev_ms) {
            DWORD dt = now - prev_ms;
            if (dt >= 100 && dt < 5000) {
                int m = (g_mode >= 0 && g_mode < NMODEFPS) ? g_mode : 0;
                unsigned long long df = (unsigned long long)(g_frames - prev_frames);
                g_fps_frames[m] += df;
                g_fps_ms[m] += dt;
                g_fps_last = (double)df * 1000.0 / (double)dt;
            }
        }
        prev_ms = now;
        prev_frames = g_frames;
        update_title();
    }
    typedef HRESULT (WINAPI *f)(void*,const void*,const void*,void*,const void*);
    return ((f)g_orig[17])(s, src, dst, wnd, dirty);
}

/* --------------------------------------------------------- device capture */

static void OnDeviceCaptured(const char *how, void *dev)
{
    if (!dev) { plog("%s: device is NULL\n", how); return; }
    plog("%s: DEVICE=%p\n", how, dev);
    void **vt = *(void***)dev;
    plog("  device vtable=%p (rva 0x%lx)\n", vt,
         in_d3d9(vt) ? (unsigned long)((unsigned char*)vt - g_d3d9_base) : 0UL);
    if (!in_d3d9(vt)) { plog("  vtable not in d3d9 range - not hooking\n"); return; }
    if (g_dev0) { plog("  NOTE: second device %p - tracing only %p\n", dev, g_dev0); return; }

    g_dev0 = dev;
    g_vt0  = vt;
    memset(&g_st, 0, sizeof(g_st));
    for (int i = 0; i < 4; i++) { g_st.world[i*5] = 1.0f; g_st.view[i*5] = 1.0f; g_st.proj[i*5] = 1.0f; }
    g_st.rs[7] = 1; g_st.rs[137] = 1;      /* sensible defaults */
    acc_seed();

    memcpy(g_orig, vt, sizeof(g_orig));

    static const struct { int slot; void *fn; const char *name; } hooktab_all[] = {
        { 17, (void*)Hook_Present,               "Present" },
        { 23, (void*)Hook_CreateTexture,         "CreateTexture" },
        { 44, (void*)Hook_SetTransform,          "SetTransform" },
        { 57, (void*)Hook_SetRenderState,        "SetRenderState" },
        { 59, (void*)Hook_CreateStateBlock,      "CreateStateBlock" },
        { 60, (void*)Hook_BeginStateBlock,       "BeginStateBlock" },
        { 61, (void*)Hook_EndStateBlock,         "EndStateBlock" },
        { 65, (void*)Hook_SetTexture,            "SetTexture" },
        { 67, (void*)Hook_SetTextureStageState,  "SetTextureStageState" },
        { 81, (void*)Hook_DrawPrimitive,         "DrawPrimitive" },
        { 82, (void*)Hook_DrawIndexedPrimitive,  "DrawIndexedPrimitive" },
        { 89, (void*)Hook_SetFVF,                "SetFVF" },
        { 92, (void*)Hook_SetVertexShader,       "SetVertexShader" },
        {108, (void*)Hook_SetPixelShader,        "SetPixelShader" },
    };
    static const struct { int slot; void *fn; const char *name; } hooktab_min[] = {
        /* Default set: just what the material decision needs.  The Set* hooks
         * keep the state cache live *and* re-apply our stage 6/7 state while
         * injected, which is what makes the normal map persist. */
        { 17, (void*)Hook_Present,               "Present" },
        { 57, (void*)Hook_SetRenderState,        "SetRenderState" },
        { 65, (void*)Hook_SetTexture,            "SetTexture" },
        { 67, (void*)Hook_SetTextureStageState,  "SetTextureStageState" },
        { 81, (void*)Hook_DrawPrimitive,         "DrawPrimitive" },
        { 82, (void*)Hook_DrawIndexedPrimitive,  "DrawIndexedPrimitive" },
        { 89, (void*)Hook_SetFVF,                "SetFVF" },
    };
    static const struct { int slot; void *fn; const char *name; } hooktab_drawonly[] = {
        /* EXPERIMENTAL (draw_hooks_only=1): no Set* hooks, state is read back
         * with Get* each draw.  Normal maps do not persist in this mode (the
         * engine's own stage 6/7 writes are no longer remapped), so it exists
         * purely for hook-overhead measurements. */
        { 17, (void*)Hook_Present,               "Present" },
        { 81, (void*)Hook_DrawPrimitive,         "DrawPrimitive" },
        { 82, (void*)Hook_DrawIndexedPrimitive,  "DrawIndexedPrimitive" },
    };
    /* Expose hook table for dynamic enable/disable. */
    typedef struct { int slot; void *fn; const char *name; } hookent_t;
    static hookent_t s_hooks[16];
    static int s_nhooks = 0;
    if (g_draw_hooks_only) s_nhooks = (int)(sizeof(hooktab_drawonly)/sizeof(hooktab_drawonly[0]));
    else s_nhooks = g_minimal_hooks ? (int)(sizeof(hooktab_min)/sizeof(hooktab_min[0]))
                                    : (int)(sizeof(hooktab_all)/sizeof(hooktab_all[0]));
    for (int i = 0; i < s_nhooks; i++) {
        int slot; void *fn; const char *name;
        if (g_draw_hooks_only) { slot = hooktab_drawonly[i].slot; fn = hooktab_drawonly[i].fn; name = hooktab_drawonly[i].name; }
        else if (g_minimal_hooks) { slot = hooktab_min[i].slot; fn = hooktab_min[i].fn; name = hooktab_min[i].name; }
        else { slot = hooktab_all[i].slot; fn = hooktab_all[i].fn; name = hooktab_all[i].name; }
        s_hooks[i].slot = slot; s_hooks[i].fn = fn; s_hooks[i].name = name;
    }

    /* Store for install_heavy_hooks/remove_heavy_hooks via globals. */
    g_hook_vt = vt;
    g_hook_n = s_nhooks;
    for (int i = 0; i < s_nhooks; i++) { g_hook_slots[i] = s_hooks[i].slot; g_hook_fns[i] = s_hooks[i].fn; }

    if (g_disable_hooks) {
        plog("  D3D hooks DISABLED by config (disable_hooks=1)\n");
    } else {
        /* Always hook Present (lightweight, per-frame) so F9 works. */
        DWORD op;
        if (VirtualProtect(vt, sizeof(void*) * 119, PAGE_READWRITE, &op)) {
            vt[17] = (void*)Hook_Present;
            VirtualProtect(vt, sizeof(void*) * 119, op, &op);
            FlushInstructionCache(GetCurrentProcess(), vt, sizeof(void*) * 119);
            plog("  hooked vt[17] Present orig=%p\n", g_orig[17]);
        }
        /* Install heavy hooks only when mode != 0 (avoids per-draw overhead at idle). */
        if (g_mode != 0) {
            install_heavy_hooks();
        } else {
            plog("  heavy D3D hooks deferred (mode=0). Press F9 to enable.\n");
        }
    }

    read_config();
    if ((g_minimal_hooks || g_draw_hooks_only) && g_worldlight) {
        plog("INJECT note: minimal/draw-only hooks disable SetTransform hook; forcing worldlight=0\n");
        g_worldlight = 0;
    }
    g_tex_flat  = make_normal_tex(dev, 0);
    g_tex_bump  = make_normal_tex(dev, 1);
    g_tex_check = make_normal_tex(dev, 2);
    for (int i = 0; i < g_nmaps; i++) {
        DWORD crc = 0;
        char full[MAX_PATH];
        g_tex_real[i] = load_real_normal_tex(dev, g_normal_file[i], &crc);
        if (g_tex_real[i]) {
            game_path(full, sizeof(full), g_normal_file[i]);
            if (crc) add_crc_for_map(i, crc);               /* header CRC */
            load_crc_sidecar_for_map(full, i);              /* sidecar CRCs */
            /* also try path as-given (relative) */
            load_crc_sidecar_for_map(g_normal_file[i], i);
        }
    }
    InterlockedExchange(&g_normal_loaded, g_nmaps ? 1 : 0);
    plog("INJECT ready: mode=%d flat=%p bump=%p check=%p nmaps=%d ncrcs=%d\n",
         g_mode, g_tex_flat, g_tex_bump, g_tex_check, g_nmaps, g_ncrc);
    for (int i = 0; i < g_nmaps; i++) {
        int ccount = 0; DWORD first = 0;
        for (int k = 0; k < g_ncrc; k++) if (g_crc_map[k] == i) { if (!ccount) first = g_crc_val[k]; ccount++; }
        plog("INJECT real[%d]=%p file='%s' crcs=%d first=0x%08lx\n", i, g_tex_real[i],
             g_normal_file[i], ccount, (unsigned long)first);
    }
}

/* ------------------------------------------------------------- detours */

static HRESULT WINAPI Detour_CreateDevice(void *self, UINT adapter, DWORD devtype,
                                          HWND hwnd, DWORD flags, void *pp,
                                          void **out)
{
    STAT_INC(g_cd_hits);
    if (hwnd) g_hwnd = hwnd;
    plog("CreateDevice ENTER self=%p adapter=%u type=%lu flags=0x%lx out=%p\n",
         self, adapter, (unsigned long)devtype, (unsigned long)flags, out);
    if (!g_real_cd) { plog("CreateDevice: no trampoline!\n"); return (HRESULT)0x8876086C; }
    HRESULT hr = g_real_cd(self, adapter, devtype, hwnd, flags, pp, out);
    plog("CreateDevice EXIT hr=0x%lx device=%p\n",
         (unsigned long)hr, (SUCCEEDED(hr) && out) ? *out : NULL);
    if (SUCCEEDED(hr) && out && *out) { OnDeviceCaptured("CreateDevice", *out); update_title(); }
    return hr;
}

static HRESULT WINAPI Detour_CreateDeviceEx(void *self, UINT adapter, DWORD devtype,
                                            HWND hwnd, DWORD flags, void *pp,
                                            void *mode, void **out)
{
    STAT_INC(g_cdex_hits);
    if (hwnd) g_hwnd = hwnd;
    plog("CreateDeviceEx ENTER self=%p adapter=%u type=%lu flags=0x%lx out=%p\n",
         self, adapter, (unsigned long)devtype, (unsigned long)flags, out);
    if (!g_real_cdex) { plog("CreateDeviceEx: no trampoline!\n"); return (HRESULT)0x8876086C; }
    HRESULT hr = g_real_cdex(self, adapter, devtype, hwnd, flags, pp, mode, out);
    plog("CreateDeviceEx EXIT hr=0x%lx device=%p\n",
         (unsigned long)hr, (SUCCEEDED(hr) && out) ? *out : NULL);
    if (SUCCEEDED(hr) && out && *out) { OnDeviceCaptured("CreateDeviceEx", *out); update_title(); }
    return hr;
}

/* --------------------------------------------------------- init thread */

static FARPROC (WINAPI *real_GetProcAddress)(HMODULE, LPCSTR);

static DWORD WINAPI InitThread(LPVOID param)
{
    (void)param;
    Sleep(50);

    int already = GetModuleHandleA("d3d9.dll") != NULL;
    HMODULE d3d = GetModuleHandleA("d3d9.dll");
    if (!d3d) d3d = LoadLibraryA("d3d9.dll");
    plog("init: d3d9=%p (already loaded=%d)\n", d3d, already);
    if (!d3d) return 0;
    cache_d3d9(d3d);

    typedef void *(WINAPI *create9_fn)(UINT);
    create9_fn create9 = (create9_fn)real_GetProcAddress(d3d, "Direct3DCreate9");
    plog("init: Direct3DCreate9=%p base=%p size=%lu\n",
         create9, g_d3d9_base, (unsigned long)g_d3d9_size);
    if (!create9) return 0;

    typedef ULONG (WINAPI *rel_fn)(void*);
    for (int attempt = 0; attempt < 25; attempt++) {
        void *fac = create9(D3D_SDK_VERSION_32);
        plog("init: probe factory=%p (attempt %d)\n", fac, attempt);
        if (fac) {
            void **vt = *(void***)fac;
            plog("init: factory vtable=%p vt[16]=%p vt[20]=%p\n", vt, vt[16], vt[20]);
            if (!g_real_cd)
                g_real_cd = (cd_fn)install_inline(vt[16], (void*)Detour_CreateDevice, "CreateDevice");
            if (!g_real_cdex)
                g_real_cdex = (cdex_fn)install_inline(vt[20], (void*)Detour_CreateDeviceEx, "CreateDeviceEx");
            ((rel_fn)vt[2])(fac);
            if (g_real_cd && g_real_cdex) break;
        }
        Sleep(200);
    }
    if (!g_real_cd && !g_real_cdex)
        plog("init: WARNING no inline hooks installed\n");
    return 0;
}


/* Periodic summary of the candidate textures: which ones exist, what they
 * hash to, how many draws each is used by, and its tag-mode colour. */
static void dump_cand_report(void)
{
    out_t o = { g_buf, sizeof(g_buf) };
    if (!(g_log_enabled || g_trace)) return;
    out_fmt(&o, "CANDRPT n=%d sel=%d:", g_ncand, g_sel);
    for (int i = 0; i < g_ncand; i++) {
        texinfo_t *t = g_cand[i];
        char f[32];
        fmt_name(t->fmt, f, sizeof(f));
        if (o.left < 160) { bigdump(g_buf, (size_t)(o.p - g_buf)); o.p = g_buf; o.left = sizeof(g_buf); }
        out_fmt(&o, " [%d]%s %ux%u crc=0x%08lx draws=%ld verts=%ld colour=%s",
                i, f, t->w, t->h, (unsigned long)t->crc, (long)t->draws,
                (long)t->verts, g_cand_colour_name[i % NCANDCOLOUR]);
    }
    out_fmt(&o, "\n");
    bigdump(g_buf, (size_t)(o.p - g_buf));
}

/* Hot-path profile, one line per heartbeat, appended to proxy_profile.txt.
 * Numbers are for the interval since the previous line: 'us' is total time
 * spent in that bucket (so us/10e6 is the fraction of wall time; us/calls is
 * the per-call cost).  Only written when profile=1. */
static void profile_report(void)
{
    static unsigned long long pt[PROF_NB];
    static long pc[PROF_NB];
    if (!g_profile) return;
    char path[MAX_PATH];
    game_path(path, sizeof(path), "proxy_profile.txt");
    FILE *fp = fopen(path, "a");
    if (!fp) return;
    fprintf(fp, "PROF " PROTO_VER " draws=%ld memo[hit=%ld miss=%ld] picks=%ld crc[calls=%ld computes=%ld] sts6=%ld",
            g_prof_draws, g_prof_memo_hit, g_prof_memo_miss, g_prof_picks,
            g_prof_crc_calls, g_prof_crc_computes, g_prof_sts6);
    for (int i = 0; i < PROF_NB; i++) {
        unsigned long long dt = g_prof_ticks[i] - pt[i];
        long dc = g_prof_calls[i] - pc[i];
        double us = g_tsc_hz ? (double)dt * 1e6 / (double)g_tsc_hz : 0.0;
        fprintf(fp, " %s=%.0fus/%ld", g_prof_name[i], us, dc);
        pt[i] = g_prof_ticks[i];
        pc[i] = g_prof_calls[i];
    }
    fprintf(fp, " tsc_hz=%llu fps[", g_tsc_hz);
    int nf = 0;
    for (int m = 0; m < NMODEFPS; m++) {
        if (!g_fps_ms[m]) continue;
        fprintf(fp, "%s%d=%.1f", nf++ ? " " : "", m,
                (double)g_fps_frames[m] * 1000.0 / (double)g_fps_ms[m]);
    }
    fprintf(fp, "%s]\n", nf ? "" : "none");
    fclose(fp);
}

static DWORD WINAPI HeartbeatThread(LPVOID param)
{
    (void)param;
    if (g_profile) {
        /* calibrate the TSC against QPC so the profiler can report microseconds */
        LARGE_INTEGER f, a, b;
        if (QueryPerformanceFrequency(&f) && QueryPerformanceCounter(&a)) {
            unsigned long long t0 = prof_now();
            do { QueryPerformanceCounter(&b); }
            while ((double)(b.QuadPart - a.QuadPart) < 0.005 * (double)f.QuadPart);
            unsigned long long t1 = prof_now();
            double secs = (double)(b.QuadPart - a.QuadPart) / (double)f.QuadPart;
            if (secs > 0.0005) g_tsc_hz = (unsigned long long)((double)(t1 - t0) / secs);
        }
    }
    for (int i = 0; i < 120; i++) {
        Sleep(10000);
        profile_report();
        plog("heartbeat %d: dev=%p draws=%ld prim=%ld idx=%ld mode=%d inj=%d "
             "injdraws=%ld applied=%ld removed=%ld rej[mode=%ld tex=%ld ab=%ld s7=%ld hash=%ld]\n",
             i, g_dev0, g_draws, g_drawprim, g_drawidx, g_mode, g_injected,
             g_inject_draws, g_applied, g_removed, g_rej_mode, g_rej_tex, g_rej_ab, g_rej_s7, g_rej_hash);
    }
    return 0;
}

BOOL WINAPI DllMain(HINSTANCE hinst, DWORD reason, LPVOID reserved)
{
    (void)reserved;
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hinst);
        InitializeCriticalSection(&g_loglock);
        g_loglock_ready = 1;
        HMODULE k32 = GetModuleHandleA("kernel32.dll");
        real_GetProcAddress =
            (FARPROC (WINAPI *)(HMODULE, LPCSTR))GetProcAddress(k32, "GetProcAddress");
        read_log_config_early();
        if (g_log_enabled) {
            /* truncate the log for this run */
            char path[MAX_PATH];
            log_path(path, sizeof(path));
            HANDLE hf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hf != INVALID_HANDLE_VALUE) {
                DWORD w;
                const char *banner = "proxy_winmm.dll loaded OK (dot3-inject prototype " PROTO_VER ")\n";
                WriteFile(hf, banner, (DWORD)strlen(banner), &w, NULL);
                CloseHandle(hf);
            }
        }
        HANDLE h = CreateThread(NULL, 0, InitThread, NULL, 0, NULL);
        if (h) CloseHandle(h);
        h = CreateThread(NULL, 0, HeartbeatThread, NULL, 0, NULL);
        if (h) CloseHandle(h);
    }
    return TRUE;
}
