#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "raylib.h"
#include "renderer.h"

#include "../game/rules.h"

#if defined(PLATFORM_WEB)
#include <emscripten/emscripten.h>
#define SHADER_DIR "assets/shaders/glsl100"
#else
#define SHADER_DIR "assets/shaders/glsl330"
#endif

#define LOG_CAP          128
#define LOG_TEXT_LEN     96
#define LOG_BOX_ROWS     6
#define LOG_MODAL_ROWS   14
#define DEED_W           240
#define DEED_H           300
#define DICE_ANIM_DUR    0.68f
#define BG_SHADER_COUNT  6
#define WEB_MAX_FIELDS   8
#define TOKEN_ANIM_CAP   32

static const char *BG_NAMES[BG_SHADER_COUNT] = {
    "Swirl", "Radial", "None", "Vortex", "Plasma", "Caustics"
};

static const Color TOKEN_COLORS[] = {
    { 254,  95,  85, 255 },   // coral red
    {  79, 168, 245, 255 },   // soft sky blue
    {  75, 194, 146, 255 },   // mint emerald
    { 243, 185,  88, 255 },   // warm amber-gold
    { 180, 142, 173, 255 },   // muted lilac
    {  41, 188, 199, 255 },   // cyan
    { 214,  69, 132, 255 },   // pink
    { 120,  87,  54, 255 },   // brown
    { 250, 250, 250, 255 },   // white
    {  60,  60,  60, 255 },   // near-black
    { 255, 127,  39, 255 },   // orange
    { 128, 255,   0, 255 },   // lime
    {   0, 128, 255, 255 },   // azure
    { 200, 200, 255, 255 },   // lavender
    { 255, 160, 190, 255 },   // rose
    { 160, 255, 160, 255 },   // mint
};

typedef struct {
    char   text[LOG_TEXT_LEN];
    Color  color;
} LogLine;

typedef struct {
    int   active;
    int   from_sq;
    int   to_sq;
    int   steps;        // >0 forward tiles, <0 backward tiles, 0 = direct arc (jail)
    float progress;     // <0 = waiting for dice bounce, >=0 = animating
    float step_dur;     // seconds per tile hop (or total duration if steps == 0)
    int   has_next;     // queued direct arc (e.g. landed on Go To Jail)
    int   next_to_sq;
} TokenAnim;

typedef struct {
    Rectangle rc;
    char     *buf;
    size_t    cap;
    int       numeric;
    int       allow_space;
} WebInputField;

struct Renderer {
    RenderTexture2D post;      // bg + world composite for CRT pass
    RenderTexture2D bgRt;      // background swirl cache
    RenderTexture2D boardRt;   // cached static board (squares, labels, houses)
    RenderTexture2D deedRt;    // offscreen deed card for dissolve shader
    Shader bgShader;
    Shader crtShader;
    Shader dissolveShader;
    Font    font;              // 24px UI/prompt font
    Font    fontSmall;         // 18px board label font
    Font    fontTitle;         // 36px headings
    int     custom_font, custom_font_small, custom_font_title;
    int     locBgTime, locBgCol1, locBgCol2, locBgCol3,
            locBgContrast, locBgSpin, locBgPattern,
            locBgPrevPattern, locBgBlend;
    int     locCrtRes, locCrtTime, locCrtIntensity, locCrtGlitch;
    int     locDisVal, locDisTime, locDisSize, locDisCol1, locDisCol2;
    float   crt_intensity;
    float   glitch;
    uint16_t local_seat;
    double  time;
    float   dt;

    int     bg_pattern;
    int     bg_prev_pattern;
    float   bg_blend;          // 0..1 crossfade transition

    // board & deed RT caches
    int      board_cache_valid;
    int      board_cache_inspect;
    int      board_cache_w, board_cache_h;
    Ownership *board_cache_own;
    int      board_cache_nsq;
    int      deed_cache_sq;
    uint32_t deed_cache_seq;

    // dice roll animation
    float   dice_anim;
    float   dice_settle_glow;
    uint8_t dice_shown[2];
    int     dice_predicted;   // local client roll animation started before host ack

    // deed card 3D transition & dissolve animation
    int     deed_cur_sq;
    float   deed_vis;
    float   deed_flip;
    int     dissolve_sq;
    float   dissolve_t;

    // event log ring (scroll offset 0 = pinned to newest entries)
    LogLine   log[LOG_CAP];
    int       log_count;
    int       log_offset;
    int       log_dragging;
    int       log_modal_offset;
    int       log_touch_active;
    int       log_touch_moved;
    int       log_touch_was_down;
    double    log_touch_time;
    float     log_touch_start_y;
    int       log_touch_start_off;
    Rectangle log_box_rect;
    Rectangle log_modal_rect;
    Rectangle dice_box_rect;
    float     secondary_anim;   // 0 = secondary row hidden, 1 = shown
    int       layout_cells;     // cells per board edge for HUD layout

    // token travel animation (visual only; GameState remains authoritative)
    TokenAnim token_anim[TOKEN_ANIM_CAP];
    int       token_sq[TOKEN_ANIM_CAP];

    // web soft-keyboard input registration
    WebInputField web_fields[WEB_MAX_FIELDS];
    int           num_web_fields;
    int           web_active_idx;

    // incoming-trade notice: shown centered for 5 seconds on arrival
    uint32_t trade_prompt_id;
    double   trade_prompt_until;

    // deed card hit rect (for click-outside dismissal) and PH_BUY dismiss seq
    Rectangle deed_rect;
    int       deed_shown;
    uint32_t  deed_hidden_seq;

    // last-drawn panel rects for click-outside dismissal
    Rectangle trade_rect;
    Rectangle confirm_rect;
    Rectangle controls_rect;

    // reusable scratch buffers (avoid O(P^2) / O(rows*S) scans)
    int *tok_scratch;       // 4 * tok_cap ints
    int  tok_cap;
    int *trade_sq_cache;
    int  trade_sq_cap;
};

static Renderer *g_web_renderer = NULL;

static float clampf(float v, float lo, float hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

static float ease_out_cubic(float t)
{
    float u = 1.0f - clampf(t, 0.0f, 1.0f);
    return 1.0f - u * u * u;
}

static const char *resolve_asset(const char *rel, char *buf, size_t cap)
{
    if (FileExists(rel)) return rel;
    snprintf(buf, cap, "monopoly/%s", rel);
    if (FileExists(buf)) return buf;
    snprintf(buf, cap, "%s%s", GetApplicationDirectory(), rel);
    if (FileExists(buf)) return buf;
    snprintf(buf, cap, "%s../%s", GetApplicationDirectory(), rel);
    if (FileExists(buf)) return buf;
    return rel;
}

static void web_register_field(Renderer *r, Rectangle rc, char *buf, size_t cap,
                               int numeric, int allow_space)
{
#if defined(PLATFORM_WEB)
    if (!r || !buf || cap == 0 || r->num_web_fields >= WEB_MAX_FIELDS) return;
    r->web_fields[r->num_web_fields++] = (WebInputField){
        .rc = rc, .buf = buf, .cap = cap,
        .numeric = numeric, .allow_space = allow_space
    };
#else
    (void)r; (void)rc; (void)buf; (void)cap; (void)numeric; (void)allow_space;
#endif
}

#if defined(PLATFORM_WEB)
EMSCRIPTEN_KEEPALIVE
void mono_web_resize(int w, int h)
{
    if (w < 320) w = 320;
    if (h < 320) h = 320;
    if (IsWindowReady()) SetWindowSize(w, h);
}

EMSCRIPTEN_KEEPALIVE
int mono_web_tap(float x, float y)
{
    Renderer *r = g_web_renderer;
    if (!r) return 0;
    for (int i = 0; i < r->num_web_fields; i++) {
        if (CheckCollisionPointRec((Vector2){ x, y }, r->web_fields[i].rc)) {
            r->web_active_idx = i;
            return r->web_fields[i].numeric ? 2 : 1;
        }
    }
    r->web_active_idx = -1;
    return 0;
}

EMSCRIPTEN_KEEPALIVE
const char *mono_web_get_text(void)
{
    Renderer *r = g_web_renderer;
    if (!r || r->web_active_idx < 0 || r->web_active_idx >= r->num_web_fields)
        return "";
    return r->web_fields[r->web_active_idx].buf;
}

EMSCRIPTEN_KEEPALIVE
void mono_web_set_text(const char *s)
{
    Renderer *r = g_web_renderer;
    if (!r || !s || r->web_active_idx < 0 || r->web_active_idx >= r->num_web_fields)
        return;
    WebInputField *f = &r->web_fields[r->web_active_idx];
    size_t o = 0;
    for (size_t i = 0; s[i] && o + 1 < f->cap; i++) {
        unsigned char c = (unsigned char)s[i];
        if (f->numeric) {
            if (c >= '0' && c <= '9') f->buf[o++] = (char)c;
        } else if (c >= 32 && c < 127 && (f->allow_space || c != ' ')) {
            f->buf[o++] = (char)c;
        }
    }
    f->buf[o] = '\0';
}
#endif

static void alloc_screen_rts(Renderer *r, int w, int h)
{
    if (w < 64) w = 64;
    if (h < 64) h = 64;
    if (r->post.id != 0) UnloadRenderTexture(r->post);
    if (r->bgRt.id != 0) UnloadRenderTexture(r->bgRt);

    r->post = LoadRenderTexture(w, h);
    int bw = w / 2, bh = h / 2;
    if (bw < 320) bw = 320;
    if (bh < 240) bh = 240;
    r->bgRt = LoadRenderTexture(bw, bh);
    SetTextureFilter(r->bgRt.texture, TEXTURE_FILTER_BILINEAR);
    SetTextureWrap(r->bgRt.texture, TEXTURE_WRAP_CLAMP);

    float res[2] = { (float)w, (float)h };
    SetShaderValue(r->crtShader, r->locCrtRes, res, SHADER_UNIFORM_VEC2);
    r->board_cache_valid = 0;
}

Renderer *renderer_create(int width, int height, const char *title,
                          MonoStatus *err)
{
    if (err) *err = MONO_OK;
    if (width <= 0) width = 1280;
    if (height <= 0) height = 720;

    SetConfigFlags(FLAG_WINDOW_RESIZABLE);
    InitWindow(width, height, title ? title : "Monopoly");
    if (!IsWindowReady()) {
        if (err) *err = MONO_ENOTSUP;
        return NULL;
    }
    SetExitKey(0);
    SetTargetFPS(60);

    Renderer *r = calloc(1, sizeof *r);
    if (!r) {
        CloseWindow();
        if (err) *err = MONO_ENOMEM;
        return NULL;
    }

    int curW = GetScreenWidth();
    int curH = GetScreenHeight();
    if (curW <= 0) curW = width;
    if (curH <= 0) curH = height;

    char path[512], rbuf[512];
    snprintf(path, sizeof path, SHADER_DIR "/bg.fs");
    r->bgShader = LoadShader(NULL, resolve_asset(path, rbuf, sizeof rbuf));
    snprintf(path, sizeof path, SHADER_DIR "/crt.fs");
    r->crtShader = LoadShader(NULL, resolve_asset(path, rbuf, sizeof rbuf));
    snprintf(path, sizeof path, SHADER_DIR "/dissolve.fs");
    r->dissolveShader = LoadShader(NULL, resolve_asset(path, rbuf, sizeof rbuf));

    if (r->bgShader.id == 0 || r->crtShader.id == 0) {
        if (r->bgShader.id != 0) UnloadShader(r->bgShader);
        if (r->crtShader.id != 0) UnloadShader(r->crtShader);
        if (r->dissolveShader.id != 0) UnloadShader(r->dissolveShader);
        CloseWindow();
        free(r);
        if (err) *err = MONO_ENOTSUP;
        return NULL;
    }

    r->locBgTime        = GetShaderLocation(r->bgShader, "uTime");
    r->locBgCol1        = GetShaderLocation(r->bgShader, "uCol1");
    r->locBgCol2        = GetShaderLocation(r->bgShader, "uCol2");
    r->locBgCol3        = GetShaderLocation(r->bgShader, "uCol3");
    r->locBgContrast    = GetShaderLocation(r->bgShader, "uContrast");
    r->locBgSpin        = GetShaderLocation(r->bgShader, "uSpin");
    r->locBgPattern     = GetShaderLocation(r->bgShader, "uPattern");
    r->locBgPrevPattern = GetShaderLocation(r->bgShader, "uPrevPattern");
    r->locBgBlend       = GetShaderLocation(r->bgShader, "uBlend");
    r->locCrtRes        = GetShaderLocation(r->crtShader, "uResolution");
    r->locCrtTime       = GetShaderLocation(r->crtShader, "uTime");
    r->locCrtIntensity  = GetShaderLocation(r->crtShader, "uIntensity");
    r->locCrtGlitch     = GetShaderLocation(r->crtShader, "uGlitch");

    alloc_screen_rts(r, curW, curH);
    r->boardRt = LoadRenderTexture(curW, curH);
    r->deedRt  = LoadRenderTexture(DEED_W, DEED_H);
    r->deed_cur_sq = -1;
    r->deed_cache_sq = -1;
    r->dissolve_sq = -1;
    r->web_active_idx = -1;
    for (int i = 0; i < TOKEN_ANIM_CAP; i++) r->token_sq[i] = -1;
    r->bg_blend = 1.0f;

    if (r->dissolveShader.id != 0) {
        r->locDisVal  = GetShaderLocation(r->dissolveShader, "uDissolve");
        r->locDisTime = GetShaderLocation(r->dissolveShader, "uTime");
        r->locDisSize = GetShaderLocation(r->dissolveShader, "uCardSize");
        r->locDisCol1 = GetShaderLocation(r->dissolveShader, "uBurnCol1");
        r->locDisCol2 = GetShaderLocation(r->dissolveShader, "uBurnCol2");
        float csize[2] = { (float)DEED_W, (float)DEED_H };
        float b1[4] = { 1.0f, 0.72f, 0.18f, 1.0f };
        float b2[4] = { 0.86f, 0.22f, 0.08f, 1.0f };
        SetShaderValue(r->dissolveShader, r->locDisSize, csize, SHADER_UNIFORM_VEC2);
        SetShaderValue(r->dissolveShader, r->locDisCol1, b1, SHADER_UNIFORM_VEC4);
        SetShaderValue(r->dissolveShader, r->locDisCol2, b2, SHADER_UNIFORM_VEC4);
    }

    // default palette: deep blue base, teal and gold accents
    SetShaderValue(r->bgShader, r->locBgCol1, (float[3]){ 0.047f, 0.071f, 0.125f }, SHADER_UNIFORM_VEC3);
    SetShaderValue(r->bgShader, r->locBgCol2, (float[3]){ 0.090f, 0.282f, 0.353f }, SHADER_UNIFORM_VEC3);
    SetShaderValue(r->bgShader, r->locBgCol3, (float[3]){ 0.478f, 0.361f, 0.102f }, SHADER_UNIFORM_VEC3);
    float contrast = 2.0f, spin = 0.25f;
    SetShaderValue(r->bgShader, r->locBgContrast, &contrast, SHADER_UNIFORM_FLOAT);
    SetShaderValue(r->bgShader, r->locBgSpin, &spin, SHADER_UNIFORM_FLOAT);
    SetShaderValue(r->bgShader, r->locBgPattern, &r->bg_pattern, SHADER_UNIFORM_INT);
    SetShaderValue(r->bgShader, r->locBgPrevPattern, &r->bg_prev_pattern, SHADER_UNIFORM_INT);
    SetShaderValue(r->bgShader, r->locBgBlend, &r->bg_blend, SHADER_UNIFORM_FLOAT);

#if defined(PLATFORM_WEB)
    // Keep text sharp by default on mobile/web; C toggles CRT back on.
    r->crt_intensity = 0.0f;
#else
    r->crt_intensity = 0.15f;
#endif

    const char *font_path = resolve_asset("assets/fonts/ChakraPetch-Bold.ttf", rbuf, sizeof rbuf);
    if (!FileExists(font_path))
        font_path = resolve_asset("assets/fonts/ChakraPetch-Regular.ttf", rbuf, sizeof rbuf);
    if (!FileExists(font_path))
        font_path = resolve_asset("assets/fonts/mono.ttf", rbuf, sizeof rbuf);
    r->font = LoadFontEx(font_path, 24, NULL, 0);
    if (r->font.texture.id == 0) r->font = GetFontDefault();
    else r->custom_font = 1;
    SetTextureFilter(r->font.texture, TEXTURE_FILTER_BILINEAR);

    r->fontSmall = LoadFontEx(font_path, 18, NULL, 0);
    if (r->fontSmall.texture.id == 0) r->fontSmall = r->font;
    else r->custom_font_small = 1;
    SetTextureFilter(r->fontSmall.texture, TEXTURE_FILTER_BILINEAR);

    r->fontTitle = LoadFontEx(font_path, 36, NULL, 0);
    if (r->fontTitle.texture.id == 0) r->fontTitle = r->font;
    else r->custom_font_title = 1;
    SetTextureFilter(r->fontTitle.texture, TEXTURE_FILTER_BILINEAR);

    r->local_seat = 0;
    r->layout_cells = 11;
    g_web_renderer = r;
    return r;
}

void renderer_set_bg_pattern(Renderer *r, int pattern)
{
    if (!r) return;
    int next = ((pattern % BG_SHADER_COUNT) + BG_SHADER_COUNT) % BG_SHADER_COUNT;
    if (next == r->bg_pattern) return;
    r->bg_prev_pattern = r->bg_pattern;
    r->bg_pattern = next;
    r->bg_blend = 0.0f;
}

void renderer_cycle_bg_pattern(Renderer *r)
{
    if (!r) return;
    renderer_set_bg_pattern(r, (r->bg_pattern + 1) % BG_SHADER_COUNT);
}

const char *renderer_bg_pattern_name(const Renderer *r)
{
    if (!r) return BG_NAMES[0];
    return BG_NAMES[r->bg_pattern % BG_SHADER_COUNT];
}

void renderer_apply_board_look(Renderer *r, const Board *b)
{
    if (!r || !b) return;
    const BoardLook *L = &b->look;
    float c1[3] = { ((L->col1 >> 16) & 0xFF) / 255.0f,
                    ((L->col1 >> 8) & 0xFF) / 255.0f,
                    (L->col1 & 0xFF) / 255.0f };
    float c2[3] = { ((L->col2 >> 16) & 0xFF) / 255.0f,
                    ((L->col2 >> 8) & 0xFF) / 255.0f,
                    (L->col2 & 0xFF) / 255.0f };
    float c3[3] = { ((L->col3 >> 16) & 0xFF) / 255.0f,
                    ((L->col3 >> 8) & 0xFF) / 255.0f,
                    (L->col3 & 0xFF) / 255.0f };
    SetShaderValue(r->bgShader, r->locBgCol1, c1, SHADER_UNIFORM_VEC3);
    SetShaderValue(r->bgShader, r->locBgCol2, c2, SHADER_UNIFORM_VEC3);
    SetShaderValue(r->bgShader, r->locBgCol3, c3, SHADER_UNIFORM_VEC3);
    float contrast = L->contrast >= 1.0f ? L->contrast : 2.0f;
    float spin = L->spin > 1.0f ? 1.0f : L->spin;
    SetShaderValue(r->bgShader, r->locBgContrast, &contrast, SHADER_UNIFORM_FLOAT);
    SetShaderValue(r->bgShader, r->locBgSpin, &spin, SHADER_UNIFORM_FLOAT);
    renderer_set_bg_pattern(r, L->pattern < BG_SHADER_COUNT ? L->pattern : 0);
}

void renderer_destroy(Renderer *r)
{
    if (!r) return;
    if (g_web_renderer == r) g_web_renderer = NULL;
    UnloadRenderTexture(r->post);
    UnloadRenderTexture(r->bgRt);
    UnloadRenderTexture(r->boardRt);
    UnloadRenderTexture(r->deedRt);
    UnloadShader(r->bgShader);
    UnloadShader(r->crtShader);
    if (r->dissolveShader.id != 0) UnloadShader(r->dissolveShader);
    if (r->custom_font) UnloadFont(r->font);
    if (r->custom_font_small) UnloadFont(r->fontSmall);
    if (r->custom_font_title) UnloadFont(r->fontTitle);
    free(r->tok_scratch);
    free(r->trade_sq_cache);
    free(r->board_cache_own);
    CloseWindow();
    free(r);
}

void renderer_toggle_crt(Renderer *r)
{
    if (!r) return;
    r->crt_intensity = (r->crt_intensity > 0.01f) ? 0.0f : 0.15f;
}

int renderer_should_close(const Renderer *r)
{
    return r ? WindowShouldClose() : 1;
}

MonoStatus renderer_begin(Renderer *r)
{
    if (!r) return MONO_EINVAL;
    r->time = GetTime();
    r->dt = GetFrameTime();
    if (r->dt <= 0.0f || r->dt > 0.1f) r->dt = 1.0f / 60.0f;
    r->num_web_fields = 0;

    int W = GetScreenWidth();
    int H = GetScreenHeight();
    if (W > 0 && H > 0 && (W != r->post.texture.width || H != r->post.texture.height)) {
        alloc_screen_rts(r, W, H);
    }

    if (r->bg_blend < 1.0f) {
        r->bg_blend += r->dt * 1.15f;
        if (r->bg_blend > 1.0f) r->bg_blend = 1.0f;
    }
    if (r->dice_anim > 0.0f) {
        r->dice_anim -= r->dt;
        if (r->dice_anim < 0.0f) r->dice_anim = 0.0f;
    }
    if (r->dice_settle_glow > 0.0f && r->dice_anim <= 0.0f) {
        r->dice_settle_glow -= r->dt * 1.6f;
        if (r->dice_settle_glow < 0.0f) r->dice_settle_glow = 0.0f;
    }
    if (r->deed_flip > 0.0f) {
        r->deed_flip -= r->dt * 4.5f;
        if (r->deed_flip < 0.0f) r->deed_flip = 0.0f;
    }
    if (r->dissolve_sq >= 0) {
        r->dissolve_t += r->dt * 0.95f;
        if (r->dissolve_t >= 1.0f) {
            r->dissolve_sq = -1;
            r->dissolve_t = 0.0f;
        }
    }
    for (int i = 0; i < TOKEN_ANIM_CAP; i++) {
        TokenAnim *ta = &r->token_anim[i];
        if (!ta->active) continue;
        ta->progress += r->dt;
        int abs_steps = ta->steps < 0 ? -ta->steps : ta->steps;
        float total = (abs_steps > 0) ? (float)abs_steps * ta->step_dur : ta->step_dur;
        if (ta->progress >= total) {
            r->token_sq[i] = ta->to_sq;
            if (ta->has_next) {
                ta->from_sq = ta->to_sq;
                ta->to_sq = ta->next_to_sq;
                ta->steps = 0;
                ta->progress = 0.0f;
                ta->step_dur = 0.36f;
                ta->has_next = 0;
            } else {
                ta->active = 0;
            }
        }
    }

    BeginTextureMode(r->bgRt);
    float t = (float)r->time;
    SetShaderValue(r->bgShader, r->locBgTime, &t, SHADER_UNIFORM_FLOAT);
    SetShaderValue(r->bgShader, r->locBgPattern, &r->bg_pattern, SHADER_UNIFORM_INT);
    SetShaderValue(r->bgShader, r->locBgPrevPattern, &r->bg_prev_pattern, SHADER_UNIFORM_INT);
    SetShaderValue(r->bgShader, r->locBgBlend, &r->bg_blend, SHADER_UNIFORM_FLOAT);
    BeginShaderMode(r->bgShader);
    DrawRectangle(0, 0, r->bgRt.texture.width, r->bgRt.texture.height, WHITE);
    EndShaderMode();
    EndTextureMode();

    BeginTextureMode(r->post);
    Rectangle bgSrc = { 0, 0, (float)r->bgRt.texture.width, -(float)r->bgRt.texture.height };
    Rectangle bgDst = { 0, 0, (float)r->post.texture.width, (float)r->post.texture.height };
    DrawTexturePro(r->bgRt.texture, bgSrc, bgDst, (Vector2){ 0, 0 }, 0.0f, WHITE);
    return MONO_OK;
}

MonoStatus renderer_end(Renderer *r)
{
    if (!r) return MONO_EINVAL;
    EndTextureMode();

    BeginDrawing();
    ClearBackground(BLACK);

    Rectangle srcPost   = { 0, 0, (float)r->post.texture.width, -(float)r->post.texture.height };
    Rectangle dstScreen = { 0, 0, (float)GetScreenWidth(), (float)GetScreenHeight() };

    if (r->crt_intensity > 0.001f || r->glitch > 0.001f) {
        float t = (float)r->time;
        float intensity = r->crt_intensity;
        float glitch = r->glitch;
        SetShaderValue(r->crtShader, r->locCrtTime, &t, SHADER_UNIFORM_FLOAT);
        SetShaderValue(r->crtShader, r->locCrtIntensity, &intensity, SHADER_UNIFORM_FLOAT);
        SetShaderValue(r->crtShader, r->locCrtGlitch, &glitch, SHADER_UNIFORM_FLOAT);

        BeginShaderMode(r->crtShader);
        DrawTexturePro(r->post.texture, srcPost, dstScreen, (Vector2){ 0, 0 }, 0.0f, WHITE);
        EndShaderMode();
    } else {
        DrawTexturePro(r->post.texture, srcPost, dstScreen, (Vector2){ 0, 0 }, 0.0f, WHITE);
    }

    EndDrawing();

    r->glitch *= 0.9f;
    if (r->glitch < 0.01f) r->glitch = 0.0f;
    return MONO_OK;
}

// --- text & UI primitives ---------------------------------------------------

static Font pick_font(Renderer *r, float size)
{
    if (size >= 30.0f) return r->fontTitle;
    if (size >= 20.5f) return r->font;
    return r->fontSmall;
}

// Largest font size <= max_size that fits the given text inside maxw x maxh.
// Handles up to three newline-separated lines (matching wrap_text()).
static float text_fit_size(Renderer *r, const char *text, float maxw, float maxh,
                           float max_size, float min_size)
{
    if (!r || !text || !text[0]) return max_size;
    if (max_size < min_size) max_size = min_size;
    if (maxw < 1.0f) maxw = 1.0f;
    if (maxh < 1.0f) maxh = 1.0f;

    int lines = 1;
    for (const char *p = text; *p; p++)
        if (*p == '\n') lines++;
    if (lines > 3) lines = 3;

    for (float s = max_size; s >= min_size; s -= 0.5f) {
        Font f = pick_font(r, s);
        const char *p = text;
        int ok = 1;
        char buf[160];
        for (int l = 0; l < lines; l++) {
            size_t n = 0;
            while (*p && *p != '\n' && n + 1 < sizeof buf)
                buf[n++] = *p++;
            if (*p == '\n') p++;
            buf[n] = '\0';
            Vector2 ts = MeasureTextEx(f, buf, s, 1.0f);
            if (ts.x > maxw || ts.y > maxh) { ok = 0; break; }
        }
        if (ok && (float)lines * (s + 1.0f) <= maxh) return s;
    }
    return min_size;
}

static float button_fit_size(Renderer *r, const char *label, Rectangle rc)
{
    float maxh = rc.height - 4.0f;
    float start = clampf(rc.height * 0.56f, 10.0f, 26.0f);
    return text_fit_size(r, label, rc.width - 8.0f, maxh, start, 9.0f);
}

static void draw_text_crisp(Font font, const char *text, Vector2 pos,
                            float size, Color color)
{
    if (color.r == 255 && color.g == 255 && color.b == 255)
        color = (Color){ 244, 238, 224, 255 };
    Vector2 p = { (float)(int)(pos.x + 0.5f), (float)(int)(pos.y + 0.5f) };
    Color sh = Fade(BLACK, 0.85f);
    DrawTextEx(font, text, (Vector2){ p.x + 2.0f, p.y + 3.0f }, size, 1.0f, sh);
    DrawTextEx(font, text, (Vector2){ p.x + 1.0f, p.y + 2.0f }, size, 1.0f, sh);
    // Slight horizontal overstrike makes monospace strokes noticeably bolder.
    DrawTextEx(font, text, (Vector2){ p.x + 0.8f, p.y }, size, 1.0f, color);
    DrawTextEx(font, text, p, size, 1.0f, color);
}

static void draw_text_paper(Font font, const char *text, Vector2 pos,
                            float size, Color color)
{
    Vector2 p = { (float)(int)(pos.x + 0.5f), (float)(int)(pos.y + 0.5f) };
    DrawTextEx(font, text, (Vector2){ p.x + 0.8f, p.y }, size, 1.0f, color);
    DrawTextEx(font, text, p, size, 1.0f, color);
}

static Color fade_col(Color c, float a)
{
    float f = clampf(a, 0.0f, 1.0f);
    c.a = (unsigned char)((float)c.a * f);
    return c;
}

static int draw_button_ex(Renderer *r, Rectangle rc, const char *label,
                          float font_size, Color base_col, Color border_col,
                          int enabled, float alpha)
{
    (void)font_size;
    if (alpha <= 0.001f) return 0;
    float fs = button_fit_size(r, label, rc);
    Vector2 mp = GetMousePosition();
    int hov = enabled && CheckCollisionPointRec(mp, rc);
    float lift = hov ? -2.0f : 0.0f;

    DrawRectangleRounded((Rectangle){ rc.x + 2, rc.y + 4, rc.width, rc.height },
                         0.22f, 6, Fade(BLACK, 0.55f * alpha));
    Color fill = !enabled ? (Color){ 45, 53, 59, 210 }
               : hov ? ColorBrightness(base_col, 0.18f) : base_col;
    DrawRectangleRounded((Rectangle){ rc.x, rc.y + lift, rc.width, rc.height },
                         0.22f, 6, fade_col(fill, alpha));
    DrawRectangleRoundedLinesEx((Rectangle){ rc.x, rc.y + lift, rc.width, rc.height },
                                0.22f, 6, hov ? 2.0f : 1.5f,
                                fade_col(enabled ? (hov ? (Color){ 244, 238, 224, 255 }
                                                         : border_col)
                                                 : (Color){ 125, 138, 145, 255 },
                                         alpha));

    Font f = pick_font(r, fs);
    Vector2 ts = MeasureTextEx(f, label, fs, 1.0f);
    draw_text_crisp(f, label,
                    (Vector2){ rc.x + (rc.width - ts.x) * 0.5f,
                               rc.y + lift + (rc.height - ts.y) * 0.5f },
                    fs,
                    fade_col(enabled ? (Color){ 244, 238, 224, 255 }
                                     : (Color){ 150, 162, 168, 255 }, alpha));

    return hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

static int draw_button_sz(Renderer *r, Rectangle rc, const char *label,
                          float font_size, Color base_col, Color border_col,
                          int enabled)
{
    (void)font_size;
    return draw_button_ex(r, rc, label, 0.0f, base_col, border_col,
                          enabled, 1.0f);
}

static int draw_button_fit(Renderer *r, Rectangle rc, const char *label,
                           float max_font, Color base_col, Color border_col,
                           int enabled, float alpha)
{
    (void)max_font;
    return draw_button_ex(r, rc, label, 0.0f, base_col, border_col, enabled, alpha);
}

static int draw_button(Renderer *r, Rectangle rc, const char *label,
                       Color base_col, Color border_col, int enabled)
{
    return draw_button_sz(r, rc, label, 21.0f, base_col, border_col, enabled);
}

// --- main screen & lobby ----------------------------------------------------

static void text_edit_buf(char *buf, size_t cap, int allow_space)
{
    int ch;
    while ((ch = GetCharPressed()) > 0) {
        if (ch >= 32 && ch < 127 && (allow_space || ch != ' ')) {
            size_t len = strlen(buf);
            if (len + 1 < cap) {
                buf[len] = (char)ch;
                buf[len + 1] = '\0';
            }
        }
    }
    if (IsKeyPressed(KEY_BACKSPACE)) {
        size_t len = strlen(buf);
        if (len > 0) buf[len - 1] = '\0';
    }
}

static void draw_input_field(Renderer *r, Rectangle rc, const char *label,
                             const char *value, int focused, const char *placeholder)
{
    if (label && label[0])
        draw_text_crisp(r->fontSmall, label, (Vector2){ rc.x, rc.y - 21.0f },
                        18.0f, LIGHTGRAY);
    DrawRectangleRounded(rc, 0.16f, 4, (Color){ 35, 44, 51, 235 });
    DrawRectangleRoundedLinesEx(rc, 0.16f, 4, focused ? 2.0f : 1.0f,
                                focused ? GOLD : Fade(WHITE, 0.4f));
    const char *show = (value && value[0]) ? value : placeholder;
    Color col = (value && value[0]) ? WHITE : GRAY;
    draw_text_crisp(r->font, show, (Vector2){ rc.x + 12, rc.y + 8 }, 22.0f, col);
    if (focused && ((int)(r->time * 2.0) % 2 == 0)) {
        Vector2 ts = MeasureTextEx(r->font, value ? value : "", 22.0f, 1.0f);
        DrawRectangle((int)(rc.x + 14 + ts.x), (int)(rc.y + 8), 2, 22, GOLD);
    }
}

#define MENU_CASH_MIN   500
#define MENU_CASH_MAX   5000
#define MENU_CASH_STEP  100

static int  draw_slider(Rectangle rc, int32_t *val, int32_t lo, int32_t hi,
                        int32_t step, int enabled);
static void text_edit_digits(char *buf, size_t cap);
static void draw_text_fit(Renderer *r, const char *text, Vector2 pos,
                          float maxw, float size, Color col);

static void draw_house_rules_panel(Renderer *r, RendererMenuState *m,
                                   float px, float py, float pw)
{
    draw_text_crisp(r->fontSmall, "House Rules",
                    (Vector2){ px + 24.0f, py }, 18.0f, SKYBLUE);
    float colW = (pw - 56.0f) * 0.5f;
    float y = py + 24.0f;

    if (m->mode == 1 || (m->mode == 3 && m->browser_view == 1)) {
        draw_text_crisp(r->fontSmall, "Lobby Cap",
                        (Vector2){ px + 24.0f, y + 7.0f }, 17.0f, LIGHTGRAY);
        Rectangle capRc = { px + pw - 24.0f - 102.0f, y, 102.0f, 34.0f };
        int cap = m->max_players;
        if (cap < 2) cap = 2;
        m->max_players = cap;
        draw_input_field(r, capRc, "", m->max_players_text,
                         m->max_players_focus, "8");
        web_register_field(r, capRc, m->max_players_text,
                           sizeof m->max_players_text, 1, 0);
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
            CheckCollisionPointRec(GetMousePosition(), capRc)) {
            m->max_players_focus = 1;
            m->start_cash_focus = 0;
            m->focus = -1;
        }
        if (m->max_players_focus) {
            text_edit_digits(m->max_players_text, sizeof m->max_players_text);
            if (m->max_players_text[0]) {
                int v = atoi(m->max_players_text);
                if (v < 2) v = 2;
                m->max_players = v;
            }
        } else {
            snprintf(m->max_players_text, sizeof m->max_players_text, "%d",
                     m->max_players);
        }
        y += 40.0f;
    }

    draw_text_crisp(r->fontSmall, "Start Cash",
                    (Vector2){ px + 24.0f, y + 7.0f }, 17.0f, LIGHTGRAY);
    Rectangle sliderRc = { px + 118.0f, y + 4.0f, pw - 48.0f - 208.0f, 26.0f };
    Rectangle entryRc  = { px + pw - 24.0f - 102.0f, y, 102.0f, 34.0f };

    int32_t cash = m->start_cash;
    int changed = draw_slider(sliderRc, &cash, MENU_CASH_MIN, MENU_CASH_MAX,
                              MENU_CASH_STEP, 1);
    m->start_cash = cash;
    if (changed)
        snprintf(m->start_cash_text, sizeof m->start_cash_text, "%d", cash);

    draw_input_field(r, entryRc, "", m->start_cash_text, m->start_cash_focus, "1500");
    web_register_field(r, entryRc, m->start_cash_text, sizeof m->start_cash_text, 1, 0);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
        CheckCollisionPointRec(GetMousePosition(), entryRc)) {
        m->start_cash_focus = 1;
        m->max_players_focus = 0;
        m->focus = -1;
    }
    if (m->start_cash_focus) {
        text_edit_digits(m->start_cash_text, sizeof m->start_cash_text);
        if (m->start_cash_text[0]) {
            int v = atoi(m->start_cash_text);
            if (v < MENU_CASH_MIN) v = MENU_CASH_MIN;
            if (v > MENU_CASH_MAX) v = MENU_CASH_MAX;
            m->start_cash = v;
        }
    } else {
        snprintf(m->start_cash_text, sizeof m->start_cash_text, "%d", m->start_cash);
    }

    y += 42.0f;
    if (draw_button_sz(r, (Rectangle){ px + 24.0f, y, colW, 34.0f },
                       TextFormat("Mortgage: %s", m->allow_mortgage ? "ON" : "OFF"), 17.0f,
                       m->allow_mortgage ? (Color){ 36, 98, 66, 240 } : (Color){ 88, 40, 44, 240 },
                       m->allow_mortgage ? GOLD : GRAY, 1)) {
        m->allow_mortgage = !m->allow_mortgage;
    }

    if (draw_button_sz(r, (Rectangle){ px + 32.0f + colW, y, colW, 34.0f },
                       TextFormat("Jail Rent: %s", m->rent_in_jail ? "ON" : "OFF"), 17.0f,
                       m->rent_in_jail ? (Color){ 36, 98, 66, 240 } : (Color){ 88, 40, 44, 240 },
                       m->rent_in_jail ? GOLD : GRAY, 1)) {
        m->rent_in_jail = !m->rent_in_jail;
    }

    y += 40.0f;
    if (draw_button_sz(r, (Rectangle){ px + 24.0f, y, colW, 34.0f },
                       TextFormat("Auctions: %s", m->auction_on ? "ON" : "OFF"), 17.0f,
                       m->auction_on ? (Color){ 36, 98, 66, 240 } : (Color){ 88, 40, 44, 240 },
                       m->auction_on ? GOLD : GRAY, 1)) {
        m->auction_on = !m->auction_on;
    }

    if (draw_button_sz(r, (Rectangle){ px + 32.0f + colW, y, colW, 34.0f },
                       TextFormat("Vacation: %s", m->vacation_pot ? "ON" : "OFF"), 17.0f,
                       m->vacation_pot ? (Color){ 36, 98, 66, 240 } : (Color){ 88, 40, 44, 240 },
                       m->vacation_pot ? GOLD : GRAY, 1)) {
        m->vacation_pot = !m->vacation_pot;
    }

    y += 40.0f;
    if (m->board_count < 1) m->board_count = 1;
    if (m->board_sel < 0) m->board_sel = 0;
    if (m->board_sel >= m->board_count) m->board_sel = m->board_count - 1;
    if (draw_button_sz(r, (Rectangle){ px + 24.0f, y, 34.0f, 34.0f },
                       "<", 18.0f, (Color){ 32, 46, 70, 240 }, GOLD, 1)) {
        m->board_sel = (m->board_sel + m->board_count - 1) % m->board_count;
    }
    if (draw_button_sz(r, (Rectangle){ px + pw - 58.0f, y, 34.0f, 34.0f },
                       ">", 18.0f, (Color){ 32, 46, 70, 240 }, GOLD, 1)) {
        m->board_sel = (m->board_sel + 1) % m->board_count;
    }
    const char *bn = m->board_names[m->board_sel][0]
                   ? m->board_names[m->board_sel] : "Classic";
    draw_text_crisp(r->fontSmall, TextFormat("Board: %s", bn),
                    (Vector2){ px + 68.0f, y + 8.0f }, 18.0f, YELLOW);
}

