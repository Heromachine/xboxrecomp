/**
 * Player-facing engine options and their menu page. See d3d8_mods.h.
 *
 * Text is stroked rather than taken from a bitmap: each glyph is a few line
 * segments that the pixel shader turns into round-capped strokes, so it stays
 * smooth at every XBOXRECOMP_RES_SCALE and no font ships with the engine.
 * Coordinates are in the guest's 640x480, whatever the back buffer's size, so
 * the page lines up with the title's menu. The colours were read from
 * Breakdown's frame dumps; they are back-buffer values, past the gamma ramp.
 */
#include "d3d8_internal.h"
#include "d3d8_mods.h"
#include <d3dcompiler.h>
#include <shlobj.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

/* ── Settings ─────────────────────────────────────────────────────── */

typedef enum { MOD_TOGGLE, MOD_LINEAR, MOD_DOUBLING, MOD_CHOICE } ModKind;

typedef struct {
    const char *key;     /* name in mods.ini */
    const char *label;
    const char *about;
    ModKind kind;
    int min, max, step;
} ModItem;

static const ModItem k_items[D3D8_MOD_COUNT] = {
    /* New keys, not BLOOM and FOG: those were toggles, and a saved BLOOM=1
     * would now read as 1%. */
    { "BLOOM_STRENGTH", "BLOOM", "GLOW AROUND BRIGHT LIGHTS. THE ORIGINAL LOOK IS 100%.", MOD_LINEAR, 0, 200, 10 },
    { "FOG_INTENSITY", "FOG INTENSITY", "MOST FOG CAN COVER A SURFACE. ORIGINAL 100%, OFF AT 0%.", MOD_LINEAR, 0, 100, 5 },
    { "FOG_DISTANCE", "FOG DISTANCE", "HOW FAR AWAY FOG BUILDS UP. THE ORIGINAL LOOK IS 100%.", MOD_LINEAR, 50, 300, 25 },
    { "FOG_BRIGHTNESS", "FOG BRIGHTNESS", "LIFTS THE FOG COLOR TOWARD WHITE. THE ORIGINAL IS 0%.", MOD_LINEAR, 0, 100, 5 },
    { "MIPMAPS", "GENERATED MIPMAPS", "SMOOTHS TEXTURES THAT SHIMMER. TEXTURES RELOAD WHEN CHANGED.",
      MOD_TOGGLE, 0, 1, 1 },
    { "ANISO", "ANISOTROPIC FILTER", "KEEPS TEXTURES SHARP AT STEEP ANGLES.", MOD_DOUBLING, 1, 16, 0 },
    /* The runtime's whole range. The Windows launcher's slider sends -72 to +14
     * through XBOXRECOMP_BRIGHTNESS, the default here, and a narrower range
     * clamped its darker settings. */
    { "BRIGHTNESS", "BRIGHTNESS", "BRIGHTENS THE PICTURE, ON TOP OF ADJUST SCREEN.", MOD_LINEAR, -90, 100, 5 },
    { "RESOLUTION", "RESOLUTION", "RENDER SIZE. APPLIES THE NEXT TIME THE GAME STARTS.", MOD_LINEAR, 1, 4, 1 },
    { "FOV", "FIELD OF VIEW", "HOW WIDE THE VIEW IS, IN DEGREES. THE ORIGINAL IS 65.", MOD_LINEAR, 65, 100, 5 },
    { "WIDESCREEN", "WIDESCREEN", "16 BY 9 PICTURE. APPLIES THE NEXT TIME THE GAME STARTS.", MOD_TOGGLE, 0, 1, 1 },
    { "FAST_PICKUPS", "FAST PICKUPS", "FASTER FOOD, GUNS, AMMO. ENEMIES SPEED UP DURING PICKUPS.", MOD_LINEAR, 100, 400, 25 },
    { "BUTTON_LAYOUT", "BUTTON LAYOUT", "SWAPS WHICH BUTTONS DO WHAT. MENUS KEEP THEIR BUTTONS.", MOD_CHOICE, 0, 6, 1 },
    { "GOD_MODE", "GOD MODE", "YOUR HEALTH NEVER DROPS. MEANT FOR TESTING.", MOD_TOGGLE, 0, 1, 1 },
    { "MOUSE_KEYBOARD", "MOUSE AND KEYBOARD", "MOUSE LOOK AND KEYS. CLICK IN THE GAME TO TAKE THE MOUSE.",
      MOD_TOGGLE, 0, 1, 1 },
    { "MOUSE_SENSITIVITY", "MOUSE SENSITIVITY", "HOW FAR THE VIEW TURNS FOR A MOUSE MOVE.", MOD_LINEAR, 1, 20, 1 },
    { "INVERT_MOUSE", "INVERT MOUSE", "PUSHING THE MOUSE FORWARD LOOKS DOWN.", MOD_TOGGLE, 0, 1, 1 },
};

