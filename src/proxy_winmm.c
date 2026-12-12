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

#define LOGNAME "proxy_winmm_loaded.txt"
#define D3D_SDK_VERSION_32 32

#define NSTAGE   8
#define NSTS     33            /* D3DTEXTURESTAGESTATETYPE 1..32           */
#define NRS      224           /* D3DRENDERSTATETYPE 0..223                */
#define NTEXCAT  4096          /* texture catalogue size                   */
#define NSIG     4096          /* distinct material states we remember     */

/* ------------------------------------------------------------------ logging */

static CRITICAL_SECTION g_loglock;
static int g_loglock_ready = 0;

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
static volatile LONG g_rs_hits, g_tex_hits, g_sts_hits, g_draws, g_drawprim,
                     g_drawidx, g_sb_hits, g_fvf_hits, g_shader_hits;
static volatile LONG g_dirty = 1;
static volatile DWORD g_cur_sig = 0;
static volatile LONG g_cur_count = 0;
static int   g_cur_id = -1;

static struct { DWORD sig; int id; } g_sigtab[NSIG];
static int   g_nsig = 0;
static LONG  g_sig_counts[NSIG];

static struct { void *p; int type; DWORD fmt; UINT w, h; DWORD levels; } g_texcat[NTEXCAT];
static int   g_ntexcat = 0;
static volatile LONG g_texcat_full = 0;

static DWORD g_fvf_seen[64];   static int g_nfvf = 0;
static void *g_vs_seen[16];    static int g_nvs = 0;
static void *g_ps_seen[16];    static int g_nps = 0;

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

static void tex_desc(void *p, int *type, DWORD *fmt, UINT *w, UINT *h, DWORD *lv)
{
    *type = -1; *fmt = 0; *w = *h = 0; *lv = 0;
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

    if (g_ntexcat >= NTEXCAT) { InterlockedIncrement(&g_texcat_full); return; }
    int n = g_ntexcat++;
    g_texcat[n].p = p;
    tex_desc(p, &g_texcat[n].type, &g_texcat[n].fmt, &g_texcat[n].w, &g_texcat[n].h,
             &g_texcat[n].levels);
    char f[32];
    fmt_name(g_texcat[n].fmt, f, sizeof(f));
    plog("TEXNEW #%d %p type=%d %s %ux%u levels=%lu\n", n, p, g_texcat[n].type, f,
         g_texcat[n].w, g_texcat[n].h, (unsigned long)g_texcat[n].levels);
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
    if (g_cur_id >= 0) InterlockedIncrement(&g_sig_counts[g_cur_id]);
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
    InterlockedIncrement(&g_draws);
    if (g_cur_id >= 0) sig_count_bump();
}

/* Called immediately before every draw.  The engine re-sets its state between
 * draws only when the material changes, but it does alternate between two
 * materials in places (UI blit / 3D pass), so a "signature changed" test alone
 * would dump the same handful of states thousands of times.  Dump once per
 * *distinct* signature; everything else is only counted. */