static int draw_create_room_modal(Renderer *r, RendererMenuState *m)
{
    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.58f));

    float pw = 560.0f, ph = 520.0f;
    if (pw > W - 28.0f) pw = W - 28.0f;
    if (ph > H - 24.0f) ph = H - 24.0f;
    float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.05f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph },
                         0.05f, 8, (Color){ 35, 44, 51, 248 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph },
                                0.05f, 8, 2.0f, GOLD);

    draw_text_crisp(r->font, "CREATE ROOM",
                    (Vector2){ px + 24.0f, py + 14.0f }, 24.0f, GOLD);
    if (draw_button_sz(r, (Rectangle){ px + pw - 44.0f, py + 10.0f, 32.0f, 30.0f },
                       "X", 17.0f, (Color){ 110, 44, 48, 255 }, RED, 1)) {
        m->browser_view = 0;
        m->focus = 0;
        return 0;
    }

    Rectangle nameRc = { px + 24.0f, py + 86.0f, pw - 48.0f, 40.0f };
    draw_input_field(r, nameRc, "Room Name", m->room_name,
                     m->focus == 2, "Room");
    web_register_field(r, nameRc, m->room_name, sizeof m->room_name, 0, 1);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
        CheckCollisionPointRec(GetMousePosition(), nameRc)) {
        m->focus = 2;
        m->start_cash_focus = 0;
        m->max_players_focus = 0;
    }
    if (IsKeyPressed(KEY_TAB)) {
        m->focus = (m->focus == 2) ? -1 : 2;
        m->start_cash_focus = 0;
        m->max_players_focus = 0;
    }
    if (m->focus == 2)
        text_edit_buf(m->room_name, sizeof m->room_name, 1);

    int priv = m->room_private ? 1 : 0;
    if (draw_button_sz(r, (Rectangle){ px + 24.0f, py + 144.0f, 230.0f, 34.0f },
                       priv ? "Visibility: Private" : "Visibility: Public",
                       17.0f,
                       priv ? (Color){ 110, 44, 48, 240 }
                            : (Color){ 36, 98, 66, 240 },
                       priv ? RED : GOLD, 1)) {
        m->room_private = !m->room_private;
        m->focus = -1;
    }
    draw_text_crisp(r->fontSmall,
                    priv ? "Hidden from the room browser"
                         : "Listed in the room browser",
                    (Vector2){ px + 270.0f, py + 152.0f }, 16.0f, LIGHTGRAY);

    draw_house_rules_panel(r, m, px, py + 200.0f, pw);

    if (m->status_msg[0]) {
        draw_text_fit(r, m->status_msg, (Vector2){ px + 24.0f, py + ph - 92.0f },
                      pw - 48.0f, 17.0f, RED);
    }

    float bw = (pw - 56.0f) * 0.5f;
    if (draw_button_sz(r, (Rectangle){ px + 24.0f, py + ph - 52.0f, bw, 38.0f },
                       "Cancel", 18.0f, (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1)) {
        m->browser_view = 0;
        m->focus = 0;
        return 0;
    }
    if (draw_button_sz(r, (Rectangle){ px + 32.0f + bw, py + ph - 52.0f, bw, 38.0f },
                       "Create Room", 18.0f, (Color){ 46, 130, 82, 255 }, GOLD,
                       m->browser_connected)) {
        m->browser_view = 0;
        m->focus = 0;
        return MENU_ACT_BROWSER_SUBMIT_CREATE;
    }
    return 0;
}