static const char *const k_layout_names[7] = { "ORIGINAL", "TIDY", "SHOOTER", "BRAWLER 3", "TIDY 2", "SHOOTER 2", "BRAWLER 2" };

typedef struct {
    const char *label;
    const char *title;
    const char *about;
    const D3D8ModId *items;
    int count;
} ModCategory;

static const D3D8ModId k_display[] = {
    D3D8_MOD_RESOLUTION, D3D8_MOD_WIDESCREEN, D3D8_MOD_FOV,
    D3D8_MOD_BRIGHTNESS, D3D8_MOD_MIPMAPS, D3D8_MOD_ANISO,
};
static const D3D8ModId k_effects[] = {
    D3D8_MOD_BLOOM, D3D8_MOD_FOG_INTENSITY, D3D8_MOD_FOG_DISTANCE, D3D8_MOD_FOG_BRIGHTNESS,
};
static const D3D8ModId k_gameplay[] = {
    D3D8_MOD_FAST_PICKUPS, D3D8_MOD_BUTTON_LAYOUT, D3D8_MOD_GOD_MODE,
    D3D8_MOD_MOUSE_KEYBOARD, D3D8_MOD_MOUSE_SENSITIVITY, D3D8_MOD_INVERT_MOUSE,
};

#define MOD_CATEGORY_COUNT 3
#define MOD_ROWS(a) a, (int)(sizeof(a) / sizeof((a)[0]))
static const ModCategory k_categories[MOD_CATEGORY_COUNT] = {
    { "DISPLAY", "MODS - DISPLAY", "PICTURE SIZE, VIEW AND TEXTURE QUALITY.", MOD_ROWS(k_display) },
    { "EFFECTS", "MODS - EFFECTS", "BLOOM AND FOG.", MOD_ROWS(k_effects) },
    { "GAMEPLAY", "MODS - GAMEPLAY", "CHANGES TO HOW THE GAME PLAYS.", MOD_ROWS(k_gameplay) },
};

/* The list's last row is an action, not a category. */
#define MOD_RESET_ROW MOD_CATEGORY_COUNT
#define MOD_LIST_ROWS (MOD_CATEGORY_COUNT + 1)

static volatile int g_values[D3D8_MOD_COUNT];
static int g_defaults[D3D8_MOD_COUNT];   /* the values without a mods.ini */

static int env_int(const char *name, int fallback)
{
    const char *e = getenv(name);
    return e && *e ? atoi(e) : fallback;
}

static int clamp_value(D3D8ModId id, int v)
{
    const ModItem *it = &k_items[id];
    if (v < it->min) v = it->min;
    if (v > it->max) v = it->max;
    if (it->kind == MOD_DOUBLING) {     /* down to a power of two */
        int p = 1;
        while (p * 2 <= v) p *= 2;
        v = p;
    }
    return v;
}

static int settings_path(wchar_t *out, size_t count)
{
    const wchar_t *dir = _wgetenv(L"XBOXRECOMP_SAVE_DIR");
    wchar_t base[MAX_PATH];
    if (dir && *dir)
        return swprintf(out, count, L"%ls\\mods.ini", dir) > 0;
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_LOCAL_APPDATA, NULL, 0, base)))
        return 0;
    return swprintf(out, count, L"%ls\\xboxrecomp\\mods.ini", base) > 0;
}