static void note_draw_begin(DWORD pt, INT v0, UINT primcount)
{
    if (!InterlockedExchange(&g_dirty, 0)) return;
    InterlockedIncrement(&g_stateswaps);

    DWORD sig = compute_sig();
    if (sig == g_cur_sig && g_cur_id >= 0) return;

    int id = -1;
    for (int i = 0; i < g_nsig; i++)
        if (g_sigtab[i].sig == sig) { id = g_sigtab[i].id; break; }

    if (id < 0) {
        if (g_nsig < NSIG) {
            id = g_nsig++;
            g_sigtab[id].sig = sig;
            g_sigtab[id].id  = id;
            g_cur_sig = sig;
            g_cur_id  = id;
            g_dumps++;
            dump_state(id, sig, g_draws, pt, v0, primcount);
            return;
        }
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
static HRESULT WINAPI Hook_DrawIndexedPrimitive(void *s, DWORD pt, INT bv, UINT mv,
                                                UINT nv, UINT si, UINT pc);

#define ORIG(slot, T) ((T)g_orig[slot])

static HRESULT WINAPI Hook_SetTextureStageState(void *s, DWORD stage, DWORD type, DWORD value)
{
    InterlockedIncrement(&g_sts_hits);
    if (find_dev(s) && stage < NSTAGE && type < NSTS) {
        DWORD old = g_st.sts[stage][type];
        if (old != value) {
            g_st.sts[stage][type] = value;
            acc_change(CAT_STS, (int)(stage * NSTS + type), old, value);
        }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD,DWORD);
    return ((f)g_orig[67])(s, stage, type, value);
}

static HRESULT WINAPI Hook_SetRenderState(void *s, DWORD state, DWORD value)
{
    InterlockedIncrement(&g_rs_hits);
    if (find_dev(s) && state < NRS) {
        DWORD old = g_st.rs[state];
        if (old != value) { g_st.rs[state] = value; acc_change(CAT_RS, (int)state, old, value); }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD,DWORD);
    return ((f)g_orig[57])(s, state, value);
}

static HRESULT WINAPI Hook_SetTexture(void *s, DWORD stage, void *tex)
{
    InterlockedIncrement(&g_tex_hits);
    int mine = find_dev(s) && stage < NSTAGE;
    if (mine) {
        void *old = g_st.tex[stage];
        if (old != tex) {
            g_st.tex[stage] = tex;
            acc_change(CAT_TEX, (int)stage, (uintptr_t)old, (uintptr_t)tex);
        }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD,void*);
    HRESULT hr = ((f)g_orig[65])(s, stage, tex);
    if (mine && tex) texcat_note(tex);
    return hr;
}

static HRESULT WINAPI Hook_SetFVF(void *s, DWORD fvf)
{
    InterlockedIncrement(&g_fvf_hits);
    if (find_dev(s)) {
        DWORD old = g_st.fvf;
        if (old != fvf) { g_st.fvf = fvf; acc_change(CAT_MISC, 0, old, fvf); }
        int seen = 0;
        for (int i = 0; i < g_nfvf; i++) if (g_fvf_seen[i] == fvf) { seen = 1; break; }
        if (!seen && g_nfvf < 64) { g_fvf_seen[g_nfvf++] = fvf; plog("FVF seen: 0x%lx\n", (unsigned long)fvf); }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD);
    return ((f)g_orig[89])(s, fvf);
}

static HRESULT WINAPI Hook_SetVertexShader(void *s, void *sh)
{
    InterlockedIncrement(&g_shader_hits);
    if (find_dev(s)) {
        void *old = g_st.vs;
        if (old != sh) { g_st.vs = sh; acc_change(CAT_MISC, 1, (uintptr_t)old, (uintptr_t)sh); }
        int seen = 0;
        for (int i = 0; i < g_nvs; i++) if (g_vs_seen[i] == sh) { seen = 1; break; }
        if (!seen && g_nvs < 16) { g_vs_seen[g_nvs++] = sh; plog("VS seen: %p\n", sh); }
    }
    typedef HRESULT (WINAPI *f)(void*,void*);
    return ((f)g_orig[92])(s, sh);
}

static HRESULT WINAPI Hook_SetPixelShader(void *s, void *sh)
{
    InterlockedIncrement(&g_shader_hits);
    if (find_dev(s)) {
        void *old = g_st.ps;
        if (old != sh) { g_st.ps = sh; acc_change(CAT_MISC, 2, (uintptr_t)old, (uintptr_t)sh); }
        int seen = 0;
        for (int i = 0; i < g_nps; i++) if (g_ps_seen[i] == sh) { seen = 1; break; }
        if (!seen && g_nps < 16) { g_ps_seen[g_nps++] = sh; plog("PS seen: %p\n", sh); }
    }
    typedef HRESULT (WINAPI *f)(void*,void*);
    return ((f)g_orig[108])(s, sh);
}

static HRESULT WINAPI Hook_SetTransform(void *s, DWORD state, const void *m)
{
    if (find_dev(s) && m) {
        float *dst = NULL;
        if (state == 256) dst = g_st.world;       /* D3DTS_WORLD        */
        else if (state == 2) dst = g_st.view;     /* D3DTS_VIEW         */
        else if (state == 3) dst = g_st.proj;     /* D3DTS_PROJECTION   */
        else if (state >= 256 && state < 259) dst = g_st.world; /* world1..3 -> first */
        if (dst) {
            /* the world matrix changes per object, so it is *not* part of the
               signature; it is just logged with each new material dump */
            memcpy(dst, m, 16 * sizeof(float));
            g_st.world_dirty = 1;
        }
    }
    typedef HRESULT (WINAPI *f)(void*,DWORD,const void*);
    return ((f)g_orig[44])(s, state, m);
}

static HRESULT WINAPI Hook_CreateStateBlock(void *s, DWORD type, void **out)
{
    InterlockedIncrement(&g_sb_hits);
    plog("CreateStateBlock type=%lu\n", (unsigned long)type);
    typedef HRESULT (WINAPI *f)(void*,DWORD,void**);
    return ((f)g_orig[59])(s, type, out);
}

static HRESULT WINAPI Hook_BeginStateBlock(void *s)
{
    InterlockedIncrement(&g_sb_hits);
    plog("BeginStateBlock (state capture may go stale)\n");
    typedef HRESULT (WINAPI *f)(void*);
    return ((f)g_orig[60])(s);
}

static HRESULT WINAPI Hook_EndStateBlock(void *s, void **out)
{
    InterlockedIncrement(&g_sb_hits);
    plog("EndStateBlock\n");
    typedef HRESULT (WINAPI *f)(void*,void**);
    return ((f)g_orig[61])(s, out);
}

static HRESULT WINAPI Hook_DrawPrimitive(void *s, DWORD pt, UINT sv, UINT pc)
{
    InterlockedIncrement(&g_drawprim);
    if (find_dev(s)) { note_pre_draw(); note_draw_begin(pt, (INT)sv, pc); }
    typedef HRESULT (WINAPI *f)(void*,DWORD,UINT,UINT);
    return ((f)g_orig[81])(s, pt, sv, pc);
}

static HRESULT WINAPI Hook_DrawIndexedPrimitive(void *s, DWORD pt, INT bv, UINT mv,
                                                UINT nv, UINT si, UINT pc)
{
    InterlockedIncrement(&g_drawidx);
    if (find_dev(s)) { note_pre_draw(); note_draw_begin(pt, mv, nv); }
    typedef HRESULT (WINAPI *f)(void*,DWORD,INT,UINT,UINT,UINT,UINT);
    return ((f)g_orig[82])(s, pt, bv, mv, nv, si, pc);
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

    static const struct { int slot; void *fn; const char *name; } hooktab[] = {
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
    DWORD op;
    if (VirtualProtect(vt, sizeof(void*) * 119, PAGE_READWRITE, &op)) {
        for (unsigned i = 0; i < sizeof(hooktab)/sizeof(hooktab[0]); i++)
            vt[hooktab[i].slot] = hooktab[i].fn;
        VirtualProtect(vt, sizeof(void*) * 119, op, &op);
        FlushInstructionCache(GetCurrentProcess(), vt, sizeof(void*) * 119);
        for (unsigned i = 0; i < sizeof(hooktab)/sizeof(hooktab[0]); i++)
            plog("  hooked vt[%d] %s orig=%p\n", hooktab[i].slot, hooktab[i].name,
                 g_orig[hooktab[i].slot]);
    } else {
        plog("  VirtualProtect(device vtable) failed (%lu)\n", (unsigned long)GetLastError());
    }
}

/* ------------------------------------------------------------- detours */

static HRESULT WINAPI Detour_CreateDevice(void *self, UINT adapter, DWORD devtype,
                                          HWND hwnd, DWORD flags, void *pp,
                                          void **out)
{
    InterlockedIncrement(&g_cd_hits);
    plog("CreateDevice ENTER self=%p adapter=%u type=%lu flags=0x%lx out=%p\n",
         self, adapter, (unsigned long)devtype, (unsigned long)flags, out);
    if (!g_real_cd) { plog("CreateDevice: no trampoline!\n"); return (HRESULT)0x8876086C; }
    HRESULT hr = g_real_cd(self, adapter, devtype, hwnd, flags, pp, out);
    plog("CreateDevice EXIT hr=0x%lx device=%p\n",
         (unsigned long)hr, (SUCCEEDED(hr) && out) ? *out : NULL);
    if (SUCCEEDED(hr) && out && *out) OnDeviceCaptured("CreateDevice", *out);
    return hr;
}

static HRESULT WINAPI Detour_CreateDeviceEx(void *self, UINT adapter, DWORD devtype,
                                            HWND hwnd, DWORD flags, void *pp,
                                            void *mode, void **out)
{
    InterlockedIncrement(&g_cdex_hits);
    plog("CreateDeviceEx ENTER self=%p adapter=%u type=%lu flags=0x%lx out=%p\n",
         self, adapter, (unsigned long)devtype, (unsigned long)flags, out);
    if (!g_real_cdex) { plog("CreateDeviceEx: no trampoline!\n"); return (HRESULT)0x8876086C; }
    HRESULT hr = g_real_cdex(self, adapter, devtype, hwnd, flags, pp, mode, out);
    plog("CreateDeviceEx EXIT hr=0x%lx device=%p\n",
         (unsigned long)hr, (SUCCEEDED(hr) && out) ? *out : NULL);
    if (SUCCEEDED(hr) && out && *out) OnDeviceCaptured("CreateDeviceEx", *out);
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

static void dump_sigusage(void)
{
    out_t o = { g_buf, sizeof(g_buf) };
    out_fmt(&o, "SIGUSAGE draws=%ld dumps=%d sigs=%d swaps=%ld :",
            g_draws, g_dumps, g_nsig, g_stateswaps);
    for (int i = 0; i < g_nsig; i++) {
        if (!g_sig_counts[i]) continue;
        if (o.left < 64) {                 /* flush a partial line */
            bigdump(g_buf, (size_t)(o.p - g_buf));
            o.p = g_buf; o.left = sizeof(g_buf);
        }
        out_fmt(&o, " #%d=%ld", i, g_sig_counts[i]);
    }
    out_fmt(&o, "\n");
    bigdump(g_buf, (size_t)(o.p - g_buf));
}

static DWORD WINAPI HeartbeatThread(LPVOID param)
{
    (void)param;
    for (int i = 0; i < 60; i++) {
        Sleep(5000);
        plog("heartbeat %d: dev=%p rs=%ld tex=%ld sts=%ld draws=%ld (prim=%ld idx=%ld) "
             "sigs=%d swaps=%ld sb=%ld fvf=%ld shader=%ld texcat=%d\n",
             i, g_dev0, g_rs_hits, g_tex_hits, g_sts_hits, g_draws,
             g_drawprim, g_drawidx, g_nsig, g_stateswaps, g_sb_hits, g_fvf_hits,
             g_shader_hits, g_ntexcat);
        if ((i % 3) == 2) dump_sigusage();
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
        {
            /* truncate the log for this run */
            char path[MAX_PATH];
            log_path(path, sizeof(path));
            HANDLE hf = CreateFileA(path, GENERIC_WRITE, FILE_SHARE_READ, NULL,
                                    CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
            if (hf != INVALID_HANDLE_VALUE) {
                DWORD w;
                const char *banner = "proxy_winmm.dll loaded OK (material-trace build v3)\n";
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