int renderer_draw_main_screen(Renderer *r, RendererMenuState *m)
{
    if (!r || !m) return 0;

    float W = (float)GetScreenWidth();
    float H = (float)GetScreenHeight();
    float cx = W * 0.5f;

    float tw = 520.0f;
    if (tw > W - 32.0f) tw = W - 32.0f;
    float bob = sinf((float)r->time * 1.8f) * 4.0f;
    float ty0 = H > 900.0f ? 68.0f : 28.0f;
    Rectangle titleRc = { cx - tw * 0.5f, ty0 + bob, tw, 86.0f };
    DrawRectangleRounded((Rectangle){ titleRc.x + 8, titleRc.y + 12, titleRc.width, titleRc.height },
                         0.18f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded(titleRc, 0.18f, 8, (Color){ 35, 44, 51, 245 });
    DrawRectangleRoundedLinesEx(titleRc, 0.18f, 8, 2.5f, GOLD);
    const char *title = "M O N O P O L Y";
    Vector2 tts = MeasureTextEx(r->fontTitle, title, 36.0f, 2.0f);
    draw_text_crisp(r->fontTitle, title,
                    (Vector2){ cx - tts.x * 0.5f, titleRc.y + 12.0f },
                    36.0f, GOLD);
    const char *sub = "C99 / RAYLIB MULTIPLAYER";
    Vector2 sts = MeasureTextEx(r->fontSmall, sub, 17.0f, 1.5f);
    draw_text_crisp(r->fontSmall, sub,
                    (Vector2){ cx - sts.x * 0.5f, titleRc.y + 56.0f },
                    17.0f, SKYBLUE);

    if (draw_button_sz(r, (Rectangle){ W - 184.0f, 16.0f, 168.0f, 32.0f },
                       TextFormat("BG: %s [G]", renderer_bg_pattern_name(r)),
                       17.0f, (Color){ 24, 34, 54, 225 }, SKYBLUE, 1)) {
        renderer_cycle_bg_pattern(r);
    }

    if (m->mode == 3 && m->browser_view == 1)
        return draw_create_room_modal(r, m);

    float pw = 560.0f, ph = 540.0f;
    if (pw > W - 28.0f) pw = W - 28.0f;
    if (ph > H - titleRc.y - 140.0f) ph = H - titleRc.y - 140.0f;
    if (ph < 420.0f) ph = 420.0f;
    float px = cx - pw * 0.5f, py = titleRc.y + 104.0f;
    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.05f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px - 4, py + 5, pw, ph },
                         0.05f, 8, (Color){ 23, 30, 35, 240 });
    DrawRectangleRounded((Rectangle){ px, py, pw, ph },
                         0.05f, 8, (Color){ 35, 44, 51, 242 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph },
                                0.05f, 8, 2.0f, Fade(WHITE, 0.35f));

    const char *modes[4] = { "Offline", "Host", "Join", "Rooms" };
    float tabW = (pw - 56.0f) / 4.0f;
    for (int i = 0; i < 4; i++) {
        Rectangle tabRc = { px + 16.0f + i * (tabW + 8.0f), py + 14.0f, tabW, 40.0f };
        Color bg = (m->mode == i) ? (Color){ 42, 92, 130, 255 } : (Color){ 30, 38, 56, 230 };
        Color bd = (m->mode == i) ? GOLD : Fade(WHITE, 0.3f);
        if (draw_button_sz(r, tabRc, modes[i], 17.0f, bg, bd, !m->connecting)) {
            m->mode = i;
            m->status_msg[0] = '\0';
            m->max_players_focus = 0;
            m->start_cash_focus = 0;
            m->browser_view = 0;
            m->focus = 0;
        }
    }

    Rectangle nameRc = { px + 24.0f, py + 88.0f, pw - 48.0f, 40.0f };
    draw_input_field(r, nameRc, "Player Name (must be unique)", m->name, m->focus == 0, "Player");
    web_register_field(r, nameRc, m->name, sizeof m->name, 0, 1);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
        CheckCollisionPointRec(GetMousePosition(), nameRc)) {
        m->focus = 0;
        m->start_cash_focus = 0;
        m->max_players_focus = 0;
    }

    int trigger = 0;
    if (m->mode == 0) {
        draw_text_crisp(r->fontSmall, "AI Opponents",
                        (Vector2){ px + 24.0f, py + 142.0f }, 18.0f, LIGHTGRAY);
        for (int b = 1; b <= 3; b++) {
            Rectangle bRc = { px + 24.0f + (b - 1) * 108.0f, py + 166.0f, 98.0f, 36.0f };
            Color bg = (m->bot_count == b) ? (Color){ 42, 92, 130, 255 } : (Color){ 30, 38, 56, 230 };
            Color bd = (m->bot_count == b) ? GOLD : Fade(WHITE, 0.3f);
            if (draw_button_sz(r, bRc, TextFormat("%d Bot%s", b, b > 1 ? "s" : ""), 17.0f, bg, bd, 1))
                m->bot_count = b;
        }
        draw_house_rules_panel(r, m, px, py + 216.0f, pw);
    } else if (m->mode == 1) {
        Rectangle portRc = { px + 24.0f, py + 160.0f, pw - 48.0f, 40.0f };
        draw_input_field(r, portRc, "Listen Port (TCP + WebSocket)",
                         m->port_str, m->focus == 1, "7777");
        web_register_field(r, portRc, m->port_str, sizeof m->port_str, 1, 0);
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
            CheckCollisionPointRec(GetMousePosition(), portRc)) {
            m->focus = 1;
            m->start_cash_focus = 0;
            m->max_players_focus = 0;
        }
        draw_house_rules_panel(r, m, px, py + 216.0f, pw);
    } else if (m->mode == 2) {
        Rectangle joinRc = { px + 24.0f, py + 168.0f, pw - 48.0f, 42.0f };
        draw_input_field(r, joinRc, "Room Code, Host:Port, or http:// Link",
                         m->join_str, m->focus == 1, "127.0.0.1:7777 or XXXXX-XXXXX");
        web_register_field(r, joinRc, m->join_str, sizeof m->join_str, 0, 0);
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
            CheckCollisionPointRec(GetMousePosition(), joinRc)) {
            m->focus = 1;
            m->start_cash_focus = 0;
            m->max_players_focus = 0;
        }
        draw_text_crisp(r->fontSmall,
                        "Accepts room code (XXXXX-XXXXX), IP:port, or link.",
                        (Vector2){ px + 24.0f, py + 224.0f }, 17.0f, SKYBLUE);
        draw_text_crisp(r->fontSmall,
                        "Disconnected mid-game? Reconnect with same name.",
                        (Vector2){ px + 24.0f, py + 250.0f }, 17.0f, LIGHTGRAY);
    } else {
        Rectangle addrRc = { px + 24.0f, py + 156.0f, pw - 48.0f - 112.0f, 38.0f };
        Rectangle connRc = { px + pw - 24.0f - 104.0f, py + 156.0f, 104.0f, 38.0f };
        draw_input_field(r, addrRc, "Server Address (host:port or ws://)",
                         m->browser_addr, m->focus == 1, "127.0.0.1:7777");
        web_register_field(r, addrRc, m->browser_addr, sizeof m->browser_addr, 0, 0);
        if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
            CheckCollisionPointRec(GetMousePosition(), addrRc)) {
            m->focus = 1;
            m->start_cash_focus = 0;
            m->max_players_focus = 0;
        }
        if (draw_button_sz(r, connRc,
                           m->browser_connected ? "Disconnect" : "Connect",
                           17.0f,
                           m->browser_connected ? (Color){ 110, 44, 48, 240 }
                                                : (Color){ 42, 92, 130, 240 },
                           m->browser_connected ? RED : SKYBLUE, 1)) {
            trigger = m->browser_connected ? MENU_ACT_BROWSER_DISCONNECT
                                           : MENU_ACT_BROWSER_CONNECT;
        }
        if (m->status_msg[0]) {
            draw_text_fit(r, m->status_msg, (Vector2){ px + 24.0f, py + 204.0f },
                          pw - 48.0f, 17.0f,
                          m->connecting ? YELLOW
                                        : (m->browser_connected ? SKYBLUE : LIGHTGRAY));
        } else {
            draw_text_crisp(r->fontSmall,
                            m->browser_connected
                                ? "Select a public room or create one."
                                : "Connect to browse public rooms.",
                            (Vector2){ px + 24.0f, py + 204.0f }, 17.0f,
                            m->browser_connected ? SKYBLUE : LIGHTGRAY);
        }

        Rectangle listRc = { px + 24.0f, py + 232.0f, pw - 48.0f, 166.0f };
        DrawRectangleRounded(listRc, 0.04f, 6, (Color){ 30, 38, 44, 230 });
        DrawRectangleRoundedLinesEx(listRc, 0.04f, 6, 1.0f, Fade(WHITE, 0.2f));
        draw_text_crisp(r->fontSmall, "Public Rooms",
                        (Vector2){ listRc.x + 10.0f, listRc.y + 7.0f }, 17.0f, SKYBLUE);
        if (m->browser_connected && m->browser_count > 0) {
            draw_text_crisp(r->fontSmall, TextFormat("%d", m->browser_count),
                            (Vector2){ listRc.x + listRc.width - 34.0f,
                                       listRc.y + 7.0f }, 17.0f, LIGHTGRAY);
        }

        float rows_top = listRc.y + 30.0f;
        float row_h = 25.0f;
        int rows = (int)((listRc.height - 34.0f) / row_h);
        if (rows < 1) rows = 1;
        Vector2 mp = GetMousePosition();
        int over_list = CheckCollisionPointRec(mp, listRc);
        if (over_list && m->browser_count > rows) {
            float wheel = GetMouseWheelMove();
            if (wheel > 0.0f) m->browser_scroll--;
            else if (wheel < 0.0f) m->browser_scroll++;
        }
        int max_scroll = m->browser_count > rows ? m->browser_count - rows : 0;
        if (m->browser_scroll < 0) m->browser_scroll = 0;
        if (m->browser_scroll > max_scroll) m->browser_scroll = max_scroll;
        if (m->browser_count <= 0) {
            m->browser_sel = -1;
        } else {
            if (m->browser_sel < 0) m->browser_sel = 0;
            if (m->browser_sel >= m->browser_count)
                m->browser_sel = m->browser_count - 1;
        }

        if (!m->browser_connected) {
            draw_text_crisp(r->fontSmall, "Not connected.",
                            (Vector2){ listRc.x + 12.0f, rows_top + 6.0f },
                            17.0f, GRAY);
        } else if (m->browser_count == 0) {
            draw_text_crisp(r->fontSmall, "No public rooms yet. Create one!",
                            (Vector2){ listRc.x + 12.0f, rows_top + 6.0f },
                            17.0f, GRAY);
        } else {
            for (int i = 0; i < rows; i++) {
                int idx = m->browser_scroll + i;
                if (idx >= m->browser_count) break;
                const RoomListEntry *e = &m->browser_rooms[idx];
                Rectangle rowRc = { listRc.x + 4.0f, rows_top + i * row_h,
                                    listRc.width - 8.0f, row_h - 2.0f };
                int hov = CheckCollisionPointRec(mp, rowRc);
                if (idx == m->browser_sel)
                    DrawRectangleRounded(rowRc, 0.2f, 4, (Color){ 42, 92, 130, 230 });
                else if (hov)
                    DrawRectangleRounded(rowRc, 0.2f, 4, Fade(WHITE, 0.08f));
                if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
                    m->browser_sel = idx;
                const char *ph = e->phase == PH_LOBBY ? "lobby"
                               : e->phase == PH_GAME_OVER ? "over" : "playing";
                char line[128];
                snprintf(line, sizeof line, "%s  [%u/%u]  %s  (%s)",
                         e->name[0] ? e->name : "Room",
                         (unsigned)e->players, (unsigned)e->max_players,
                         e->board[0] ? e->board : "Classic", ph);
                draw_text_fit(r, line, (Vector2){ rowRc.x + 8.0f, rowRc.y + 4.0f },
                              rowRc.width - 16.0f, 16.0f,
                              idx == m->browser_sel ? GOLD : WHITE);
            }
        }

        float bw3 = (pw - 48.0f - 16.0f) / 3.0f;
        float by3 = py + 408.0f;
        int can_join = m->browser_connected && m->browser_sel >= 0 &&
                       m->browser_sel < m->browser_count &&
                       m->browser_rooms[m->browser_sel].phase == PH_LOBBY;
        if (draw_button_sz(r, (Rectangle){ px + 24.0f, by3, bw3, 38.0f },
                           "Refresh", 17.0f, (Color){ 42, 92, 130, 240 }, SKYBLUE,
                           m->browser_connected))
            trigger = MENU_ACT_BROWSER_REFRESH;
        if (draw_button_sz(r, (Rectangle){ px + 32.0f + bw3, by3, bw3, 38.0f },
                           "Join Selected", 17.0f, (Color){ 46, 130, 82, 240 }, GOLD,
                           can_join))
            trigger = MENU_ACT_BROWSER_JOIN;
        if (draw_button_sz(r, (Rectangle){ px + 40.0f + 2.0f * bw3, by3, bw3, 38.0f },
                           "Create Room", 17.0f, (Color){ 110, 74, 34, 240 }, ORANGE,
                           m->browser_connected)) {
            m->browser_view = 1;
            m->focus = 2;
            m->start_cash_focus = 0;
            m->max_players_focus = 0;
        }
        draw_text_crisp(r->fontSmall,
                        "Public rooms only. Private rooms need their room code.",
                        (Vector2){ px + 24.0f, py + 458.0f }, 16.0f, LIGHTGRAY);
    }

    if (IsKeyPressed(KEY_TAB) && m->mode != 0) {
        m->focus = (m->focus == 0) ? 1 : 0;
        m->start_cash_focus = 0;
        m->max_players_focus = 0;
    }
    if (!m->connecting) {
        if (m->focus == 0) text_edit_buf(m->name, sizeof m->name, 1);
        else if (m->focus == 1 && m->mode == 1) text_edit_buf(m->port_str, sizeof m->port_str, 0);
        else if (m->focus == 1 && m->mode == 2) text_edit_buf(m->join_str, sizeof m->join_str, 0);
        else if (m->focus == 1 && m->mode == 3) text_edit_buf(m->browser_addr, sizeof m->browser_addr, 0);
    }

    if (m->mode != 3) {
        if (m->status_msg[0]) {
            draw_text_crisp(r->fontSmall, m->status_msg,
                            (Vector2){ px + 24.0f, py + ph - 96.0f }, 17.0f,
                            m->connecting ? YELLOW : RED);
        }

        const char *goLabel = m->mode == 0 ? "Start Offline Game"
                            : m->mode == 1 ? "Create Host Lobby"
                            : (m->connecting ? "Connecting..." : "Connect to Host");
        Rectangle goRc = { px + 24.0f, py + ph - 62.0f, pw - 48.0f, 46.0f };
        if (draw_button(r, goRc, goLabel, (Color){ 46, 130, 82, 255 }, GOLD, !m->connecting) ||
            (!m->connecting && IsKeyPressed(KEY_ENTER))) {
            trigger = 1;
        }
    }

    draw_text_crisp(r->fontSmall, "TAB: Switch Field   G: Switch Background",
                    (Vector2){ cx - 180.0f, H - 30.0f }, 17.0f, LIGHTGRAY);
    return trigger;
}

int renderer_draw_lobby(Renderer *r, const GameState *g, int is_host,
                        const char *lan_ip, uint16_t port,
                        const char *room_code, int ping_ms)
{
    if (!r) return 0;
    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    float cx = W * 0.5f;
    float pw = 560.0f, ph = 460.0f;
    if (pw > W - 28.0f) pw = W - 28.0f;
    float px = cx - pw * 0.5f, py = (H - ph) * 0.5f;
    if (py < 40.0f) py = 40.0f;

    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.06f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph },
                         0.06f, 8, (Color){ 35, 44, 51, 242 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph },
                                0.06f, 8, 2.0f, GOLD);

    draw_text_crisp(r->font, is_host ? "HOST LOBBY" : "ONLINE LOBBY",
                    (Vector2){ px + 24.0f, py + 18.0f }, 24.0f, GOLD);

    if (is_host) {
        if (port == 0) {
            draw_text_crisp(r->fontSmall,
                            TextFormat("Dedicated Room:  %s",
                                       (room_code && room_code[0]) ? room_code : "MAIN"),
                            (Vector2){ px + 24.0f, py + 54.0f }, 18.0f, YELLOW);
            draw_text_crisp(r->fontSmall,
                            "Waiting for players to join this room...",
                            (Vector2){ px + 24.0f, py + 78.0f }, 18.0f, SKYBLUE);
        } else {
            draw_text_crisp(r->fontSmall,
                            TextFormat("Direct Address:  %s:%u",
                                       lan_ip ? lan_ip : "127.0.0.1", (unsigned)port),
                            (Vector2){ px + 24.0f, py + 54.0f }, 18.0f, WHITE);
            draw_text_crisp(r->fontSmall,
                            TextFormat("Room Code:       %s",
                                       (room_code && room_code[0]) ? room_code : "(local)"),
                            (Vector2){ px + 24.0f, py + 78.0f }, 18.0f, YELLOW);
            draw_text_crisp(r->fontSmall,
                            TextFormat("Browser Link:    http://%s:%u",
                                       lan_ip ? lan_ip : "127.0.0.1", (unsigned)port),
                            (Vector2){ px + 24.0f, py + 102.0f }, 18.0f, SKYBLUE);
        }
    } else {
        draw_text_crisp(r->fontSmall, "Waiting for host to start the game...",
                        (Vector2){ px + 24.0f, py + 58.0f }, 18.0f, SKYBLUE);
        if (ping_ms >= 0) {
            draw_text_crisp(r->fontSmall, TextFormat("Ping: %d ms", ping_ms),
                            (Vector2){ px + 24.0f, py + 84.0f }, 18.0f, GREEN);
        }
    }

    DrawLine((int)(px + 20), (int)(py + 130), (int)(px + pw - 20), (int)(py + 130),
             Fade(WHITE, 0.25f));
    draw_text_crisp(r->fontSmall, "Players Seated:", (Vector2){ px + 24.0f, py + 140.0f },
                    18.0f, LIGHTGRAY);

    float y = py + 168.0f;
    if (g) {
        for (uint16_t s = 0; s < g->num_players && y < py + ph - 120.0f; s++) {
            const Player *p = &g->players[s];
            if (!p->used) continue;
            Color tc = TOKEN_COLORS[p->token % 16];
            DrawCircle((int)(px + 34.0f), (int)(y + 11.0f), 7.5f, tc);
            draw_text_crisp(r->font,
                            TextFormat("%s%s%s", p->name,
                                       s == 0 ? " [Host]" : "",
                                       p->is_bot ? " [Bot]" : ""),
                            (Vector2){ px + 52.0f, y }, 22.0f, WHITE);
            y += 30.0f;
        }
    }

    int act = 0;
    if (is_host) {
        int can_start = g && g->num_players >= 2;
        if (draw_button(r, (Rectangle){ px + 24.0f, py + ph - 110.0f, 170.0f, 40.0f },
                        "+ Add Bot", (Color){ 42, 92, 130, 255 }, SKYBLUE, 1))
            act = 1;
        if (draw_button(r, (Rectangle){ px + 206.0f, py + ph - 110.0f, pw - 230.0f, 40.0f },
                        "Start Game", (Color){ 46, 130, 82, 255 }, GOLD, can_start) ||
            (can_start && IsKeyPressed(KEY_ENTER)))
            act = 2;
    }
    if (draw_button(r, (Rectangle){ px + 24.0f, py + ph - 58.0f, pw - 48.0f, 38.0f },
                    is_host ? "Close Host & Back" : "Disconnect",
                    (Color){ 120, 42, 48, 255 }, RED, 1))
        act = 3;
    return act;
}

// --- event log & FX triggers ------------------------------------------------

static void log_push(Renderer *r, Color col, const char *text)
{
    LogLine *l;
    if (r->log_count < LOG_CAP) {
        l = &r->log[r->log_count++];
    } else {
        memmove(&r->log[0], &r->log[1], (LOG_CAP - 1) * sizeof r->log[0]);
        l = &r->log[LOG_CAP - 1];
    }
    size_t o = 0;
    for (size_t i = 0; text[i] && o + 1 < sizeof l->text; i++)
        l->text[o++] = (text[i] == '\n' || text[i] == '\r') ? ' ' : text[i];
    l->text[o] = '\0';
    l->color = col;
}

static const char *pname(const GameState *g, uint16_t seat)
{
    if (!g || seat >= g->num_players) return "?";
    return g->players[seat].name;
}

static const char *sqname_line(const Board *b, int sq)
{
    static char ring[4][SQ_NAME_LEN];
    static int slot;
    if (!b || sq < 0 || sq >= b->num_squares) return "?";
    char *dst = ring[slot];
    slot = (slot + 1) & 3;
    mono_str_copy(dst, SQ_NAME_LEN, b->sq[sq].name);
    for (char *p = dst; *p; p++)
        if (*p == '\n') *p = ' ';
    return dst;
}

static int draw_slider(Rectangle rc, int32_t *val, int32_t lo, int32_t hi,
                       int32_t step, int enabled)
{
    if (hi < lo) hi = lo;
    if (*val < lo) *val = lo;
    if (*val > hi) *val = hi;

    Vector2 mp = GetMousePosition();
    int hot = enabled && CheckCollisionPointRec(mp, rc);
    int dragging = enabled && hot && IsMouseButtonDown(MOUSE_BUTTON_LEFT);
    int32_t before = *val;

    if (dragging) {
        float f = (mp.x - rc.x - 8.0f) / (rc.width - 16.0f);
        f = clampf(f, 0.0f, 1.0f);
        int32_t v = lo + (int32_t)(f * (float)(hi - lo) + 0.5f);
        if (step > 1) v = lo + ((v - lo + step / 2) / step) * step;
        *val = v < lo ? lo : (v > hi ? hi : v);
    }

    float frac = (hi > lo) ? (float)(*val - lo) / (float)(hi - lo) : 0.0f;
    float kx = rc.x + 8.0f + frac * (rc.width - 16.0f);
    float cy = rc.y + rc.height * 0.5f;
    DrawRectangleRounded((Rectangle){ rc.x, cy - 3.0f, rc.width, 6.0f }, 0.9f, 4,
                         (Color){ 30, 40, 60, 255 });
    DrawRectangleRounded((Rectangle){ rc.x, cy - 3.0f, kx - rc.x, 6.0f }, 0.9f, 4,
                         enabled ? SKYBLUE : GRAY);
    DrawCircle((int)kx, (int)cy, hot ? 9.0f : 7.5f,
               enabled ? (hot ? WHITE : GOLD) : GRAY);
    return *val != before;
}

static void text_edit_digits(char *buf, size_t cap)
{
    int ch;
    while ((ch = GetCharPressed()) > 0) {
        if (ch >= '0' && ch <= '9') {
            size_t len = strlen(buf);
            if (len + 1 < cap) {
                buf[len] = (char)ch;
                buf[len + 1] = '\0';
            }
        }
    }
    if (IsKeyPressed(KEY_BACKSPACE)) {
        size_t len = strlen(buf);
        if (len > 0) buf[len - 1] = '\0';
    }
}

void renderer_trigger_dissolve(Renderer *r, int sq)
{
    if (!r || sq < 0) return;
    r->dissolve_sq = sq;
    r->dissolve_t = 0.01f;
}

void renderer_predict_roll(Renderer *r)
{
    if (!r || r->dice_predicted) return;
    r->dice_predicted = 1;
    r->dice_anim = DICE_ANIM_DUR;
    r->dice_settle_glow = 0.0f;
}

void renderer_cancel_predicted_roll(Renderer *r)
{
    if (!r || !r->dice_predicted) return;
    r->dice_predicted = 0;
    r->dice_anim = 0.0f;
    r->dice_settle_glow = 0.0f;
}

int renderer_roll_predicted(const Renderer *r)
{
    return r && r->dice_predicted;
}

void renderer_on_events(Renderer *r, const GameState *g,
                        const Event *events, int n)
{
    if (!r || !g || !events || n <= 0) return;
    char buf[LOG_TEXT_LEN];
    int had_dice = 0;
    for (int i = 0; i < n; i++)
        if (events[i].type == EV_DICE) { had_dice = 1; break; }

    for (int i = 0; i < n; i++) {
        const Event *e = &events[i];
        switch (e->type) {
        case EV_START:
            r->log_count = 0;
            r->log_offset = 0;
            r->log_modal_offset = 0;
            memset(r->token_anim, 0, sizeof r->token_anim);
            for (int k = 0; k < TOKEN_ANIM_CAP; k++) r->token_sq[k] = 0;
            log_push(r, (Color){ 243, 185, 88, 255 }, "Game started");
            break;
        case EV_DICE: {
            uint8_t d0 = (uint8_t)(e->value & 0xFF);
            uint8_t d1 = (uint8_t)((e->value >> 8) & 0xFF);
            r->dice_shown[0] = d0;
            r->dice_shown[1] = d1;
            if (r->dice_predicted && e->player == r->local_seat) {
                // Predicted roll already animating: let it finish with the
                // authoritative faces instead of restarting the animation.
                r->dice_predicted = 0;
                if (r->dice_anim <= DICE_ANIM_DUR * 0.18f)
                    r->dice_anim = 0.0f;
            } else {
                r->dice_predicted = 0;
                r->dice_anim = DICE_ANIM_DUR;
            }
            r->dice_settle_glow = 1.0f;
            if (d0 == d1) r->glitch = 0.35f;
            snprintf(buf, sizeof buf, "%s rolled %u + %u%s",
                     pname(g, e->player), d0, d1,
                     d0 == d1 ? " (doubles!)" : "");
            log_push(r, (Color){ 232, 236, 232, 255 }, buf);
            break;
        }
        case EV_PASS_GO:
            snprintf(buf, sizeof buf, "%s passed GO (+$%d)",
                     pname(g, e->player), e->value);
            log_push(r, (Color){ 75, 194, 146, 255 }, buf);
            break;
        case EV_BUY:
            snprintf(buf, sizeof buf, "%s bought %s ($%d)",
                     pname(g, e->player), sqname_line(g->board, e->other), e->value);
            log_push(r, (Color){ 79, 168, 245, 255 }, buf);
            break;
        case EV_RENT:
            snprintf(buf, sizeof buf, "%s paid $%d rent to %s",
                     pname(g, e->player), e->value, pname(g, e->other));
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        case EV_TAX:
            snprintf(buf, sizeof buf, "%s paid $%d tax",
                     pname(g, e->player), e->value);
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        case EV_MOVE:
            if (e->player < TOKEN_ANIM_CAP && g->board && g->board->num_squares > 0) {
                int nsq = g->board->num_squares;
                int from = (int)e->other;
                int to = (int)e->value;
                if (from != to) {
                    int fwd = (to - from + nsq) % nsq;
                    int bwd = (from - to + nsq) % nsq;
                    int steps = (!had_dice && bwd > 0 && bwd <= 6) ? -bwd : fwd;
                    int abs_s = steps < 0 ? -steps : steps;
                    TokenAnim *ta = &r->token_anim[e->player];
                    ta->active = 1;
                    ta->from_sq = from;
                    ta->to_sq = to;
                    ta->steps = steps;
                    ta->progress = had_dice ? -0.28f : 0.0f;
                    ta->step_dur = clampf(1.10f / (float)abs_s, 0.045f, 0.105f);
                    ta->has_next = 0;
                    r->token_sq[e->player] = to;
                }
            }
            break;
        case EV_JAIL:
            r->glitch = 0.7f;
            if (e->player < TOKEN_ANIM_CAP) {
                TokenAnim *ta = &r->token_anim[e->player];
                int jail_sq = (int)e->other;
                if (ta->active) {
                    ta->has_next = 1;
                    ta->next_to_sq = jail_sq;
                } else {
                    int from = (r->token_sq[e->player] >= 0)
                             ? r->token_sq[e->player] : jail_sq;
                    if (from != jail_sq) {
                        ta->active = 1;
                        ta->from_sq = from;
                        ta->to_sq = jail_sq;
                        ta->steps = 0;
                        ta->progress = had_dice ? -0.28f : 0.0f;
                        ta->step_dur = 0.36f;
                        ta->has_next = 0;
                    }
                }
                r->token_sq[e->player] = jail_sq;
            }
            snprintf(buf, sizeof buf, "%s went to Jail!", pname(g, e->player));
            log_push(r, (Color){ 254, 95, 85, 255 }, buf);
            break;
        case EV_LEAVE_JAIL:
            snprintf(buf, sizeof buf, "%s left Jail", pname(g, e->player));
            log_push(r, (Color){ 75, 194, 146, 255 }, buf);
            break;
        case EV_BUILD:
            snprintf(buf, sizeof buf, "%s built on %s (%s)",
                     pname(g, e->player), sqname_line(g->board, e->other),
                     e->value == 5 ? "hotel" : "house");
            log_push(r, (Color){ 75, 194, 146, 255 }, buf);
            break;
        case EV_MORTGAGE:
            snprintf(buf, sizeof buf, "%s mortgaged %s (+$%d)",
                     pname(g, e->player), sqname_line(g->board, e->other), e->value);
            log_push(r, (Color){ 232, 236, 232, 255 }, buf);
            break;
        case EV_AUCTION:
            snprintf(buf, sizeof buf, "Auction started for %s", sqname_line(g->board, e->other));
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        case EV_AUCTION_WON:
            snprintf(buf, sizeof buf, "%s won %s for $%d",
                     pname(g, e->player), sqname_line(g->board, e->other), e->value);
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        case EV_AUCTION_LOST:
            renderer_trigger_dissolve(r, e->other);
            snprintf(buf, sizeof buf, "%s went unsold", sqname_line(g->board, e->other));
            log_push(r, (Color){ 232, 236, 232, 255 }, buf);
            break;
        case EV_TRADE_OFFER:
            snprintf(buf, sizeof buf, "%s offered trade to %s",
                     pname(g, e->player), pname(g, e->other));
            log_push(r, (Color){ 79, 168, 245, 255 }, buf);
            break;
        case EV_TRADE_DONE:
            snprintf(buf, sizeof buf, "%s & %s completed a trade",
                     pname(g, e->player), pname(g, e->other));
            log_push(r, (Color){ 75, 194, 146, 255 }, buf);
            break;
        case EV_TRADE_REJECT:
            snprintf(buf, sizeof buf, "%s declined %s's trade",
                     pname(g, e->other), pname(g, e->player));
            log_push(r, (Color){ 232, 236, 232, 255 }, buf);
            break;
        case EV_BANKRUPT:
            r->glitch = 1.0f;
            if (e->player < TOKEN_ANIM_CAP) r->token_anim[e->player].active = 0;
            snprintf(buf, sizeof buf, "%s went BANKRUPT!", pname(g, e->player));
            log_push(r, (Color){ 254, 95, 85, 255 }, buf);
            break;
        case EV_PARKING_WIN:
            snprintf(buf, sizeof buf, "%s collected $%d pot!",
                     pname(g, e->player), e->value);
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        case EV_DESTROY:
            renderer_trigger_dissolve(r, e->other);
            snprintf(buf, sizeof buf, "%s destroyed %s (+$%d)",
                     pname(g, e->player), sqname_line(g->board, e->other), e->value);
            log_push(r, (Color){ 232, 236, 232, 255 }, buf);
            break;
        case EV_GAME_OVER:
            r->glitch = 0.8f;
            snprintf(buf, sizeof buf, "%s WINS the game!", pname(g, e->player));
            log_push(r, (Color){ 243, 185, 88, 255 }, buf);
            break;
        default:
            break;
        }
    }
}