static BOOL CALLBACK settings_load(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    wchar_t path[MAX_PATH * 2];
    FILE *f;
    int i;
    (void)once; (void)param; (void)ctx;

    g_values[D3D8_MOD_BLOOM] = 100;
    g_values[D3D8_MOD_FOG_INTENSITY] = 100;
    g_values[D3D8_MOD_FOG_DISTANCE] = 100;
    g_values[D3D8_MOD_FOG_BRIGHTNESS] = 0;
    g_values[D3D8_MOD_MIPMAPS] = env_int("XBOXRECOMP_TEX_AUTOMIPS", 0) == 1;
    g_values[D3D8_MOD_ANISO] = env_int("XBOXRECOMP_TEX_ANISO", 1);
    g_values[D3D8_MOD_BRIGHTNESS] = env_int("XBOXRECOMP_BRIGHTNESS", 0);
    g_values[D3D8_MOD_RESOLUTION] = env_int("XBOXRECOMP_RES_SCALE", 1);
    g_values[D3D8_MOD_FOV] = 65;
    g_values[D3D8_MOD_WIDESCREEN] = 0;
    g_values[D3D8_MOD_FAST_PICKUPS] = 100;
    g_values[D3D8_MOD_BUTTON_LAYOUT] = 0;
    g_values[D3D8_MOD_GOD_MODE] = 0;
    /* On by default: it replaces the keyboard stand-in, which was always on. */
    g_values[D3D8_MOD_MOUSE_KEYBOARD] = 1;
    g_values[D3D8_MOD_MOUSE_SENSITIVITY] = 10;
    g_values[D3D8_MOD_INVERT_MOUSE] = 0;
    for (i = 0; i < D3D8_MOD_COUNT; i++)
        g_defaults[i] = clamp_value((D3D8ModId)i, g_values[i]);

    f = settings_path(path, sizeof(path) / sizeof(path[0])) ? _wfopen(path, L"r") : NULL;
    if (f) {
        char line[64], key[32];
        int value;
        while (fgets(line, sizeof(line), f)) {
            if (sscanf(line, "%31[^=]=%d", key, &value) != 2)
                continue;
            for (i = 0; i < D3D8_MOD_COUNT; i++)
                if (!strcmp(key, k_items[i].key))
                    g_values[i] = value;
        }
        fclose(f);
    }
    for (i = 0; i < D3D8_MOD_COUNT; i++)
        g_values[i] = clamp_value((D3D8ModId)i, g_values[i]);
    return TRUE;
}

static void settings_ensure_loaded(void)
{
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    InitOnceExecuteOnce(&once, settings_load, NULL, NULL);
}

static void settings_save(void)
{
    wchar_t path[MAX_PATH * 2];
    FILE *f = settings_path(path, sizeof(path) / sizeof(path[0])) ? _wfopen(path, L"w") : NULL;
    int i;
    if (!f) {
        fprintf(stderr, "[MODS] could not write mods.ini\n");
        return;
    }
    for (i = 0; i < D3D8_MOD_COUNT; i++)
        fprintf(f, "%s=%d\n", k_items[i].key, g_values[i]);
    fclose(f);
}

int d3d8_mods_get(D3D8ModId id)
{
    settings_ensure_loaded();
    return g_values[id];
}

int d3d8_mods_widescreen(void)
{
    static int latched = -1;
    if (latched < 0)
        latched = d3d8_mods_get(D3D8_MOD_WIDESCREEN);
    return latched;
}

#define MODS_CAMERA_GRACE_MS 1000
static volatile LONGLONG g_camera_built_ms;
static volatile int g_in_gameplay;

void d3d8_mods_note_gameplay_camera(void)
{
    g_camera_built_ms = (LONGLONG)GetTickCount64();
    g_in_gameplay = 1;
}

void d3d8_mods_note_camera_built(void)
{
    g_camera_built_ms = (LONGLONG)GetTickCount64();
}

int d3d8_mods_wide_view(void)
{
    if (!d3d8_mods_widescreen())
        return 0;
    if ((LONGLONG)GetTickCount64() - g_camera_built_ms > MODS_CAMERA_GRACE_MS)
        g_in_gameplay = 0;
    return g_in_gameplay;
}

/* ── Menu state ───────────────────────────────────────────────────── */

/* Wall time, not frames: the flip runs several times per displayed frame, and
 * not in step with the title's menu state. */
#define MODS_LIST_GRACE_MS 150
static volatile LONGLONG g_list_seen_ms;
static volatile int g_row_focus;
static volatile int g_page_open;
static volatile int g_page_row;
static volatile int g_page_category;    /* below zero: the list of categories */

void d3d8_mods_list_seen(void)
{
    g_list_seen_ms = (LONGLONG)GetTickCount64();
}

void d3d8_mods_set_row_focus(int focused)
{
    g_row_focus = focused;
}

void d3d8_mods_open_page(void)
{
    settings_ensure_loaded();
    g_page_category = -1;
    g_page_row = 0;
    g_page_open = 1;
    fprintf(stderr, "[MODS] page open\n");
}

int d3d8_mods_page_open(void)
{
    return g_page_open;
}