// --- board layout (responsive to landscape & portrait) ----------------------

typedef struct {
    float x, y, w, h;
} Rect;

typedef struct {
    int mode;       // 0 desktop, 1 portrait mobile, 2 landscape mobile
    Rect board;     // full screen on desktop, square board area on mobile
    Rect panel;     // mobile control panel
    Rect log_box;
    Rect dice_box;
    Rect primary;
    Rect secondary;
    Rect bottom;
} UiLayout;

static float smooth_anim(float t)
{
    t = clampf(t, 0.0f, 1.0f);
    return t * t * (3.0f - 2.0f * t);
}

static int is_touch_device(void)
{
#if defined(PLATFORM_WEB)
    static int cached = -1;
    if (cached < 0) {
        cached = emscripten_run_script_int(
            "((window.matchMedia&&window.matchMedia('(pointer: coarse)').matches)||"
            "(navigator.maxTouchPoints>0&&/Mobi|Android|iPhone|iPad|iPod/i.test(navigator.userAgent)))?1:0");
    }
    return cached;
#else
    return 0;
#endif
}

static int mobile_mode(void)
{
    int W = GetScreenWidth();
    int H = GetScreenHeight();
    if (W <= 0 || H <= 0) return 0;
    if (H > W) return 1;
    return is_touch_device() ? 2 : 0;
}

static float mobile_scale(void)
{
    int W = GetScreenWidth();
    int H = GetScreenHeight();
    float m = (float)(W < H ? W : H);
    return clampf(m / 720.0f, 0.65f, 1.35f);
}

static void board_bounds(Rect *out)
{
    float W = (float)GetScreenWidth();
    float H = (float)GetScreenHeight();
    int mode = mobile_mode();
    if (mode == 0) {
        *out = (Rect){ 0.0f, 0.0f, W, H };
        return;
    }
    float ms = mobile_scale();
    float min_panel = 380.0f * ms;
    if (mode == 1) {
        float cap = H * 0.62f;
        if (min_panel > cap) min_panel = cap;
        float side = H - min_panel;
        if (side > W) side = W;
        if (side < 120.0f * ms) side = W < H ? W : H;
        *out = (Rect){ (W - side) * 0.5f, 0.0f, side, side };
    } else {
        float cap = W * 0.62f;
        if (min_panel > cap) min_panel = cap;
        float side = W - min_panel;
        if (side > H) side = H;
        if (side < 120.0f * ms) side = W < H ? W : H;
        *out = (Rect){ 0.0f, (H - side) * 0.5f, side, side };
    }
}

static void ui_layout(Renderer *r, UiLayout *L)
{
    memset(L, 0, sizeof *L);
    board_bounds(&L->board);
    L->mode = mobile_mode();
    if (L->mode == 0) return;

    float W = (float)GetScreenWidth();
    float H = (float)GetScreenHeight();
    if (L->mode == 1) {
        float py = L->board.y + L->board.h;
        L->panel = (Rect){ 0.0f, py, W, H - py };
    } else {
        float px = L->board.x + L->board.w;
        L->panel = (Rect){ px, 0.0f, W - px, H };
    }

    float ms = mobile_scale();
    float pad = 10.0f * ms;
    float gap = 6.0f * ms;
    float bottom_h = 46.0f * ms;
    float primary_h = 54.0f * ms;
    float secondary_h = 48.0f * ms;

    float bottom_y = L->panel.y + L->panel.h - pad - bottom_h;
    L->bottom = (Rect){ L->panel.x + pad, bottom_y,
                        L->panel.w - 2.0f * pad, bottom_h };

    float e = smooth_anim(r ? r->secondary_anim : 0.0f);
    float off = (secondary_h + gap) * e;
    float primary_y = bottom_y - gap - primary_h - off;
    L->primary = (Rect){ L->panel.x + pad, primary_y,
                         L->panel.w - 2.0f * pad, primary_h };
    L->secondary = (Rect){ L->panel.x + pad, primary_y + primary_h + gap,
                           L->panel.w - 2.0f * pad, secondary_h * e };

    float log_top = L->panel.y + pad;
    float log_bottom = primary_y - gap;
    float log_h = log_bottom - log_top;
    if (log_h < 40.0f * ms) log_h = 40.0f * ms;
    L->log_box = (Rect){ L->panel.x + pad, log_top,
                         L->panel.w - 2.0f * pad, log_h };

    float dice_h = 84.0f * ms;
    float dice_w = clampf(L->log_box.w * 0.32f, 120.0f * ms, 190.0f * ms);
    if (dice_w > L->log_box.w - 20.0f * ms) dice_w = L->log_box.w - 20.0f * ms;
    if (dice_w < 40.0f * ms) dice_w = 40.0f * ms;
    L->dice_box = (Rect){ L->log_box.x + (L->log_box.w - dice_w) * 0.5f,
                          L->log_box.y + L->log_box.h - dice_h - 6.0f * ms,
                          dice_w, dice_h };
}

static int board_per_side(const Board *b)
{
    int n = b ? b->num_squares : 40;
    int per_side = (n + 3) / 4;
    if (per_side < 2) per_side = 2;
    return per_side;
}

static void board_grid(const Board *b, float *ox, float *oy,
                       float *cw, float *ch)
{
    const float inset = 12.0f;
    Rect br;
    board_bounds(&br);
    int cells = board_per_side(b) + 1;
    *ox = br.x + inset;
    *oy = br.y + inset;
    *cw = (br.w - inset * 2.0f) / (float)cells;
    *ch = (br.h - inset * 2.0f) / (float)cells;
}

static void board_inner_area_cells(int cells, float *ix, float *iy,
                                   float *iw, float *ih)
{
    const float inset = 12.0f;
    Rect br;
    board_bounds(&br);
    float cw = (br.w - inset * 2.0f) / (float)cells;
    float ch = (br.h - inset * 2.0f) / (float)cells;
    *ix = br.x + inset + cw;
    *iy = br.y + inset + ch;
    *iw = br.w - inset * 2.0f - 2.0f * cw;
    *ih = br.h - inset * 2.0f - 2.0f * ch;
}

static void board_inner_area(const Board *b, float *ix, float *iy,
                             float *iw, float *ih)
{
    board_inner_area_cells(board_per_side(b) + 1, ix, iy, iw, ih);
}

typedef struct {
    Rect log_box;
    Rect dice_box;
    Rect primary;
    Rect secondary;
    int rows;
} DesktopLayout;

static DesktopLayout desktop_layout(const Renderer *r, const Board *b)
{
    const float gap = 8.0f;
    const float bar_h = 34.0f;
    const float primary_h = 36.0f;
    const float secondary_h = 32.0f;
    const float row_h = 24.0f;
    const float header_h = 30.0f;
    const float dice_gap = 8.0f;
    const float dice_h = 62.0f;
    const float dice_pad = 10.0f;

    float ix, iy, iw, ih;
    board_inner_area(b, &ix, &iy, &iw, &ih);

    DesktopLayout D;
    memset(&D, 0, sizeof D);

    float bar_y = iy + ih - 8.0f - bar_h;
    float e = smooth_anim(r ? r->secondary_anim : 0.0f);
    float off = (secondary_h + gap) * e;
    float primary_y = bar_y - gap - primary_h - off;
    D.primary = (Rect){ ix + 10.0f, primary_y, iw - 20.0f, primary_h };
    D.secondary = (Rect){ ix + 10.0f, primary_y + primary_h + gap,
                          iw - 20.0f, secondary_h * e };

    float base_bottom = bar_y - gap - primary_h - gap;
    float base_h = header_h + (float)LOG_BOX_ROWS * row_h +
                   dice_gap + dice_h + dice_pad;
    float log_top = base_bottom - base_h;
    if (log_top < iy + 8.0f) log_top = iy + 8.0f;
    float log_bottom = primary_y - gap;
    float min_h = header_h + row_h + dice_gap + dice_h + dice_pad;
    if (log_bottom < log_top + min_h) log_bottom = log_top + min_h;

    float bw = clampf(iw * 0.42f, 260.0f, 460.0f);
    float x = ix + (iw - bw) * 0.5f;
    D.log_box = (Rect){ x, log_top, bw, log_bottom - log_top };
    D.dice_box = (Rect){ x + (bw - 132.0f) * 0.5f,
                         log_bottom - dice_pad - dice_h,
                         132.0f, dice_h };

    float rows_h = D.dice_box.y - dice_gap - (log_top + header_h);
    D.rows = (int)(rows_h / row_h);
    if (D.rows < 1) D.rows = 1;
    return D;
}

static Rect square_rect(const Board *b, int sq, float inset)
{
    (void)inset;
    float ox, oy, cw, ch;
    board_grid(b, &ox, &oy, &cw, &ch);
    int per_side = board_per_side(b);
    int cells = per_side + 1;
    int side = sq / per_side;
    int idx = sq % per_side;
    int col, row;
    switch (side) {
    case 0:  col = cells - 1 - idx; row = cells - 1; break;
    case 1:  col = 0;               row = cells - 1 - idx; break;
    case 2:  col = idx;             row = 0; break;
    default: col = cells - 1;       row = idx; break;
    }
    if (col < 0) col = 0;
    if (col >= cells) col = cells - 1;
    if (row < 0) row = 0;
    if (row >= cells) row = cells - 1;
    return (Rect){ ox + (float)col * cw, oy + (float)row * ch, cw, ch };
}

int renderer_square_at(const Board *b, float x, float y)
{
    if (!b || b->num_squares < 4) return -1;
    const float inset = 12.0f;
    Rect br;
    board_bounds(&br);
    if (x < br.x + inset || x > br.x + br.w - inset ||
        y < br.y + inset || y > br.y + br.h - inset)
        return -1;
    int per_side = board_per_side(b);
    int cells = per_side + 1;
    float ox, oy, cw, ch;
    board_grid(b, &ox, &oy, &cw, &ch);
    int col = (int)((x - ox) / cw);
    int row = (int)((y - oy) / ch);
    if (col < 0) col = 0;
    if (col >= cells) col = cells - 1;
    if (row < 0) row = 0;
    if (row >= cells) row = cells - 1;

    int sq = -1;
    if (row == cells - 1) {
        if (col == 0) sq = per_side;
        else if (col == cells - 1) sq = 0;
        else sq = per_side - col;
    } else if (col == 0) {
        if (row == 0) sq = 2 * per_side;
        else sq = per_side + (per_side - row);
    } else if (row == 0) {
        if (col == cells - 1) sq = 3 * per_side;
        else sq = 2 * per_side + col;
    } else if (col == cells - 1) {
        sq = 3 * per_side + row;
    }
    if (sq < 0 || sq >= b->num_squares) return -1;
    return sq;
}

int renderer_deed_hit(const Renderer *r, float x, float y)
{
    if (!r || !r->deed_shown) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->deed_rect) ? 1 : 0;
}

int renderer_trade_hit(const Renderer *r, float x, float y)
{
    if (!r) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->trade_rect) ? 1 : 0;
}

int renderer_confirm_hit(const Renderer *r, float x, float y)
{
    if (!r) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->confirm_rect) ? 1 : 0;
}

int renderer_controls_hit(const Renderer *r, float x, float y)
{
    if (!r) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->controls_rect) ? 1 : 0;
}

int renderer_log_box_hit(const Renderer *r, float x, float y)
{
    if (!r) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->log_box_rect) ? 1 : 0;
}

int renderer_log_modal_hit(const Renderer *r, float x, float y)
{
    if (!r) return 0;
    return CheckCollisionPointRec((Vector2){ x, y }, r->log_modal_rect) ? 1 : 0;
}

static void wrap_text(Font font, const char *text, Rect rc, float size,
                      Color color)
{
    if (!text || !text[0]) return;
    char buf[SQ_NAME_LEN * 2];
    int line = 0;
    const char *p = text;
    float maxw = rc.w - 6.0f;
    while (*p && line < 3) {
        int len = 0;
        while (p[len] && p[len] != '\n' && len < (int)sizeof buf - 1) {
            buf[len] = p[len];
            len++;
        }
        buf[len] = 0;
        float s = size;
        Vector2 ts = MeasureTextEx(font, buf, s, 1.0f);
        while (s > 11.0f && ts.x > maxw) {
            s -= 1.0f;
            ts = MeasureTextEx(font, buf, s, 1.0f);
        }
        Vector2 pos = { rc.x + (rc.w - ts.x) * 0.5f,
                        rc.y + 5.0f + line * (size + 1.0f) };
        draw_text_crisp(font, buf, pos, s, color);
        p += len;
        if (*p == '\n') p++;
        line++;
    }
}