static int step_value(D3D8ModId id, int direction)
{
    const ModItem *it = &k_items[id];
    int old = g_values[id], v;
    if (it->kind == MOD_TOGGLE)
        v = !old;
    else if (it->kind == MOD_DOUBLING)
        v = direction > 0 ? old * 2 : old / 2;
    else if (it->kind == MOD_CHOICE)    /* wraps, so A alone reaches every choice */
        v = old + direction > it->max ? it->min : old + direction < it->min ? it->max : old + direction;
    else
        v = old + direction * it->step;
    v = clamp_value(id, v);
    if (v == old)
        return 0;
    g_values[id] = v;
    fprintf(stderr, "[MODS] %s = %d\n", it->key, v);
    settings_save();
    return 1;
}

static void reset_values(void)
{
    int i;
    for (i = 0; i < D3D8_MOD_COUNT; i++)
        g_values[i] = g_defaults[i];
    fprintf(stderr, "[MODS] reset to defaults\n");
    settings_save();
}

static D3D8ModsSound list_input(unsigned buttons)
{
    int row = g_page_row;
    if (buttons & D3D8_MODS_BACK) {
        g_page_open = 0;
        return D3D8_MODS_SOUND_BACK;
    }
    if (buttons & D3D8_MODS_UP) {
        g_page_row = row > 0 ? row - 1 : MOD_LIST_ROWS - 1;
        return D3D8_MODS_SOUND_MOVE;
    }
    if (buttons & D3D8_MODS_DOWN) {
        g_page_row = row < MOD_LIST_ROWS - 1 ? row + 1 : 0;
        return D3D8_MODS_SOUND_MOVE;
    }
    if (!(buttons & D3D8_MODS_ACCEPT))
        return D3D8_MODS_SOUND_NONE;
    if (row == MOD_RESET_ROW) {
        reset_values();
    } else {
        g_page_row = 0;
        g_page_category = row;
    }
    return D3D8_MODS_SOUND_ACCEPT;
}

static D3D8ModsSound category_input(unsigned buttons, const ModCategory *c)
{
    int row = g_page_row;
    D3D8ModId id = c->items[row];
    if (buttons & D3D8_MODS_BACK) {
        int back_to = g_page_category;
        g_page_category = -1;
        g_page_row = back_to;
        return D3D8_MODS_SOUND_BACK;
    }
    if (buttons & D3D8_MODS_UP) {
        g_page_row = row > 0 ? row - 1 : c->count - 1;
        return D3D8_MODS_SOUND_MOVE;
    }
    if (buttons & D3D8_MODS_DOWN) {
        g_page_row = row < c->count - 1 ? row + 1 : 0;
        return D3D8_MODS_SOUND_MOVE;
    }
    if (buttons & (D3D8_MODS_LEFT | D3D8_MODS_RIGHT))
        return step_value(id, buttons & D3D8_MODS_RIGHT ? 1 : -1)
               ? D3D8_MODS_SOUND_MOVE : D3D8_MODS_SOUND_NONE;
    if ((buttons & D3D8_MODS_ACCEPT) && (k_items[id].kind == MOD_TOGGLE || k_items[id].kind == MOD_CHOICE)) {
        step_value(id, 1);
        return D3D8_MODS_SOUND_ACCEPT;
    }
    return D3D8_MODS_SOUND_NONE;
}

D3D8ModsSound d3d8_mods_input(unsigned buttons)
{
    int category = g_page_category;
    return category < 0 ? list_input(buttons) : category_input(buttons, &k_categories[category]);
}

/* ── Stroked font ─────────────────────────────────────────────────── */

/* A glyph is pairs of digits, x (0-4) then y (0-6, downward), joined by lines;
 * ';' lifts the pen. */
static const char *glyph_strokes(char c)
{
    static const char *const letters[26] = {
        "060110304146;0343", "06003041423303;3344453606", "4130100105163645",
        "00304145360600", "40000646;0333", "400006;0333", "41301001051636454323",
        "0006;4046;0343", "1030;2026;1636", "4045361605", "0006;400346", "000646",
        "0600234046", "06004640", "103041453616050110", "06003041423303",
        "103041453616050110;2546", "06003041423303;2346", "413010010213334445361605",
        "0040;2026", "000516364540", "002640", "0016233640", "0046;4006",
        "002340;2326", "00400646",
    };
    static const char *const digits[10] = {
        "103041453616050110", "112026;1636", "01103041420646", "01103041423313;334445361605",
        "36300343", "400003334445361605", "4130100105163645443303", "004016",
        "13334241301001021304051636454433", "4313020110304145361605",
    };
    if (c >= 'A' && c <= 'Z') return letters[c - 'A'];
    if (c >= '0' && c <= '9') return digits[c - '0'];
    switch (c) {
    case '+': return "0343;2125";
    case '-': return "0343";
    case '%': return "4006;1011;3536";
    case '.': return "2626";
    case ',': return "2526";
    default:  return "";
    }
}

/* ── Drawing ──────────────────────────────────────────────────────── */

typedef struct {
    float x, y;
    float r, g, b, a;
    float ax, ay, bx, by;
    float radius;       /* below zero: a flat rectangle */
} ModVertex;

#define MOD_MAX_VERTS 18000

static ModVertex g_verts[MOD_MAX_VERTS];
static int g_nverts;

static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11InputLayout *g_layout;
static ID3D11Buffer *g_vb;
static ID3D11BlendState *g_blend;
static ID3D11DepthStencilState *g_depth;
static ID3D11RasterizerState *g_raster;
static int g_init_failed;

static const char k_mods_hlsl[] =
    "struct VI { float2 pos : POSITION; float4 col : COLOR; float4 seg : TEXCOORD0; float rad : TEXCOORD1; };\n"
    "struct VO { float4 pos : SV_Position; float2 p : TEXCOORD2; float4 col : COLOR;\n"
    "            float4 seg : TEXCOORD0; float rad : TEXCOORD1; };\n"
    "VO vs_main(VI i) {\n"
    "    VO o;\n"
    "    o.pos = float4(i.pos.x / 320.0 - 1.0, 1.0 - i.pos.y / 240.0, 0.0, 1.0);\n"
    "    o.p = i.pos; o.col = i.col; o.seg = i.seg; o.rad = i.rad;\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VO i) : SV_Target {\n"
    "    if (i.rad < 0.0) return i.col;\n"
    "    float2 pa = i.p - i.seg.xy, ba = i.seg.zw - i.seg.xy;\n"
    "    float len = dot(ba, ba);\n"
    "    float h = len > 0.0 ? saturate(dot(pa, ba) / len) : 0.0;\n"
    "    float d = length(pa - ba * h);\n"
    "    float aa = max(fwidth(d), 0.001);\n"
    "    float a = saturate((i.rad - d) / aa + 0.5);\n"
    "    return float4(i.col.rgb, i.col.a * a);\n"
    "}\n";

static int compile_shader(const char *entry, const char *target, ID3DBlob **code)
{
    ID3DBlob *err = NULL;
    HRESULT hr = D3DCompile(k_mods_hlsl, sizeof(k_mods_hlsl) - 1, "d3d8_mods", NULL, NULL,
                            entry, target, 0, 0, code, &err);
    if (FAILED(hr)) {
        fprintf(stderr, "[MODS] %s compile failed: %s\n", entry,
                err ? (char *)ID3D10Blob_GetBufferPointer(err) : "?");
        if (err) ID3D10Blob_Release(err);
        return 0;
    }
    return 1;
}