static Color color_from_u32(uint32_t c)
{
    return (Color){ (c >> 24) & 0xFF, (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF };
}

static void draw_house_sprite(float x, float y, Color fill, Color roof)
{
    DrawRectangle((int)x, (int)(y + 4), 10, 7, fill);
    DrawTriangle((Vector2){ x - 1, y + 4 },
                 (Vector2){ x + 11, y + 4 },
                 (Vector2){ x + 5, y - 1 }, roof);
    DrawRectangleLines((int)x, (int)(y + 4), 10, 7, Fade(BLACK, 0.7f));
}

static void draw_hotel_sprite(float x, float y)
{
    DrawRectangle((int)x, (int)(y + 4), 22, 10, (Color){ 254, 95, 85, 255 });
    DrawTriangle((Vector2){ x - 1, y + 4 },
                 (Vector2){ x + 23, y + 4 },
                 (Vector2){ x + 11, y - 2 }, (Color){ 243, 185, 88, 255 });
    DrawRectangle((int)(x + 9), (int)(y + 8), 4, 6, (Color){ 244, 238, 224, 255 });
    DrawRectangleLines((int)x, (int)(y + 4), 22, 10, Fade(BLACK, 0.75f));
}

void renderer_draw_board(Renderer *r, const GameState *g, const Board *b,
                         int inspect_sq)
{
    const float inset = 12.0f;
    int W = GetScreenWidth();
    int H = GetScreenHeight();

    int nsq = b->num_squares;
    r->layout_cells = board_per_side(b) + 1;
    int own_changed = (nsq != r->board_cache_nsq || !r->board_cache_own ||
                       memcmp(g->own, r->board_cache_own,
                              (size_t)nsq * sizeof(Ownership)) != 0);
    if (!r->board_cache_valid || own_changed ||
        inspect_sq != r->board_cache_inspect ||
        W != r->board_cache_w || H != r->board_cache_h) {
        if (W != r->board_cache_w || H != r->board_cache_h) {
            UnloadRenderTexture(r->boardRt);
            r->boardRt = LoadRenderTexture(W, H);
        }
        EndTextureMode();
        BeginTextureMode(r->boardRt);
        ClearBackground((Color){ 0, 0, 0, 0 });

        for (int sq = 0; sq < b->num_squares; sq++) {
            const SquareDef *q = &b->sq[sq];
            Rect rc = square_rect(b, sq, inset);

            DrawRectangleRec((Rectangle){ rc.x, rc.y, rc.w, rc.h },
                             (Color){ 43, 53, 60, 255 });
            DrawRectangleRec((Rectangle){ rc.x, rc.y + rc.h - 3.0f, rc.w, 3.0f },
                             (Color){ 23, 30, 35, 255 });

            const Ownership *o = &g->own[sq];
            Color owner_col = { 0 };
            float edge = 0.0f;
            if (o->owner != OWNER_NONE) {
                owner_col = TOKEN_COLORS[(g->players[o->owner - 1].token) % 16];
                if (!o->mortgaged) {
                    edge = 3.0f;
                    DrawRectangleLinesEx((Rectangle){ rc.x, rc.y, rc.w, rc.h },
                                         3.0f, Fade(owner_col, 0.95f));
                }
            }

            Rect text_rc = rc;
            if (sq_is_ownable(b, sq) && q->group != GROUP_NONE) {
                Color gc = color_from_u32(b->groups[q->group].color);
                float strip_h = clampf(rc.h * 0.16f, 5.0f, 10.0f);
                DrawRectangleRec((Rectangle){ rc.x + edge, rc.y + edge,
                                              rc.w - 2.0f * edge, strip_h },
                                 Fade(gc, o->mortgaged ? 0.35f : 0.95f));
                text_rc.y += strip_h + edge;
                text_rc.h -= strip_h + edge;
            } else {
                text_rc.y += edge;
                text_rc.h -= edge;
            }

            if (o->owner != OWNER_NONE && o->mortgaged) {
                DrawRectangleRec((Rectangle){ rc.x, rc.y, rc.w, rc.h },
                                 Fade(BLACK, 0.55f));
                draw_text_crisp(r->fontSmall, "M",
                                (Vector2){ rc.x + rc.w - 16, rc.y + 4 },
                                17.0f, Fade(owner_col, 0.95f));
            }

            if (sq == inspect_sq) {
                DrawRectangleLinesEx((Rectangle){ rc.x - 1, rc.y - 1, rc.w + 2, rc.h + 2 },
                                     2.5f, (Color){ 243, 185, 88, 255 });
            } else if (o->owner == OWNER_NONE) {
                DrawRectangleLinesEx((Rectangle){ rc.x, rc.y, rc.w, rc.h }, 1.0f,
                                     (Color){ 61, 77, 87, 210 });
            }

            float tile_max_fs = clampf(text_rc.h * 0.42f, 9.0f, 24.0f);
            float tile_fs = text_fit_size(r, q->name, text_rc.w - 6.0f,
                                          text_rc.h - 5.0f, tile_max_fs, 9.0f);
            wrap_text(pick_font(r, tile_fs), q->name, text_rc, tile_fs, WHITE);

            if (o->houses > 0 && o->houses < 5) {
                for (int h = 0; h < o->houses; h++)
                    draw_house_sprite(rc.x + 6 + h * 13, rc.y + rc.h - 15,
                                      (Color){ 75, 194, 146, 255 },
                                      (Color){ 55, 150, 112, 255 });
            } else if (o->houses == 5) {
                draw_hotel_sprite(rc.x + rc.w * 0.5f - 11, rc.y + rc.h - 17);
            }
        }

        EndTextureMode();
        BeginTextureMode(r->post);
        r->board_cache_valid = 1;
        r->board_cache_inspect = inspect_sq;
        r->board_cache_w = W;
        r->board_cache_h = H;
        if (nsq != r->board_cache_nsq) {
            Ownership *no = realloc(r->board_cache_own,
                                    (size_t)nsq * sizeof *no);
            if (no) {
                r->board_cache_own = no;
                r->board_cache_nsq = nsq;
            }
        }
        if (r->board_cache_own && r->board_cache_nsq == nsq)
            memcpy(r->board_cache_own, g->own, (size_t)nsq * sizeof(Ownership));
    }

    Rectangle bSrc = { 0, 0, (float)r->boardRt.texture.width, -(float)r->boardRt.texture.height };
    Rectangle bDst = { 0, 0, (float)W, (float)H };
    DrawTexturePro(r->boardRt.texture, bSrc, bDst, (Vector2){ 0, 0 }, 0.0f, WHITE);

    if (nsq > r->tok_cap) {
        int *np = realloc(r->tok_scratch, (size_t)nsq * 4 * sizeof *np);
        if (np) {
            r->tok_scratch = np;
            r->tok_cap = nsq;
        }
    }
    int *tok_total = NULL, *tok_seen = NULL, *tok_bits = NULL, *tok_drawn = NULL;
    int use_buckets = 0;
    if (r->tok_scratch) {
        use_buckets = 1;
        tok_total = r->tok_scratch;
        tok_seen = tok_total + nsq;
        tok_bits = tok_seen + nsq;
        tok_drawn = tok_bits + nsq;
        memset(tok_total, 0, (size_t)nsq * 4 * sizeof *tok_total);
        for (uint16_t seat = 0; seat < g->num_players; seat++) {
            const Player *p = &g->players[seat];
            if (!p->used || p->bankrupt) continue;
            int pos = (int)p->pos;
            if (pos >= nsq) continue;
            tok_total[pos]++;
            if (seat == g->current) tok_bits[pos] |= 1;
            else if (seat == r->local_seat) tok_bits[pos] |= 2;
        }
    }

    for (uint16_t seat = 0; seat < g->num_players; seat++) {
        const Player *p = &g->players[seat];
        if (!p->used || p->bankrupt) continue;

        int pos = (int)p->pos;
        int idx = 0, count = 0, bits = 0, prio = 0;
        if (use_buckets && pos < nsq) {
            idx = tok_seen[pos]++;
            count = tok_total[pos];
            bits = tok_bits[pos];
            prio = ((bits & 1) ? 1 : 0) + ((bits & 2) ? 1 : 0);
        } else {
            for (uint16_t o2 = 0; o2 < g->num_players; o2++) {
                const Player *q = &g->players[o2];
                if (!q->used || q->bankrupt || q->pos != p->pos) continue;
                if (o2 < seat) idx++;
                count++;
            }
        }

        int has_extra = use_buckets && pos < nsq && count > 5;
        int limit = has_extra ? (5 - prio) : count;
        int is_prio = (seat == g->current || seat == r->local_seat);
        if (has_extra && idx >= limit && !is_prio) {
            if (seat < TOKEN_ANIM_CAP && !r->token_anim[seat].active)
                r->token_sq[seat] = pos;
            continue;
        }

        int vis_idx;
        if (!has_extra || idx < limit) vis_idx = idx;
        else if (seat == g->current) vis_idx = limit;
        else vis_idx = limit + ((bits & 1) ? 1 : 0);
        int vis_count = has_extra ? 5 : count;
        float slot_off = ((float)vis_idx - (float)(vis_count - 1) * 0.5f) * 18.0f;

        Rect rc_rest = square_rect(b, (int)p->pos, inset);
        float gx = rc_rest.x + rc_rest.w * 0.5f + slot_off;
        float gy = rc_rest.y + rc_rest.h * 0.5f;
        float hop_z = 0.0f;
        int show_jail = p->in_jail;

        if (seat < TOKEN_ANIM_CAP && r->token_anim[seat].active) {
            const TokenAnim *ta = &r->token_anim[seat];
            show_jail = 0;
            if (ta->progress <= 0.0f) {
                Rect rc0 = square_rect(b, ta->from_sq, inset);
                gx = rc0.x + rc0.w * 0.5f;
                gy = rc0.y + rc0.h * 0.5f;
            } else if (ta->steps != 0) {
                int nsq = b->num_squares;
                int abs_s = ta->steps < 0 ? -ta->steps : ta->steps;
                int dir = ta->steps < 0 ? -1 : 1;
                float fstep = ta->progress / ta->step_dur;
                int cur_idx = (int)fstep;
                if (cur_idx >= abs_s) cur_idx = abs_s - 1;
                float frac = clampf(fstep - (float)cur_idx, 0.0f, 1.0f);
                float ease = frac * frac * (3.0f - 2.0f * frac);

                int sq_a = (ta->from_sq + dir * cur_idx) % nsq;
                if (sq_a < 0) sq_a += nsq;
                int sq_b = (ta->from_sq + dir * (cur_idx + 1)) % nsq;
                if (sq_b < 0) sq_b += nsq;

                Rect rcA = square_rect(b, sq_a, inset);
                Rect rcB = square_rect(b, sq_b, inset);
                float ax = rcA.x + rcA.w * 0.5f;
                float ay = rcA.y + rcA.h * 0.5f;
                float bx = rcB.x + rcB.w * 0.5f + ((cur_idx == abs_s - 1 && !ta->has_next) ? slot_off : 0.0f);
                float by = rcB.y + rcB.h * 0.5f;

                gx = ax + (bx - ax) * ease;
                gy = ay + (by - ay) * ease;
                hop_z = sinf(frac * 3.14159265f) * 14.0f;
            } else {
                float frac = clampf(ta->progress / ta->step_dur, 0.0f, 1.0f);
                float ease = frac * frac * (3.0f - 2.0f * frac);
                Rect rcA = square_rect(b, ta->from_sq, inset);
                Rect rcB = square_rect(b, ta->to_sq, inset);
                float ax = rcA.x + rcA.w * 0.5f;
                float ay = rcA.y + rcA.h * 0.5f;
                float bx = rcB.x + rcB.w * 0.5f + slot_off;
                float by = rcB.y + rcB.h * 0.5f;

                gx = ax + (bx - ax) * ease;
                gy = ay + (by - ay) * ease;
                hop_z = sinf(frac * 3.14159265f) * 42.0f;
            }
        } else if (seat < TOKEN_ANIM_CAP) {
            r->token_sq[seat] = (int)p->pos;
        }
        if (use_buckets && pos < nsq) tok_drawn[pos]++;

        Color tc = TOKEN_COLORS[p->token % 16];
        float sh_r = clampf(10.5f - hop_z * 0.08f, 6.5f, 10.5f);
        float sh_a = clampf(0.50f - hop_z * 0.008f, 0.16f, 0.50f);
        DrawCircle((int)(gx + 1.0f + hop_z * 0.25f), (int)(gy + 2.0f + hop_z * 0.30f),
                   sh_r, Fade(BLACK, sh_a));

        float ty = gy - hop_z;
        DrawCircle((int)gx, (int)ty, 10.0f, tc);
        DrawCircleLines((int)gx, (int)ty, 10.0f,
                        (seat == g->current) ? WHITE : Fade(BLACK, 0.6f));
        if (show_jail) {
            draw_text_crisp(r->fontSmall, "J",
                            (Vector2){ gx - 4, ty - 9 }, 16.0f, WHITE);
        }
    }

    if (use_buckets) {
        for (int pos = 0; pos < nsq; pos++) {
            int hidden = tok_total[pos] - tok_drawn[pos];
            if (hidden <= 0) continue;
            Rect rc = square_rect(b, pos, inset);
            draw_text_crisp(r->fontSmall, TextFormat("+%d", hidden),
                            (Vector2){ rc.x + rc.w * 0.5f - 8.0f,
                                       rc.y + rc.h * 0.5f + 12.0f },
                            13.0f, GOLD);
        }
    }
}

void renderer_draw_players(Renderer *r, const GameState *g, uint16_t my_seat)
{
    if (!r || !g || g->num_players == 0) return;
    float ix, iy, iw, ih;
    board_inner_area(g->board, &ix, &iy, &iw, &ih);
    float right = ix + iw - 10.0f;
    float y = iy + 42.0f;
    float max_y = iy + ih - 54.0f;
    int max_rows = (int)((max_y - y) / 28.0f);
    if (max_rows < 1) max_rows = 1;

    uint16_t shown[64];
    int n_shown = 0;
    int cap = max_rows < 64 ? max_rows : 64;

    if ((int)g->num_players <= cap) {
        for (uint16_t s = 0; s < g->num_players; s++)
            if (g->players[s].used) shown[n_shown++] = s;
    } else {
        if (my_seat < g->num_players && g->players[my_seat].used)
            shown[n_shown++] = my_seat;
        if (g->current < g->num_players && g->current != my_seat &&
            g->players[g->current].used && n_shown < cap)
            shown[n_shown++] = g->current;
        uint16_t start = (g->current < g->num_players) ? g->current : 0;
        for (uint16_t k = 0; k < g->num_players && n_shown < cap - 1; k++) {
            uint16_t s = (uint16_t)((start + k) % g->num_players);
            if (!g->players[s].used || s == my_seat || s == g->current) continue;
            shown[n_shown++] = s;
        }
    }

    int has_more = ((int)g->num_players > n_shown);
    float card_w = 285.0f;
    float card_x = ix + iw - card_w;
    float card_y = iy + 30.0f;
    float card_h = (float)(n_shown + (has_more ? 1 : 0)) * 28.0f + 18.0f;
    if (card_y + card_h > max_y + 20.0f) card_h = max_y + 20.0f - card_y;
    if (n_shown > 0 && card_h > 20.0f) {
        DrawRectangleRounded((Rectangle){ card_x, card_y, card_w, card_h },
                             0.12f, 6, (Color){ 35, 44, 51, 225 });
        DrawRectangleRoundedLinesEx((Rectangle){ card_x, card_y, card_w, card_h },
                                    0.12f, 6, 1.5f, (Color){ 61, 77, 87, 255 });
    }

    int active_cnt = (g->phase == PH_DEBT && g->debt_each)
                   ? game_active_count(g) : 0;
    for (int i = 0; i < n_shown && y + 24.0f <= max_y; i++) {
        uint16_t seat = shown[i];
        const Player *p = &g->players[seat];
        Color tc = TOKEN_COLORS[p->token % 16];
        int32_t shown_cash = p->cash;
        if (g->phase == PH_DEBT && g->debtor == seat) {
            int32_t debt = g->debt_each
                ? g->debt_value * (active_cnt > 1 ? active_cnt - 1 : 0)
                : g->debt;
            shown_cash -= debt;
        }
        char money[24];
        if (shown_cash < 0)
            snprintf(money, sizeof money, "-$%d", -shown_cash);
        else
            snprintf(money, sizeof money, "$%d", shown_cash);
        char line[72];
        snprintf(line, sizeof line, "%s  %s%s%s",
                 p->name, money,
                 p->bankrupt ? " (out)" : p->in_jail ? " (jail)" : "",
                 (!p->is_bot && !p->connected) ? " [dc]" : "");
        float row_fs = text_fit_size(r, line, card_w - 30.0f, 24.0f,
                                     clampf(28.0f * 0.86f, 10.0f, 26.0f), 9.0f);
        Font lf = pick_font(r, row_fs);
        float tw = MeasureTextEx(lf, line, row_fs, 1.0f).x;
        float tx = right - tw;
        if (tx < card_x + 10.0f) tx = card_x + 10.0f;
        DrawCircle((int)(tx - 14.0f), (int)(y + 13.0f), 7.0f, tc);
        DrawCircleLines((int)(tx - 14.0f), (int)(y + 13.0f), 7.0f,
                        seat == g->current ? (Color){ 244, 238, 224, 255 }
                                           : Fade(BLACK, 0.6f));
        Color text_col = p->bankrupt ? (Color){ 125, 138, 145, 180 } : WHITE;
        if (seat == my_seat) text_col = tc;
        draw_text_crisp(lf, line, (Vector2){ tx, y }, row_fs, text_col);
        y += 28.0f;
    }

    if (has_more && y + 20.0f <= max_y) {
        const char *more = TextFormat("... +%u more",
                                      (unsigned)(g->num_players - (uint16_t)n_shown));
        float tw = MeasureTextEx(r->fontSmall, more, 18.0f, 1.0f).x;
        draw_text_crisp(r->fontSmall, more, (Vector2){ right - tw, y }, 18.0f,
                        (Color){ 232, 236, 232, 255 });
    }
}

void renderer_set_local_seat(Renderer *r, uint16_t seat)
{
    if (r) r->local_seat = seat;
}

void renderer_draw_prompt(Renderer *r, const GameState *g, uint16_t my_seat)
{
    const char *prompt = NULL;
    const OpenTrade *incoming = game_first_trade_to(g, my_seat);
    if (incoming) {
        if (r->trade_prompt_id != incoming->id) {
            r->trade_prompt_id = incoming->id;
            r->trade_prompt_until = r->time + 5.0;
        }
        if (r->time < r->trade_prompt_until)
            prompt = TextFormat("%s offers a trade - press T to review",
                                pname(g, incoming->from));
    }
    if (!prompt) {
        switch (g->phase) {
        case PH_LOBBY:
            if (g->num_players < 2) prompt = "waiting for players...";
            break;
        case PH_ROLL:
        case PH_BUY:
        case PH_CARD:
        case PH_END_TURN:
            if (g->current != my_seat)
                prompt = TextFormat("waiting for %s...", g->players[g->current].name);
            break;
        case PH_DEBT:
            if (g->debtor == my_seat)
                prompt = TextFormat("you owe $%d - raise cash or declare bankrupt", g->debt);
            else
                prompt = TextFormat("waiting for %s...", g->players[g->debtor].name);
            break;
        default:
            break;
        }
    }
    if (!prompt) return;

    Rect br;
    board_bounds(&br);
    float max_fs = clampf(fminf(br.w, br.h) * 0.035f, 12.0f, 28.0f);
    float size = text_fit_size(r, prompt, br.w - 40.0f, br.h - 20.0f,
                               max_fs, 10.0f);
    Font pf = pick_font(r, size);
    Vector2 ts = MeasureTextEx(pf, prompt, size, 1.0f);
    float center_y = br.y + br.h * 0.5f;
    if (mobile_mode() == 0 && g && g->board) {
        float ix, iy, iw, ih;
        board_inner_area(g->board, &ix, &iy, &iw, &ih);
        DesktopLayout D = desktop_layout(r, g->board);
        float top = iy;
        float bottom = D.log_box.y - 8.0f;
        if (bottom > top + 24.0f) center_y = (top + bottom) * 0.5f;
    }
    Vector2 pos = { br.x + (br.w - ts.x) * 0.5f,
                    center_y - ts.y * 0.5f };
    draw_text_crisp(pf, prompt, pos, size, YELLOW);
}

static void draw_text_fit(Renderer *r, const char *text, Vector2 pos,
                          float maxw, float size, Color col)
{
    Font f = pick_font(r, size);
    char buf[160];
    mono_str_copy(buf, sizeof buf, text);
    size_t len = strlen(buf);
    float w = MeasureTextEx(f, buf, size, 1.0f).x;
    if (w > maxw && w > 0.0f && size > 13.0f) {
        size = clampf(floorf(size * (maxw / w)), 13.0f, size);
        f = pick_font(r, size);
        while (size > 13.0f && MeasureTextEx(f, buf, size, 1.0f).x > maxw) {
            size -= 1.0f;
            f = pick_font(r, size);
        }
    }
    if (len > 0 && MeasureTextEx(f, buf, size, 1.0f).x > maxw) {
        size_t lo = 0, hi = len;
        while (lo < hi) {
            size_t mid = (lo + hi + 1) / 2;
            char saved = buf[mid];
            buf[mid] = '\0';
            float mw = MeasureTextEx(f, buf, size, 1.0f).x;
            buf[mid] = saved;
            if (mw <= maxw) lo = mid;
            else hi = mid - 1;
        }
        buf[lo] = '\0';
    }
    draw_text_crisp(f, buf, pos, size, col);
}

int renderer_draw_auction(Renderer *r, const GameState *g, uint16_t my_seat)
{
    if (!r || !g || g->phase != PH_AUCTION) return 0;
    const SquareDef *q = &g->board->sq[g->auction_sq];
    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.45f));
    float cx = W * 0.5f, cy = H * 0.5f;
    float pw = 420.0f, ph = 260.0f;
    if (pw > W - 36.0f) pw = W - 36.0f;
    float px = cx - pw * 0.5f, py = cy - ph * 0.5f;

    DrawRectangleRounded((Rectangle){ px + 8, py + 12, pw, ph },
                         0.05f, 6, Fade(BLACK, 0.5f));
    DrawRectangle((int)px, (int)py, (int)pw, (int)ph, (Color){ 35, 44, 51, 240 });
    Color band = (q->group != GROUP_NONE)
               ? color_from_u32(g->board->groups[q->group].color)
               : GOLD;
    DrawRectangle((int)px, (int)py, (int)pw, 32, Fade(band, 0.8f));
    DrawRectangleLinesEx((Rectangle){ px, py, pw, ph }, 2.0f, GOLD);

    draw_text_fit(r, TextFormat("AUCTION: %s", sqname_line(g->board, g->auction_sq)),
                  (Vector2){ px + 12, py + 5 }, pw - 24.0f, 24.0f, WHITE);
    draw_text_crisp(r->fontSmall, TextFormat("List Price: $%d   (Your Cash: $%d)",
                                             q->price, g->players[my_seat].cash),
                    (Vector2){ px + 14, py + 42 }, 18.0f, LIGHTGRAY);

    const char *leader = (g->auction_high == SEAT_NONE)
                       ? "no bids"
                       : pname(g, g->auction_high);
    draw_text_crisp(r->font, TextFormat("High Bid: $%d (%s)", g->auction_bid, leader),
                    (Vector2){ px + 14, py + 68 }, 22.0f, YELLOW);

    float y = py + 102;
    for (uint16_t s = 0; s < g->num_players && y < py + ph - 66; s++) {
        if (!g->players[s].used || g->players[s].bankrupt) continue;
        int passed = g->auction_passed && g->auction_passed[s];
        const char *tag = passed ? "passed" : (s == g->auction_turn ? "BIDDING" : "active");
        Color col = passed ? GRAY : (s == g->auction_turn ? (s == my_seat ? GOLD : WHITE) : LIGHTGRAY);
        draw_text_crisp(r->fontSmall, TextFormat("%s: %s", g->players[s].name, tag),
                        (Vector2){ px + 18, y }, 18.0f, col);
        y += 22.0f;
    }

    int clicked = 0;
    if (g->auction_turn == my_seat) {
        int32_t cash = g->players[my_seat].cash;
        int can10 = (cash >= g->auction_bid + 10);
        int can50 = (cash >= g->auction_bid + 50);
        int can_pass = (my_seat != g->auction_high);
        float bw = (pw - 44.0f) / 3.0f;
        if (draw_button(r, (Rectangle){ px + 14, py + ph - 48, bw, 36 },
                        "+$10", (Color){ 46, 120, 76, 255 }, GOLD, can10))
            clicked = 1;
        if (draw_button(r, (Rectangle){ px + 22 + bw, py + ph - 48, bw, 36 },
                        "+$50", (Color){ 42, 92, 130, 255 }, SKYBLUE, can50))
            clicked = 2;
        if (draw_button(r, (Rectangle){ px + 30 + bw * 2, py + ph - 48, bw, 36 },
                        "Pass", (Color){ 110, 44, 48, 255 }, RED, can_pass))
            clicked = 3;
    }
    return clicked;
}

// --- trade menu helpers -----------------------------------------------------

static int trade_pick_index(const int *list, int count, int sq)
{
    for (int i = 0; i < count; i++)
        if (list[i] == sq) return i;
    return -1;
}

static int trade_pick_has(const int *list, int count, int sq)
{
    return trade_pick_index(list, count, sq) >= 0;
}

static int trade_pick_toggle(int *list, int count, int sq)
{
    int idx = trade_pick_index(list, count, sq);
    if (idx >= 0) {
        list[idx] = list[count - 1];
        return count - 1;
    }
    if (count < TRADE_MAX_PICKS) list[count++] = sq;
    return count;
}

static int trade_owned_count(const GameState *g, uint16_t seat)
{
    int n = 0;
    for (int sq = 0; sq < g->board->num_squares; sq++)
        if (g->own[sq].owner == seat + 1 && game_can_trade_property(g, sq))
            n++;
    return n;
}

static int trade_owned_nth(const GameState *g, uint16_t seat, int idx)
{
    for (int sq = 0; sq < g->board->num_squares; sq++) {
        if (g->own[sq].owner != seat + 1 || !game_can_trade_property(g, sq))
            continue;
        if (idx-- == 0) return sq;
    }
    return -1;
}

static void draw_trade_props(Renderer *r, const GameState *g, uint16_t owner_seat,
                             int *picks, int *count, int *page,
                             Rectangle area, Color accent)
{
    int nsq = g->board->num_squares;
    int use_cache = 0;
    if (nsq > r->trade_sq_cap || !r->trade_sq_cache) {
        int *arr = realloc(r->trade_sq_cache, (size_t)nsq * sizeof *arr);
        if (arr) {
            r->trade_sq_cache = arr;
            r->trade_sq_cap = nsq;
        }
    }
    if (r->trade_sq_cache && r->trade_sq_cap >= nsq) use_cache = 1;

    int total = 0;
    if (use_cache) {
        for (int sq = 0; sq < nsq; sq++) {
            if (g->own[sq].owner == owner_seat + 1 &&
                game_can_trade_property(g, sq))
                r->trade_sq_cache[total++] = sq;
        }
    } else {
        total = trade_owned_count(g, owner_seat);
    }
    const int rowH = 26;
    int rows = (int)((area.height - 34.0f) / rowH);
    if (rows < 1) rows = 1;
    int pages = (total + rows - 1) / rows;
    if (pages < 1) pages = 1;
    if (*page >= pages) *page = pages - 1;
    if (*page < 0) *page = 0;

    DrawRectangleRounded(area, 0.04f, 4, (Color){ 30, 38, 44, 220 });
    DrawRectangleRoundedLinesEx(area, 0.04f, 4, 1.0f, Fade(accent, 0.55f));

    if (total == 0) {
        draw_text_crisp(r->fontSmall, "(no tradeable properties)",
                        (Vector2){ area.x + 10, area.y + 10 }, 17.0f, GRAY);
    }

    float y = area.y + 6;
    for (int i = 0; i < rows; i++) {
        int idx = *page * rows + i;
        if (idx >= total) break;
        int sq = use_cache ? r->trade_sq_cache[idx]
                           : trade_owned_nth(g, owner_seat, idx);
        if (sq < 0) break;
        Rectangle row = { area.x + 6, y, area.width - 12, (float)rowH - 2 };
        int sel = trade_pick_has(picks, *count, sq);
        int hov = CheckCollisionPointRec(GetMousePosition(), row);
        if (hov) DrawRectangleRounded(row, 0.25f, 4, Fade(accent, 0.18f));
        DrawRectangleRounded((Rectangle){ row.x + 4, row.y + 5, 13, 13 }, 0.3f, 3,
                             sel ? accent : (Color){ 30, 40, 60, 255 });
        draw_text_crisp(r->fontSmall, sqname_line(g->board, sq),
                        (Vector2){ row.x + 24, row.y + 2 }, 17.0f,
                        sel ? WHITE : LIGHTGRAY);
        if (g->own[sq].mortgaged)
            draw_text_crisp(r->fontSmall, "M",
                            (Vector2){ row.x + row.width - 18, row.y + 2 },
                            17.0f, ORANGE);
        if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
            *count = trade_pick_toggle(picks, *count, sq);
        y += rowH;
    }

    float fy = area.y + area.height - 28.0f;
    if (draw_button_sz(r, (Rectangle){ area.x + 6, fy, 28, 22 },
                       "<", 17.0f, (Color){ 30, 42, 62, 240 }, accent, pages > 1)) {
        *page = (*page + pages - 1) % pages;
    }
    if (draw_button_sz(r, (Rectangle){ area.x + area.width - 34, fy, 28, 22 },
                       ">", 17.0f, (Color){ 30, 42, 62, 240 }, accent, pages > 1)) {
        *page = (*page + 1) % pages;
    }
    draw_text_crisp(r->fontSmall,
                    TextFormat("page %d/%d   %d sel", *page + 1, pages, *count),
                    (Vector2){ area.x + 42, fy + 2 }, 17.0f, LIGHTGRAY);
}

static void draw_trade_cash(Renderer *r, const char *label, int32_t *val,
                            char *text, size_t tcap, int focus_id, int *focus,
                            int32_t max, Rectangle area, Color accent)
{
    if (max < 0) max = 0;
    if (*val < 0) *val = 0;
    if (*val > max) *val = max;

    draw_text_crisp(r->fontSmall, label, (Vector2){ area.x, area.y }, 17.0f, accent);
    Rectangle sliderRc = { area.x, area.y + 22.0f, area.width - 104.0f, 22.0f };
    Rectangle entryRc  = { area.x + area.width - 96.0f, area.y + 16.0f, 96.0f, 32.0f };

    int changed = draw_slider(sliderRc, val, 0, max, 10, 1);
    if (*val > max) *val = max;
    if (changed) snprintf(text, tcap, "%d", *val);

    draw_input_field(r, entryRc, "", text, *focus == focus_id, "0");
    web_register_field(r, entryRc, text, tcap, 1, 0);
    if (IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
        CheckCollisionPointRec(GetMousePosition(), entryRc)) {
        *focus = focus_id;
    }
    if (*focus == focus_id) {
        text_edit_digits(text, tcap);
        if (text[0]) {
            int v = atoi(text);
            if (v < 0) v = 0;
            if (v > max) v = max;
            *val = v;
        }
    } else {
        snprintf(text, tcap, "%d", *val);
    }
    draw_text_crisp(r->fontSmall, TextFormat("max $%d", max),
                    (Vector2){ area.x, area.y + 48.0f }, 17.0f, GRAY);
}

static void trade_summary(const OpenTrade *tr, char *buf, size_t cap)
{
    int32_t cash = tr->offer.cash;
    if (cash > 0)
        snprintf(buf, cap, "$%d + %u prop%s", cash, tr->offer.num_give,
                 tr->offer.num_give == 1 ? "" : "s");
    else if (cash < 0)
        snprintf(buf, cap, "$%d + %u prop%s", -cash, tr->offer.num_want,
                 tr->offer.num_want == 1 ? "" : "s");
    else
        snprintf(buf, cap, "%u prop%s for %u prop%s", tr->offer.num_give,
                 tr->offer.num_give == 1 ? "" : "s", tr->offer.num_want,
                 tr->offer.num_want == 1 ? "" : "s");
}

static void trade_draft_clear(RendererTradeDraft *d)
{
    d->negotiate_id = 0;
    d->to = SEAT_NONE;
    d->give_count = d->want_count = 0;
    d->give_page = d->want_page = 0;
    d->list_page = 0;
    d->cash_give = d->cash_want = 0;
    d->give_text[0] = d->want_text[0] = '\0';
    d->cash_focus = 0;
}

static int trade_draft_empty(const RendererTradeDraft *d)
{
    return d->give_count == 0 && d->want_count == 0 &&
           d->cash_give == 0 && d->cash_want == 0;
}

static void trade_draft_counter(RendererTradeDraft *d, const OpenTrade *tr)
{
    trade_draft_clear(d);
    d->negotiate_id = tr->id;
    d->to = tr->from;
    for (uint16_t i = 0; i < tr->offer.num_want && d->give_count < TRADE_MAX_PICKS; i++)
        d->give_sq[d->give_count++] = tr->offer.want[i];
    for (uint16_t i = 0; i < tr->offer.num_give && d->want_count < TRADE_MAX_PICKS; i++)
        d->want_sq[d->want_count++] = tr->offer.give[i];
    if (tr->offer.cash < 0) d->cash_give = -tr->offer.cash;
    if (tr->offer.cash > 0) d->cash_want = tr->offer.cash;
    snprintf(d->give_text, sizeof d->give_text, "%d", d->cash_give);
    snprintf(d->want_text, sizeof d->want_text, "%d", d->cash_want);
}

static int trade_view_list(Renderer *r, const GameState *g, uint16_t my_seat,
                           RendererTradeDraft *d, Rectangle body)
{
    draw_text_crisp(r->fontSmall, "Every open trade is visible to all players.",
                    (Vector2){ body.x, body.y }, 18.0f, LIGHTGRAY);

    float y = body.y + 26.0f;
    const float rowH = 50.0f;
    float list_bottom = body.y + body.height - 52.0f;
    int max_rows = (int)((list_bottom - y) / rowH);
    if (max_rows < 1) max_rows = 1;
    int total = g->num_trades;
    int pages = (total + max_rows - 1) / max_rows;
    if (pages < 1) pages = 1;
    if (d->list_page >= pages) d->list_page = pages - 1;
    if (d->list_page < 0) d->list_page = 0;
    int first = d->list_page * max_rows;

    if (total == 0) {
        draw_text_crisp(r->font, "No open trades.",
                        (Vector2){ body.x + 8, y + 10 }, 22.0f, GRAY);
    }

    for (int i = first; i < total && y + rowH <= list_bottom; i++) {
        const OpenTrade *tr = &g->trades[i];
        Rectangle row = { body.x, y, body.width, rowH - 6.0f };
        int hov = CheckCollisionPointRec(GetMousePosition(), row);
        Color accent = (tr->offer.to == my_seat) ? GOLD
                     : (tr->from == my_seat) ? SKYBLUE : LIGHTGRAY;
        DrawRectangleRounded(row, 0.18f, 4,
                             hov ? (Color){ 40, 54, 80, 240 } : (Color){ 24, 34, 52, 230 });
        DrawRectangleRoundedLinesEx(row, 0.18f, 4, 1.0f, Fade(accent, hov ? 0.9f : 0.5f));

        char summary[80];
        trade_summary(tr, summary, sizeof summary);
        draw_text_crisp(r->fontSmall, TextFormat("Trade #%u", (unsigned)tr->id),
                        (Vector2){ row.x + 12, row.y + 6 }, 17.0f, accent);
        draw_text_crisp(r->font, TextFormat("%s -> %s", pname(g, tr->from),
                                            pname(g, tr->offer.to)),
                        (Vector2){ row.x + 120, row.y + 3 }, 21.0f, WHITE);
        draw_text_crisp(r->fontSmall, summary,
                        (Vector2){ row.x + 12, row.y + 24 }, 17.0f, LIGHTGRAY);

        if (hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT)) {
            d->detail_id = tr->id;
            d->view = TRADE_VIEW_DETAILS;
        }
        y += rowH;
    }

    float fy = body.y + body.height - 40.0f;
    if (draw_button(r, (Rectangle){ body.x, fy, 170.0f, 38.0f }, "Place Trade",
                    (Color){ 42, 92, 130, 255 }, SKYBLUE, 1)) {
        trade_draft_clear(d);
        d->view = TRADE_VIEW_PICK_PLAYER;
    }
    if (my_seat == g->current && g->phase == PH_END_TURN &&
        draw_button(r, (Rectangle){ body.x + body.width - 130.0f, fy, 130.0f, 38.0f },
                    "End Turn", (Color){ 46, 130, 82, 255 }, GOLD, 1)) {
        return 7;
    }

    if (pages > 1) {
        float pagex = body.x + body.width * 0.5f - 90.0f;
        if (draw_button_sz(r, (Rectangle){ pagex, fy, 30.0f, 38.0f },
                           "<", 18.0f, (Color){ 30, 42, 62, 240 }, SKYBLUE, 1))
            d->list_page = (d->list_page + pages - 1) % pages;
        if (draw_button_sz(r, (Rectangle){ pagex + 150.0f, fy, 30.0f, 38.0f },
                           ">", 18.0f, (Color){ 30, 42, 62, 240 }, SKYBLUE, 1))
            d->list_page = (d->list_page + 1) % pages;
        draw_text_crisp(r->fontSmall,
                        TextFormat("%d/%d", d->list_page + 1, pages),
                        (Vector2){ pagex + 66.0f, fy + 10.0f }, 17.0f, LIGHTGRAY);
    }
    return 0;
}

static int trade_view_pick(Renderer *r, const GameState *g, uint16_t my_seat,
                           RendererTradeDraft *d, Rectangle body)
{
    draw_text_crisp(r->font, "Choose a player to trade with",
                    (Vector2){ body.x, body.y }, 22.0f, SKYBLUE);
    uint16_t stack_cnt[256];
    uint16_t *cnt = NULL;
    if (g->num_players <= 256) {
        cnt = stack_cnt;
        memset(cnt, 0, (size_t)g->num_players * sizeof *cnt);
    } else {
        cnt = calloc(g->num_players, sizeof *cnt);
    }
    if (cnt) {
        for (int sq = 0; sq < g->board->num_squares; sq++) {
            uint16_t owner = g->own[sq].owner;
            if (owner == OWNER_NONE || !game_can_trade_property(g, sq))
                continue;
            uint16_t seat_i = (uint16_t)(owner - 1);
            if (seat_i < g->num_players) cnt[seat_i]++;
        }
    }
    float y = body.y + 36.0f;
    for (uint16_t s = 0; s < g->num_players && y + 46.0f <= body.y + body.height - 52; s++) {
        if (s == my_seat || !g->players[s].used || g->players[s].bankrupt) continue;
        Rectangle row = { body.x, y, body.width, 40.0f };
        Color accent = TOKEN_COLORS[g->players[s].token % 16];
        if (draw_button_sz(r, row, "", 17.0f, (Color){ 24, 34, 52, 235 }, accent, 1)) {
            trade_draft_clear(d);
            d->to = s;
            d->view = TRADE_VIEW_BUILDER;
        }
        DrawCircle((int)(row.x + 16.0f), (int)(row.y + 20.0f), 7.5f, accent);
        draw_text_crisp(r->font, g->players[s].name,
                        (Vector2){ row.x + 32.0f, row.y + 8.0f }, 22.0f, WHITE);
        int prop_cnt = cnt ? (int)cnt[s] : trade_owned_count(g, s);
        draw_text_crisp(r->fontSmall,
                        TextFormat("$%d   %d properties", g->players[s].cash,
                                   prop_cnt),
                        (Vector2){ row.x + row.width - 230.0f, row.y + 10.0f },
                        18.0f, LIGHTGRAY);
        y += 46.0f;
    }
    if (cnt && cnt != stack_cnt) free(cnt);
    float fy = body.y + body.height - 40.0f;
    if (draw_button(r, (Rectangle){ body.x, fy, 120.0f, 38.0f }, "Back",
                    (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1)) {
        d->view = TRADE_VIEW_LIST;
    }
    return 0;
}

static int trade_view_builder(Renderer *r, const GameState *g, uint16_t my_seat,
                              RendererTradeDraft *d, Rectangle body)
{
    if (d->to == SEAT_NONE || d->to >= g->num_players ||
        !g->players[d->to].used || g->players[d->to].bankrupt) {
        d->view = TRADE_VIEW_PICK_PLAYER;
        return 0;
    }

    draw_text_crisp(r->font,
                    TextFormat("%s  You -> %s",
                               d->negotiate_id ? "COUNTER OFFER" : "NEW TRADE",
                               pname(g, d->to)),
                    (Vector2){ body.x, body.y }, 22.0f, SKYBLUE);

    int32_t net = d->cash_give - d->cash_want;
    draw_text_crisp(r->fontSmall,
                    net == 0 ? "net cash: $0"
                             : TextFormat("net cash: %s$%d",
                                          net > 0 ? "you pay " : "you receive ",
                                          net > 0 ? net : -net),
                    (Vector2){ body.x + body.width - 230.0f, body.y + 3.0f },
                    18.0f, YELLOW);

    float top = body.y + 32.0f;
    float colW = (body.width - 26.0f) * 0.5f;
    Rectangle left  = { body.x, top, colW, body.y + body.height - top - 52.0f };
    Rectangle right = { body.x + colW + 26.0f, top, colW, left.height };

    DrawLine((int)(body.x + colW + 13.0f), (int)top,
             (int)(body.x + colW + 13.0f), (int)(top + left.height),
             Fade(WHITE, 0.25f));

    draw_trade_cash(r, "You give", &d->cash_give, d->give_text,
                    sizeof d->give_text, 1, &d->cash_focus,
                    g->players[my_seat].cash,
                    (Rectangle){ left.x, left.y, left.width, 72.0f }, GREEN);
    draw_trade_cash(r, "You request", &d->cash_want, d->want_text,
                    sizeof d->want_text, 2, &d->cash_focus,
                    g->players[d->to].cash,
                    (Rectangle){ right.x, right.y, right.width, 72.0f }, ORANGE);

    float pickTop = top + 78.0f;
    Rectangle lp = { left.x, pickTop, left.width, body.y + body.height - pickTop - 52.0f };
    Rectangle rp = { right.x, pickTop, right.width, lp.height };
    draw_text_crisp(r->fontSmall, "Your properties",
                    (Vector2){ lp.x, lp.y - 20.0f }, 17.0f, GREEN);
    draw_text_crisp(r->fontSmall, TextFormat("%s's properties", pname(g, d->to)),
                    (Vector2){ rp.x, rp.y - 20.0f }, 17.0f, ORANGE);
    draw_trade_props(r, g, my_seat, d->give_sq, &d->give_count, &d->give_page,
                     lp, GREEN);
    draw_trade_props(r, g, d->to, d->want_sq, &d->want_count, &d->want_page,
                     rp, ORANGE);

    float fy = body.y + body.height - 40.0f;
    int can_send = !trade_draft_empty(d);
    if (draw_button(r, (Rectangle){ body.x, fy, 180.0f, 38.0f },
                    d->negotiate_id ? "Send Counter" : "Send Offer",
                    (Color){ 46, 130, 82, 255 }, GOLD, can_send)) {
        return 5;
    }
    if (draw_button(r, (Rectangle){ body.x + 192.0f, fy, 120.0f, 38.0f },
                    "Back", (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1)) {
        trade_draft_clear(d);
        d->view = TRADE_VIEW_LIST;
    }
    if (my_seat == g->current && g->phase == PH_END_TURN &&
        draw_button(r, (Rectangle){ body.x + body.width - 130.0f, fy, 130.0f, 38.0f },
                    "End Turn", (Color){ 46, 130, 82, 255 }, GOLD, 1)) {
        return 7;
    }
    return 0;
}

static int trade_view_details(Renderer *r, const GameState *g, uint16_t my_seat,
                              RendererTradeDraft *d, Rectangle body)
{
    const OpenTrade *tr = game_find_trade(g, d->detail_id);
    if (!tr) {
        d->view = TRADE_VIEW_LIST;
        return 0;
    }

    draw_text_crisp(r->font,
                    TextFormat("Trade #%u   %s -> %s", (unsigned)tr->id,
                               pname(g, tr->from), pname(g, tr->offer.to)),
                    (Vector2){ body.x, body.y }, 22.0f, SKYBLUE);

    float y = body.y + 36.0f;
    draw_text_crisp(r->fontSmall, "Offers:", (Vector2){ body.x, y }, 18.0f, GREEN);
    y += 22.0f;
    if (tr->offer.cash > 0) {
        draw_text_crisp(r->fontSmall, TextFormat("  $%d cash", tr->offer.cash),
                        (Vector2){ body.x, y }, 18.0f, WHITE);
        y += 20.0f;
    }
    for (uint16_t i = 0; i < tr->offer.num_give; i++) {
        draw_text_crisp(r->fontSmall, TextFormat("  %s", sqname_line(g->board, tr->offer.give[i])),
                        (Vector2){ body.x, y }, 18.0f, WHITE);
        y += 20.0f;
    }
    if (tr->offer.num_give == 0 && tr->offer.cash <= 0)
        draw_text_crisp(r->fontSmall, "  (nothing)", (Vector2){ body.x, y }, 18.0f, GRAY);

    float ry = body.y + 58.0f;
    draw_text_crisp(r->fontSmall, "Requests:", (Vector2){ body.x + body.width * 0.5f, ry },
                    18.0f, ORANGE);
    ry += 22.0f;
    if (tr->offer.cash < 0) {
        draw_text_crisp(r->fontSmall, TextFormat("  $%d cash", -tr->offer.cash),
                        (Vector2){ body.x + body.width * 0.5f, ry }, 18.0f, WHITE);
        ry += 20.0f;
    }
    for (uint16_t i = 0; i < tr->offer.num_want; i++) {
        draw_text_crisp(r->fontSmall, TextFormat("  %s", sqname_line(g->board, tr->offer.want[i])),
                        (Vector2){ body.x + body.width * 0.5f, ry }, 18.0f, WHITE);
        ry += 20.0f;
    }
    if (tr->offer.num_want == 0 && tr->offer.cash >= 0)
        draw_text_crisp(r->fontSmall, "  (nothing)",
                        (Vector2){ body.x + body.width * 0.5f, ry }, 18.0f, GRAY);

    float fy = body.y + body.height - 40.0f;
    if (tr->offer.to == my_seat) {
        Action chk = { .type = ACT_TRADE_ACCEPT, .player = my_seat,
                       .a = (int32_t)tr->id };
        int can_accept = (game_check(g, &chk) == MONO_OK);
        if (!can_accept) {
            const char *why = "cannot accept: trade is no longer valid";
            if (tr->offer.cash < 0 &&
                g->players[my_seat].cash < -tr->offer.cash) {
                why = TextFormat("cannot accept: need $%d more cash",
                                 -tr->offer.cash - g->players[my_seat].cash);
            } else if (tr->offer.cash > 0 &&
                       g->players[tr->from].cash < tr->offer.cash) {
                why = TextFormat("cannot accept: %s lacks cash",
                                 pname(g, tr->from));
            }
            draw_text_crisp(r->fontSmall, why,
                            (Vector2){ body.x, fy - 24.0f }, 17.0f, ORANGE);
        }
        if (draw_button(r, (Rectangle){ body.x, fy, 118.0f, 38.0f }, "Accept",
                        (Color){ 46, 130, 82, 255 }, GOLD, can_accept)) return 1;
        if (draw_button(r, (Rectangle){ body.x + 126.0f, fy, 128.0f, 38.0f },
                        "Negotiate", (Color){ 42, 92, 130, 255 }, SKYBLUE, 1)) {
            trade_draft_counter(d, tr);
            d->view = TRADE_VIEW_BUILDER;
            return 0;
        }
        if (draw_button(r, (Rectangle){ body.x + 262.0f, fy, 118.0f, 38.0f }, "Reject",
                        (Color){ 110, 44, 48, 255 }, RED, 1)) return 3;
    } else if (tr->from == my_seat) {
        if (draw_button(r, (Rectangle){ body.x, fy, 136.0f, 38.0f }, "Withdraw",
                        (Color){ 110, 44, 48, 255 }, RED, 1)) return 3;
    }
    if (draw_button(r, (Rectangle){ body.x + body.width - 270.0f, fy, 130.0f, 38.0f },
                    "Place Trade", (Color){ 42, 92, 130, 255 }, SKYBLUE, 1)) {
        trade_draft_clear(d);
        d->view = TRADE_VIEW_PICK_PLAYER;
    }
    if (draw_button(r, (Rectangle){ body.x + body.width - 130.0f, fy, 130.0f, 38.0f },
                    "Back", (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1)) {
        d->view = TRADE_VIEW_LIST;
    }
    return 0;
}

int renderer_draw_trade(Renderer *r, const GameState *g, uint16_t my_seat,
                        RendererTradeDraft *draft)
{
    if (!r || !g || !draft || draft->view == TRADE_VIEW_CLOSED) return 0;

    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.45f));

    float pw = 860.0f, ph = 560.0f;
    if (pw > W - 32.0f) pw = W - 32.0f;
    if (ph > H - 40.0f) ph = H - 40.0f;
    float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
    r->trade_rect = (Rectangle){ px, py, pw, ph };

    DrawRectangleRounded((Rectangle){ px + 8, py + 12, pw, ph },
                         0.05f, 6, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph }, 0.05f, 6,
                         (Color){ 35, 44, 51, 246 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph }, 0.05f, 6, 2.0f, SKYBLUE);

    const char *title = draft->view == TRADE_VIEW_LIST      ? "TRADES"
                      : draft->view == TRADE_VIEW_PICK_PLAYER ? "PLACE TRADE"
                      : draft->view == TRADE_VIEW_BUILDER   ? "TRADE BUILDER"
                      : "TRADE DETAILS";
    draw_text_crisp(r->font, title, (Vector2){ px + 18.0f, py + 12.0f }, 22.0f, GOLD);
    if (draw_button_sz(r, (Rectangle){ px + pw - 44.0f, py + 8.0f, 32.0f, 30.0f },
                       "X", 17.0f, (Color){ 110, 44, 48, 255 }, RED, 1)) {
        return 6;
    }

    Rectangle body = { px + 16.0f, py + 50.0f, pw - 32.0f, ph - 66.0f };
    int res = 0;
    switch (draft->view) {
    case TRADE_VIEW_LIST:        res = trade_view_list(r, g, my_seat, draft, body); break;
    case TRADE_VIEW_PICK_PLAYER: res = trade_view_pick(r, g, my_seat, draft, body); break;
    case TRADE_VIEW_BUILDER:     res = trade_view_builder(r, g, my_seat, draft, body); break;
    case TRADE_VIEW_DETAILS:     res = trade_view_details(r, g, my_seat, draft, body); break;
    default: break;
    }
    if (res) return res;
    return 0;
}

typedef struct {
    int code;
    char label[32];
    Color base;
    Color border;
} MobileBtn;

static int collect_secondary_buttons(const GameState *g, uint16_t my_seat,
                                     int inspect_sq, MobileBtn *out, int max)
{
    int n = 0;
    if (!g || my_seat >= g->num_players || g->players[my_seat].bankrupt) return 0;
    if (g->phase == PH_LOBBY || g->phase == PH_GAME_OVER) return 0;
    if (g->current != my_seat) return 0;

    if (inspect_sq >= 0 && inspect_sq < g->board->num_squares &&
        g->own[inspect_sq].owner == my_seat + 1 &&
        (g->phase == PH_ROLL || g->phase == PH_END_TURN || g->phase == PH_DEBT)) {
        if (n < max && game_can_build(g, my_seat, inspect_sq)) {
            out[n] = (MobileBtn){ .code = 13, .label = "Build",
                                  .base = { 40, 120, 72, 245 }, .border = GOLD };
            n++;
        }
        int sell_bld = game_can_sell(g, my_seat, inspect_sq);
        int sell_prop = (g->own[inspect_sq].houses == 0);
        if (n < max && (sell_bld || sell_prop)) {
            out[n] = (MobileBtn){ .code = sell_bld ? 14 : 17, .label = "Sell",
                                  .base = { 110, 74, 34, 245 }, .border = ORANGE };
            n++;
        }
        if (n < max && game_can_mortgage(g, my_seat, inspect_sq)) {
            out[n] = (MobileBtn){ .code = 15, .label = "Mort",
                                  .base = { 90, 52, 92, 245 }, .border = LIGHTGRAY };
            n++;
        }
        if (n < max && g->own[inspect_sq].mortgaged &&
            g->players[my_seat].cash >= game_unmortgage_cost(g, inspect_sq)) {
            out[n] = (MobileBtn){ .code = 16, .label = "Unmort",
                                  .base = { 42, 92, 130, 245 }, .border = SKYBLUE };
            n++;
        }
    }
    if (g->phase == PH_ROLL && g->players[my_seat].in_jail) {
        if (n < max && g->players[my_seat].jail_cards > 0) {
            out[n] = (MobileBtn){ .code = 24, .label = "Use Jail Card",
                                  .base = { 46, 130, 82, 255 }, .border = GOLD };
            n++;
        }
        if (n < max && g->players[my_seat].cash >= g->rules.jail_fine) {
            out[n] = (MobileBtn){ .code = 23,
                                  .base = { 120, 82, 32, 255 }, .border = YELLOW };
            snprintf(out[n].label, sizeof out[n].label, "Pay Fine $%d",
                     g->rules.jail_fine);
            n++;
        }
    }
    return n;
}

int renderer_draw_action_bar(Renderer *r, const GameState *g, uint16_t my_seat,
                             int inspect_sq)
{
    if (!r || !g || g->phase == PH_LOBBY || g->phase == PH_GAME_OVER) return 0;
    float ix, iy, iw, ih;
    board_inner_area(g->board, &ix, &iy, &iw, &ih);
    int alive = (my_seat < g->num_players && !g->players[my_seat].bankrupt);

    // Top-right BG shader switcher
    if (draw_button_sz(r, (Rectangle){ ix + iw - 148.0f, iy + 6.0f, 140.0f, 26.0f },
                       TextFormat("BG: %s", renderer_bg_pattern_name(r)),
                       17.0f, (Color){ 24, 34, 54, 210 }, SKYBLUE, 1))
        return 12;

    UiLayout L;
    ui_layout(r, &L);
    if (L.mode != 0) {
        float ms = mobile_scale();
        float gap = 6.0f * ms;
        int has_incoming = game_first_trade_to(g, my_seat) != NULL;

        float bh = L.bottom.h - 8.0f * ms;
        if (bh < 24.0f * ms) bh = 24.0f * ms;
        float by = L.bottom.y + (L.bottom.h - bh) * 0.5f;
        float bw = clampf(L.bottom.w * 0.28f, 90.0f * ms, 140.0f * ms);
        if (draw_button_fit(r, (Rectangle){ L.bottom.x, by, bw, bh },
                            has_incoming ? "Trade (!)" : "Trade", 18.0f * ms,
                            has_incoming ? (Color){ 200, 140, 40, 255 }
                                         : (Color){ 45, 135, 211, 255 },
                            has_incoming ? (Color){ 243, 185, 88, 255 }
                                         : (Color){ 79, 168, 245, 255 }, alive, 1.0f))
            return 10;
        if (draw_button_fit(r, (Rectangle){ L.bottom.x + L.bottom.w - bw, by, bw, bh },
                            "Bankrupt", 18.0f * ms,
                            (Color){ 217, 76, 67, 255 },
                            (Color){ 254, 95, 85, 255 }, alive, 1.0f))
            return 11;

        int own_turn = (g->current == my_seat);
        if (alive && own_turn) {
            float pbh = L.primary.h - 10.0f * ms;
            float pby = L.primary.y + (L.primary.h - pbh) * 0.5f;
            float pcx = L.primary.x + L.primary.w * 0.5f;
            float pbw = clampf(L.primary.w * 0.42f, 110.0f * ms, 220.0f * ms);
            if (g->phase == PH_ROLL) {
                if (!r->dice_predicted &&
                    draw_button_fit(r, (Rectangle){ pcx - pbw * 0.5f, pby, pbw, pbh },
                                    "ROLL DICE", 19.0f * ms,
                                    (Color){ 230, 157, 53, 255 },
                                    (Color){ 243, 185, 88, 255 }, 1, 1.0f))
                    return 26;
            } else if (g->phase == PH_BUY) {
                int32_t price = g->board->sq[g->players[my_seat].pos].price;
                int can_buy = g->players[my_seat].cash >= price;
                float two_w = clampf((L.primary.w - 3.0f * gap) * 0.5f,
                                     100.0f * ms, 200.0f * ms);
                float total = two_w * 2.0f + gap;
                float x0 = pcx - total * 0.5f;
                if (draw_button_fit(r, (Rectangle){ x0, pby, two_w, pbh },
                                    TextFormat("Buy $%d", price), 19.0f * ms,
                                    (Color){ 46, 130, 82, 255 }, GOLD, can_buy, 1.0f))
                    return 20;
                if (draw_button_fit(r, (Rectangle){ x0 + two_w + gap, pby, two_w, pbh },
                                    g->rules.auction_on_decline ? "Auction" : "Decline",
                                    19.0f * ms, (Color){ 110, 44, 48, 255 }, RED, 1, 1.0f))
                    return 21;
            } else if (g->phase == PH_END_TURN) {
                if (draw_button_fit(r, (Rectangle){ pcx - pbw * 0.5f, pby, pbw, pbh },
                                    "End Turn", 19.0f * ms,
                                    (Color){ 42, 92, 130, 255 }, GOLD, 1, 1.0f))
                    return 22;
            } else if (g->phase == PH_CARD) {
                if (draw_button_fit(r, (Rectangle){ pcx - pbw * 0.5f, pby, pbw, pbh },
                                    "Continue", 19.0f * ms,
                                    (Color){ 46, 130, 82, 255 }, GOLD, 1, 1.0f))
                    return 25;
            }
        }

        if (r->secondary_anim > 0.01f) {
            MobileBtn btns[8];
            int nb = collect_secondary_buttons(g, my_seat, inspect_sq, btns, 8);
            float e = smooth_anim(r->secondary_anim);
            float alpha = clampf((e - 0.08f) / 0.55f, 0.0f, 1.0f);
            if (nb > 0 && alpha > 0.001f && L.secondary.h > 2.0f * ms) {
                float sh = L.secondary.h;
                float sbh = sh - 4.0f * ms;
                if (sbh < 2.0f * ms) sbh = 2.0f * ms;
                float sby = L.secondary.y + (sh - sbh) * 0.5f;
                float ngap = 6.0f * ms;
                float sbw = (L.secondary.w - ngap * (float)(nb - 1)) / (float)nb;
                float capw = 140.0f * ms;
                float total = L.secondary.w;
                if (sbw > capw) {
                    sbw = capw;
                    total = sbw * (float)nb + ngap * (float)(nb - 1);
                }
                if (sbw < 20.0f * ms) sbw = 20.0f * ms;
                float sx = L.secondary.x + (L.secondary.w - total) * 0.5f;
                float fs = 17.0f * ms * (0.55f + 0.45f * e);
                for (int i = 0; i < nb; i++) {
                    Rectangle brc = { sx + (float)i * (sbw + ngap), sby, sbw, sbh };
                    if (draw_button_fit(r, brc, btns[i].label, fs,
                                        btns[i].base, btns[i].border, 1, alpha))
                        return btns[i].code;
                }
            }
        }
        return 0;
    }

    int has_incoming = game_first_trade_to(g, my_seat) != NULL;
    float barY = iy + ih - 42.0f;
    if (draw_button_sz(r, (Rectangle){ ix + 10.0f, barY, 114.0f, 34.0f },
                       has_incoming ? "Trade (!)" : "Trade", 18.0f,
                       has_incoming ? (Color){ 200, 140, 40, 255 }
                                    : (Color){ 45, 135, 211, 255 },
                       has_incoming ? (Color){ 243, 185, 88, 255 }
                                    : (Color){ 79, 168, 245, 255 }, alive))
        return 10;

    int can_bankrupt = alive;
    if (draw_button_sz(r, (Rectangle){ ix + iw - 120.0f, barY, 110.0f, 34.0f },
                       "Bankrupt", 18.0f, (Color){ 217, 76, 67, 255 },
                       (Color){ 254, 95, 85, 255 }, can_bankrupt))
        return 11;

    int own_turn = (g->current == my_seat);
    DesktopLayout D = desktop_layout(r, g->board);
    if (!alive || !own_turn) return 0;

    float cx = ix + iw * 0.5f, by = D.primary.y;
    if (g->phase == PH_ROLL) {
        if (!r->dice_predicted &&
            draw_button_sz(r, (Rectangle){ cx - 90.0f, by, 180.0f, 36.0f },
                           "ROLL DICE", 19.0f,
                           (Color){ 230, 157, 53, 255 },
                           (Color){ 243, 185, 88, 255 }, 1))
            return 26;
    } else if (g->phase == PH_BUY) {
        int32_t price = g->board->sq[g->players[my_seat].pos].price;
        int can_buy = g->players[my_seat].cash >= price;
        if (draw_button_sz(r, (Rectangle){ cx - 146.0f, by, 138.0f, 36.0f },
                           TextFormat("Buy $%d", price), 19.0f,
                           (Color){ 46, 130, 82, 255 }, GOLD, can_buy))
            return 20;
        if (draw_button_sz(r, (Rectangle){ cx + 8.0f, by, 138.0f, 36.0f },
                           g->rules.auction_on_decline ? "Auction" : "Decline",
                           19.0f, (Color){ 110, 44, 48, 255 }, RED, 1))
            return 21;
    } else if (g->phase == PH_END_TURN) {
        if (draw_button_sz(r, (Rectangle){ cx - 76.0f, by, 152.0f, 36.0f },
                           "End Turn", 19.0f, (Color){ 42, 92, 130, 255 }, GOLD, 1))
            return 22;
    } else if (g->phase == PH_CARD) {
        if (draw_button_sz(r, (Rectangle){ cx - 72.0f, by, 144.0f, 36.0f },
                           "Continue", 19.0f, (Color){ 46, 130, 82, 255 }, GOLD, 1))
            return 25;
    }

    if (r->secondary_anim > 0.01f) {
        MobileBtn btns[8];
        int nb = collect_secondary_buttons(g, my_seat, inspect_sq, btns, 8);
        float e = smooth_anim(r->secondary_anim);
        float alpha = clampf((e - 0.08f) / 0.55f, 0.0f, 1.0f);
        if (nb > 0 && alpha > 0.001f && D.secondary.h > 2.0f) {
            float sh = D.secondary.h;
            float sbh = sh - 4.0f;
            if (sbh < 2.0f) sbh = 2.0f;
            float sby = D.secondary.y + (sh - sbh) * 0.5f;
            float ngap = 6.0f;
            float sbw = (D.secondary.w - ngap * (float)(nb - 1)) / (float)nb;
            float capw = 140.0f;
            float total = D.secondary.w;
            if (sbw > capw) {
                sbw = capw;
                total = sbw * (float)nb + ngap * (float)(nb - 1);
            }
            if (sbw < 20.0f) sbw = 20.0f;
            float sx = D.secondary.x + (D.secondary.w - total) * 0.5f;
            float fs = 17.0f * (0.55f + 0.45f * e);
            for (int i = 0; i < nb; i++) {
                Rectangle brc = { sx + (float)i * (sbw + ngap), sby, sbw, sbh };
                if (draw_button_fit(r, brc, btns[i].label, fs,
                                    btns[i].base, btns[i].border, 1, alpha))
                    return btns[i].code;
            }
        }
    }
    return 0;
}