static int draw_init(void)
{
    static const D3D11_INPUT_ELEMENT_DESC layout[] = {
        { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 24, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 40, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    ID3D11Device *dev = d3d8_GetD3D11Device();
    ID3DBlob *code = NULL;
    D3D11_BUFFER_DESC bd;
    D3D11_BLEND_DESC bl;
    D3D11_DEPTH_STENCIL_DESC ds;
    D3D11_RASTERIZER_DESC rs;
    HRESULT hr;

    if (g_vs && g_ps && g_layout && g_vb && g_blend && g_depth && g_raster)
        return 1;
    if (g_init_failed || !dev)
        return 0;
    g_init_failed = 1;   /* cleared on success */

    if (!compile_shader("vs_main", "vs_5_0", &code))
        return 0;
    hr = ID3D11Device_CreateVertexShader(dev, ID3D10Blob_GetBufferPointer(code),
                                         ID3D10Blob_GetBufferSize(code), NULL, &g_vs);
    if (SUCCEEDED(hr))
        hr = ID3D11Device_CreateInputLayout(dev, layout, 4, ID3D10Blob_GetBufferPointer(code),
                                            ID3D10Blob_GetBufferSize(code), &g_layout);
    ID3D10Blob_Release(code);
    if (FAILED(hr) || !compile_shader("ps_main", "ps_5_0", &code))
        return 0;
    hr = ID3D11Device_CreatePixelShader(dev, ID3D10Blob_GetBufferPointer(code),
                                        ID3D10Blob_GetBufferSize(code), NULL, &g_ps);
    ID3D10Blob_Release(code);
    if (FAILED(hr))
        return 0;

    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(g_verts);
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    memset(&bl, 0, sizeof(bl));
    bl.RenderTarget[0].BlendEnable = TRUE;
    bl.RenderTarget[0].SrcBlend = bl.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_SRC_ALPHA;
    bl.RenderTarget[0].DestBlend = bl.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    bl.RenderTarget[0].BlendOp = bl.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
    bl.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    memset(&ds, 0, sizeof(ds));
    ds.DepthFunc = D3D11_COMPARISON_ALWAYS;
    memset(&rs, 0, sizeof(rs));
    rs.FillMode = D3D11_FILL_SOLID;
    rs.CullMode = D3D11_CULL_NONE;
    if (FAILED(ID3D11Device_CreateBuffer(dev, &bd, NULL, &g_vb)) ||
        FAILED(ID3D11Device_CreateBlendState(dev, &bl, &g_blend)) ||
        FAILED(ID3D11Device_CreateDepthStencilState(dev, &ds, &g_depth)) ||
        FAILED(ID3D11Device_CreateRasterizerState(dev, &rs, &g_raster)))
        return 0;
    g_init_failed = 0;
    return 1;
}

typedef struct { float r, g, b; } ModColor;

#define RGB8(r, g, b) { (r) / 255.0f, (g) / 255.0f, (b) / 255.0f }
static const ModColor k_row_edge = RGB8(2, 2, 2);
static const ModColor k_row_fill = RGB8(13, 13, 13);
static const ModColor k_row_on = RGB8(77, 18, 0);
static const ModColor k_panel = RGB8(6, 6, 6);
static const ModColor k_head_fill = RGB8(17, 5, 0);
static const ModColor k_head_text = RGB8(110, 30, 8);
static const ModColor k_text_dim = RGB8(83, 83, 83);
static const ModColor k_text_on = RGB8(240, 235, 230);
static const ModColor k_text_about = RGB8(150, 150, 150);
static const ModColor k_track = RGB8(45, 45, 45);

static void push_quad(float x0, float y0, float x1, float y1, ModColor c,
                      float ax, float ay, float bx, float by, float radius)
{
    static const unsigned char corners[6] = { 0, 1, 2, 2, 1, 3 };
    int i;
    if (g_nverts + 6 > MOD_MAX_VERTS)
        return;
    for (i = 0; i < 6; i++) {
        ModVertex *v = &g_verts[g_nverts++];
        v->x = corners[i] & 1 ? x1 : x0;
        v->y = corners[i] & 2 ? y1 : y0;
        v->r = c.r; v->g = c.g; v->b = c.b; v->a = 1.0f;
        v->ax = ax; v->ay = ay; v->bx = bx; v->by = by;
        v->radius = radius;
    }
}

static void rect(float x0, float y0, float x1, float y1, ModColor c)
{
    push_quad(x0, y0, x1, y1, c, 0, 0, 0, 0, -1.0f);
}

static void stroke(float ax, float ay, float bx, float by, float radius, ModColor c)
{
    float pad = radius + 1.5f;
    push_quad((ax < bx ? ax : bx) - pad, (ay < by ? ay : by) - pad,
              (ax > bx ? ax : bx) + pad, (ay > by ? ay : by) + pad,
              c, ax, ay, bx, by, radius);
}

typedef struct { float sx, sy, gap, radius; } ModFont;

static const ModFont k_font_row = { 2.5f, 1.85f, 3.5f, 0.95f };
static const ModFont k_font_about = { 1.55f, 1.3f, 2.3f, 0.65f };

static float text_width(const char *s, const ModFont *f)
{
    size_t n = strlen(s);
    return n ? n * (4.0f * f->sx + f->gap) - f->gap : 0.0f;
}

/* y is the vertical middle of the capitals. */
static void text(float x, float y, const char *s, const ModFont *f, ModColor c)
{
    float top = y - 3.0f * f->sy;
    for (; *s; s++, x += 4.0f * f->sx + f->gap) {
        const char *p = glyph_strokes(*s);
        int pen = 0;
        float lx = 0, ly = 0;
        while (*p) {
            float px, py;
            if (*p == ';') {
                pen = 0;
                p++;
                continue;
            }
            px = x + (p[0] - '0') * f->sx;
            py = top + (p[1] - '0') * f->sy;
            if (pen)
                stroke(lx, ly, px, py, f->radius, c);
            lx = px;
            ly = py;
            pen = 1;
            p += 2;
        }
    }
}

static void text_centered(float y, const char *s, const ModFont *f, ModColor c)
{
    text(321.0f - text_width(s, f) * 0.5f, y, s, f, c);
}

/* The title's rows: 28 apart, the fill inside a one-pixel-plus edge. */
static void row_bar(float top, int focused)
{
    rect(69, top - 2, 573, top + 22, k_row_edge);
    rect(71, top, 571, top + 21, focused ? k_row_on : k_row_fill);
}

static void value_text(D3D8ModId id, char *out, size_t n)
{
    int v = g_values[id];
    switch (id) {
    case D3D8_MOD_BLOOM:
    case D3D8_MOD_FOG_INTENSITY:
    case D3D8_MOD_FOG_DISTANCE:
    case D3D8_MOD_FOG_BRIGHTNESS:
        snprintf(out, n, "%d%%", v);
        break;
    case D3D8_MOD_ANISO:
        if (v <= 1) snprintf(out, n, "OFF");
        else snprintf(out, n, "%dX", v);
        break;
    case D3D8_MOD_BRIGHTNESS:
        snprintf(out, n, v > 0 ? "+%d" : "%d", v);
        break;
    case D3D8_MOD_RESOLUTION:
        snprintf(out, n, "%dX", v);
        break;
    case D3D8_MOD_FOV:
    case D3D8_MOD_MOUSE_SENSITIVITY:
        snprintf(out, n, "%d", v);
        break;
    case D3D8_MOD_FAST_PICKUPS:
        if (v <= 100) snprintf(out, n, "OFF");
        else snprintf(out, n, "%d%%", v);
        break;
    case D3D8_MOD_BUTTON_LAYOUT:
        snprintf(out, n, "%s", k_layout_names[v]);
        break;
    default:
        snprintf(out, n, "%s", v ? "ON" : "OFF");
        break;
    }
}

/* A slider's knob as a fraction of its track. A doubling value moves evenly
 * by step, not by amount. */
static float slider_position(D3D8ModId id)
{
    const ModItem *it = &k_items[id];
    int v = g_values[id];
    if (it->kind == MOD_DOUBLING) {
        int steps = 0, at = 0, p;
        for (p = it->min; p < it->max; p *= 2) {
            steps++;
            if (p < v) at++;
        }
        return steps ? (float)at / steps : 0.0f;
    }
    return (float)(v - it->min) / (float)(it->max - it->min);
}

/* Input may move the row between the draw's reads, so each page limits its own. */
static void build_list(int row)
{
    int i;

    if (row >= MOD_LIST_ROWS)
        row = MOD_LIST_ROWS - 1;
    rect(62, 146, 580, 410, k_panel);
    rect(66, 116, 576, 137, k_head_fill);
    text_centered(126.5f, "MODS", &k_font_row, k_head_text);
    for (i = 0; i < MOD_LIST_ROWS; i++) {
        int on = i == row;
        /* One empty row keeps the reset apart from the categories. */
        float top = 151.0f + (i == MOD_RESET_ROW ? i + 1 : i) * 20.0f;
        row_bar(top, on);
        text_centered(top + 10.5f, i == MOD_RESET_ROW ? "SET TO DEFAULTS" : k_categories[i].label,
                      &k_font_row, on ? k_text_on : k_text_dim);
    }
    text_centered(403, row == MOD_RESET_ROW ? "RETURNS EVERY MOD TO ITS DEFAULT." : k_categories[row].about,
                  &k_font_about, k_text_about);
}

static void build_category(const ModCategory *c, int row)
{
    char value[16];
    int i;

    if (row >= c->count)
        row = c->count - 1;
    rect(62, 146, 580, 410, k_panel);
    rect(66, 116, 576, 137, k_head_fill);
    text_centered(126.5f, c->title, &k_font_row, k_head_text);
    for (i = 0; i < c->count; i++) {
        D3D8ModId id = c->items[i];
        const ModItem *it = &k_items[id];
        int on = i == row;
        float top = 151.0f + i * 20.0f, mid = top + 10.5f;
        ModColor ink = on ? k_text_on : k_text_dim;

        row_bar(top, on);
        text(84, mid, it->label, &k_font_row, ink);
        value_text(id, value, sizeof(value));
        if (it->kind == MOD_TOGGLE || it->kind == MOD_CHOICE) {
            text(558 - text_width(value, &k_font_row), mid, value, &k_font_row, ink);
        } else {
            float x0 = 368, x1 = 490, knob = x0 + (x1 - x0) * slider_position(id);
            stroke(x0, mid, x1, mid, 1.3f, on ? k_text_dim : k_track);
            stroke(x0, mid, knob, mid, 1.3f, ink);
            stroke(knob, mid, knob, mid, 4.5f, ink);
            text(558 - text_width(value, &k_font_row), mid, value, &k_font_row, ink);
        }
    }
    text_centered(403, k_items[c->items[row]].about, &k_font_about, k_text_about);
}

static void build_page(void)
{
    int category = g_page_category;
    int row = g_page_row;
    if (category < 0)
        build_list(row);
    else
        build_category(&k_categories[category], row);
}

static void build_row(void)
{
    int on = g_row_focus;
    row_bar(263, on);
    text_centered(273.5f, "MODS", &k_font_row, on ? k_text_on : k_text_dim);
    if (on) {
        /* The title's line for the row it last had stays up; cover it. */
        rect(62, 288, 580, 345, k_panel);
        text_centered(328, "CHANGE GRAPHICS AND GAMEPLAY MODS.", &k_font_about, k_text_about);
    }
}

void d3d8_mods_draw(struct ID3D11RenderTargetView *rtv, unsigned x, unsigned width, unsigned height)
{
    ID3D11DeviceContext *ctx = d3d8_GetD3D11Context();
    D3D11_MAPPED_SUBRESOURCE map;
    D3D11_VIEWPORT vp;
    UINT stride = sizeof(ModVertex), offset = 0;
    float blend_factor[4] = { 1, 1, 1, 1 };
    ID3D11VertexShader *old_vs = NULL;
    ID3D11InputLayout *old_layout = NULL;
    ID3D11Buffer *old_vb = NULL;
    UINT old_stride = 0, old_offset = 0;
    D3D11_PRIMITIVE_TOPOLOGY old_topology;

    if ((LONGLONG)GetTickCount64() - g_list_seen_ms > MODS_LIST_GRACE_MS) {
        g_page_open = 0;
        g_row_focus = 0;
        return;
    }
    if (!ctx || !rtv || !draw_init())
        return;

    g_nverts = 0;
    if (g_page_open)
        build_page();
    else
        build_row();

    if (FAILED(ID3D11DeviceContext_Map(ctx, (ID3D11Resource *)g_vb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)))
        return;
    memcpy(map.pData, g_verts, (size_t)g_nverts * sizeof(ModVertex));
    ID3D11DeviceContext_Unmap(ctx, (ID3D11Resource *)g_vb, 0);

    ID3D11DeviceContext_VSGetShader(ctx, &old_vs, NULL, NULL);
    ID3D11DeviceContext_IAGetInputLayout(ctx, &old_layout);
    ID3D11DeviceContext_IAGetVertexBuffers(ctx, 0, 1, &old_vb, &old_stride, &old_offset);
    ID3D11DeviceContext_IAGetPrimitiveTopology(ctx, &old_topology);

    vp.TopLeftX = (float)x;
    vp.TopLeftY = 0.0f;
    vp.Width = (float)width;
    vp.Height = (float)height;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 1, (ID3D11RenderTargetView **)&rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(ctx, 1, &vp);
    ID3D11DeviceContext_OMSetBlendState(ctx, g_blend, blend_factor, 0xFFFFFFFF);
    ID3D11DeviceContext_OMSetDepthStencilState(ctx, g_depth, 0);
    ID3D11DeviceContext_RSSetState(ctx, g_raster);
    ID3D11DeviceContext_IASetInputLayout(ctx, g_layout);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &g_vb, &stride, &offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(ctx, g_ps, NULL, 0);
    ID3D11DeviceContext_Draw(ctx, (UINT)g_nverts, 0);

    /* The translator keeps these cached across a flip, so it gets them back.
     * The caller resets the render targets it tracks. */
    {
        ID3D11PixelShader *null_ps = NULL;
        ID3D11DeviceContext_PSSetShader(ctx, null_ps, NULL, 0);
    }
    ID3D11DeviceContext_VSSetShader(ctx, old_vs, NULL, 0);
    ID3D11DeviceContext_IASetInputLayout(ctx, old_layout);
    ID3D11DeviceContext_IASetVertexBuffers(ctx, 0, 1, &old_vb, &old_stride, &old_offset);
    ID3D11DeviceContext_IASetPrimitiveTopology(ctx, old_topology);
    ID3D11DeviceContext_OMSetRenderTargets(ctx, 0, NULL, NULL);
    if (old_vs) ID3D11VertexShader_Release(old_vs);
    if (old_layout) ID3D11InputLayout_Release(old_layout);
    if (old_vb) ID3D11Buffer_Release(old_vb);
}