// --- 3D-depth dice with bounce, shadow, spin & mouse roll -------------------

static void draw_die_3d(float cx, float cy, float sz, float z,
                        float sx, float sy, float angle_deg,
                        int val, int doubles, int highlighted)
{
    float w = sz * sx;
    float h = sz * sy;

    float sh_scale = clampf(1.0f - z * 0.0055f, 0.65f, 1.0f);
    float sh_alpha = clampf(0.46f - z * 0.0045f, 0.14f, 0.46f);
    float sh_x = cx + 4.0f + z * 0.36f;
    float sh_y = cy + 6.0f + z * 0.46f;
    DrawRectanglePro((Rectangle){ sh_x, sh_y, w * sh_scale, h * sh_scale },
                     (Vector2){ w * sh_scale * 0.5f, h * sh_scale * 0.5f },
                     angle_deg, Fade(BLACK, sh_alpha));

    float draw_y = cy - z;
    float depth = 6.0f;
    Color sideCol = doubles ? (Color){ 168, 140, 88, 255 } : (Color){ 140, 150, 156, 255 };
    DrawRectanglePro((Rectangle){ cx + 2.0f, draw_y + depth, w, h },
                     (Vector2){ w * 0.5f, h * 0.5f }, angle_deg, sideCol);

    Color faceCol = doubles ? (Color){ 250, 238, 205, 255 } : (Color){ 242, 235, 220, 255 };
    DrawRectanglePro((Rectangle){ cx, draw_y, w, h },
                     (Vector2){ w * 0.5f, h * 0.5f }, angle_deg, faceCol);

    if (highlighted || doubles) {
        Color rim = (Color){ 243, 185, 88, 255 };
        DrawRectanglePro((Rectangle){ cx, draw_y, w, h },
                         (Vector2){ w * 0.5f, h * 0.5f }, angle_deg, Fade(rim, 0.16f));
    }

    static const float off[3] = { -0.26f, 0.0f, 0.26f };
    int pips = 0;
    switch (val) {
    case 1: pips = (1 << 4); break;
    case 2: pips = (1 << 0) | (1 << 8); break;
    case 3: pips = (1 << 0) | (1 << 4) | (1 << 8); break;
    case 4: pips = (1 << 0) | (1 << 2) | (1 << 6) | (1 << 8); break;
    case 5: pips = (1 << 0) | (1 << 2) | (1 << 4) | (1 << 6) | (1 << 8); break;
    case 6: pips = (1 << 0) | (1 << 2) | (1 << 3) | (1 << 5) | (1 << 6) | (1 << 8); break;
    default: break;
    }

    float rad = angle_deg * 0.01745329f;
    float ca = cosf(rad), sa = sinf(rad);
    float pip_r = 3.4f * clampf(sx, 0.7f, 1.15f);
    for (int i = 0; i < 9; i++) {
        if (!(pips & (1 << i))) continue;
        float lx = off[i % 3] * w;
        float ly = off[i / 3] * h;
        float px = cx + lx * ca - ly * sa;
        float py = draw_y + lx * sa + ly * ca;
        DrawCircle((int)(px + 0.5f), (int)(py + 0.5f), pip_r, (Color){ 35, 44, 51, 255 });
    }
}

int renderer_draw_game_over(Renderer *r, const GameState *g)
{
    if (!r || !g || g->phase != PH_GAME_OVER) return 0;
    int mobile = mobile_mode() != 0;

    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.72f));

    float pw = 520.0f, ph = 220.0f;
    if (pw > W - 32.0f) pw = W - 32.0f;
    float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.06f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph }, 0.06f, 8,
                         (Color){ 35, 44, 51, 248 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph }, 0.06f, 8, 3.0f, GOLD);

    const char *title = "GAME OVER";
    Vector2 ts = MeasureTextEx(r->fontTitle, title, 38.0f, 2.0f);
    draw_text_crisp(r->fontTitle, title, (Vector2){ (W - ts.x) * 0.5f, py + 24.0f },
                    38.0f, GOLD);

    const char *winner = (g->winner != SEAT_NONE)
                       ? TextFormat("%s wins!", pname(g, g->winner))
                       : "no winner";
    Vector2 ws = MeasureTextEx(r->font, winner, 24.0f, 1.0f);
    draw_text_crisp(r->font, winner, (Vector2){ (W - ws.x) * 0.5f, py + 84.0f },
                    24.0f, WHITE);

    if (g->winner != SEAT_NONE) {
        const char *worth = TextFormat("net worth $%d", game_net_worth(g, g->winner));
        Vector2 ns = MeasureTextEx(r->fontSmall, worth, 18.0f, 1.0f);
        draw_text_crisp(r->fontSmall, worth,
                        (Vector2){ (W - ns.x) * 0.5f, py + 122.0f }, 18.0f, SKYBLUE);
    }
    const char *hint = mobile ? "Touch anywhere to return to main menu"
                              : "Press ESC to return to the menu";
    float hsize = 18.0f;
    Vector2 hs = MeasureTextEx(r->fontSmall, hint, hsize, 1.0f);
    while (hsize > 13.0f && hs.x > pw - 32.0f) {
        hsize -= 1.0f;
        hs = MeasureTextEx(r->fontSmall, hint, hsize, 1.0f);
    }
    draw_text_crisp(r->fontSmall, hint,
                    (Vector2){ px + (pw - hs.x) * 0.5f, py + ph - 36.0f },
                    hsize, LIGHTGRAY);

    return mobile && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

int renderer_draw_bankrupt_confirm(Renderer *r)
{
    if (!r) return 0;

    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.6f));

    float pw = 460.0f, ph = 200.0f;
    if (pw > W - 32.0f) pw = W - 32.0f;
    float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
    r->confirm_rect = (Rectangle){ px, py, pw, ph };
    DrawRectangleRounded((Rectangle){ px + 8, py + 12, pw, ph },
                         0.06f, 8, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph }, 0.06f, 8,
                         (Color){ 35, 44, 51, 248 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph }, 0.06f, 8, 2.5f, RED);

    draw_text_crisp(r->font, "DECLARE BANKRUPTCY?",
                    (Vector2){ px + 24, py + 22 }, 24.0f, GOLD);
    draw_text_crisp(r->fontSmall, "Your cash, cards and properties are forfeited.",
                    (Vector2){ px + 24, py + 64 }, 18.0f, LIGHTGRAY);
    draw_text_crisp(r->fontSmall, "This cannot be undone.",
                    (Vector2){ px + 24, py + 88 }, 18.0f, LIGHTGRAY);

    float bw = (pw - 60.0f) * 0.5f;
    int res = 0;
    if (draw_button_sz(r, (Rectangle){ px + 24, py + ph - 58, bw, 38 },
                       "Bankrupt", 19.0f, (Color){ 120, 38, 44, 255 }, RED, 1))
        res = 1;
    if (draw_button_sz(r, (Rectangle){ px + 36 + bw, py + ph - 58, bw, 38 },
                       "Cancel", 19.0f, (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1))
        res = 2;
    return res;
}

int renderer_draw_dice(Renderer *r, const GameState *g, int can_roll)
{
    if (!r || !g || g->phase == PH_LOBBY) return 0;
    int d0 = r->dice_shown[0] ? r->dice_shown[0] : (g->dice[0] ? g->dice[0] : 3);
    int d1 = r->dice_shown[1] ? r->dice_shown[1] : (g->dice[1] ? g->dice[1] : 4);
    int has_rolled_ever = (r->dice_shown[0] != 0 || g->dice[0] != 0);
    int pred = r->dice_predicted;
    if (pred) can_roll = 0;    // animation already running for this roll

    UiLayout L;
    ui_layout(r, &L);
    int mobile = (L.mode != 0);
    float ms = mobile_scale();
    float base_cx, base_cy, die_sz, die_sep;
    Rectangle hitbox, dice_rect;
    if (mobile) {
        dice_rect = (Rectangle){ L.dice_box.x, L.dice_box.y,
                                 L.dice_box.w, L.dice_box.h };
        base_cx = dice_rect.x + dice_rect.width * 0.5f;
        base_cy = dice_rect.y + dice_rect.height * 0.5f;
        die_sz = clampf(L.dice_box.h * 0.50f, 26.0f * ms, 44.0f * ms);
        die_sep = die_sz * 0.70f;
        hitbox = dice_rect;
    } else {
        DesktopLayout D = desktop_layout(r, g->board);
        dice_rect = (Rectangle){ D.dice_box.x, D.dice_box.y,
                                 D.dice_box.w, D.dice_box.h };
        base_cx = dice_rect.x + dice_rect.width * 0.5f;
        base_cy = dice_rect.y + dice_rect.height * 0.5f;
        die_sz = 40.0f;
        die_sep = 28.0f;
        hitbox = (Rectangle){ dice_rect.x - 6.0f, dice_rect.y - 4.0f,
                              dice_rect.width + 12.0f,
                              dice_rect.height + 8.0f };
    }

    Vector2 mp = GetMousePosition();
    int hovered = can_roll && CheckCollisionPointRec(mp, hitbox);

    float z0 = 0.0f, z1 = 0.0f;
    float sx0 = 1.0f, sy0 = 1.0f, sx1 = 1.0f, sy1 = 1.0f;
    float ang0 = 0.0f, ang1 = 0.0f;
    float ox0 = 0.0f, ox1 = 0.0f;

    if (r->dice_anim > 0.0f) {
        float p = 1.0f - (r->dice_anim / DICE_ANIM_DUR);
        float decay = 1.0f - p;
        float b0 = fabsf(sinf(p * 3.14159265f * 2.5f)) * decay;
        float b1 = fabsf(sinf((p + 0.08f) * 3.14159265f * 2.5f)) * decay;
        z0 = b0 * 52.0f;
        z1 = b1 * 48.0f;
        if (b0 < 0.08f && p > 0.15f && p < 0.92f) { sy0 = 0.86f; sx0 = 1.14f; }
        if (b1 < 0.08f && p > 0.15f && p < 0.92f) { sy1 = 0.86f; sx1 = 1.14f; }
        ang0 = decay * 540.0f;
        ang1 = -decay * 610.0f;
        sx0 *= 0.72f + 0.28f * fabsf(cosf(ang0 * 0.01745f));
        sx1 *= 0.72f + 0.28f * fabsf(cosf(ang1 * 0.01745f));
        ox0 = -decay * 56.0f;
        ox1 = -decay * 42.0f;
        if (p < 0.82f || pred) {
            int tick = (int)(r->time * 22.0);
            d0 = 1 + (tick * 5 + 1) % 6;
            d1 = 1 + (tick * 3 + 4) % 6;
        }
    } else if (pred) {
        // Host confirmation has not arrived yet; keep the faces moving.
        int tick = (int)(r->time * 22.0);
        d0 = 1 + (tick * 5 + 1) % 6;
        d1 = 1 + (tick * 3 + 4) % 6;
        ang0 = sinf((float)r->time * 11.0f) * 7.0f;
        ang1 = -sinf((float)r->time * 11.0f + 0.7f) * 7.0f;
        sx0 = 1.0f + sinf((float)r->time * 14.0f) * 0.08f;
        sx1 = 1.0f - sinf((float)r->time * 14.0f) * 0.08f;
    } else if (hovered) {
        z0 = 5.0f;
        z1 = 5.0f;
        ang0 = -4.0f;
        ang1 = 4.0f;
    }

    if (mobile || has_rolled_ever || can_roll || pred) {
        float roundness = mobile ? 0.18f : 0.25f;
        DrawRectangleRounded(dice_rect, roundness, 6,
                             Fade(BLACK, hovered ? 0.42f : 0.26f));
        DrawRectangleRoundedLinesEx(dice_rect, roundness, 6,
                                    hovered ? 2.0f : 1.0f,
                                    hovered ? GOLD : Fade(WHITE, 0.22f));

        int dbl = (!pred && r->dice_anim <= 0.0f && has_rolled_ever && d0 == d1);
        float dy = mobile ? 0.0f : 2.0f;
        draw_die_3d(base_cx - die_sep + ox0, base_cy + dy, die_sz, z0, sx0, sy0,
                    ang0, d0, dbl, hovered);
        draw_die_3d(base_cx + die_sep + ox1, base_cy + dy, die_sz, z1, sx1, sy1,
                    ang1, d1, dbl, hovered);
    }

    return can_roll && hovered && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

// --- 3D-depth deed card overlay (PH_BUY only shown to active player) --------

static void render_deed_to_rt(Renderer *r, const GameState *g, const Board *b, int sq)
{
    const SquareDef *q = &b->sq[sq];
    const Ownership *o = &g->own[sq];

    EndTextureMode();
    BeginTextureMode(r->deedRt);
    ClearBackground((Color){ 0, 0, 0, 0 });

    DrawRectangleRounded((Rectangle){ 4, 4, DEED_W - 8, DEED_H - 8 }, 0.06f, 6,
                         (Color){ 242, 235, 220, 255 });
    DrawRectangleRoundedLinesEx((Rectangle){ 4, 4, DEED_W - 8, DEED_H - 8 }, 0.06f, 6,
                                2.0f, (Color){ 30, 35, 45, 255 });

    Color header = (q->group != GROUP_NONE)
                 ? color_from_u32(b->groups[q->group].color)
                 : (q->type == SQ_RAILROAD ? DARKGRAY : (Color){ 60, 120, 150, 255 });
    DrawRectangle(12, 12, DEED_W - 24, 52, header);
    DrawRectangleLines(12, 12, DEED_W - 24, 52, BLACK);
    float title_max = clampf(52.0f * 0.45f, 10.0f, 24.0f);
    float title_fs = text_fit_size(r, q->name, DEED_W - 28.0f - 6.0f,
                                   44.0f - 5.0f, title_max, 9.0f);
    wrap_text(pick_font(r, title_fs), q->name,
              (Rect){ 14, 16, DEED_W - 28, 44 }, title_fs, WHITE);

    float body_fs = clampf(fminf((float)(DEED_W - 40) * 0.09f,
                                 (float)(DEED_H - 130) / 9.0f),
                           10.0f, 18.0f);
    float body_line = body_fs * 1.17f;
    int y = 78;
    draw_text_paper(pick_font(r, body_fs), TextFormat("Price: $%d", q->price),
                    (Vector2){ 20, (float)y }, body_fs, BLACK);
    y += (int)(body_line + 3.0f);

    if (q->type == SQ_PROPERTY) {
        const char *labels[6] = { "Rent", "1 House", "2 Houses", "3 Houses", "4 Houses", "Hotel" };
        for (int i = 0; i < 6; i++) {
            draw_text_paper(pick_font(r, body_fs),
                            TextFormat("%-10s $%d", labels[i], q->rent[i]),
                            (Vector2){ 20, (float)y }, body_fs, BLACK);
            y += (int)body_line;
        }
        y += 6;
        draw_text_paper(pick_font(r, body_fs),
                        TextFormat("House cost: $%d", q->house_cost),
                        (Vector2){ 20, (float)y }, body_fs, BLACK);
    } else if (q->type == SQ_RAILROAD) {
        for (int i = 0; i < 4; i++) {
            draw_text_paper(pick_font(r, body_fs),
                            TextFormat("%d RR:  $%d", i + 1, q->rent[i]),
                            (Vector2){ 20, (float)y }, body_fs, BLACK);
            y += (int)(body_line + 2.0f);
        }
    } else if (q->type == SQ_UTILITY) {
        draw_text_paper(pick_font(r, body_fs),
                        TextFormat("1 Util: %dx dice", q->rent[0]),
                        (Vector2){ 20, (float)y }, body_fs, BLACK);
        y += (int)(body_line + 2.0f);
        draw_text_paper(pick_font(r, body_fs),
                        TextFormat("2 Util: %dx dice", q->rent[1]),
                        (Vector2){ 20, (float)y }, body_fs, BLACK);
    }

    const char *owner_str = (o->owner == OWNER_NONE) ? "Unowned"
                          : pname(g, o->owner - 1);
    draw_text_paper(pick_font(r, body_fs),
                    TextFormat("Owner: %s%s", owner_str, o->mortgaged ? " [M]" : ""),
                    (Vector2){ 20, (float)(DEED_H - 34) }, body_fs, BLACK);

    EndTextureMode();
    BeginTextureMode(r->post);
}

void renderer_draw_deed_overlay(Renderer *r, const GameState *g, const Board *b,
                                uint16_t my_seat, int inspect_sq)
{
    if (!r || !g || !b) return;
    r->deed_shown = 0;

    int target_sq = -1;
    if (r->dissolve_sq >= 0) {
        target_sq = r->dissolve_sq;
    } else if (g->phase == PH_BUY && g->current == my_seat &&
               g->current < g->num_players && r->deed_hidden_seq != g->seq) {
        target_sq = g->players[g->current].pos;
    } else if (inspect_sq >= 0 && inspect_sq < b->num_squares &&
               sq_is_ownable(b, inspect_sq)) {
        target_sq = inspect_sq;
    }

    if (target_sq >= 0 && sq_is_ownable(b, target_sq)) {
        if (target_sq != r->deed_cur_sq) {
            r->deed_cur_sq = target_sq;
            r->deed_flip = 1.0f;
        }
        r->deed_vis += r->dt * 7.5f;
        if (r->deed_vis > 1.0f) r->deed_vis = 1.0f;
    } else {
        r->deed_vis -= r->dt * 7.5f;
        if (r->deed_vis <= 0.0f) {
            r->deed_vis = 0.0f;
            r->deed_cur_sq = -1;
        }
    }

    if (r->deed_cur_sq < 0 || r->deed_vis <= 0.01f) return;

    if (r->deed_cur_sq != r->deed_cache_sq || g->seq != r->deed_cache_seq) {
        render_deed_to_rt(r, g, b, r->deed_cur_sq);
        r->deed_cache_sq = r->deed_cur_sq;
        r->deed_cache_seq = g->seq;
    }

    float e = ease_out_cubic(r->deed_vis);
    float flip_cos = fabsf(cosf(r->deed_flip * 1.570796f));
    if (flip_cos < 0.14f) flip_cos = 0.14f;

    float scale = 0.84f + 0.16f * e;
    float w = (float)DEED_W * scale * flip_cos;
    float h = (float)DEED_H * scale;

    float ix, iy, iw, ih;
    board_inner_area(g->board, &ix, &iy, &iw, &ih);
    float rest_cx = (iw >= 700.0f) ? (ix + 24.0f + (float)DEED_W * 0.5f) : (ix + iw * 0.5f);
    float rest_cy = iy + ih * 0.5f - 10.0f;
    float cx = rest_cx - (1.0f - e) * 65.0f;
    float cy = rest_cy + (1.0f - e) * 28.0f;

    Vector2 mp = GetMousePosition();
    Rectangle cardArea = { cx - w * 0.5f, cy - h * 0.5f, w, h };
    r->deed_rect = cardArea;
    r->deed_shown = 1;
    if (r->dissolve_sq < 0 && g->phase == PH_BUY && g->current == my_seat &&
        IsMouseButtonPressed(MOUSE_BUTTON_LEFT) &&
        !CheckCollisionPointRec(mp, cardArea))
        r->deed_hidden_seq = g->seq;
    float tilt_x = 0.0f, tilt_y = 0.0f, rot = (1.0f - e) * -6.0f;
    if (CheckCollisionPointRec(mp, cardArea)) {
        tilt_x = clampf((mp.x - cx) / (DEED_W * 0.5f), -1.0f, 1.0f) * 6.0f;
        tilt_y = clampf((mp.y - cy) / (DEED_H * 0.5f), -1.0f, 1.0f) * 5.0f;
        rot += tilt_x * 0.45f;
    }

    float dis = (r->dissolve_sq >= 0) ? r->dissolve_t : 0.0f;
    if (dis < 0.05f) {
        float sh_ox = 12.0f + (1.0f - e) * 18.0f - tilt_x * 0.6f;
        float sh_oy = 16.0f + (1.0f - e) * 22.0f - tilt_y * 0.6f;
        DrawRectanglePro((Rectangle){ cx + sh_ox, cy + sh_oy, w, h },
                         (Vector2){ w * 0.5f, h * 0.5f }, rot,
                         Fade(BLACK, 0.48f * e));

        float bev_ox = -5.0f - tilt_x * 0.4f;
        float bev_oy = 6.0f - tilt_y * 0.4f;
        DrawRectanglePro((Rectangle){ cx + bev_ox, cy + bev_oy, w, h },
                         (Vector2){ w * 0.5f, h * 0.5f }, rot,
                         Fade((Color){ 150, 145, 132, 255 }, e));
    }

    Rectangle src = { 0, 0, (float)DEED_W, -(float)DEED_H };
    Rectangle dst = { cx, cy, w, h };
    Vector2 origin = { w * 0.5f, h * 0.5f };
    Color tint = Fade(WHITE, e);

    if (r->dissolveShader.id != 0) {
        float t = (float)r->time;
        SetShaderValue(r->dissolveShader, r->locDisVal, &dis, SHADER_UNIFORM_FLOAT);
        SetShaderValue(r->dissolveShader, r->locDisTime, &t, SHADER_UNIFORM_FLOAT);
        BeginShaderMode(r->dissolveShader);
        DrawTexturePro(r->deedRt.texture, src, dst, origin, rot, tint);
        EndShaderMode();
    } else {
        DrawTexturePro(r->deedRt.texture, src, dst, origin, rot, tint);
    }
}

void renderer_draw_card_anim(Renderer *r, const GameState *g)
{
    if (g->phase != PH_CARD) return;
    const CardDef *c = &g->board->cards[g->card_deck][g->card_index];
    const char *deck_name = g->card_deck == DECK_FORTUNE ? "FORTUNE" : "TREASURY";
    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    float cw = 440.0f, ch = 190.0f;
    if (cw > W - 36.0f) cw = W - 36.0f;
    float cx = W * 0.5f, cy = H * 0.5f;
    DrawRectangleRounded((Rectangle){ cx - cw * 0.5f + 8, cy - ch * 0.5f + 10, cw, ch },
                         0.06f, 6, Fade(BLACK, 0.5f));
    DrawRectangle((int)(cx - cw * 0.5f), (int)(cy - ch * 0.5f), (int)cw, (int)ch,
                  (Color){ 35, 44, 51, 238 });
    DrawRectangleLinesEx((Rectangle){ cx - cw * 0.5f, cy - ch * 0.5f, cw, ch }, 2.0f,
                         g->card_deck == DECK_FORTUNE ? (Color){ 220, 90, 40, 255 }
                                                      : (Color){ 90, 200, 220, 255 });
    float deck_max = clampf(ch * 0.14f, 12.0f, 26.0f);
    float deck_fs = text_fit_size(r, deck_name, cw - 24.0f, 30.0f, deck_max, 10.0f);
    Color deck_col = g->card_deck == DECK_FORTUNE ? (Color){ 220, 90, 40, 255 }
                                                  : (Color){ 90, 200, 220, 255 };
    draw_text_crisp(pick_font(r, deck_fs), deck_name,
                    (Vector2){ cx - cw * 0.5f + 12, cy - ch * 0.5f + 12 },
                    deck_fs, deck_col);
    float body_max = clampf(ch * 0.14f, 12.0f, 26.0f);
    float body_fs = text_fit_size(r, c->text, cw - 24.0f - 6.0f,
                                  ch - 60.0f - 5.0f, body_max, 10.0f);
    wrap_text(pick_font(r, body_fs), c->text,
              (Rect){ cx - cw * 0.5f + 12, cy - ch * 0.5f + 50, cw - 24, ch - 60 },
              body_fs, WHITE);
}

int renderer_draw_event_log(Renderer *r, const GameState *g, uint16_t my_seat,
                            int inspect_sq, int interactive)
{
    if (!r) return 0;

    MobileBtn tmp[8];
    int need_secondary = collect_secondary_buttons(g, my_seat, inspect_sq,
                                                   tmp, 8) > 0;
    float target = need_secondary ? 1.0f : 0.0f;
    float k = 1.0f - expf(-14.0f * r->dt);
    r->secondary_anim += (target - r->secondary_anim) * k;
    if (fabsf(target - r->secondary_anim) < 0.002f)
        r->secondary_anim = target;
    r->secondary_anim = clampf(r->secondary_anim, 0.0f, 1.0f);

    if (mobile_mode() != 0) {
        if (!interactive) {
            r->log_dragging = 0;
            r->log_touch_active = 0;
            r->log_touch_was_down = GetTouchPointCount() > 0;
        }

        UiLayout L;
        ui_layout(r, &L);
        float ms = mobile_scale();
        Rect panel = L.panel;
        DrawRectangleRounded((Rectangle){ panel.x, panel.y, panel.w, panel.h },
                             0.03f, 6, (Color){ 35, 44, 51, 215 });
        DrawRectangleRoundedLinesEx((Rectangle){ panel.x, panel.y, panel.w, panel.h },
                                    0.03f, 6, 1.0f, (Color){ 61, 77, 87, 255 });

        Rectangle box = { L.log_box.x, L.log_box.y, L.log_box.w, L.log_box.h };
        Rectangle dice_rect = { L.dice_box.x, L.dice_box.y,
                                L.dice_box.w, L.dice_box.h };
        r->log_box_rect = box;
        r->dice_box_rect = dice_rect;

        float header_h = 26.0f * ms;
        float rows_top = box.y + header_h + 4.0f * ms;
        float rows_bottom = dice_rect.y - 6.0f * ms;
        float row_h = 24.0f * ms;
        float log_fs = clampf(row_h * 0.75f, 10.0f, 20.0f);
        int rows = (int)((rows_bottom - rows_top) / row_h);
        if (rows < 1) rows = 1;
        int max_off = r->log_count > rows ? r->log_count - rows : 0;

        Vector2 mp = GetMousePosition();
        int touch_n = GetTouchPointCount();
        int touch_down = touch_n > 0;
        Vector2 tp = touch_down ? GetTouchPosition(0) : mp;
        if (touch_down || r->log_touch_active) r->log_touch_time = r->time;
        int recent_touch = (r->log_touch_time > 0.0 &&
                            (r->time - r->log_touch_time) < 0.35);
        int use_touch = touch_down || r->log_touch_active || recent_touch;
        Vector2 pp = use_touch ? tp : mp;
        int mouse_down = IsMouseButtonDown(MOUSE_BUTTON_LEFT);
        int mouse_pressed = IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
        int pointer_down = use_touch ? touch_down : mouse_down;
        int pointer_pressed = use_touch
                            ? (touch_down && !r->log_touch_was_down)
                            : mouse_pressed;
        int hov = interactive && CheckCollisionPointRec(pp, box);
        int dice_roll = g && my_seat < g->num_players &&
                        !g->players[my_seat].bankrupt &&
                        g->phase == PH_ROLL && g->current == my_seat;
        int in_dice = dice_roll && CheckCollisionPointRec(pp, dice_rect);

        float track_x = box.x + box.width - 11.0f * ms;
        float track_y = rows_top;
        float track_w = 5.0f * ms;
        float track_h = rows_bottom - rows_top;
        if (track_h < 10.0f * ms) track_h = 10.0f * ms;
        Rectangle trackHit = { box.x + box.width - 20.0f * ms, track_y - 2.0f * ms,
                               20.0f * ms, track_h + 4.0f * ms };
        int in_track = interactive && (max_off > 0) &&
                       CheckCollisionPointRec(pp, trackHit);

        if (interactive && hov && !in_dice) {
            float wheel = GetMouseWheelMove();
            if (wheel > 0.0f) r->log_offset++;
            else if (wheel < 0.0f) r->log_offset--;
        }

        float thumb_frac = (r->log_count > 0)
                         ? clampf((float)rows / (float)r->log_count, 0.18f, 1.0f)
                         : 1.0f;
        float thumb_h = track_h * thumb_frac;

        if (interactive && !use_touch && in_track && mouse_pressed)
            r->log_dragging = 1;
        if (!mouse_down)
            r->log_dragging = 0;

        if (interactive && r->log_dragging && max_off > 0 && track_h > thumb_h) {
            float f = clampf((mp.y - track_y - thumb_h * 0.5f) / (track_h - thumb_h),
                             0.0f, 1.0f);
            r->log_offset = (int)((1.0f - f) * (float)max_off + 0.5f);
        }

        int clicked = 0;
        int in_scroll_area = hov && !in_dice && !(in_track && !use_touch);
        if (interactive && in_scroll_area && pointer_pressed) {
            r->log_touch_active = 1;
            r->log_touch_moved = 0;
            r->log_touch_start_y = pp.y;
            r->log_touch_start_off = r->log_offset;
        }
        if (interactive && r->log_touch_active) {
            if (pointer_down) {
                float dy = pp.y - r->log_touch_start_y;
                if (fabsf(dy) > 6.0f * ms) r->log_touch_moved = 1;
                if (r->log_touch_moved) {
                    int delta = (int)(dy / row_h);
                    r->log_offset = r->log_touch_start_off + delta;
                }
            } else {
                if (!r->log_touch_moved) clicked = 1;
                r->log_touch_active = 0;
            }
        }
        r->log_touch_was_down = touch_down;

        if (r->log_offset < 0) r->log_offset = 0;
        if (r->log_offset > max_off) r->log_offset = max_off;

        DrawRectangleRounded(box, 0.06f, 6, (Color){ 35, 44, 51, 235 });
        DrawRectangleRoundedLinesEx(box, 0.06f, 6, 1.5f,
                                    hov ? (Color){ 243, 185, 88, 220 }
                                        : (Color){ 61, 77, 87, 255 });
        draw_text_crisp(r->fontSmall, "LOG",
                        (Vector2){ box.x + 12.0f * ms, box.y + 5.0f * ms },
                        log_fs, (Color){ 243, 185, 88, 255 });

        DrawRectangleRounded((Rectangle){ track_x, track_y, track_w, track_h },
                             0.9f, 4, (Color){ 61, 77, 87, 180 });
        if (max_off > 0) {
            float top_frac = 1.0f - (float)r->log_offset / (float)max_off;
            float thumb_y = track_y + top_frac * (track_h - thumb_h);
            Color thumb_col = (r->log_dragging || in_track)
                            ? (Color){ 243, 185, 88, 255 }
                            : (Color){ 79, 168, 245, 220 };
            DrawRectangleRounded((Rectangle){ track_x, thumb_y, track_w, thumb_h },
                                 0.9f, 4, thumb_col);
        } else {
            DrawRectangleRounded((Rectangle){ track_x, track_y, track_w, track_h },
                                 0.9f, 4, (Color){ 61, 77, 87, 220 });
        }

        float y = rows_top;
        if (r->log_count == 0) {
            draw_text_crisp(r->fontSmall, "(no events yet)",
                            (Vector2){ box.x + 12.0f * ms, y }, log_fs,
                            (Color){ 232, 236, 232, 255 });
        } else {
            int end = r->log_count - r->log_offset;
            int start = end - rows;
            if (start < 0) start = 0;
            for (int i = start; i < end; i++) {
                draw_text_fit(r, r->log[i].text,
                              (Vector2){ box.x + 12.0f * ms, y },
                              box.width - 34.0f * ms, log_fs, r->log[i].color);
                y += row_h;
            }
        }
        return clicked;
    }

    float row_h = 24.0f;
    float log_fs = clampf(row_h * 0.75f, 10.0f, 20.0f);
    DesktopLayout D = desktop_layout(r, g ? g->board : NULL);
    Rectangle box = { D.log_box.x, D.log_box.y, D.log_box.w, D.log_box.h };
    Rectangle dice_rect = { D.dice_box.x, D.dice_box.y,
                            D.dice_box.w, D.dice_box.h };
    int rows = D.rows;
    r->log_box_rect = box;
    r->dice_box_rect = dice_rect;

    Vector2 mp = GetMousePosition();
    Rectangle dice_hit = { dice_rect.x - 6.0f, dice_rect.y - 4.0f,
                           dice_rect.width + 12.0f, dice_rect.height + 8.0f };
    int in_dice = CheckCollisionPointRec(mp, dice_hit);
    int hov = interactive && CheckCollisionPointRec(mp, box) && !in_dice;
    if (!interactive) r->log_dragging = 0;

    int max_off = r->log_count > rows ? r->log_count - rows : 0;
    if (interactive && hov) {
        float wheel = GetMouseWheelMove();
        if (wheel > 0.0f) r->log_offset++;
        else if (wheel < 0.0f) r->log_offset--;
    }

    float rows_top = box.y + 30.0f;
    float track_x = box.x + box.width - 11.0f;
    float track_y = rows_top;
    float track_w = 5.0f;
    float track_h = (float)rows * row_h;
    Rectangle trackHit = { box.x + box.width - 20.0f, track_y - 2.0f,
                           20.0f, track_h + 4.0f };
    int in_track = interactive && (max_off > 0) &&
                   CheckCollisionPointRec(mp, trackHit);

    float thumb_frac = (r->log_count > 0)
                     ? clampf((float)rows / (float)r->log_count, 0.18f, 1.0f)
                     : 1.0f;
    float thumb_h = track_h * thumb_frac;

    if (interactive && in_track && IsMouseButtonPressed(MOUSE_BUTTON_LEFT))
        r->log_dragging = 1;
    if (!IsMouseButtonDown(MOUSE_BUTTON_LEFT))
        r->log_dragging = 0;

    if (interactive && r->log_dragging && max_off > 0 && track_h > thumb_h) {
        float f = clampf((mp.y - track_y - thumb_h * 0.5f) / (track_h - thumb_h),
                         0.0f, 1.0f);
        r->log_offset = (int)((1.0f - f) * (float)max_off + 0.5f);
    }

    if (r->log_offset < 0) r->log_offset = 0;
    if (r->log_offset > max_off) r->log_offset = max_off;

    DrawRectangleRounded(box, 0.06f, 6, (Color){ 35, 44, 51, 235 });
    DrawRectangleRoundedLinesEx(box, 0.06f, 6, 1.5f,
                                hov ? (Color){ 243, 185, 88, 220 }
                                    : (Color){ 61, 77, 87, 255 });

    draw_text_crisp(r->fontSmall, "LOG",
                    (Vector2){ box.x + 12.0f, box.y + 5.0f }, log_fs,
                    (Color){ 243, 185, 88, 255 });

    // Scrollbar track & thumb (top = oldest, bottom = newest)
    DrawRectangleRounded((Rectangle){ track_x, track_y, track_w, track_h },
                         0.9f, 4, (Color){ 61, 77, 87, 180 });
    if (max_off > 0) {
        float top_frac = 1.0f - (float)r->log_offset / (float)max_off;
        float thumb_y = track_y + top_frac * (track_h - thumb_h);
        Color thumb_col = (r->log_dragging || in_track)
                        ? (Color){ 243, 185, 88, 255 }
                        : (Color){ 79, 168, 245, 220 };
        DrawRectangleRounded((Rectangle){ track_x, thumb_y, track_w, thumb_h },
                             0.9f, 4, thumb_col);
    } else {
        DrawRectangleRounded((Rectangle){ track_x, track_y, track_w, track_h },
                             0.9f, 4, (Color){ 61, 77, 87, 220 });
    }

    float y = rows_top;
    if (r->log_count == 0) {
        draw_text_crisp(r->fontSmall, "(no events yet)",
                        (Vector2){ box.x + 12.0f, y }, log_fs,
                        (Color){ 232, 236, 232, 255 });
    } else {
        int end = r->log_count - r->log_offset;
        int start = end - rows;
        if (start < 0) start = 0;
        for (int i = start; i < end; i++) {
            draw_text_fit(r, r->log[i].text, (Vector2){ box.x + 12.0f, y },
                          box.width - 30.0f, log_fs, r->log[i].color);
            y += row_h;
        }
    }

    return interactive && hov && !in_track && !r->log_dragging &&
           IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
}

int renderer_draw_log_modal(Renderer *r)
{
    if (!r) return 0;
    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    DrawRectangle(0, 0, (int)W, (int)H, Fade(BLACK, 0.45f));

    float pw = 580.0f, ph = 430.0f;
    if (pw > W - 32.0f) pw = W - 32.0f;
    if (ph > H - 40.0f) ph = H - 40.0f;
    float px = (W - pw) * 0.5f, py = (H - ph) * 0.5f;
    r->log_modal_rect = (Rectangle){ px, py, pw, ph };

    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.05f, 6, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph },
                         0.05f, 6, (Color){ 35, 44, 51, 245 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph },
                                0.05f, 6, 2.0f, (Color){ 61, 77, 87, 255 });

    draw_text_crisp(r->font, "EVENT LOG", (Vector2){ px + 18, py + 14 }, 24.0f,
                    (Color){ 243, 185, 88, 255 });
    if (draw_button_sz(r, (Rectangle){ px + pw - 44.0f, py + 10.0f, 32.0f, 30.0f },
                       "X", 17.0f, (Color){ 110, 44, 48, 255 }, RED, 1))
        return 1;

    float wheel = GetMouseWheelMove();
    if (wheel > 0.0f) r->log_modal_offset++;
    else if (wheel < 0.0f) r->log_modal_offset--;

    float modal_row_h = 24.0f;
    float log_fs = clampf(modal_row_h * 0.75f, 10.0f, 20.0f);
    int rows = (int)((ph - 108.0f) / modal_row_h);
    if (rows < 1) rows = 1;
    if (rows > LOG_MODAL_ROWS) rows = LOG_MODAL_ROWS;
    int max_off = r->log_count > rows ? r->log_count - rows : 0;
    if (r->log_modal_offset < 0) r->log_modal_offset = 0;
    if (r->log_modal_offset > max_off) r->log_modal_offset = max_off;

    float y = py + 54.0f;
    if (r->log_count == 0) {
        draw_text_crisp(r->font, "No events yet.",
                        (Vector2){ px + 18, y + 8 }, 24.0f,
                        (Color){ 232, 236, 232, 255 });
    } else {
        int end = r->log_count - r->log_modal_offset;
        int start = end - rows;
        if (start < 0) start = 0;
        for (int i = start; i < end; i++) {
            draw_text_fit(r, r->log[i].text, (Vector2){ px + 18, y },
                          pw - 36.0f, log_fs, r->log[i].color);
            y += modal_row_h;
        }
    }

    float fy = py + ph - 48.0f;
    if (draw_button_sz(r, (Rectangle){ px + 18, fy, 96.0f, 34.0f },
                       "< Older", 17.0f, (Color){ 30, 42, 62, 240 },
                       SKYBLUE, r->log_modal_offset < max_off)) {
        r->log_modal_offset += rows;
        if (r->log_modal_offset > max_off) r->log_modal_offset = max_off;
    }
    if (draw_button_sz(r, (Rectangle){ px + 124, fy, 96.0f, 34.0f },
                       "Newer >", 17.0f, (Color){ 30, 42, 62, 240 },
                       SKYBLUE, r->log_modal_offset > 0)) {
        r->log_modal_offset -= rows;
        if (r->log_modal_offset < 0) r->log_modal_offset = 0;
    }

    int pages = (r->log_count + rows - 1) / rows;
    if (pages < 1) pages = 1;
    int cur_page = pages - (r->log_modal_offset + rows - 1) / rows;
    if (cur_page < 1) cur_page = 1;
    draw_text_crisp(r->fontSmall, TextFormat("page %d/%d", cur_page, pages),
                    (Vector2){ px + pw * 0.5f - 28.0f, fy + 8.0f },
                    18.0f, LIGHTGRAY);

    if (draw_button_sz(r, (Rectangle){ px + pw - 118.0f, fy, 100.0f, 34.0f },
                       "Close", 17.0f, (Color){ 60, 60, 72, 255 }, LIGHTGRAY, 1))
        return 1;
    return 0;
}

void renderer_draw_ping(Renderer *r, int ping_ms)
{
    if (!r || ping_ms < 0) return;
    float ix, iy, iw, ih;
    board_inner_area_cells(r->layout_cells, &ix, &iy, &iw, &ih);
    Color col = ping_ms < 60 ? GREEN : (ping_ms < 150 ? YELLOW : RED);
    draw_text_crisp(r->fontSmall, TextFormat("PING: %d ms", ping_ms),
                    (Vector2){ ix + iw - 265.0f, iy + 10.0f },
                    18.0f, col);
}

void renderer_draw_timers(Renderer *r, int turn_rem_ms, int turn_limit_ms,
                          int bid_rem_ms)
{
    if (!r) return;
    float ix, iy, iw, ih;
    board_inner_area_cells(r->layout_cells, &ix, &iy, &iw, &ih);
    float cx = ix + iw * 0.5f;
    float ty = iy + (iw < 800.0f ? 36.0f : 10.0f);
    if (bid_rem_ms >= 0) {
        float sec = (float)bid_rem_ms / 1000.0f;
        Color col = sec <= 1.2f ? RED : GOLD;
        const char *txt = TextFormat("BID TIMER: %.1fs", sec);
        Vector2 ts = MeasureTextEx(r->font, txt, 24.0f, 1.0f);
        draw_text_crisp(r->font, txt, (Vector2){ cx - ts.x * 0.5f, ty }, 24.0f, col);
    } else if (turn_rem_ms >= 0) {
        int sec = (turn_rem_ms + 999) / 1000;
        int lim_sec = turn_limit_ms > 0 ? turn_limit_ms / 1000 : 90;
        Color col = sec <= 15 ? RED : (sec <= 30 ? ORANGE : SKYBLUE);
        const char *txt = (lim_sec < 90)
                        ? TextFormat("TURN: %d:%02d  (penalty cap %ds)", sec / 60, sec % 60, lim_sec)
                        : TextFormat("TURN: %d:%02d", sec / 60, sec % 60);
        Vector2 ts = MeasureTextEx(r->fontSmall, txt, 18.0f, 1.0f);
        draw_text_crisp(r->fontSmall, txt, (Vector2){ cx - ts.x * 0.5f, ty }, 18.0f, col);
    }
}

int renderer_draw_controls_help(Renderer *r, int visible)
{
    if (!r) return 0;
    int toggled = 0;
    if (mobile_mode() == 0) {
        float ix, iy, iw, ih;
        board_inner_area_cells(r->layout_cells, &ix, &iy, &iw, &ih);
        Rectangle chip = { ix + 10.0f, iy + 6.0f, 134.0f, 26.0f };
        int hov = CheckCollisionPointRec(GetMousePosition(), chip);
        DrawRectangleRounded(chip, 0.35f, 4,
                             Fade(BLACK, hov ? 0.65f : 0.40f));
        DrawRectangleRoundedLinesEx(chip, 0.35f, 4, 1.0f,
                                    hov ? GOLD : Fade(WHITE, 0.35f));
        draw_text_crisp(r->fontSmall, "[H] Controls",
                        (Vector2){ chip.x + 10.0f, chip.y + 4.0f },
                        17.0f, hov ? GOLD : LIGHTGRAY);
        toggled = hov && IsMouseButtonPressed(MOUSE_BUTTON_LEFT);
    }

    if (!visible) return toggled;

    float W = (float)GetScreenWidth(), H = (float)GetScreenHeight();
    float cx = W * 0.5f, cy = H * 0.5f;
    float pw = 540.0f, ph = 390.0f;
    if (pw > W - 28.0f) pw = W - 28.0f;
    float px = cx - pw * 0.5f, py = cy - ph * 0.5f;
    r->controls_rect = (Rectangle){ px, py, pw, ph };

    DrawRectangleRounded((Rectangle){ px + 10, py + 14, pw, ph },
                         0.05f, 6, Fade(BLACK, 0.55f));
    DrawRectangleRounded((Rectangle){ px, py, pw, ph },
                         0.05f, 6, (Color){ 35, 44, 51, 245 });
    DrawRectangleRoundedLinesEx((Rectangle){ px, py, pw, ph },
                                0.05f, 6, 2.0f, GOLD);

    draw_text_crisp(r->font, "CONTROLS", (Vector2){ px + 18, py + 14 }, 24.0f, GOLD);
    draw_text_crisp(r->fontSmall, "[H] to close",
                    (Vector2){ px + pw - 125, py + 18 }, 18.0f, LIGHTGRAY);

    static const char *lines[] = {
        "Click Dice / SPACE      : Roll dice / Pass auction / Ack card",
        "Click Square            : Inspect deed card (3D view)",
        "ENTER                   : End turn / Submit trade",
        "Y / N                   : Buy / Decline, Accept / Reject trade",
        "B (Auction) / V         : Bid +$10 / Bid +$50",
        "B / S (Selected Sq)     : Build house/hotel / Sell building",
        "M / U (Selected Sq)     : Mortgage / Unmortgage",
        "J                       : Pay jail fine or use Jail card",
        "T                       : Open / Toggle Trade Builder (anytime)",
        "K                       : Declare bankruptcy (when in debt)",
        "G / C                   : Cycle BG Shader / Toggle CRT pass",
    };
    float y = py + 54.0f;
    for (int i = 0; i < (int)(sizeof lines / sizeof lines[0]); i++) {
        draw_text_fit(r, lines[i], (Vector2){ px + 18, y }, pw - 36.0f, 17.0f, WHITE);
        y += 29.0f;
    }
    return toggled;
}
