#include <3ds.h>

#include <citro3d.h>
#include <math.h>
#include <stdio.h>
#include <sys/stat.h>
#include <strings.h>
#include <stdlib.h>
#include <string.h>
#include "render.h"

enum {
    FRAMEBUFFER = 0x8d40, RENDERBUFFER = 0x8d41, COLOR0 = 0x8ce0, DEPTH = 0x8d00,
    FRAMEBUFFER_BINDING = 0x8ca6, RENDERBUFFER_BINDING = 0x8ca7,
    WIDTH = 0x8d42, HEIGHT = 0x8d43, FORMAT = 0x8d44, COMPLETE = 0x8cd5,
    RGBA8 = 0x8058, DEPTH24 = 0x81a6, CLEAR_COLOR = 0x4000, CLEAR_DEPTH = 0x100,
};

typedef struct {
    unsigned width, height, format;
} Renderbuffer;

static Renderbuffer storage[4];
static C3D_Tex offscreen_texture, incomplete_texture;
static bool offscreen_texture_ready, offscreen_color_attached, offscreen_depth_attached;
static C3D_RenderTarget *offscreen_target;
static unsigned rb, fb, rb_count, fb_count, color, depth;
static bool storage_complete, gpu_ready, pending_clear, direct_race_frame, direct_race_baseline;
static bool staged_scene;
static unsigned completed_scene_frames;
static C3D_RenderTarget *target, *right_target;
static bool stereo_active, stereo_unavailable, perspective_draw[512];
static int eye_uniform, menu_curve_uniform;
static unsigned course_number;
static bool pending_sky, sky_texture[257], sky_draw[512];
static float depth_slider(void)
{
    float depth = osGet3DSliderState();
    static int previous = -1;
    int bucket = (int)(depth * 10 + 0.5f);
    if (bucket != previous) {
        probe_log("DEPTH shared=%.3f\n", (double)depth);
        previous = bucket;
    }
    return depth;
}

static char ui_name[80];
static bool legacy_ui;

void render_asset_request(const char *path)
{
    legacy_ui = !strncasecmp(path,"textures\\font_",14) ||
                !strncasecmp(path,"textures\\interf\\hud\\",19);
    const char *filename = strrchr(path, '\\');
    unsigned track, config;
    if (sscanf(path, "tracks\\track%2u\\track%2u.cfg", &track, &config) == 2 &&
        track == config && track >= 1 && track <= 12)
        course_number = track;
    pending_sky = false;
    if (filename && !strncasecmp(path, "tracks\\", 7)) {
        /* The panorama is the first asset named in each track's CFG. The
           later tracks use these names instead of the background.rle suffix. */
        static const char *const additional_panorama[] = {
            "skybox_02_city.rle", "skybox_03.rle", "sp_skybox.rle",
            "sf_sky.rle", "skybox_00.rle", "haw_sky.rle",
        };
        ++filename;
        size_t len = strlen(filename);
        pending_sky = len >= 14 && !strcasecmp(filename + len - 14, "background.rle");
        for (unsigned i = 0; i < sizeof additional_panorama / sizeof additional_panorama[0]; ++i)
            pending_sky |= !strcasecmp(filename, additional_panorama[i]);
    }
    ui_name[0] = 0;
    if (strncasecmp(path,"textures\\",9)) return;
    const char *name = strrchr(path,'\\')+1;
    const char *ext = strrchr(name,'.');
    if (!ext || (strcasecmp(ext,".bsp") && strncasecmp(path,"textures\\interf\\",15))) return;
    if (strlen(name) < sizeof ui_name && strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_.-") == strlen(name))
        strcpy(ui_name, name);
}

static uint32_t clear_color, clear_depth, initial_clear_color;
static unsigned clear_mask;
enum { MAX_TEXTURE_NAMES = 256 };
static C3D_Tex textures[MAX_TEXTURE_NAMES + 1];
static bool texture_live[MAX_TEXTURE_NAMES + 1];
static bool generate_mips[MAX_TEXTURE_NAMES + 1];
static bool lighting_enabled, light0_enabled;
static struct {
    float ambient[4], diffuse[4], specular[4], position[4], spot[3];
    float cutoff, exponent;
} light0 = {.diffuse = {1, 1, 1, 1}, .position = {0, 0, 1, 0},
            .spot = {0, 0, -1}, .cutoff = -1};
static float material_ambient[4] = {.2f, .2f, .2f, 1};
static float material_diffuse[4] = {.8f, .8f, .8f, 1};
static bool normal_enabled;
static const float *guest_normals;
static bool vertex_enabled, color_enabled, quad_queued;
static const uint8_t *guest_colors;
static unsigned color_stride;
static bool blend_enabled, cull_enabled;
static GPU_BLENDFACTOR blend_src = GPU_ONE, blend_dst = GPU_ZERO;
static GPU_CULLMODE cull_mode = GPU_CULL_BACK_CCW;
static uint8_t current_rgba[4] = {255, 255, 255, 255};

static void color4ub(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
{
    current_rgba[0] = r;
    current_rgba[1] = g;
    current_rgba[2] = b;
    current_rgba[3] = a;
}
static unsigned texture_name, matrix_mode, projection_depth, model_depth;
static unsigned active_unit, client_unit;
static struct {
    unsigned binding;
    bool enabled, coords_enabled, modulate;
    unsigned combine;
    uint32_t constant;
    const float *uv;
} units[2] = {{.modulate = true}, {.modulate = true}};
#define texture_binding (units[active_unit].binding)
#define texture_enabled (units[active_unit].enabled)
#define guest_uv (units[client_unit].uv)
#define uv_enabled (units[client_unit].coords_enabled)
static const uint8_t *guest_positions;
static unsigned position_stride, position_type, position_count;
static unsigned projection_rotation, saved_projection_rotation;
static float projection_width, projection_height;
static float perspective[4][4];
static float model_matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
static float saved_model_matrix[8][16];
static float texture_matrix[2][16] = {
    {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1},
    {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}
};
static float saved_texture_matrix[2][16];
static unsigned texture_depth[2];
static bool depth_enabled, depth_write = true;
static GPU_TESTFUNC depth_comparison = GPU_GREATER;
static GPU_TESTFUNC alpha_comparison = GPU_ALWAYS;
static bool alpha_test_enabled;
static unsigned alpha_threshold;
static unsigned color_write_mask = GPU_WRITE_COLOR;
static bool polygon_offset_enabled;
static float polygon_depth_bias;
static bool perspective_active, saved_perspective_active;
static DVLB_s *dvlb;
static shaderProgram_s shader;
static bool shader_ready;
extern const uint32_t shader_start[], shader_end[];
typedef struct { float x, y, z, w, u, v, r, g, b, a, u1, v1; } Vertex;
enum { MAX_DRAWS = 512, MAX_VERTICES = 65536, FOCUS_VERTICES = 24, DIM_VERTICES = 6, GUIDE_VERTICES = 6 };
static Vertex *quad;
static bool enlarge_menu_labels;
static bool small_menu_font[MAX_TEXTURE_NAMES + 1];
static bool ui_font[MAX_TEXTURE_NAMES + 1];
static bool race_interface[MAX_TEXTURE_NAMES + 1];
static bool menu_button_texture[MAX_TEXTURE_NAMES + 1];
static bool menu_promo_font[MAX_TEXTURE_NAMES + 1];
enum { HIDE_PROMOTION = 1, HIDE_MULTIPLAYER = 2 };
static unsigned hidden_menu_controls, staged_hidden_controls;
static bool staged_sidebar;
static float tuning_background_centers[8];
static unsigned tuning_background_count;
static C3D_Tex guide_texture;
#include "menu_indicator.inc"
#include "ui_baked.inc"
static struct { unsigned first, count; GPU_Primitive_t mode; C3D_Tex *texture, *reflection; unsigned reflection_combine, base_combine; uint32_t reflection_constant, base_constant; GPU_CULLMODE cull; GPU_TESTFUNC depth_comparison, alpha_comparison; unsigned color_mask, alpha_threshold; float depth_bias; GPU_BLENDFACTOR blend_src, blend_dst; bool alpha_test; bool modulated, blend, depth_test, depth_write; } draws[MAX_DRAWS];
static unsigned draw_count, vertex_count;
static bool draw_linear_arrow[MAX_DRAWS];
static C3D_Tex arrow_sampler;
typedef struct { unsigned left, top, right, bottom; } Scissor;
static Scissor scissor = {0, 0, 240, 400};
static Scissor draw_scissors[MAX_DRAWS];
static bool scissor_enabled, draw_scissor_enabled[MAX_DRAWS];


static void require(bool condition, const char *why)
{
    if (!condition)
        probe_stop(why);
}

static void get_integer(unsigned pname, int *out)
{
    require(out && (pname == FRAMEBUFFER_BINDING || pname == RENDERBUFFER_BINDING),
            "unsupported glGetIntegerv");
    *out = pname == FRAMEBUFFER_BINDING ? fb : rb;
    probe_log("GLES binding %04x -> %d\n", pname, *out);
}

static void gen_framebuffers(int count, unsigned *out)
{
    require(count == 1 && out && fb_count < 2, "unexpected framebuffer allocation");
    *out = ++fb_count;
}

static void gen_renderbuffers(int count, unsigned *out)
{
    require(count == 1 && out && rb_count < 3, "unexpected renderbuffer allocation");
    *out = ++rb_count;
}

static void bind_framebuffer(unsigned kind, unsigned name)
{
    require(kind == FRAMEBUFFER && name <= fb_count, "invalid framebuffer binding");
    fb = name;
}

static void bind_renderbuffer(unsigned kind, unsigned name)
{
    require(kind == RENDERBUFFER && name <= rb_count, "invalid renderbuffer binding");
    rb = name;
}

bool render_drawable_storage(unsigned kind)
{
    require(kind == RENDERBUFFER && rb == 1, "unsupported drawable storage request");
    storage[rb] = (Renderbuffer){320, 480, RGBA8};
    probe_log("GLES drawable color storage %ux%u RGBA8\n", storage[rb].width, storage[rb].height);
    return true;
}

static void depth_storage(unsigned kind, unsigned format, int width, int height)
{
    probe_log("GLES depth request kind=%x rb=%u format=%x size=%dx%d\n", kind, rb, format, width, height);
    require(kind == RENDERBUFFER && format == DEPTH24 &&
            ((rb == 2 && width == 320 && height == 480) ||
             (rb == 3 && width == 512 && height == 512)), "unsupported depth storage request");
    storage[rb] = (Renderbuffer){width, height, format};
    probe_log("GLES depth storage %dx%d D24\n", width, height);
}

static void attach(unsigned target_kind, unsigned attachment, unsigned kind, unsigned name)
{
    if (fb == 2) {
        require(target_kind == FRAMEBUFFER && attachment == DEPTH && kind == RENDERBUFFER &&
                name == 3 && storage[name].width, "invalid offscreen depth attachment");
        offscreen_depth_attached = true;
        return;
    }
    require(target_kind == FRAMEBUFFER && fb == 1 && kind == RENDERBUFFER &&
            ((attachment == COLOR0 && name == 1) || (attachment == DEPTH && name == 2)) &&
            storage[name].width, "invalid framebuffer attachment");
    if (attachment == COLOR0)
        color = name;
    else
        depth = name;
}

static void get_renderbuffer(unsigned kind, unsigned pname, int *out)
{
    require(kind == RENDERBUFFER && rb && out && storage[rb].width,
            "bad renderbuffer query");
    const Renderbuffer *s = &storage[rb];
    switch (pname) {
    case WIDTH: *out = s->width; break;
    case HEIGHT: *out = s->height; break;
    case FORMAT: *out = s->format; break;
    case 0x8d50: case 0x8d51: case 0x8d52: case 0x8d53:
        *out = s->format == RGBA8 ? 8 : 0;
        break;
    case 0x8d54: *out = s->format == DEPTH24 ? 24 : 0; break;
    case 0x8d55: *out = 0; break;
    default: probe_stop("unsupported renderbuffer query");
    }
}

static bool minimap_draws;
static bool frame_open, race_paced;
static uint64_t previous_race_present_end;
static u32 last_blank, three_refreshes, late_frames, max_interval;
static u64 sample_tick;

/* Panorama tiles are screen-aligned strips. Give each horizontal edge a
   pixel of overlap and sample inside its UV span to keep the join covered
   when the projected edge lands between LCD pixels. */
static void guard_panorama_edges(Vertex *v, const C3D_Tex *texture)
{
    if (v[0].w != 1 || v[1].w != 1 || v[2].w != 1 || v[3].w != 1 ||
        v[0].x != v[1].x || v[2].x != v[3].x ||
        v[0].y != v[2].y || v[1].y != v[3].y ||
        v[0].u != v[2].u || v[1].u != v[3].u ||
        v[0].y == v[1].y)
        return;
    float inset = 0.5f / texture->width;
    if (fabsf(v[1].u - v[0].u) > 2 * inset) {
        float edge = v[0].y > v[1].y ? 2.0f / 400 : -2.0f / 400;
        if (v[0].u > v[1].u)
            inset = -inset;
        v[0].y += edge;
        v[2].y += edge;
        v[1].y -= edge;
        v[3].y -= edge;
        v[0].u += inset;
        v[2].u += inset;
        v[1].u -= inset;
        v[3].u -= inset;
    }

    /* The rotated target maps increasing clip X toward the top of the LCD. */
    if (v[0].x == v[2].x || v[0].v != v[1].v || v[2].v != v[3].v)
        return;
    unsigned top = v[0].x > v[2].x ? 0 : 2;
    unsigned bottom = top ^ 2;
    float span = v[bottom].v - v[top].v;
    inset = 0.5f / texture->height;
    if (fabsf(span) <= 2 * inset)
        return;
    float top_uv = v[top].v + copysignf(inset, span);
    v[top].v = v[top + 1].v = top_uv;
    v[top].x += 2.0f / 240;
    v[top + 1].x += 2.0f / 240;
}

static unsigned pause_focus_y, pause_focus_height, pause_focus_inset;
static bool focus_top;

void render_pause_focus(unsigned y, unsigned half_height, unsigned inset, bool top)
{
    pause_focus_y = y;
    pause_focus_height = half_height;
    pause_focus_inset = inset;
    focus_top = top;
}

static void focus_bar(Vertex *out, int left, int top, int right, int bottom, float half_width)
{
    const Vertex a = {.x = 1 - top / 120.0f, .y = 1 - left / half_width,
                      .w = 1, .r = 27 / 255.0f, .g = 100 / 255.0f, .b = 111 / 255.0f, .a = 1};
    Vertex b = a, c = a, d = a;
    b.y = d.y = 1 - right / half_width;
    c.x = d.x = 1 - bottom / 120.0f;
    out[0] = a; out[1] = b; out[2] = c;
    out[3] = b; out[4] = d; out[5] = c;
}

static void draw_overlay(Vertex *vertices, unsigned count, bool blend, C3D_Tex *texture)
{
    C3D_FVUnifSet(GPU_VERTEX_SHADER, eye_uniform, 0, 0, 1, 0);
    C3D_BoolUnifSet(GPU_VERTEX_SHADER, menu_curve_uniform, false);
    C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
    C3D_CullFace(GPU_CULL_NONE);
    C3D_DepthTest(false, GPU_ALWAYS, GPU_WRITE_COLOR);
    C3D_AlphaTest(false, GPU_ALWAYS, 0);
    C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD, blend ? GPU_SRC_ALPHA : GPU_ONE, blend ? GPU_ONE_MINUS_SRC_ALPHA : GPU_ZERO,
                    GPU_ONE, GPU_ZERO);
    C3D_TexEnv *color = C3D_GetTexEnv(0);
    C3D_TexEnvInit(color);
    if (texture)
        C3D_TexBind(0, texture);
    C3D_TexEnvSrc(color, C3D_Both, texture ? GPU_TEXTURE0 : GPU_PRIMARY_COLOR,
                  GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
    C3D_TexEnvInit(C3D_GetTexEnv(1));
    C3D_BufInfo *buffers = C3D_GetBufInfo();
    BufInfo_Init(buffers);
    BufInfo_Add(buffers, vertices, sizeof(*vertices), 4, 0x3210);
    C3D_DrawArrays(GPU_TRIANGLES, 0, count);
}

static void draw_pause_focus(void)
{
    Vertex *focus = quad + MAX_VERTICES;
    int left = pause_focus_inset, right = (focus_top ? 347 : 320) - left;
    float half_width = focus_top ? 200.0f : 160.0f;
    int top = (int)pause_focus_y - (int)pause_focus_height;
    int bottom = pause_focus_y + pause_focus_height;
    if (bottom > 240)
        bottom = 240;
    focus_bar(focus, left, top, right, top + 2, half_width);
    focus_bar(focus + 6, left, bottom - 2, right, bottom, half_width);
    focus_bar(focus + 12, left, top + 2, left + 2, bottom - 2, half_width);
    focus_bar(focus + 18, right - 2, top + 2, right, bottom - 2, half_width);
    GSPGPU_FlushDataCache(focus, FOCUS_VERTICES * sizeof(*focus));

    draw_overlay(focus, FOCUS_VERTICES, false, NULL);
}

static void draw_menu_guide(void)
{
    Vertex *vertices = quad + MAX_VERTICES + FOCUS_VERTICES + DIM_VERTICES;
    if (!guide_texture.data) {
        require(C3D_TexInit(&guide_texture, GUIDE_TW, GUIDE_TH, GPU_RGBA8),
                "Menu guide texture allocation failed");
        memcpy(guide_texture.data, guide_pixels, sizeof guide_pixels);
        C3D_TexSetFilter(&guide_texture, GPU_NEAREST, GPU_NEAREST);
        C3D_TexSetWrap(&guide_texture, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
        C3D_TexFlush(&guide_texture);
        focus_bar(vertices, GUIDE_X, GUIDE_Y, GUIDE_X + GUIDE_W, GUIDE_Y + GUIDE_H, 200.0f);
        vertices[1].u = vertices[3].u = vertices[4].u = (float)GUIDE_W / GUIDE_TW;
        vertices[0].v = vertices[1].v = vertices[3].v = 1.0f;
        vertices[2].v = vertices[4].v = vertices[5].v = 1.0f - (float)GUIDE_H / GUIDE_TH;
        GSPGPU_FlushDataCache(vertices, GUIDE_VERTICES * sizeof(*vertices));
    }
    draw_overlay(vertices, GUIDE_VERTICES, true, &guide_texture);
}

static void draw_eye(C3D_RenderTarget *target, uint32_t rgba, unsigned mask, bool draw, float eye, bool racing, unsigned crop_origin)
{
    require(C3D_FrameDrawOn(target), "PICA target bind failed");
    if (mask)
        C3D_RenderTargetClear(target, mask, rgba, clear_depth);
    if (draw) {
        C3D_BindProgram(&shader);
        C3D_AttrInfo *attributes = C3D_GetAttrInfo();
        AttrInfo_Init(attributes);
        AttrInfo_AddLoader(attributes, 0, GPU_FLOAT, 4);
        AttrInfo_AddLoader(attributes, 1, GPU_FLOAT, 2);
        AttrInfo_AddLoader(attributes, 2, GPU_FLOAT, 4);
        AttrInfo_AddLoader(attributes, 3, GPU_FLOAT, 2);
        C3D_BufInfo *buffers = C3D_GetBufInfo();
        BufInfo_Init(buffers);
        BufInfo_Add(buffers, quad, sizeof(*quad), 4, 0x3210);

        C3D_SetScissor(GPU_SCISSOR_DISABLE, 0, 0, 0, 0);
        bool clipping = false;
        int last_perspective = -1;
        for (unsigned i = 0; i < draw_count; ++i) {
            int layer = sky_draw[i] ? 2 : perspective_draw[i];
            if (last_perspective != layer) {
                bool race_world = racing && layer == 1;
                C3D_BoolUnifSet(GPU_VERTEX_SHADER, menu_curve_uniform, !racing && layer == 1);
                float separation = race_world ? eye * 0.72f : eye;
                float slope = layer == 2 ? 0.0f : race_world ? 0.89f : 8.0f;
                C3D_FVUnifSet(GPU_VERTEX_SHADER, eye_uniform, layer ? separation : 0, slope, crop_origin == 20 ? 400.0f / 347 : crop_origin ? 1.25f : 1.0f,
                                  crop_origin == 20 ? 1.0f - 400.0f / 347 : 0);
                last_perspective = layer;
            }
            Scissor box = draw_scissors[i];
            if (crop_origin == 20) {
                /* PICA scissor Y grows toward the landscape left edge.
                 * The tuning transform keeps the landscape left edge fixed. */
                unsigned start = box.top > 53 ? box.top - 53 : 0;
                unsigned end = box.bottom > 53 ? box.bottom - 53 : 0;
                box.top = start * 320 / 347;
                box.bottom = (end * 320 + 346) / 347;
            } else if (crop_origin) {
                box.top = box.top <= crop_origin ? 0 : box.top >= crop_origin + 320 ? 320 : box.top - crop_origin;
                box.bottom = box.bottom <= crop_origin ? 0 : box.bottom >= crop_origin + 320 ? 320 : box.bottom - crop_origin;
            }
            if (draw_scissor_enabled[i] && (box.left == box.right || box.top == box.bottom))
                continue;
            if (draw_scissor_enabled[i] || clipping)
                C3D_SetScissor(draw_scissor_enabled[i] ? GPU_SCISSOR_NORMAL : GPU_SCISSOR_DISABLE,
                               box.left, box.top, box.right, box.bottom);
            clipping = draw_scissor_enabled[i];
            if (draw_linear_arrow[i]) {
                arrow_sampler = *draws[i].texture;
                C3D_TexSetFilter(&arrow_sampler, GPU_LINEAR, GPU_LINEAR);
                C3D_TexBind(0, &arrow_sampler);
            } else if (draws[i].texture) {
                C3D_TexBind(0, draws[i].texture);
            }
            C3D_TexEnv *env = C3D_GetTexEnv(0);
            C3D_TexEnvInit(env);
            C3D_TexEnvSrc(env, C3D_Both, draws[i].texture ? GPU_TEXTURE0 : GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR, GPU_PRIMARY_COLOR);
            C3D_TexEnvFunc(env, C3D_Both, draws[i].texture && draws[i].modulated ? GPU_MODULATE : GPU_REPLACE);
            if (draws[i].texture && draws[i].base_combine == 0x2100) {
                C3D_TexEnvColor(env, draws[i].base_constant);
                C3D_TexEnvSrc(env, C3D_RGB, GPU_TEXTURE0, GPU_CONSTANT, GPU_PRIMARY_COLOR);
                C3D_TexEnvFunc(env, C3D_RGB, GPU_MODULATE);
            }
            C3D_TexEnv *reflection = C3D_GetTexEnv(1);
            C3D_TexEnvInit(reflection);
            if (draws[i].reflection) {
                C3D_TexBind(1, draws[i].reflection);
                if (draws[i].reflection_combine == 0x104) {
                    C3D_TexEnvSrc(reflection, C3D_RGB, GPU_PREVIOUS, GPU_TEXTURE1, GPU_PREVIOUS);
                    C3D_TexEnvFunc(reflection, C3D_RGB, GPU_ADD);
                } else {
                    C3D_TexEnvColor(reflection, draws[i].reflection_constant);
                    C3D_TexEnvSrc(reflection, C3D_RGB, GPU_TEXTURE1, GPU_CONSTANT, GPU_PREVIOUS);
                    C3D_TexEnvFunc(reflection, C3D_RGB, GPU_MODULATE);
                }
            }
            C3D_CullFace(draws[i].cull);
            C3D_DepthMap(true, -1.0f, draws[i].depth_bias);
            C3D_DepthTest(draws[i].depth_test, draws[i].depth_comparison,
                          draws[i].color_mask | (draws[i].depth_write ? GPU_WRITE_DEPTH : 0));
            C3D_AlphaTest(draws[i].alpha_test, draws[i].alpha_comparison, draws[i].alpha_threshold);
            C3D_AlphaBlend(GPU_BLEND_ADD, GPU_BLEND_ADD,
                           draws[i].blend ? draws[i].blend_src : GPU_ONE,
                           draws[i].blend ? draws[i].blend_dst : GPU_ZERO,
                           draws[i].blend ? draws[i].blend_src : GPU_ONE,
                           draws[i].blend ? draws[i].blend_dst : GPU_ZERO);
            C3D_DrawArrays(draws[i].mode, draws[i].first, draws[i].count);
        }
        if (!crop_origin && !racing && staged_sidebar)
            draw_menu_guide();
        if (pause_focus_height && (crop_origin != 0) != focus_top)
            draw_pause_focus();
    }
}

static C3D_RenderTarget *pause_target;
static unsigned bottom_crop_origin;

unsigned render_bottom_crop_origin(void)
{
    return bottom_crop_origin;
}
enum { BOTTOM_OVERLAY = 13, RACE_MAP_ORIGIN = 9, RACE_MAP_SIZE = 219 };
static unsigned bottom_course = BOTTOM_OVERLAY;

typedef struct { unsigned width, height; const uint8_t *pixels; } RaceSprite;
#include "race_overlay.inc"

static void blit_race_sprite(uint8_t *frame, const RaceSprite *sprite, int x, int y)
{
    for (unsigned row = 0; row < sprite->height; ++row) {
        for (unsigned col = 0; col < sprite->width; ++col) {
            int px = x + (int)col, py = y + (int)row;
            if (px < 0 || px >= 320 || py < 0 || py >= 240)
                continue;
            const uint8_t *src = sprite->pixels + (row * sprite->width + col) * 4;
            unsigned alpha = src[3];
            if (!alpha)
                continue;
            uint8_t *dst = frame + (px * 240 + 239 - py) * 3;
            for (unsigned c = 0; c < 3; ++c)
                dst[c] = (dst[c] * (255 - alpha) + src[2 - c] * alpha + 127) / 255;
        }
    }
}

/* Route artwork and its calibrated marker coordinates have the same
 * mirrored orientation. Flip the map square in the rotated framebuffer. */
static void mirror_race_map(uint8_t *frame)
{
    for (unsigned x = 0; x < RACE_MAP_SIZE / 2; ++x) {
        const unsigned opposite = RACE_MAP_SIZE - 1 - x;
        for (unsigned y = RACE_MAP_ORIGIN; y < RACE_MAP_ORIGIN + RACE_MAP_SIZE; ++y) {
            uint8_t *left = frame + ((RACE_MAP_ORIGIN + x) * 240 + 239 - y) * 3;
            uint8_t *right = frame + ((RACE_MAP_ORIGIN + opposite) * 240 + 239 - y) * 3;
            for (unsigned channel = 0; channel < 3; ++channel) {
                uint8_t value = left[channel];
                left[channel] = right[channel];
                right[channel] = value;
            }
        }
    }
}

static void draw_race_telemetry(uint8_t *frame, unsigned track, const RaceTelemetry *sample)
{
    static const RaceSprite *digits[] = {&race_glyph_1, &race_glyph_2, &race_glyph_3,
        &race_glyph_4, &race_glyph_5, &race_glyph_6, &race_glyph_7, &race_glyph_8};
    static const RaceSprite *suffixes[] = {&race_glyph_st, &race_glyph_nd, &race_glyph_rd,
        &race_glyph_th, &race_glyph_th, &race_glyph_th, &race_glyph_th, &race_glyph_th};
    if (sample->lap && sample->lap <= 8 && sample->laps && sample->laps <= 8) {
        blit_race_sprite(frame, digits[sample->lap-1], 270, 54);
        blit_race_sprite(frame, &race_glyph_slash, 284, 54);
        blit_race_sprite(frame, digits[sample->laps-1], 302, 54);
    }
    if (sample->position && sample->position <= 8) {
        blit_race_sprite(frame, digits[sample->position-1], 278, 126);
        blit_race_sprite(frame, suffixes[sample->position-1], 288, 134);
    }

    const float (*transform)[3] = race_projection[track-1];
    for (unsigned i = 0; i <= sample->count; ++i) {
        /* Draw the player last so an opponent cannot hide it. */
        if (i == sample->player)
            continue;
        unsigned car = i == sample->count ? sample->player : i;
        /* The guest expands the track's coordinates by four at load time. */
        float x = sample->cars[car].x * 0.25f, z = sample->cars[car].z * 0.25f;
        float map_x = transform[0][0]*x + transform[0][1]*z + transform[0][2];
        float map_y = transform[1][0]*x + transform[1][1]*z + transform[1][2];
        if (map_x < 0 || map_x >= RACE_MAP_SIZE || map_y < 0 || map_y >= RACE_MAP_SIZE)
            continue;
        const RaceSprite *sprite = car == sample->player ? &race_player : &race_opponent;
        int marker_x = RACE_MAP_SIZE - 1 - (int)(map_x + .5f);
        blit_race_sprite(frame, sprite, RACE_MAP_ORIGIN + marker_x - 5,
                         RACE_MAP_ORIGIN + (int)(map_y + .5f) - 5);
    }
}

static void show_race_map(bool racing)
{
    static uint8_t base[320 * 240 * 3];
    static unsigned base_course = BOTTOM_OVERLAY;
    static int base_companion = -1;
    static uint64_t next_refresh;
    unsigned next = racing ? course_number : 0;
    uint64_t now = osGetTime();
    if (bottom_course == next && (!next || now < next_refresh))
        return;
    uint8_t *frame = gfxGetFramebuffer(GFX_BOTTOM, GFX_LEFT, NULL, NULL);
    if (!frame)
        return;
    int companion = next ? game_companion() : -1;
    if (companion < 0 || companion > 2)
        companion = -1;
    if (base_course != next || base_companion != companion) {
        char path[100] = "sdmc:/3ds/Asphalt4/race-ui/nonrace.bgr";
        if (next)
            snprintf(path, sizeof path, "sdmc:/3ds/Asphalt4/race-ui/track%02u.bgr", next);
        FILE *f = fopen(path, "rb");
        bool loaded = f && fread(base, 1, sizeof base, f) == sizeof base;
        if (f)
            fclose(f);
        if (!loaded)
            memset(base, 0, sizeof base);
        probe_log("BOTTOM %s %u %s\n", next ? "course" : "backdrop", next,
                  loaded ? "loaded" : "art missing");
        if (loaded && next)
            mirror_race_map(base);
        if (loaded && companion >= 0) {
            const RaceSprite *portraits[] = {&race_girl1, &race_girl2, &race_girl3};
            const RaceSprite *portrait = portraits[companion];
            blit_race_sprite(base, portrait, 320 - portrait->width, 240 - portrait->height);
        }
        base_companion = companion;
        base_course = next;
    }
    memcpy(frame, base, sizeof base);
    RaceTelemetry sample;
    if (next && next <= 12 && game_race_telemetry(&sample))
        draw_race_telemetry(frame, next, &sample);
    GSPGPU_FlushDataCache(frame, sizeof base);
    gfxScreenSwapBuffers(GFX_BOTTOM, false);
    bottom_course = next;
    next_refresh = now + 200;
}

static void dim_buffered_top(void)
{
    Vertex *dim = quad + MAX_VERTICES + FOCUS_VERTICES;
    focus_bar(dim, 0, 0, 400, 240, 200.0f);
    for (unsigned i = 0; i < DIM_VERTICES; ++i) {
        dim[i].r = dim[i].g = dim[i].b = 0;
        dim[i].a = 0.44f;
    }
    GSPGPU_FlushDataCache(dim, DIM_VERTICES * sizeof(*dim));
    require(C3D_FrameDrawOn(target), "Frozen top buffer bind failed");
    draw_overlay(dim, DIM_VERTICES, true, NULL);
    if (stereo_active && right_target) {
        require(C3D_FrameDrawOn(right_target), "Frozen right buffer bind failed");
        draw_overlay(dim, DIM_VERTICES, true, NULL);
    }
}

typedef struct {
    uint64_t frame, vertices, lit_vertices, flush, submit;
    uint64_t begin, stereo_fence, frame_sync, vblank;
    unsigned draws, references, lit_references, reused, frames, skipped_vblanks;
    unsigned unlit_perspective_refs, repeated_unlit_refs;
} GarageProfile;

static GarageProfile frame_profile, garage_total;
static uint64_t garage_previous;
static bool garage_measuring, garage_detail, profile_checked, race_measuring;
static bool garage_detail_done;
static bool garage_tuning, garage_previous_tuning;

static void finish_garage_profile(uint64_t end)
{
    if (garage_tuning != garage_previous_tuning) {
        garage_total = (GarageProfile){0};
        garage_previous = 0;
    }
    if (garage_measuring && garage_previous) {
        garage_total.frame += end - garage_previous;
        garage_total.vertices += frame_profile.vertices;
        garage_total.lit_vertices += frame_profile.lit_vertices;
        garage_total.flush += frame_profile.flush;
        garage_total.submit += frame_profile.submit;
        garage_total.begin += frame_profile.begin;
        garage_total.stereo_fence += frame_profile.stereo_fence;
        garage_total.frame_sync += frame_profile.frame_sync;
        garage_total.vblank += frame_profile.vblank;
        garage_total.skipped_vblanks += frame_profile.skipped_vblanks;
        garage_total.draws += frame_profile.draws;
        garage_total.reused += frame_profile.reused;
        garage_total.references += frame_profile.references;
        garage_total.lit_references += frame_profile.lit_references;
        if (++garage_total.frames == 60) {
            double scale = 60.0 * CPU_TICKS_PER_MSEC;
            uint64_t sync = garage_total.begin + garage_total.stereo_fence +
                            garage_total.frame_sync + garage_total.vblank;
            uint64_t measured = garage_total.vertices + garage_total.flush +
                                garage_total.submit + sync;
            uint64_t other = garage_total.frame > measured ? garage_total.frame - measured : 0;
            probe_log("GARAGE PROFILE frames=60 frame_ms=%.2f vertex_ms=%.2f lit_vertex_ms=%.2f flush_ms=%.2f submit_ms=%.2f sync_ms=%.2f other_ms=%.2f draws=%u refs=%u lit_refs=%u reused=%u reuse=%s eyes=%u screen=%s begin_ms=%.2f stereo_fence_ms=%.2f frame_sync_ms=%.2f vblank_ms=%.2f skipped_vblanks=%u\n",
                      garage_total.frame / scale, garage_total.vertices / scale,
                      garage_total.lit_vertices / scale, garage_total.flush / scale,
                      garage_total.submit / scale, sync / scale, other / scale,
                      garage_total.draws, garage_total.references, garage_total.lit_references,
                      garage_total.reused, game_garage_reuse_enabled() ? "on" : "off",
                      !bottom_crop_origin && stereo_active ? 2u : 1u,
                      garage_tuning ? "tuning" : "car",
                      garage_total.begin / scale, garage_total.stereo_fence / scale,
                      garage_total.frame_sync / scale, garage_total.vblank / scale,
                      garage_total.skipped_vblanks);
            garage_total = (GarageProfile){0};
            end = svcGetSystemTick();
        }
    }
    if (!garage_measuring)
        garage_total = (GarageProfile){0};
    garage_previous = garage_measuring ? end : 0;
    garage_previous_tuning = garage_tuning;
    frame_profile = (GarageProfile){0};
    garage_detail = profile_checked = false;
}

static void sync_menu_frame(uint64_t timing, bool garage_menu)
{
    C3D_FrameSync();
    if (timing) {
        uint64_t now = svcGetSystemTick();
        frame_profile.frame_sync += now - timing;
        timing = now;
    }
    if (garage_menu && osGet3DSliderState() <= 0.0f) {
        ++frame_profile.skipped_vblanks;
        return;
    }
    gspWaitForVBlank();
    if (timing)
        frame_profile.vblank += svcGetSystemTick() - timing;
}

static void submit(uint32_t rgba, unsigned mask, bool draw, bool racing, bool paused, bool tuning,
                   uint64_t present_start)
{
    if ((paused || tuning) && !pause_target) {
        pause_target = C3D_RenderTargetCreate(240, 320, GPU_RB_RGBA8, GPU_RB_DEPTH24);
        if (pause_target)
            C3D_RenderTargetSetOutput(pause_target, GFX_BOTTOM, GFX_LEFT,
                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
    }
    unsigned crop = pause_target ? tuning ? 20 : paused ? 40 : 0 : 0;
    bool entering_overlay = crop && crop != bottom_crop_origin;
    if (crop != bottom_crop_origin)
        probe_log("BOTTOM crop origin=%u\n", crop);
    bottom_crop_origin = crop;
    if (crop) {
        uint64_t timing = garage_measuring ? svcGetSystemTick() : 0;
        if (!frame_open)
            require(C3D_FrameBegin(C3D_FRAME_SYNCDRAW), "pause frame begin failed");
        if (timing) {
            uint64_t now = svcGetSystemTick();
            frame_profile.begin += now - timing;
            timing = now;
        }
        frame_open = false;
        draw_eye(pause_target, tuning ? rgba : 0x000000ff, C3D_CLEAR_ALL, draw, 0, false, crop);
        if (entering_overlay && draw)
            dim_buffered_top();
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
        if (timing) {
            uint64_t now = svcGetSystemTick();
            frame_profile.submit += now - timing;
            timing = now;
        }
        sync_menu_frame(timing, garage_measuring && tuning && !paused && !racing);
        bottom_course = BOTTOM_OVERLAY; /* Force replacement when leaving the pause menu. */
        race_paced = false;
        return;
    }
    show_race_map(racing);
    bool has_depth = staged_scene || racing;
    float slider = has_depth ? depth_slider() : 0;
#ifdef ASPHALT_STEREO_REPLAY
    if (has_depth) slider = ASPHALT_STEREO_REPLAY;
#endif
    if (slider > 0 && !right_target && !stereo_unavailable) {
        probe_log("STEREO allocating right target\n");
        right_target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24);
        if (right_target)
            C3D_RenderTargetSetOutput(right_target, GFX_TOP, GFX_RIGHT,
                GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) | GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
        else {
            stereo_unavailable = true;
            probe_log("STEREO right target unavailable; using mono\n");
        }
    }
    bool stereo = slider > 0 && right_target;
    if (stereo != stereo_active) {
        gfxSet3D(stereo);
        stereo_active = stereo;
        probe_log("STEREO eyes=%u\n", stereo ? 2 : 1);
    }
    uint64_t timing = garage_measuring ? svcGetSystemTick() : 0;
    if (!frame_open)
        require(C3D_FrameBegin(racing ? 0 : C3D_FRAME_SYNCDRAW), "PICA frame begin failed");
    if (timing) {
        uint64_t now = svcGetSystemTick();
        frame_profile.begin += now - timing;
        timing = now;
    }
    frame_open = false;
    static bool first_menu_finished;
    bool trace_menu = stereo && !racing && !first_menu_finished;
    if (trace_menu) probe_log("STEREO first menu submission\n");
    float eye = stereo ? 0.025f * slider : 0;
    uint64_t draw_start = racing ? svcGetSystemTick() : 0;
    draw_eye(target, rgba, mask, draw, eye, racing, false);
    if (stereo) draw_eye(right_target, rgba, mask, draw, -eye, racing, false);
    if (racing) {
        static uint64_t vertex_ticks, lit_vertex_ticks;
        static uint64_t fence_ticks, pacing_ticks, previous_fence_ticks;
        static uint64_t between_present_ticks, draw_ticks, present_other_ticks;
        uint64_t pacing_start = svcGetSystemTick();
        static unsigned lit_refs, unlit_refs, repeated_refs, reused_refs;
        u32 blank = C3D_FrameCounter(0);
        while (race_paced && blank - last_blank < 3) {
            gspWaitForVBlank();
            blank = C3D_FrameCounter(0);
        }
        uint64_t pacing_elapsed = svcGetSystemTick() - pacing_start;
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
        u64 now = svcGetSystemTick();
        if (race_paced) {
            fence_ticks += previous_fence_ticks;
            pacing_ticks += pacing_elapsed;
            uint64_t draw_elapsed = pacing_start - draw_start;
            uint64_t between_presents = present_start - previous_race_present_end;
            between_present_ticks += between_presents > frame_profile.vertices
                ? between_presents - frame_profile.vertices : 0;
            draw_ticks += draw_elapsed;
            present_other_ticks += now - present_start - draw_elapsed - pacing_elapsed;
            vertex_ticks += frame_profile.vertices;
            lit_vertex_ticks += frame_profile.lit_vertices;
            lit_refs += frame_profile.lit_references;
            unlit_refs += frame_profile.unlit_perspective_refs;
            repeated_refs += frame_profile.repeated_unlit_refs;
            reused_refs += frame_profile.reused;
            u32 interval = blank - last_blank;
            if (interval == 3) ++three_refreshes;
            else ++late_frames;
            if (interval > max_interval) max_interval = interval;
            if (three_refreshes + late_frames == 40) {
                const double ticks_per_sample_ms = 40.0 * CPU_TICKS_PER_MSEC;
                probe_log("PACE frames=40 fps=%.2f three=%lu late=%lu max_refreshes=%lu vertex_ms=%.2f lit_vertex_ms=%.2f lit_refs=%u unlit_perspective_refs=%u repeated_unlit_refs=%u reused=%u reuse=%s eyes=%u gpu_fence_ms=%.2f pacing_wait_ms=%.2f between_present_other_ms=%.2f draw_submit_ms=%.2f present_other_ms=%.2f\n",
                    40.0 * SYSCLOCK_ARM11 / (now - sample_tick),
                    (unsigned long)three_refreshes, (unsigned long)late_frames,
                    (unsigned long)max_interval,
                    vertex_ticks / (40.0 * CPU_TICKS_PER_MSEC),
                    lit_vertex_ticks / (40.0 * CPU_TICKS_PER_MSEC),
                    lit_refs, unlit_refs, repeated_refs, reused_refs, game_race_reuse_enabled() ? "on" : "off",
                    stereo ? 2u : 1u, fence_ticks / ticks_per_sample_ms,
                    pacing_ticks / ticks_per_sample_ms,
                    between_present_ticks / ticks_per_sample_ms, draw_ticks / ticks_per_sample_ms,
                    present_other_ticks / ticks_per_sample_ms);
                fence_ticks = pacing_ticks = 0;
                between_present_ticks = draw_ticks = present_other_ticks = 0;
                vertex_ticks = lit_vertex_ticks = 0;
                lit_refs = unlit_refs = repeated_refs = reused_refs = 0;
                three_refreshes = late_frames = max_interval = 0;
                sample_tick = now;
            }
        } else {
            fence_ticks = pacing_ticks = 0;
            between_present_ticks = draw_ticks = present_other_ticks = 0;
            vertex_ticks = lit_vertex_ticks = 0;
            lit_refs = unlit_refs = repeated_refs = reused_refs = 0;
            three_refreshes = late_frames = max_interval = 0;
            sample_tick = now;
        }
        last_blank = blank;
        race_paced = true;
        /* Blocking begin drains the submitted GPU queue before guest code can
           rewrite the shared vertices or release a texture. */
        uint64_t fence_start = svcGetSystemTick();
        require(C3D_FrameBegin(0), "PICA frame fence failed");
        previous_fence_ticks = svcGetSystemTick() - fence_start;
        frame_open = true;
    } else {
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
        if (timing) {
            uint64_t now = svcGetSystemTick();
            frame_profile.submit += now - timing;
            timing = now;
        }
        if (stereo) {
            require(C3D_FrameBegin(0), "menu stereo GPU fence failed");
            frame_open = true;
            if (timing) {
                uint64_t now = svcGetSystemTick();
                frame_profile.stereo_fence += now - timing;
                timing = now;
            }
            if (trace_menu) {
                first_menu_finished = true;
                probe_log("STEREO first menu GPU complete\n");
            }
        }
        sync_menu_frame(timing, garage_measuring && !paused && !stereo);
        race_paced = false;
    }
}

static unsigned check_framebuffer(unsigned kind)
{
    if (fb == 2) {
        require(kind == FRAMEBUFFER && offscreen_color_attached && offscreen_depth_attached &&
                offscreen_texture_ready && !offscreen_target, "offscreen framebuffer incomplete");
        offscreen_target = C3D_RenderTargetCreateFromTex(&offscreen_texture, GPU_TEXFACE_2D,
                                                         0, GPU_RB_DEPTH24);
        require(offscreen_target != NULL, "PICA offscreen target allocation failed");
        probe_log("GLES offscreen framebuffer complete, 512x512 RGB8+D24\n");
        return COMPLETE;
    }
    require(kind == FRAMEBUFFER && fb == 1 && color && depth &&
            storage[color].width == storage[depth].width &&
            storage[color].height == storage[depth].height, "framebuffer incomplete");
    require(!gpu_ready && C3D_Init(2 * C3D_DEFAULT_CMDBUF_SIZE), "citro3d init failed");
    gpu_ready = true;
    target = C3D_RenderTargetCreate(240, 400, GPU_RB_RGBA8, GPU_RB_DEPTH24);
    require(target != NULL, "PICA target allocation failed");
    C3D_RenderTargetSetOutput(target, GFX_TOP, GFX_LEFT,
                              GX_TRANSFER_IN_FORMAT(GX_TRANSFER_FMT_RGBA8) |
                              GX_TRANSFER_OUT_FORMAT(GX_TRANSFER_FMT_RGB8));
    storage_complete = true;
    probe_log("PICA target 240x400 RGBA8+D24, 672000 bytes of color/depth storage\n");
    return COMPLETE;
}

static void set_region(int x, int y, int w, int h)
{
    require(!x && !y && w == 320 && h == 480, "unsupported viewport or scissor");
}

/* The guest scissor is in its rotated 320x480 viewport. The mode-2
 * menu's axes have the opposite direction in the direct PICA mapping. */
static unsigned scissor_edge(int64_t coordinate, unsigned guest_extent, unsigned extent)
{
    if (coordinate <= 0)
        return 0;
    if (coordinate >= guest_extent)
        return extent;
    return (unsigned)(coordinate * extent / guest_extent);
}

static void set_scissor(int x, int y, int w, int h)
{
    require(w >= 0 && h >= 0, "invalid scissor rectangle");
    scissor = (Scissor){
        scissor_edge(320 - (int64_t)x - w, 320, 240),
        scissor_edge(480 - (int64_t)y - h, 480, 400),
        scissor_edge(320 - (int64_t)x, 320, 240),
        scissor_edge(480 - (int64_t)y, 480, 400)
    };
}

static void shade_model(unsigned mode) { require(mode == 0x1d01, "unsupported shade mode"); }
static void enable(unsigned mode)
{
    if (mode == 0xde1)
        texture_enabled = true;
    else if (mode == 0xbe2)
        blend_enabled = true;
    else if (mode == 0xb44)
        cull_enabled = true;
    else if (mode == 0xb71)
        depth_enabled = true;
    else if (mode == 0x8037)
        polygon_offset_enabled = true;
    else if (mode == 0xbc0)
        alpha_test_enabled = true;
    else if (mode == 0xc11)
        scissor_enabled = true;
    else if (mode == 0xb50)
        lighting_enabled = true;
    else if (mode == 0x4000)
        light0_enabled = true;
    else {
        probe_log("UNRESOLVED glEnable mode=0x%x\n", mode);
        probe_stop("unsupported glEnable");
    }
}
static void cull_face(unsigned mode)
{
    require(mode == 0x404 || mode == 0x405, "unsupported face culling mode");
    cull_mode = mode == 0x404 ? GPU_CULL_FRONT_CCW : GPU_CULL_BACK_CCW;
}
static void depth_func(unsigned mode)
{
    static const GPU_TESTFUNC reversed[] = {
        GPU_NEVER, GPU_GREATER, GPU_EQUAL, GPU_GEQUAL,
        GPU_LESS, GPU_NOTEQUAL, GPU_LEQUAL, GPU_ALWAYS
    };
    require(mode >= 0x200 && mode <= 0x207, "unsupported depth function");
    depth_comparison = reversed[mode - 0x200];
}
static void depth_mask(unsigned on)
{
    require(on <= 1, "unsupported depth mask");
    depth_write = on;
}

static void hint(unsigned target_hint, unsigned mode)
{
    require(target_hint == 0xc50 && mode == 0x1102 && storage_complete,
            "unexpected final GLES initialization hint");
    probe_log("GLES initialization complete, returning to normal guest startup\n");
}

static float unpack_float(uint32_t bits)
{
    float value;
    memcpy(&value, &bits, sizeof value);
    return value;
}

/* The Darwin guest passes float bits in core registers. */
static void polygon_offset(uint32_t factor, uint32_t units)
{
    float slope_factor = unpack_float(factor);
    float constant = unpack_float(units);
    require(isfinite(slope_factor) && isfinite(constant), "invalid polygon offset");
    /* This bridge approximates slope bias with one D24 unit per factor. */
    polygon_depth_bias = -(constant + slope_factor) / 16777215.0f;
}

static void set_color_mask(unsigned red, unsigned green, unsigned blue, unsigned alpha)
{
    color_write_mask = (red ? GPU_WRITE_RED : 0) | (green ? GPU_WRITE_GREEN : 0) |
                       (blue ? GPU_WRITE_BLUE : 0) | (alpha ? GPU_WRITE_ALPHA : 0);
}

static void alpha_func(unsigned mode, uint32_t bits)
{
    static const GPU_TESTFUNC comparisons[] = {
        GPU_NEVER, GPU_LESS, GPU_EQUAL, GPU_LEQUAL,
        GPU_GREATER, GPU_NOTEQUAL, GPU_GEQUAL, GPU_ALWAYS
    };
    float threshold = unpack_float(bits);
    require(mode >= 0x200 && mode <= 0x207 && isfinite(threshold), "invalid alpha comparison");
    alpha_comparison = comparisons[mode - 0x200];
    alpha_threshold = (unsigned)(fminf(1.0f, fmaxf(0.0f, threshold)) * 255.0f + 0.5f);
}

static uint32_t guest_round(uint32_t argument)
{
    float rounded = roundf(unpack_float(argument));
    uint32_t bits;
    memcpy(&bits, &rounded, sizeof bits);
    return bits;
}

static uint32_t color_byte(uint32_t bits)
{
    float value = unpack_float(bits);
    return (uint32_t)(fminf(1.0f, fmaxf(0.0f, value)) * 255.0f + 0.5f);
}

static void set_clear_color(uint32_t r, uint32_t g, uint32_t b, uint32_t a)
{
    clear_color = color_byte(r) << 24 | color_byte(g) << 16 | color_byte(b) << 8 | color_byte(a);
}

static void set_clear_depth(uint32_t bits)
{
    require(bits == 0x3f800000, "unexpected guest clear depth");
    clear_depth = 0;
}

static void guest_clear(unsigned mask)
{
    require(storage_complete && (fb == 1 || (fb == 2 && offscreen_target)) &&
            mask && !(mask & ~(CLEAR_COLOR | CLEAR_DEPTH)), "unsupported guest clear request");
    if (fb == 2) {
        if (!direct_race_frame)
            probe_log("RACE drawing offscreen scene directly for feasibility baseline\n");
        direct_race_frame = true;
        direct_race_baseline = true;
    } else if (direct_race_frame) {
        /* Keep the directly rendered scene when the guest clears for its composite. */
        return;
    }
    unsigned bits = ((mask & CLEAR_COLOR) ? C3D_CLEAR_COLOR : 0) |
                    ((mask & CLEAR_DEPTH) ? C3D_CLEAR_DEPTH : 0);
    require(mask == (CLEAR_COLOR | CLEAR_DEPTH) || !draw_count,
            "partial clear with pending geometry");
    clear_mask = bits;
    initial_clear_color = clear_color;
    draw_count = vertex_count = 0;
    minimap_draws = false;
    staged_sidebar = false;
    tuning_background_count = 0;
    staged_scene = false;
    quad_queued = false;
    pending_clear = true;
    probe_log("GUEST glClear on framebuffer %u mask=%x\n", fb, mask);
}

static void texture_unpack_alignment(unsigned pname, int value)
{
    require(pname == 0xcf5 && value == 1, "unsupported unpack setting");
}

static void gen_textures(int count, unsigned *out)
{
    require(count == 1 && out, "unexpected texture allocation");
    for (unsigned i = 1; i < sizeof texture_live / sizeof texture_live[0]; ++i) {
        if (!texture_live[i]) {
            texture_live[i] = true;
            if (i > texture_name)
                texture_name = i;
            *out = i;
            return;
        }
    }
    probe_stop("texture name table full");
}

static void bind_texture(unsigned type, unsigned name)
{
    if (type != 0xde1 || name > MAX_TEXTURE_NAMES)
        probe_log("GLES bind target=%x name=%u\n", type, name);
    require(type == 0xde1 && name <= MAX_TEXTURE_NAMES, "invalid texture binding");
    if (name)
        texture_live[name] = true;
    if (name > texture_name)
        texture_name = name;
    texture_binding = name;
}

static void delete_textures(int count, const unsigned *names)
{
    require(count == 1 && names, "unsupported texture deletion count");
    unsigned name = *names;
    probe_log("TEXTURE delete id=%u\n", name);
    require(name > 1 && name <= texture_name && texture_live[name],
            "unsupported texture deletion name");
    C3D_Tex *tex = &textures[name];
    for (unsigned i = 0; i < draw_count; ++i)
        require(draws[i].texture != tex && draws[i].reflection != tex && draws[i].texture != &ui_atlases[name].tex && draws[i].reflection != &ui_atlases[name].tex, "texture deletion with a queued draw");
    if (tex->data) {
        C3D_FrameSync();
        C3D_TexDelete(tex);
        memset(tex, 0, sizeof *tex);
    }
    for (unsigned unit = 0; unit < 2; ++unit)
        if (units[unit].binding == name)
            units[unit].binding = 0;
    release_ui(name);
    small_menu_font[name] = false;
    ui_font[name] = false;
    race_interface[name] = false;
    menu_button_texture[name] = false;
    menu_promo_font[name] = false;
    texture_live[name] = false;
    generate_mips[name] = false;
}

static unsigned morton8(unsigned x, unsigned y)
{
    unsigned index = 0;
    for (unsigned bit = 0; bit < 3; ++bit) {
        index |= ((x >> bit) & 1u) << (2 * bit);
        index |= ((y >> bit) & 1u) << (2 * bit + 1);
    }
    return index;
}

static const uint8_t morton_lookup[8][8] = {
    { 0,  1,  4,  5, 16, 17, 20, 21},
    { 2,  3,  6,  7, 18, 19, 22, 23},
    { 8,  9, 12, 13, 24, 25, 28, 29},
    {10, 11, 14, 15, 26, 27, 30, 31},
    {32, 33, 36, 37, 48, 49, 52, 53},
    {34, 35, 38, 39, 50, 51, 54, 55},
    {40, 41, 44, 45, 56, 57, 60, 61},
    {42, 43, 46, 47, 58, 59, 62, 63},
};

static bool reference_tiling;

void render_set_reference_tiling(bool enable)
{
    reference_tiling = enable;
}

static inline __attribute__((always_inline))
void tile_texture(void *output, const uint8_t *rgba, unsigned width,
                  unsigned gpu_width, unsigned gpu_height, unsigned x_shift, unsigned y_shift,
                  unsigned channels, bool luminance, bool rgb565, bool rgba5551,
                  bool mipmaps, bool font, bool reference)
{
    uint32_t *tiled = output;
    for (unsigned y = 0; y < gpu_height; ++y) {
        for (unsigned x = 0; x < gpu_width; ++x) {
            unsigned index = ((y / 8) * (gpu_width / 8) + x / 8) * 64 + (reference ? morton8(x, y) : morton_lookup[y & 7][x & 7]);
            unsigned source_index = (y >> y_shift) * width + (x >> x_shift);
            if (luminance) {
                uint8_t l = rgba[source_index];
                if (mipmaps)
                    tiled[index] = (uint32_t)l * 0x01010100u | 255;
                else
                    ((uint8_t *)output)[index] = l;
                continue;
            }
            if (rgb565 || rgba5551) {
                uint16_t pixel;
                memcpy(&pixel, rgba + 2 * source_index, sizeof pixel);
                if (mipmaps) {
                    unsigned r = pixel >> 11;
                    unsigned g = rgba5551 ? (pixel >> 6) & 31 : (pixel >> 5) & 63;
                    unsigned b = rgba5551 ? (pixel >> 1) & 31 : pixel & 31;
                    unsigned g8 = rgba5551 ? ((g << 3) | (g >> 2)) : ((g << 2) | (g >> 4));
                    unsigned alpha = rgba5551 && !(pixel & 1) ? 0 : 255;
                    tiled[index] = (uint32_t)((r << 3) | (r >> 2)) << 24 |
                                   (uint32_t)g8 << 16 |
                                   (uint32_t)((b << 3) | (b >> 2)) << 8 | alpha;
                } else {
                    ((uint16_t *)output)[index] = pixel;
                }
                continue;
            }
            const uint8_t *pixel = rgba + channels * source_index;
            unsigned alpha = channels == 4 ? pixel[3] : 255;
            if (font && channels == 4 && alpha > 0 && alpha < 255)
                alpha += (alpha * (255 - alpha) + 127) / 255;
            tiled[index] = ((uint32_t)pixel[0] << 24) | ((uint32_t)pixel[1] << 16) |
                           ((uint32_t)pixel[2] << 8) | alpha;
        }
    }
}

static void upload_texture(unsigned kind, int level, unsigned internal, unsigned width,
                           const uintptr_t *stack)
{
    uint64_t upload_start = svcGetSystemTick();
    unsigned height = stack[0];
    probe_log("ASSET guest texture request id=%u %ux%u internal=%x format=%lx type=%lx\n", texture_binding, width, height, internal, (unsigned long)stack[2], (unsigned long)stack[3]);
    const uint8_t *rgba = (const uint8_t *)stack[4];
    if (fb == 2) {
        require(!offscreen_texture_ready && storage_complete && texture_binding == 1 && kind == 0xde1 &&
                level == 0 && width == 512 && height == 512 && internal == 0x1907 &&
                !stack[1] && stack[2] == 0x1907 && stack[3] == 0x1401 && !rgba,
                "unsupported offscreen texture allocation");
        require(C3D_TexInitVRAM(&offscreen_texture, width, height, GPU_RGB8),
                "PICA offscreen texture allocation failed");
        offscreen_texture_ready = true;
        profile_work(PROFILE_TEXTURE, svcGetSystemTick() - upload_start, offscreen_texture.size);
        return;
    }
    bool luminance = internal == 0x1909;
    bool rgb565 = internal == 0x1907 && stack[3] == 0x8363;
    bool rgba5551 = internal == 0x1908 && stack[3] == 0x8034;
    require(storage_complete && texture_binding > 1 && texture_binding <= texture_name &&
            kind == 0xde1 && level == 0 && width >= 1 && width <= 1024 &&
            !(width & (width - 1)) && height >= 1 && height <= 1024 &&
            !(height & (height - 1)) && (internal == 0x1908 || internal == 0x1907 || luminance) &&
            !stack[1] && stack[2] == internal && (stack[3] == 0x1401 || rgb565 || rgba5551) && rgba,
            "unsupported texture upload");
    sky_texture[texture_binding] = pending_sky;
    if (pending_sky) probe_log("STEREO panorama texture=%u\n", texture_binding);
    pending_sky = false;
    uint8_t *replacement = NULL;
    bool font = !strncasecmp(ui_name, "font_", 5) || !strcasecmp(ui_name, "moneyfontsmall.rle");
    ui_font[texture_binding] = font;
    if (legacy_ui && ui_name[0] && internal == 0x1908 && stack[3] == 0x1401) {
        char path[180];
        static int export_enabled = -1;
        if (export_enabled < 0) {
            struct stat info;
            export_enabled = stat("sdmc:/3ds/Asphalt4/ui-source", &info) == 0 && S_ISDIR(info.st_mode);
        }
        if (export_enabled) {
            snprintf(path, sizeof path, "sdmc:/3ds/Asphalt4/ui-source/%s.rgba", ui_name);
            struct stat info;
            if (stat(path, &info) != 0) {
                FILE *out = fopen(path, "wb");
                if (out) {
                    uint32_t dims[2] = {width, height};
                    size_t bytes = (size_t)width * height * 4;
                    bool ok = fwrite(dims, sizeof dims, 1, out) == 1 && fwrite(rgba, 1, bytes, out) == bytes;
                    if (fclose(out) != 0 || !ok) remove(path);
                }
            }
        }
        snprintf(path, sizeof path, "sdmc:/3ds/Asphalt4/ui/%s.rgba", ui_name);
        FILE *in = fopen(path, "rb");
        if (in) {
            uint32_t dims[2];
            size_t bytes = (size_t)width * height * 4;
            if (fread(dims, sizeof dims, 1, in) == 1 && dims[0] == width && dims[1] == height)
                replacement = malloc(bytes);
            if (replacement && fread(replacement, 1, bytes, in) == bytes && fgetc(in) == EOF) {
                rgba = replacement;
                font = false;
                probe_log("UI custom %s\n", ui_name);
            } else {
                free(replacement);
                replacement = NULL;
                probe_log("UI invalid override %s\n", ui_name);
            }
            fclose(in);
        }
        if (font) probe_log("UI coverage %s %ux%u\n", ui_name, width, height);
    }
    race_interface[texture_binding] = !strcasecmp(ui_name, "interface.bsp");
    menu_button_texture[texture_binding] = !strcasecmp(ui_name, "menu_buttons.bsp");
    menu_promo_font[texture_binding] = !strcasecmp(ui_name, "font_normal_white.bsp");
    small_menu_font[texture_binding] =
        !strcasecmp(ui_name, "font_small_white.bsp") ||
        !strcasecmp(ui_name, "font_small_grey.bsp");
    if (ui_name[0] && !replacement && !generate_mips[texture_binding] &&
        load_ui(texture_binding,ui_name,width,height)) {
        ui_name[0]=0;
        profile_work(PROFILE_TEXTURE, svcGetSystemTick() - upload_start, 0);
        return;
    }
    ui_name[0] = 0;
    unsigned channels = internal == 0x1908 ? 4 : 3;
    uint64_t start = svcGetSystemTick();
    C3D_Tex *tex = &textures[texture_binding];
    unsigned gpu_width = width < 8 ? 8 : width;
    unsigned gpu_height = height < 8 ? 8 : height;
    unsigned x_shift = __builtin_ctz(gpu_width) - __builtin_ctz(width);
    unsigned y_shift = __builtin_ctz(gpu_height) - __builtin_ctz(height);
    bool mipmaps = generate_mips[texture_binding];
    GPU_TEXCOLOR format = mipmaps ? GPU_RGBA8 : luminance ? GPU_L8 : rgb565 ? GPU_RGB565 : rgba5551 ? GPU_RGBA5551 : GPU_RGBA8;
    require(!tex->data, "texture already allocated");
    require(mipmaps ? C3D_TexInitMipmap(tex, gpu_width, gpu_height, format) :
                     C3D_TexInit(tex, gpu_width, gpu_height, format), "PICA texture allocation failed");
    uint64_t phase = svcGetSystemTick();
    if (reference_tiling)
        tile_texture(tex->data, rgba, width, gpu_width, gpu_height, x_shift, y_shift,
                     channels, luminance, rgb565, rgba5551, mipmaps, font, true);
    else
        tile_texture(tex->data, rgba, width, gpu_width, gpu_height, x_shift, y_shift,
                     channels, luminance, rgb565, rgba5551, mipmaps, font, false);
    profile_work(PROFILE_TEXTURE_TILE, svcGetSystemTick() - phase, tex->size);
    free(replacement);
    if (mipmaps) {
        phase = svcGetSystemTick();
        C3D_TexGenerateMipmap(tex, GPU_TEXFACE_2D);
        profile_work(PROFILE_TEXTURE_MIPS, svcGetSystemTick() - phase,
                     C3D_TexCalcTotalSize(tex->size, tex->maxLevel) - tex->size);
    }
    phase = svcGetSystemTick();
    C3D_TexFlush(tex);
    profile_work(PROFILE_TEXTURE_FLUSH, svcGetSystemTick() - phase,
                 C3D_TexCalcTotalSize(tex->size, tex->maxLevel));
    C3D_TexSetFilter(tex, GPU_NEAREST, GPU_NEAREST);
    C3D_TexSetWrap(tex, GPU_CLAMP_TO_EDGE, GPU_CLAMP_TO_EDGE);
    profile_work(PROFILE_TEXTURE, svcGetSystemTick() - upload_start,
                 C3D_TexCalcTotalSize(tex->size, tex->maxLevel));
    probe_log("ASSET guest texture %u tiled and uploaded %ux%u, %u GPU bytes in %.3f ms\n",
              texture_binding, width, height, C3D_TexCalcTotalSize(tex->size, tex->maxLevel),
              (svcGetSystemTick() - start) / (double)CPU_TICKS_PER_MSEC);
}

extern uint32_t decode_pvrtc(const void *data, unsigned two_bit, unsigned width,
                             unsigned height, uint8_t *rgba);

static void compressed_texture(unsigned kind, int level, unsigned format, unsigned width,
                               const uintptr_t *stack)
{
    unsigned height = stack[0], bytes = stack[2];
    const void *data = (const void *)stack[3];
    bool two_bit = format == 0x8c01 || format == 0x8c03;
    bool alpha = format == 0x8c02 || format == 0x8c03;
    unsigned min_width = two_bit ? 16 : 8;
    unsigned padded_width = width < min_width ? min_width : width;
    probe_log("GLES compressed texture target=%x level=%d format=%x size=%ux%u bytes=%u\n",
              kind, level, format, width, height, bytes);
    require(kind == 0xde1 && level == 0 && format >= 0x8c00 && format <= 0x8c03 &&
            width >= 8 && width <= 1024 && !(width & (width - 1)) &&
            height >= 8 && height <= 1024 && !(height & (height - 1)) &&
            !stack[1] && data && bytes == padded_width * height / (two_bit ? 4 : 2),
            "unsupported PVRTC texture");
    uint8_t *rgba = malloc(width * height * 4);
    require(rgba != NULL, "PVRTC buffer allocation failed");
    uint64_t start = svcGetSystemTick();
    unsigned decoded = decode_pvrtc(data, two_bit, width, height, rgba);
    if (decoded != bytes) {
        free(rgba);
        probe_stop("PVRTC decoder consumed unexpected byte count");
    }
    if (!alpha)
        for (unsigned i = 0; i < width * height; ++i)
            rgba[4 * i + 3] = 255;
    profile_work(PROFILE_PVRTC, svcGetSystemTick() - start, bytes);
    probe_log("PVRTC decoded %.3f ms\n",
              (svcGetSystemTick() - start) / (double)CPU_TICKS_PER_MSEC);
    const uintptr_t args[] = {height, 0, 0x1908, 0x1401, (uintptr_t)rgba};
    upload_texture(kind, level, 0x1908, width, args);
    free(rgba);
}

static void select_texture_unit(unsigned unit)
{
    require(unit == 0x84c0 || unit == 0x84c1, "unsupported active texture unit");
    active_unit = unit - 0x84c0;
}

static void select_client_texture_unit(unsigned unit)
{
    require(unit == 0x84c0 || unit == 0x84c1, "unsupported client texture unit");
    client_unit = unit - 0x84c0;
}

static void texture_parameter(unsigned target_kind, unsigned pname, unsigned value)
{
    probe_log("TEXTURE parameter %x -> %x\n", pname, value);
    require(target_kind == 0xde1 && texture_binding, "bad texture parameter target");
    if (pname == 0x8191) {
        require(value <= 1 && texture_binding > 1, "invalid automatic mipmap setting");
        generate_mips[texture_binding] = value;
        return;
    }
    C3D_Tex *tex = texture_binding == 1 && offscreen_texture_ready ? &offscreen_texture : &textures[texture_binding];
    require(tex->data != NULL, "texture parameter before allocation");
    if ((pname == 0x2800 || pname == 0x2801) && (value == 0x2600 || value == 0x2601)) {
        unsigned mask = pname == 0x2800 ? GPU_TEXTURE_MAG_FILTER(GPU_LINEAR) :
                                         GPU_TEXTURE_MIN_FILTER(GPU_LINEAR);
        tex->param = (tex->param & ~mask) | (value == 0x2601 ? mask : 0);
    } else if (pname == 0x2801 && value >= 0x2700 && value <= 0x2703) {
        require(tex->maxLevel, "mipmap filter requested for texture without mipmaps");
        unsigned min_mask = GPU_TEXTURE_MIN_FILTER(GPU_LINEAR);
        tex->param = (tex->param & ~min_mask) | ((value & 1) ? min_mask : 0);
        C3D_TexSetFilterMipmap(tex, value >= 0x2702 ? GPU_LINEAR : GPU_NEAREST);
    } else if ((pname == 0x2802 || pname == 0x2803) && (value == 0x2901 || value == 0x812f)) {
        unsigned wrap = value == 0x2901 ? GPU_REPEAT : GPU_CLAMP_TO_EDGE;
        unsigned mask = pname == 0x2802 ? GPU_TEXTURE_WRAP_S(3) : GPU_TEXTURE_WRAP_T(3);
        unsigned param = pname == 0x2802 ? GPU_TEXTURE_WRAP_S(wrap) : GPU_TEXTURE_WRAP_T(wrap);
        tex->param = (tex->param & ~mask) | param;
    } else {
        probe_stop("unsupported texture parameter");
    }
}

static void attach_texture(unsigned target_kind, unsigned attachment, unsigned kind,
                           unsigned name, const uintptr_t *stack)
{
    require(fb == 2 && target_kind == FRAMEBUFFER && attachment == COLOR0 && kind == 0xde1 &&
            name == 1 && offscreen_texture_ready && stack[0] == 0, "invalid offscreen color attachment");
    offscreen_color_attached = true;
}

static void get_attachment(unsigned target_kind, unsigned attachment, unsigned pname, int *out)
{
    require(fb == 2 && target_kind == FRAMEBUFFER && pname == 0x8cd1 && out &&
            ((attachment == COLOR0 && offscreen_color_attached) ||
             (attachment == DEPTH && offscreen_depth_attached)), "unsupported attachment query");
    *out = attachment == COLOR0 ? 0x1702 : RENDERBUFFER;
}

static void material_vector(unsigned face, unsigned parameter, const float *values)
{
    require(face == 0x408 && values && (parameter == 0x1200 || parameter == 0x1201),
            "unsupported garage material");
    memcpy(parameter == 0x1200 ? material_ambient : material_diffuse, values, 4 * sizeof(float));
}

static void light_vector(unsigned light, unsigned parameter, const float *values)
{
    require(light == 0x4000 && values, "unsupported garage light");
    switch (parameter) {
    case 0x1200: memcpy(light0.ambient, values, sizeof light0.ambient); break;
    case 0x1201: memcpy(light0.diffuse, values, sizeof light0.diffuse); break;
    case 0x1202: memcpy(light0.specular, values, sizeof light0.specular); break;
    case 0x1203: memcpy(light0.position, values, sizeof light0.position); break;
    case 0x1204: memcpy(light0.spot, values, sizeof light0.spot); break;
    default: probe_stop("unsupported garage light vector");
    }
}

static void light_scalar(unsigned light, unsigned parameter, uint32_t bits)
{
    require(light == 0x4000, "unsupported garage light");
    float value = unpack_float(bits);
    if (parameter == 0x1205)
        light0.exponent = value;
    else if (parameter == 0x1206)
        light0.cutoff = value == 180.0f ? -1.0f : cosf(value * 0.01745329252f);
    else
        probe_stop("unsupported garage light scalar");
}

static void normalize_vector(float v[3])
{
    float length = sqrtf(v[0]*v[0] + v[1]*v[1] + v[2]*v[2]);
    if (length > 0)
        for (unsigned i = 0; i < 3; ++i)
            v[i] /= length;
}

static void shade_garage_vertex(Vertex *vertex, unsigned index, float x, float y, float z)
{
    const float *source = normal_enabled ? guest_normals + index * 3 : (float[3]){0, 0, 1};
    float normal[3], light[3];
    for (unsigned i = 0; i < 3; ++i) {
        normal[i] = model_matrix[i]*source[0] + model_matrix[4+i]*source[1] + model_matrix[8+i]*source[2];
        float position = model_matrix[i]*x + model_matrix[4+i]*y + model_matrix[8+i]*z + model_matrix[12+i];
        light[i] = light0.position[i] - position * light0.position[3];
    }
    normalize_vector(normal);
    normalize_vector(light);
    float contribution = light0_enabled ?
        fmaxf(0, normal[0]*light[0] + normal[1]*light[1] + normal[2]*light[2]) : 0;
    if (light0_enabled && light0.cutoff >= 0) {
        float spot = -(light[0]*light0.spot[0] + light[1]*light0.spot[1] + light[2]*light0.spot[2]);
        contribution *= spot >= light0.cutoff ? powf(fminf(1, spot), light0.exponent) : 0;
    }
    float color[3];
    for (unsigned i = 0; i < 3; ++i)
        color[i] = fminf(1, .2f * material_ambient[i] +
                        (light0_enabled ? light0.ambient[i]*material_ambient[i] : 0) +
                        contribution * light0.diffuse[i]*material_diffuse[i]);
    vertex->r = color[0];
    vertex->g = color[1];
    vertex->b = color[2];
    vertex->a = material_diffuse[3];
}

static void normal_pointer(unsigned type, unsigned stride, const float *ptr)
{
    require(type == 0x1406 && !stride && ptr, "unsupported normal pointer");
    guest_normals = ptr;
}

static void client_enable(unsigned array)
{
    if (array == 0x8074)
        vertex_enabled = true;
    else if (array == 0x8078)
        uv_enabled = true;
    else if (array == 0x8076)
        color_enabled = true;
    else if (array == 0x8075)
        normal_enabled = true;
    else {
        probe_log("GLES enable client array=%x\n", array);
        probe_stop("unsupported enabled client array");
    }
}

static void client_disable(unsigned array)
{
    if (array == 0x8074)
        vertex_enabled = false;
    else if (array == 0x8078)
        uv_enabled = false;
    else if (array == 0x8076)
        color_enabled = false;
    else if (array == 0x8075)
        normal_enabled = false;
    else {
        probe_log("GLES disable client array=%x\n", array);
        probe_stop("unsupported disabled client array");
    }
}

static void vertex_pointer(unsigned count, unsigned type, unsigned stride, const void *ptr)
{
    unsigned component_size = type == 0x1406 ? sizeof(float) : sizeof(int16_t);
    unsigned packed = count * component_size;
    if (count != 2 || type != 0x1402 || stride)
        probe_log("GLES vertex pointer count=%u type=%x stride=%u\n", count, type, stride);
    require((count == 2 || count == 3) && (type == 0x1402 || type == 0x1406) &&
            (!stride || stride >= packed) && ptr, "unsupported vertex pointer");
    guest_positions = ptr;
    position_stride = stride ? stride : packed;
    position_type = type;
    position_count = count;
}

static float vertex_coordinate(const uint8_t *point, unsigned component)
{
    if (position_type == 0x1406) {
        float result;
        memcpy(&result, point + component * sizeof result, sizeof result);
        return result;
    }
    int16_t result;
    memcpy(&result, point + component * sizeof result, sizeof result);
    return result;
}

static void uv_pointer(unsigned count, unsigned type, unsigned stride, const float *ptr)
{
    require(count == 2 && type == 0x1406 && !stride && ptr, "unsupported UV pointer");
    guest_uv = ptr;
}

static void color_pointer(unsigned count, unsigned type, unsigned stride, const uint8_t *ptr)
{
    require(count == 4 && type == 0x1401 && (!stride || stride >= 4) && ptr,
            "unsupported color pointer");
    guest_colors = ptr;
    color_stride = stride ? stride : 4;
}

static void set_tex_env_color(unsigned target_env, unsigned pname, const uint32_t *rgba)
{
    require(target_env == 0x2300 && pname == 0x2201 && rgba,
            "unsupported texture environment color");
    units[active_unit].constant = color_byte(rgba[0]) | color_byte(rgba[1]) << 8 |
                        color_byte(rgba[2]) << 16 | color_byte(rgba[3]) << 24;
}

static void tex_env(unsigned target_env, unsigned pname, unsigned value)
{
    require(target_env == 0x2300, "unsupported texture environment target");
    if (pname == 0x2200 && (value == 0x1e01 || value == 0x2100)) {
        units[active_unit].modulate = value == 0x2100;
        units[active_unit].combine = 0;
        return;
    }
    if (!((pname == 0x2200 && value == 0x8570) ||
          (pname == 0x8571 && (value == 0x104 || value == 0x2100)) ||
          (pname == 0x8580 && value == 0x1702) ||
          (pname == 0x8581 && (value == 0x8578 || value == 0x8576)) ||
          ((pname == 0x8590 || pname == 0x8591) && value == 0x300))) {
        probe_log("GLES texture combine unit=%u pname=%x value=%x\n", active_unit, pname, value);
        probe_stop("unsupported texture combine");
    }
    if (pname == 0x8571)
        units[active_unit].combine = value;
}

static void disable(unsigned mode)
{
    if (mode == 0xde1)
        texture_enabled = false;
    else if (mode == 0xbe2)
        blend_enabled = false;
    else if (mode == 0xb44)
        cull_enabled = false;
    else if (mode == 0xb71)
        depth_enabled = false;
    else if (mode == 0x8037)
        polygon_offset_enabled = false;
    else if (mode == 0xbc0)
        alpha_test_enabled = false;
    else if (mode == 0xc11)
        scissor_enabled = false;
    else if (mode == 0xb50)
        lighting_enabled = false;
    else if (mode == 0x4000)
        light0_enabled = false;
    else {
        probe_log("UNRESOLVED glDisable mode=0x%x\n", mode);
        probe_stop("unsupported glDisable");
    }
}

static GPU_BLENDFACTOR blend_factor(unsigned factor)
{
    switch (factor) {
    case 0: return GPU_ZERO;
    case 1: return GPU_ONE;
    case 0x300: return GPU_SRC_COLOR;
    case 0x301: return GPU_ONE_MINUS_SRC_COLOR;
    case 0x302: return GPU_SRC_ALPHA;
    case 0x303: return GPU_ONE_MINUS_SRC_ALPHA;
    case 0x304: return GPU_DST_ALPHA;
    case 0x305: return GPU_ONE_MINUS_DST_ALPHA;
    case 0x306: return GPU_DST_COLOR;
    case 0x307: return GPU_ONE_MINUS_DST_COLOR;
    default: probe_stop("unsupported sprite blend factor");
    }
}

static void blend(unsigned src, unsigned dst)
{
    blend_src = blend_factor(src);
    blend_dst = blend_factor(dst);
}

static void set_matrix_mode(unsigned mode)
{
    if (mode < 0x1700 || mode > 0x1702)
        probe_log("GLES matrix mode=%x\n", mode);
    require(mode >= 0x1700 && mode <= 0x1702, "unsupported matrix mode");
    matrix_mode = mode;
}

static unsigned *matrix_depth(void)
{
    require(matrix_mode >= 0x1700 && matrix_mode <= 0x1702, "matrix mode unset");
    return matrix_mode == 0x1700 ? &model_depth :
           matrix_mode == 0x1701 ? &projection_depth : &texture_depth[active_unit];
}

static void push_matrix(void)
{
    unsigned *depth_ptr = matrix_depth();
    require(*depth_ptr < (matrix_mode == 0x1700 ? 8u : 1u), "matrix stack overflow");
    ++*depth_ptr;
    if (matrix_mode == 0x1701)
        saved_projection_rotation = projection_rotation;
    if (matrix_mode == 0x1701)
        saved_perspective_active = perspective_active;
    else if (matrix_mode == 0x1702)
        memcpy(saved_texture_matrix[active_unit], texture_matrix[active_unit], sizeof model_matrix);
    else
        memcpy(saved_model_matrix[model_depth - 1], model_matrix, sizeof model_matrix);
}

static void pop_matrix(void)
{
    unsigned *depth_ptr = matrix_depth();
    require(*depth_ptr > 0, "matrix stack underflow");
    --*depth_ptr;
    if (matrix_mode == 0x1701)
        projection_rotation = saved_projection_rotation;
    if (matrix_mode == 0x1701)
        perspective_active = saved_perspective_active;
    else if (matrix_mode == 0x1702)
        memcpy(texture_matrix[active_unit], saved_texture_matrix[active_unit], sizeof model_matrix);
    else
        memcpy(model_matrix, saved_model_matrix[model_depth], sizeof model_matrix);
}

static void identity(void)
{
    (void)matrix_depth();
    if (matrix_mode == 0x1701) {
        projection_rotation = 0;
        perspective_active = false;
    } else {
        const float unit[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        memcpy(matrix_mode == 0x1702 ? texture_matrix[active_unit] : model_matrix, unit, sizeof unit);
    }
}

static void load_matrix(const float *matrix)
{
    require((matrix_mode == 0x1700 || matrix_mode == 0x1702) && matrix, "unsupported GLES matrix load");
    memcpy(matrix_mode == 0x1702 ? texture_matrix[active_unit] : model_matrix, matrix, sizeof model_matrix);
}

static void multiply_matrix(const float *matrix)
{
    require((matrix_mode == 0x1700 || matrix_mode == 0x1702) && matrix, "unsupported GLES matrix multiplication");
    float *current = matrix_mode == 0x1702 ? texture_matrix[active_unit] : model_matrix;
    float product[16];
    for (unsigned col = 0; col < 4; ++col) {
        for (unsigned row = 0; row < 4; ++row) {
            product[col * 4 + row] =
                current[row] * matrix[col * 4] +
                current[4 + row] * matrix[col * 4 + 1] +
                current[8 + row] * matrix[col * 4 + 2] +
                current[12 + row] * matrix[col * 4 + 3];
        }
    }
    memcpy(current, product, sizeof product);
}

static void translate_matrix(uint32_t x, uint32_t y, uint32_t z)
{
    const float matrix[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0,
                              unpack_float(x), unpack_float(y), unpack_float(z), 1};
    multiply_matrix(matrix);
}

static void scale_matrix(uint32_t x, uint32_t y, uint32_t z)
{
    const float matrix[16] = {unpack_float(x), 0, 0, 0, 0, unpack_float(y), 0, 0,
                              0, 0, unpack_float(z), 0, 0, 0, 0, 1};
    multiply_matrix(matrix);
}

static void guest_rotate(uint32_t angle, uint32_t x, uint32_t y, uint32_t z)
{
    float deg = unpack_float(angle);
    if (matrix_mode == 0x1702 && !x && !y &&
        (z == 0x3f800000 || z == 0xbf800000) && isfinite(deg)) {
        float radians = deg * unpack_float(z) * 0.017453292519943295f;
        float c = cosf(radians), s = sinf(radians);
        const float matrix[16] = {c, s, 0, 0, -s, c, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        multiply_matrix(matrix);
        return;
    }
    if (matrix_mode != 0x1701 || x || y || z != 0x3f800000 || (deg != 90.0f && deg != 270.0f))
        probe_log("GLES rotation mode=%x depth=%u degrees=%.2f axis=(%.2f,%.2f,%.2f)\n",
                  matrix_mode, projection_depth, (double)deg, (double)unpack_float(x),
                  (double)unpack_float(y), (double)unpack_float(z));
    require(matrix_mode == 0x1701 && !x && !y &&
            z == 0x3f800000 && (deg == 90.0f || deg == 270.0f), "unsupported guest rotation");
    projection_rotation = (unsigned)deg;
}

static void guest_ortho(uint32_t left, uint32_t right, uint32_t bottom, uint32_t top,
                        const uintptr_t *stack)
{
    perspective_active = false;
    projection_width = unpack_float(right);
    projection_height = unpack_float(bottom);
    static unsigned previous_width, previous_rotation;
    if (previous_width != (unsigned)projection_width || previous_rotation != projection_rotation) {
        probe_log("GLES ortho %.0fx%.0f rotate=%u\n", (double)projection_width, (double)projection_height, projection_rotation);
        previous_width = (unsigned)projection_width;
        previous_rotation = projection_rotation;
    }
    require(matrix_mode == 0x1701 && projection_depth == 1 && left == 0 && top == 0 &&
            ((projection_width == 320 && projection_height == 480) ||
             (projection_width == 480 && projection_height == 320)) &&
            stack[0] == 0xbf800000 && stack[1] == 0x3f800000,
            "unexpected Darwin orthographic projection");
}

static void guest_frustum(uint32_t left, uint32_t right, uint32_t bottom, uint32_t top,
                          const uint32_t *stack)
{
    float l = unpack_float(left), r = unpack_float(right);
    float b = unpack_float(bottom), t = unpack_float(top);
    float n = unpack_float(stack[0]), f = unpack_float(stack[1]);
    require(matrix_mode == 0x1701 && isfinite(l) && isfinite(r) &&
            isfinite(b) && isfinite(t) && isfinite(n) && isfinite(f) &&
            l != r && b != t && n > 0 && f > n, "invalid guest perspective frustum");
    /* Preserve the guest's vertical FOV while widening its 480x320 view
       to the 400x240 top screen. The orthographic HUD has its own path. */
    const float horizontal_scale = (480.0f / 320.0f) / (400.0f / 240.0f);
    const float matrix[4][4] = {
        {horizontal_scale * 2*n/(r-l), 0, horizontal_scale * (r+l)/(r-l), 0},
        {0, 2*n/(t-b), (t+b)/(t-b), 0},
        {0, 0, -(f+n)/(f-n), -2*f*n/(f-n)},
        {0, 0, -1, 0}
    };
    memcpy(perspective, matrix, sizeof matrix);
    perspective_active = true;
    probe_log("GLES perspective l=%.3f r=%.3f b=%.3f t=%.3f near=%.3f far=%.3f horizontal_scale=%.3f\n",
              (double)l, (double)r, (double)b, (double)t, (double)n, (double)f, (double)horizontal_scale);
}

/* Remove the icon and glyph quads, preserving the full-width sidebar panel.
   Check each quad because the game can batch several controls together. */
static unsigned filter_menu_controls(Vertex *vertices, unsigned count, unsigned texture, bool strip, bool race_hud_frame)
{
    bool icons = menu_button_texture[texture];
    bool caption = small_menu_font[texture];
    bool promo_text = menu_promo_font[texture];
    unsigned stride = strip ? 4 : 6;
    if ((strip && count != 4) || count % stride ||
        (!race_hud_frame && !icons && !caption && !promo_text))
        return count;

    unsigned kept = 0;
    for (unsigned i = 0; i < count; i += stride) {
        float left = 400, right = 0, top = 240, bottom = 0;
        for (unsigned j = i; j < i + stride; ++j) {
            float x = 200 * (1 - vertices[j].y);
            float y = 120 * (1 - vertices[j].x);
            left = fminf(left, x);
            right = fmaxf(right, x);
            top = fminf(top, y);
            bottom = fmaxf(bottom, y);
        }
        if (icons && left >= 347 && right <= 400 && right - left >= 18 &&
            top >= 0 && bottom <= 235 && bottom - top >= 8)
            staged_sidebar = true;
        unsigned hidden = 0;
        if (!strip && ((icons && left >= 350 && right <= 398 && top >= 197 && bottom <= 222) ||
            (caption && left >= 350 && right <= 399 && top >= 222 && bottom <= 235)))
            hidden = HIDE_MULTIPLAYER;
        else if (!strip && ((icons && left >= 9 && left <= 13 && right <= 50 && top >= 170 && top <= 177 && bottom <= 205) ||
                 (promo_text && (staged_hidden_controls & HIDE_PROMOTION) && left >= 41 && right <= 153 && top >= 181 && bottom <= 193)))
            hidden = HIDE_PROMOTION;

        float center_x = (left + right) / 2, center_y = (top + bottom) / 2;
        bool race_icon = race_hud_frame && right - left < 52 && bottom - top < 48 &&
            ((center_x >= 8 && center_x < 27 && center_y >= 5 && center_y < 24) ||
             (center_x >= 315 && center_x <= 334 && center_y >= 191 && center_y <= 208) ||
             (center_x >= 370 && center_x <= 394 && center_y >= 158 && center_y <= 181));
        if (hidden || race_icon)
            staged_hidden_controls |= hidden;
        else {
            if (kept != i)
                memmove(vertices + kept, vertices + i, stride * sizeof *vertices);
            kept += stride;
        }
    }
    return kept;
}

static unsigned complete_tuning_icons(Vertex *v, unsigned count, unsigned capacity)
{
    if (count % 6)
        return count;
    for (unsigned i = 0; i < count; i += 6) {
        float left = 400, right = 0, top = 240, bottom = 0, min_u = 1;
        for (unsigned j = i; j < i + 6; ++j) {
            float x = 200 * (1 - v[j].y), y = 120 * (1 - v[j].x);
            left = fminf(left, x);
            right = fmaxf(right, x);
            top = fminf(top, y);
            bottom = fmaxf(bottom, y);
            min_u = fminf(min_u, v[j].u);
        }
        float center = (top + bottom) * 0.5f;
        bool background = fabsf(left - 14 * (400.0f / 480)) < 0.5f &&
                          fabsf(min_u - 351.0f / 512) < 0.001f;
        if (background) {
            if (tuning_background_count < sizeof tuning_background_centers / sizeof(float))
                tuning_background_centers[tuning_background_count++] = center;
            continue;
        }
        /* Only replace gaps under complete category icons inside the scrolling
         * viewport. Edge-clipped icons keep the guest's clipped background. */
        if (left < 12 || left > 17 || right < 24 || right > 29 ||
            top <= 126.25f || bottom >= 206.0f || bottom - top < 8 || bottom - top > 15)
            continue;
        bool found = false;
        for (unsigned j = 0; j < tuning_background_count; ++j)
            found |= fabsf(tuning_background_centers[j] - center) <= 2.0f;
        if (found || capacity - count < 6)
            continue;

        Vertex a = v[i], b = v[i], c = v[i], d = v[i];
        const float half_height = 21 * 0.75f * 0.5f;
        float y0 = fmaxf(126.0f, center - half_height);
        float y1 = fminf(206.25f, center + half_height);
        a.x = b.x = 1 - y0 / 120;
        c.x = d.x = 1 - y1 / 120;
        a.y = c.y = 1 - 14.0f / 240;
        b.y = d.y = 1 - 36.0f / 240;
        a.u = c.u = 351.0f / 512;
        b.u = d.u = 373.0f / 512;
        a.v = b.v = 1 - (425 + (y0 - center + half_height) / 0.75f) / 512;
        c.v = d.v = 1 - (425 + (y1 - center + half_height) / 0.75f) / 512;
        memmove(v + i + 6, v + i, (count - i) * sizeof *v);
        v[i] = a; v[i + 1] = b; v[i + 2] = c;
        v[i + 3] = c; v[i + 4] = b; v[i + 5] = d;
        count += 6;
        i += 6;
    }
    return count;
}

bool render_hidden_menu_touch(unsigned x, unsigned y)
{
    return ((hidden_menu_controls & HIDE_MULTIPLAYER) && x >= 416 && y >= 256) ||
           ((hidden_menu_controls & HIDE_PROMOTION) && x <= 187 && y >= 226 && y <= 269);
}

/* Give the tiny text more LCD pixels within its existing button. Clip-space
   x/y are rotated for the top LCD, so use landscape coordinates for the bounds. */
static bool enlarge_menu_label(Vertex *vertices, unsigned count)
{
    float left = 400, top = 240, right = 0, bottom = 0;
    for (unsigned i = 0; i < count; ++i) {
        float x = 200 * (1 - vertices[i].y), y = 120 * (1 - vertices[i].x);
        left = fminf(left, x);
        right = fmaxf(right, x);
        top = fminf(top, y);
        bottom = fmaxf(bottom, y);
    }
    float center_x = (left + right) * 0.5f;
    float center_y = (top + bottom) * 0.5f;
    float available_width, available_height;
    if (left >= 348 && right <= 400) {
        unsigned row = (unsigned)center_y / 48;
        if (row >= 5 || top < 48 * row + 29 || bottom > 48 * row + 48)
            return false;
        available_width = 2 * fminf(center_x - 350, 399 - center_x);
        available_height = 2 * fminf(center_y - (48 * row + 29), 48 * row + 48 - center_y);
    } else if (left >= 1 && right <= 126 &&
               ((top >= 101 && bottom <= 122) || (top >= 180 && bottom <= 200))) {
        float cell_left = center_x < 64 ? 2 : 65;
        float cell_right = cell_left + 59;
        float cell_top = center_y < 150 ? 101 : 180;
        available_width = 2 * fminf(center_x - cell_left, cell_right - center_x);
        available_height = 2 * fminf(center_y - cell_top, cell_top + 20 - center_y);
    } else {
        return false;
    }
    float sx = fmaxf(1, fminf(1.20f, available_width / fmaxf(1, right - left)));
    float sy = fmaxf(1, fminf(1.42f, available_height / fmaxf(1, bottom - top)));
    float cx = 1 - center_y / 120, cy = 1 - center_x / 200;
    for (unsigned i = 0; i < count; ++i) {
        vertices[i].x = cx + (vertices[i].x - cx) * sy;
        vertices[i].y = cy + (vertices[i].y - cy) * sx;
    }
    return true;
}

static C3D_Tex *bound_draw_texture(unsigned unit)
{
    if (!units[unit].enabled)
        return NULL;
    if (units[unit].binding == 1 && offscreen_texture_ready) {
        require(fb != 2, "offscreen framebuffer feedback loop");
        return &offscreen_texture;
    }
    C3D_Tex *bound = &textures[units[unit].binding];
    if (bound->data)
        return bound;
    /* GLES samples opaque black from textures without a complete base level. */
    if (!incomplete_texture.data) {
        require(C3D_TexInit(&incomplete_texture, 8, 8, GPU_RGBA8),
                "incomplete texture allocation failed");
        uint32_t *pixels = incomplete_texture.data;
        for (unsigned i = 0; i < 64; ++i)
            pixels[i] = 0x000000ff;
        C3D_TexFlush(&incomplete_texture);
    }
    return &incomplete_texture;
}

/* The guest map is square before the HUD's unequal X/Y scaling. Use
 * one screen-pixel transform for its fill, route, markers, and border. */
static void align_minimap(Vertex *vertices, unsigned count, bool lines)
{
    const float left = 10.0f / 3, right = 235.0f / 6;
    const float top = 61.5f, bottom = 93.75f;
    bool fill_candidate = !lines && count == 6;
    if (!minimap_draws && !fill_candidate)
        return;

    float min_x = 400, max_x = 0, min_y = 240, max_y = 0;
    for (unsigned i = 0; i < count; ++i) {
        float x = 200 * (1 - vertices[i].y);
        float y = 120 * (1 - vertices[i].x);
        if (x < left - 1 || x > right + 1 || y < top - 1 || y > bottom + 1)
            return;
        if (fill_candidate) {
            min_x = fminf(min_x, x); max_x = fmaxf(max_x, x);
            min_y = fminf(min_y, y); max_y = fmaxf(max_y, y);
        }
    }
    if (fill_candidate && fabsf(min_x - left) < .05f &&
        fabsf(max_x - (left + 35)) < .05f &&
        fabsf(min_y - top) < .05f && fabsf(max_y - 93) < .05f)
        minimap_draws = true;
    if (!minimap_draws)
        return;

    for (unsigned i = 0; i < count; ++i) {
        Vertex *v = &vertices[i];
        float x = 3.5f + (200 * (1 - v->y) - left) * (32 / (right - left));
        float y = 61.5f + (120 * (1 - v->x) - top) * (32 / (bottom - top));
        v->y = 1 - x / 200;
        v->x = 1 - y / 120;
    }
    if (!lines)
        return;

    const float edges[2][2] = {{3.5f, 35.5f}, {61.5f, 93.5f}};
    for (unsigned i = 0; i < count; i += 2) {
        Vertex *a = &vertices[i], *b = &vertices[i + 1];
        float x[2] = {200 * (1 - a->y), 200 * (1 - b->y)};
        float y[2] = {120 * (1 - a->x), 120 * (1 - b->x)};
        for (unsigned edge = 0; edge < 2; ++edge) {
            if (fabsf(x[1] - x[0]) > 29 &&
                fabsf(y[0] - edges[1][edge]) < 1 && fabsf(y[1] - edges[1][edge]) < 1) {
                a->x = b->x = 1 - edges[1][edge] / 120;
                a->y = 1 - (x[0] < x[1] ? 3 : 36) / 200.0f;
                b->y = 1 - (x[0] < x[1] ? 36 : 3) / 200.0f;
            }
            if (fabsf(y[1] - y[0]) > 29 &&
                fabsf(x[0] - edges[0][edge]) < 1 && fabsf(x[1] - edges[0][edge]) < 1) {
                a->y = b->y = 1 - edges[0][edge] / 200;
                a->x = 1 - (y[0] < y[1] ? 61 : 94) / 120.0f;
                b->x = 1 - (y[0] < y[1] ? 94 : 61) / 120.0f;
            }
        }
    }
}

/* The race HUD uses a cropped part of the interface sheet for this
 * backing. Identify it in the original UV space before atlas remapping. */
static void shorten_nitro_backing(Vertex *vertices, unsigned count, unsigned stride)
{
    for (unsigned i = 0; i + stride <= count; i += stride) {
        float left = INFINITY, right = -INFINITY, top = INFINITY, bottom = -INFINITY;
        float u0 = INFINITY, u1 = -INFINITY, v0 = INFINITY, v1 = -INFINITY;
        for (unsigned j = i; j < i + stride; ++j) {
            const Vertex *v = &vertices[j];
            float x = 200 * (1 - v->y), y = 120 * (1 - v->x);
            left = fminf(left, x);
            right = fmaxf(right, x);
            top = fminf(top, y);
            bottom = fmaxf(bottom, y);
            float u = 512 * v->u, row = 512 * (1 - v->v);
            u0 = fminf(u0, u);
            u1 = fmaxf(u1, u);
            v0 = fminf(v0, row);
            v1 = fmaxf(v1, row);
        }
        if (fabsf(left) > 0.25f || fabsf(right - 126.66667f) > 0.25f ||
            fabsf(top - 225) > 0.25f || fabsf(bottom - 240) > 0.25f ||
            fabsf(u0 - 299) > 0.25f || fabsf(u1 - 451) > 0.25f ||
            fabsf(v0 - 453) > 0.25f || fabsf(v1 - 473) > 0.25f)
            continue;

        float anchor = 1 - left / 200;
        float scale = 1 - 8.0f / (right - left);
        for (unsigned j = i; j < i + stride; ++j)
            vertices[j].y = anchor + (vertices[j].y - anchor) * scale;
    }
}

/* Snap HUD rectangles in the final LCD grid. A small V bias avoids
 * interpolating an axis-aligned row exactly at a nearest-texel boundary. */
static bool align_ui_quads(Vertex *vertices, unsigned count, unsigned stride, unsigned texture,
                           const C3D_Tex *sampled, UiAlignmentPage page)
{
    bool city = page == UI_ALIGNMENT_CITY &&
                (menu_button_texture[texture] || small_menu_font[texture]);
    bool font = sampled && ui_font[texture];
    bool race = page == UI_ALIGNMENT_RACE && sampled && race_interface[texture];
    bool results = page == UI_ALIGNMENT_RESULTS;
    if ((!city && !font && !race && !results) || count % stride)
        return false;

    static bool reported_rpm;
    bool filter_arrows = false;
    const float tolerance = .01f;
    const float scale = page == UI_ALIGNMENT_TUNING ? 320.0f / 347 : 1;
    for (unsigned i = 0; i < count; i += stride) {
        float x[6], y[6];
        float left = 400, right = 0, top = 240, bottom = 0;
        for (unsigned j = 0; j < stride; ++j) {
            const Vertex *v = &vertices[i + j];
            x[j] = 200 * (1 - v->y);
            y[j] = 120 * (1 - v->x);
            left = fminf(left, x[j]); right = fmaxf(right, x[j]);
            top = fminf(top, y[j]); bottom = fmaxf(bottom, y[j]);
        }
        float width = right - left, height = bottom - top;
        bool city_events = city && left >= 0 && right <= 124 && top >= 48 && bottom <= 201;
        bool city_arrows = city && menu_button_texture[texture] && top >= 155 && bottom <= 209 &&
                           ((left >= 123 && right <= 180) || (left >= 291 && right <= 349));
        bool rpm = race && left >= 329 && right <= 401 && top >= 178 && bottom <= 241;
        bool banner = results && !font && width >= 24 && top >= 31 && bottom <= 69;
        filter_arrows |= city_arrows;
        if ((!font && !city_events && !city_arrows && !rpm && !banner) ||
            width < 2 || width > (banner ? 401 : rpm ? 72 : 62) || height < 2 || height > 60)
            continue;

        unsigned corners = 0, j = 0;
        for (; j < stride; ++j) {
            bool at_left = fabsf(x[j] - left) < tolerance;
            bool at_top = fabsf(y[j] - top) < tolerance;
            if ((!at_left && fabsf(x[j] - right) >= tolerance) ||
                (!at_top && fabsf(y[j] - bottom) >= tolerance))
                break;
            corners |= 1u << (2 * at_left + at_top);
        }
        if (j != stride || corners != 15)
            continue;

        float screen_x[2] = {roundf(left * scale) / scale, roundf(right * scale) / scale};
        float screen_y[2] = {roundf(top), roundf(bottom)};
        float v_bias = sampled ? (city_arrows || rpm || banner ? .125f : 1.0f / 64) /
                                 sampled->height : 0;
        for (unsigned k = 0; k < stride; ++k) {
            Vertex *v = &vertices[i + k];
            v->y = 1 - screen_x[x[k] > (left + right) * .5f] / 200;
            v->x = 1 - screen_y[y[k] > (top + bottom) * .5f] / 120;
            v->v += v_bias;
        }
        if (rpm && !reported_rpm) {
            probe_log("HUD RPM alignment active\n");
            reported_rpm = true;
        }
    }
    return filter_arrows;
}

/* The Tuning view crops the top-screen coordinates into a 320px target. */
static void align_tuning_rectangles(Vertex *vertices, unsigned count, unsigned mode)
{
    const float scale = 320.0f / 347;
    unsigned step = mode == 1 ? 2 : 6;
    if (count % step)
        return;
    for (unsigned i = 0; i < count; i += step) {
        float left = 400, right = 0, top = 240, bottom = 0;
        for (unsigned j = i; j < i + step; ++j) {
            float x = 200 * (1 - vertices[j].y), y = 120 * (1 - vertices[j].x);
            left = fminf(left, x); right = fmaxf(right, x);
            top = fminf(top, y); bottom = fmaxf(bottom, y);
        }
        float width = right - left, height = bottom - top;
        bool swatch = left >= 267 && right <= 321 && top >= 126 && bottom <= 210;
        bool row = left >= 3 && right <= 345 && top >= 124 && bottom <= 233;
        bool row_span = row && left < 11 && right > 335 && width > 320;
        bool row_side = row && (right < 11 || left > 335);
        bool horizontal = mode == 1 && height <= 1 &&
                          ((swatch && width > 45) || row_span);
        bool vertical = mode == 1 && width <= 1 && height > 1 &&
                        ((swatch && height < 21 && (right < 272 || left > 316)) ||
                         (row_side && height < 32));
        bool fill = mode == 4 && height >= 2 &&
                    ((swatch && width > 45 && height < 21) || (row_span && height < 32));
        if (!horizontal && !vertical && !fill)
            continue;

        for (unsigned j = i; j < i + step; ++j) {
            Vertex *v = &vertices[j];
            float x = 200 * (1 - v->y), y = 120 * (1 - v->x);
            if (fill && ((fabsf(x - left) > .01f && fabsf(x - right) > .01f) ||
                         (fabsf(y - top) > .01f && fabsf(y - bottom) > .01f))) {
                fill = false;
                break;
            }
        }
        if (!horizontal && !vertical && !fill)
            continue;
        for (unsigned j = i; j < i + step; ++j) {
            Vertex *v = &vertices[j];
            float x = vertical ? (left + right) * .5f : 200 * (1 - v->y);
            float y = horizontal ? (top + bottom) * .5f : 120 * (1 - v->x);
            x = fill ? roundf(x * scale) : floorf(x * scale) + .5f;
            y = fill ? roundf(y) : floorf(y) + .5f;
            v->y = 1 - x / (200 * scale);
            v->x = 1 - y / 120;
        }
    }
}

static void garage_describe_draw(const uint16_t *elements, unsigned count, const Vertex *vertices)
{
    uint8_t seen[(10000 + 7) / 8] = {0};
    unsigned unique = 0, unclippable = 0;
    float lo_x = INFINITY, hi_x = -INFINITY;
    float lo_y = INFINITY, hi_y = -INFINITY;
    for (unsigned i = 0; i < count; ++i) {
        unsigned index = elements[i], bit = 1u << (index & 7);
        if (!(seen[index / 8] & bit)) {
            seen[index / 8] |= bit;
            ++unique;
        }
        const Vertex *v = &vertices[i];
        if (v->w <= 0 || v->z > 0 || v->z < -v->w) {
            ++unclippable;
            continue;
        }
        float x = v->x / v->w;
        float y = v->y / v->w;
        lo_x = fminf(lo_x, x);
        hi_x = fmaxf(hi_x, x);
        lo_y = fminf(lo_y, y);
        hi_y = fmaxf(hi_y, y);
    }
    probe_log("GARAGE DRAW texture=%u lit=%u refs=%u unique=%u clip_x_min=%.3f clip_x_max=%.3f clip_y_min=%.3f clip_y_max=%.3f outside_depth_refs=%u\n",
              texture_binding, lighting_enabled, count, unique,
              unclippable == count ? 0.0 : (double)lo_x,
              unclippable == count ? 0.0 : (double)hi_x,
              unclippable == count ? 0.0 : (double)lo_y,
              unclippable == count ? 0.0 : (double)hi_y, unclippable);
}

static void draw_elements(unsigned mode, int count, unsigned type, const uint16_t *elements)
{
    probe_log("DRAW mode=%x count=%d type=%x v=%d uv=%d t=%u clear=%d p=%u m=%u queued=%d staged=%u batches=%u\n", mode,count,type,vertex_enabled,uv_enabled,texture_binding,pending_clear,projection_depth,model_depth,quad_queued,vertex_count,draw_count);
    if (texture_enabled && !textures[texture_binding].data)
        probe_log("DRAW missing textured storage id=%u live=%d\n", texture_binding, texture_live[texture_binding]);
    require(((mode == 1 && count >= 2 && count % 2 == 0) || (mode == 5 && count >= 3) || (mode == 4 && count >= 3 && count % 3 == 0)) && type == 0x1403 && elements && vertex_enabled &&
            guest_positions && (!units[0].enabled || (units[0].coords_enabled && units[0].uv)) && pending_clear &&
            (perspective_active || (projection_depth == 1 && model_depth == 1)) && draw_count < MAX_DRAWS && (unsigned)count <= MAX_VERTICES - vertex_count, "unsupported guest draw");
    require(!units[1].enabled || (units[1].coords_enabled && units[1].uv && units[1].combine),
            "missing reflection coordinates or combine state");
    require(!normal_enabled || guest_normals, "missing enabled normal array");
    require(!perspective_active || (position_count == 3 && mode != 1), "unsupported perspective vertex stream");
    if (direct_race_baseline && fb == 1 && units[0].enabled && units[0].binding == 1) {
        if (!direct_race_frame && !draw_count)
            clear_mask = 0;
        probe_log("RACE skipped framebuffer composite quad\n");
        return;
    }
    if (!profile_checked) {
        profile_checked = true;
        race_measuring = game_race_hud_active();
        garage_tuning = !race_measuring && game_tuning_active();
        garage_measuring = !race_measuring && (garage_tuning || game_garage_profile_active());
        garage_detail = garage_measuring && !garage_detail_done;
    }
    unsigned staged_count = mode == 1 ? (unsigned)count * 3 : (unsigned)count;
    require(staged_count <= MAX_VERTICES - vertex_count, "expanded draw exceeds staging capacity");
    uint64_t start = svcGetSystemTick();
    if (!quad)
        quad = linearAlloc((MAX_VERTICES + FOCUS_VERTICES + DIM_VERTICES + GUIDE_VERTICES) * sizeof(Vertex));
    require(quad != NULL, "vertex staging allocation failed");
    bool race_unlit = race_measuring && perspective_active && !lighting_enabled;
    bool reuse = (garage_measuring && perspective_active && lighting_enabled &&
                  game_garage_reuse_enabled()) ||
                 (race_unlit && game_race_reuse_enabled());
    static uint16_t first_vertex[10000];
    uint8_t seen[(10000 + 7) / 8];
    unsigned reused = 0, repeated = 0;
    if (reuse || race_unlit)
        memset(seen, 0, sizeof seen);
    for (int i = 0; i < count; ++i) {
        unsigned index = elements[i];
        Vertex *vertex = &quad[vertex_count + i];
        require(index < 10000, "unexpected immediate sprite index");
        if (reuse || race_unlit) {
            unsigned bit = 1u << (index & 7);
            if (seen[index / 8] & bit) {
                ++repeated;
                if (reuse) {
                    *vertex = quad[vertex_count + first_vertex[index]];
                    ++reused;
                    continue;
                }
            } else {
                seen[index / 8] |= bit;
                if (reuse)
                    first_vertex[index] = (uint16_t)i;
            }
        }
        const uint8_t *point = guest_positions + index * position_stride;
        float x = vertex_coordinate(point, 0), y = vertex_coordinate(point, 1);
        float cx, cy, cz = 0, cw = 1;
        if (perspective_active) {
            float z = vertex_coordinate(point, 2);
            float vx = model_matrix[0]*x + model_matrix[4]*y + model_matrix[8]*z + model_matrix[12];
            float vy = model_matrix[1]*x + model_matrix[5]*y + model_matrix[9]*z + model_matrix[13];
            float vz = model_matrix[2]*x + model_matrix[6]*y + model_matrix[10]*z + model_matrix[14];
            float vw = model_matrix[3]*x + model_matrix[7]*y + model_matrix[11]*z + model_matrix[15];
            cx = perspective[0][0] * vx + perspective[0][2] * vz;
            cy = -(perspective[1][1] * vy + perspective[1][2] * vz);
            cw = -vz;
            float gl_z = perspective[2][2] * vz + perspective[2][3] * vw;
            cz = (gl_z - cw) * 0.5f;
        } else {
            cx = 2.0f * x / projection_width - 1.0f;
            cy = 2.0f * y / projection_height - 1.0f;
        }
        if (!perspective_active && projection_width == 320 && projection_rotation == 90) {
            float prior = cx;
            cx = -cy;
            cy = prior;
        } else if (!perspective_active && projection_width == 320 && projection_rotation == 270) {
            float prior = cx;
            cx = cy;
            cy = -prior;
        }
        *vertex = (Vertex){.x = -cy, .y = -cx, .z = cz, .w = cw, .r = 1, .g = 1, .b = 1, .a = 1};
        for (unsigned unit = 0; unit < 2; ++unit) {
            if (!units[unit].enabled)
                continue;
            float u = units[unit].uv[2 * index], v = units[unit].uv[2 * index + 1];
            const float *matrix = texture_matrix[unit];
            float s = matrix[0]*u + matrix[4]*v + matrix[12];
            float t = matrix[1]*u + matrix[5]*v + matrix[13];
            if (!unit) {
                vertex->u = s;
                vertex->v = 1.0f - t;
            } else {
                vertex->u1 = s;
                vertex->v1 = 1.0f - t;
            }
        }
        require(!color_enabled || guest_colors, "missing guest color array");
        {
            const uint8_t *rgba = color_enabled ? guest_colors + index * color_stride : current_rgba;
            vertex->r = rgba[0] / 255.0f;
            vertex->g = rgba[1] / 255.0f;
            vertex->b = rgba[2] / 255.0f;
            vertex->a = rgba[3] / 255.0f;
        }
        if (lighting_enabled && position_count == 3)
            shade_garage_vertex(vertex, index, x, y, vertex_coordinate(point, 2));
    }
    if (garage_measuring || race_measuring) {
        ++frame_profile.draws;
        frame_profile.reused += reused;
        uint64_t elapsed = svcGetSystemTick() - start;
        frame_profile.vertices += elapsed;
        frame_profile.references += count;
        if (race_unlit) {
            frame_profile.unlit_perspective_refs += count;
            frame_profile.repeated_unlit_refs += repeated;
        }
        if (lighting_enabled && position_count == 3) {
            frame_profile.lit_vertices += elapsed;
            frame_profile.lit_references += count;
        }
        if (garage_detail && perspective_active) {
            garage_describe_draw(elements, count, quad + vertex_count);
            garage_detail_done = true;
        }
    }
    UiAlignmentPage ui_page = perspective_active ? UI_ALIGNMENT_NONE : game_ui_alignment_page();
    if (!perspective_active && !units[0].enabled && !units[1].enabled &&
        (mode == 1 || mode == 4)) {
        if (ui_page == UI_ALIGNMENT_TUNING)
            align_tuning_rectangles(quad + vertex_count, count, mode);
        else if (game_race_hud_active())
            align_minimap(quad + vertex_count, count, mode == 1);
    }
    if (mode == 1) {
        /* PICA draws triangles. Expand each line to a one-pixel-wide quad. */
        for (int i = count - 2; i >= 0; i -= 2) {
            Vertex a = quad[vertex_count + i], b = quad[vertex_count + i + 1];
            float dx = (b.x - a.x) * 120.0f;
            float dy = (b.y - a.y) * 200.0f;
            float length = sqrtf(dx * dx + dy * dy);
            float ox = length > 0 ? -dy / (length * 240.0f) : 0;
            float oy = length > 0 ? dx / (length * 400.0f) : 0;
            Vertex c = a, d = b;
            c.x -= ox; c.y -= oy;
            d.x -= ox; d.y -= oy;
            a.x += ox; a.y += oy;
            b.x += ox; b.y += oy;
            Vertex *out = &quad[vertex_count + 3 * i];
            out[0] = a; out[1] = b; out[2] = c;
            out[3] = c; out[4] = b; out[5] = d;
        }
    }
    if (!shader_ready) {
        dvlb = DVLB_ParseFile((uint32_t *)shader_start, (shader_end - shader_start) * sizeof(uint32_t));
        require(dvlb && R_SUCCEEDED(shaderProgramInit(&shader)), "texture shader init failed");
        shader_ready = true;
        require(R_SUCCEEDED(shaderProgramSetVsh(&shader, &dvlb->DVLE[0])), "texture shader bind failed");
        eye_uniform = shaderInstanceGetUniformLocation(shader.vertexShader, "parallax");
        menu_curve_uniform = shaderInstanceGetUniformLocation(shader.vertexShader, "menu_curve");
        require(eye_uniform >= 0 && menu_curve_uniform >= 0, "missing stereo uniform");
    }
    /* Results reuse the menu sheet, and meter segments overlap the hidden
       multiplayer button's rectangle. Keep all results quads. */
    if (!perspective_active && units[0].enabled && ui_page != UI_ALIGNMENT_RESULTS &&
        (mode == 4 || mode == 5)) {
        bool race_hud_frame = game_race_hud_active();
        staged_count = filter_menu_controls(quad + vertex_count, staged_count, units[0].binding, mode == 5, race_hud_frame);
        if (!staged_count)
            return;
        if (mode == 4 && menu_button_texture[units[0].binding] && game_tuning_active())
            staged_count = complete_tuning_icons(quad + vertex_count, staged_count,
                                                 MAX_VERTICES - vertex_count);
        count = (int)staged_count;
    }
    bool enlarged_label = enlarge_menu_labels && !perspective_active && mode == 4 &&
        units[0].enabled && small_menu_font[units[0].binding] &&
        enlarge_menu_label(quad + vertex_count, count);
    perspective_draw[draw_count] = perspective_active;
    draw_scissors[draw_count] = scissor;
    draw_scissor_enabled[draw_count] = scissor_enabled;
    draws[draw_count].first = vertex_count;
    draws[draw_count].count = staged_count;
    draws[draw_count].mode = mode == 5 ? GPU_TRIANGLE_STRIP : GPU_TRIANGLES;
    unsigned ui_stride = mode == 4 ? 6 : mode == 5 && staged_count == 4 ? 4 : 0;
    if (ui_stride && ui_page == UI_ALIGNMENT_RACE && units[0].enabled &&
        race_interface[units[0].binding])
        shorten_nitro_backing(quad + vertex_count, staged_count, ui_stride);
    draws[draw_count].texture = bound_draw_texture(0);
    if ((enlarged_label || perspective_active) && units[0].enabled &&
        ui_atlases[units[0].binding].count)
        draws[draw_count].texture = logical_ui(units[0].binding);
    else if (!perspective_active && units[0].enabled)
        draws[draw_count].texture = map_ui(units[0].binding, quad+vertex_count,count,mode,draws[draw_count].texture);
    C3D_Tex *ui_texture = draws[draw_count].texture;
    draw_linear_arrow[draw_count] = !perspective_active && ui_stride &&
        (units[0].enabled || ui_page == UI_ALIGNMENT_RESULTS) &&
        align_ui_quads(quad + vertex_count, staged_count, ui_stride,
                       units[0].enabled ? units[0].binding : 0, ui_texture, ui_page);
    if (draw_linear_arrow[draw_count]) {
        static bool reported;
        if (!reported) {
            probe_log("CITY arrow filter active\n");
            reported = true;
        }
    }
    sky_draw[draw_count] = units[0].binding <= MAX_TEXTURE_NAMES && sky_texture[units[0].binding] && draws[draw_count].texture;
    if (sky_draw[draw_count] && !perspective_active && mode == 5 && count == 4)
        guard_panorama_edges(quad + vertex_count, draws[draw_count].texture);
    draws[draw_count].reflection = bound_draw_texture(1);
    if (units[1].enabled && ui_atlases[units[1].binding].count)
        draws[draw_count].reflection = logical_ui(units[1].binding);
    draws[draw_count].reflection_combine = units[1].combine;
    draws[draw_count].reflection_constant = units[1].constant;
    draws[draw_count].modulated = units[0].modulate;
    draws[draw_count].base_combine = units[0].combine;
    draws[draw_count].base_constant = units[0].constant;
    draws[draw_count].blend = blend_enabled;
    draws[draw_count].blend_src = blend_src;
    draws[draw_count].blend_dst = blend_dst;
    draws[draw_count].color_mask = color_write_mask;
    draws[draw_count].alpha_test = alpha_test_enabled;
    draws[draw_count].alpha_comparison = alpha_comparison;
    draws[draw_count].alpha_threshold = alpha_threshold;
    draws[draw_count].depth_bias = polygon_offset_enabled ? polygon_depth_bias : 0;
    draws[draw_count].depth_comparison = depth_comparison;
    draws[draw_count].depth_test = perspective_active && depth_enabled;
    draws[draw_count].depth_write = draws[draw_count].depth_test && depth_write;
    draws[draw_count].cull = cull_enabled ? cull_mode : GPU_CULL_NONE;
    ++draw_count;
    vertex_count += staged_count;
    staged_scene |= perspective_active;
    quad_queued = true;
    probe_log("GUEST glDrawElements indices %u,%u,%u,%u; stage+shader %.3f ms, %u vertex bytes\n",
              elements[0], elements[1], elements[2], elements[3],
              (svcGetSystemTick() - start) / (double)CPU_TICKS_PER_MSEC,
              (unsigned)(count * sizeof(Vertex)));
}

static unsigned completed_frames;

unsigned render_completed_frames(void)
{
    return completed_frames;
}

unsigned render_completed_scene_frames(void)
{
    return completed_scene_frames;
}

bool render_present(unsigned kind, bool racing, bool menu, bool paused, bool tuning)
{
    uint64_t present_start = racing ? svcGetSystemTick() : 0;
    enlarge_menu_labels = menu;
    require(kind == RENDERBUFFER && rb == color && fb == 1 && !model_depth && !projection_depth,
            "unsupported guest present");
    uint64_t start = osGetTime();
    if (!pending_clear)
        return true;
    uint64_t flush_start = garage_measuring ? svcGetSystemTick() : 0;
    if (vertex_count)
        GSPGPU_FlushDataCache(quad, vertex_count * sizeof(Vertex));
    if (flush_start) frame_profile.flush += svcGetSystemTick() - flush_start;
    hidden_menu_controls = menu ? staged_hidden_controls : 0;
    staged_hidden_controls = 0;
    submit(initial_clear_color, clear_mask, quad_queued, racing, paused, tuning, present_start);
    clear_mask = 0;
    finish_garage_profile(svcGetSystemTick());
    garage_measuring = race_measuring = false;
    ++completed_frames;
    if (staged_scene)
        ++completed_scene_frames;
    staged_scene = false;
    draw_count = vertex_count = 0;
    minimap_draws = false;
    staged_sidebar = false;
    tuning_background_count = 0;
    pending_clear = false;
    direct_race_frame = false;
    quad_queued = false;
    probe_log("PICA guest frame transferred to top LCD (%llu ms system clock, including sync)\n",
              (unsigned long long)(osGetTime() - start));
    probe_log("citro3d drawing=%.3f ms processing=%.3f ms (submitted frame and transfer)\n",
              (double)C3D_GetDrawingTime(), (double)C3D_GetProcessingTime());
    if (racing)
        previous_race_present_end = svcGetSystemTick();
    return true;
}

bool render_pause_on_bottom(void)
{
    return pause_target != NULL;
}

void render_suspend(void)
{
    /* The post-present fence can leave an empty command list open. Close it
       before Citro3D's APT hook relinquishes the display. */
    if (frame_open) {
        C3D_FrameEnd(GX_CMDLIST_FLUSH);
        frame_open = false;
    }
    race_paced = false;
}

void render_shutdown(void)
{
    if (frame_open) {
        C3D_FrameEnd(0);
        frame_open = false;
    }
    if (guide_texture.data)
        C3D_TexDelete(&guide_texture);
    if (incomplete_texture.data)
        C3D_TexDelete(&incomplete_texture);
    if (shader_ready)
        shaderProgramFree(&shader);
    if (dvlb)
        DVLB_Free(dvlb);
    for (unsigned i = 2; i <= texture_name; ++i) {
        release_ui(i);
        if (textures[i].data) C3D_TexDelete(&textures[i]);
    }
    if (quad)
        linearFree(quad);
    if (offscreen_target)
        C3D_RenderTargetDelete(offscreen_target);
    if (offscreen_texture_ready)
        C3D_TexDelete(&offscreen_texture);
    if (pause_target) C3D_RenderTargetDelete(pause_target);
    if (right_target) C3D_RenderTargetDelete(right_target);
    if (stereo_active) gfxSet3D(false);
    if (target)
        C3D_RenderTargetDelete(target);
    if (gpu_ready)
        C3D_Fini();
}

uintptr_t render_import(const char *name)
{
    static const struct { const char *name; uintptr_t target; } imports[] = {
        {"_glGetIntegerv", (uintptr_t)get_integer},
        {"_glGenFramebuffersOES", (uintptr_t)gen_framebuffers},
        {"_glGenRenderbuffersOES", (uintptr_t)gen_renderbuffers},
        {"_glBindFramebufferOES", (uintptr_t)bind_framebuffer},
        {"_glBindRenderbufferOES", (uintptr_t)bind_renderbuffer},
        {"_glRenderbufferStorageOES", (uintptr_t)depth_storage},
        {"_glFramebufferRenderbufferOES", (uintptr_t)attach},
        {"_glGetRenderbufferParameterivOES", (uintptr_t)get_renderbuffer},
        {"_glCheckFramebufferStatusOES", (uintptr_t)check_framebuffer},
        {"_glViewport", (uintptr_t)set_region}, {"_glScissor", (uintptr_t)set_scissor},
        {"_glColorMask", (uintptr_t)set_color_mask}, {"_glAlphaFunc", (uintptr_t)alpha_func},
        {"_glPolygonOffset", (uintptr_t)polygon_offset},
        {"_glCullFace", (uintptr_t)cull_face},
        {"_glShadeModel", (uintptr_t)shade_model}, {"_glEnable", (uintptr_t)enable},
        {"_glDepthFunc", (uintptr_t)depth_func}, {"_glDepthMask", (uintptr_t)depth_mask},
        {"_glHint", (uintptr_t)hint}, {"_roundf", (uintptr_t)guest_round},
        {"_glClearColor", (uintptr_t)set_clear_color}, {"_glClearDepthf", (uintptr_t)set_clear_depth},
        {"_glClear", (uintptr_t)guest_clear},
        {"_glPixelStorei", (uintptr_t)texture_unpack_alignment},
        {"_glActiveTexture", (uintptr_t)select_texture_unit},
        {"_glClientActiveTexture", (uintptr_t)select_client_texture_unit},
        {"_glGenTextures", (uintptr_t)gen_textures}, {"_glBindTexture", (uintptr_t)bind_texture},
        {"_glDeleteTextures", (uintptr_t)delete_textures},
        {"_glTexImage2D", (uintptr_t)upload_texture},
        {"_glCompressedTexImage2D", (uintptr_t)compressed_texture},
        {"_glTexParameteri", (uintptr_t)texture_parameter},
        {"_glFramebufferTexture2DOES", (uintptr_t)attach_texture},
        {"_glGetFramebufferAttachmentParameterivOES", (uintptr_t)get_attachment},
        {"_glEnableClientState", (uintptr_t)client_enable},
        {"_glDisableClientState", (uintptr_t)client_disable},
        {"_glVertexPointer", (uintptr_t)vertex_pointer}, {"_glTexCoordPointer", (uintptr_t)uv_pointer},
        {"_glColor4ub", (uintptr_t)color4ub},
        {"_glNormalPointer", (uintptr_t)normal_pointer},
        {"_glMaterialfv", (uintptr_t)material_vector}, {"_glLightfv", (uintptr_t)light_vector},
        {"_glLightf", (uintptr_t)light_scalar},
        {"_glColorPointer", (uintptr_t)color_pointer},
        {"_glTexEnvfv", (uintptr_t)set_tex_env_color},
        {"_glTexEnvi", (uintptr_t)tex_env}, {"_glDisable", (uintptr_t)disable},
        {"_glBlendFunc", (uintptr_t)blend}, {"_glMatrixMode", (uintptr_t)set_matrix_mode},
        {"_glPushMatrix", (uintptr_t)push_matrix}, {"_glPopMatrix", (uintptr_t)pop_matrix},
        {"_glLoadMatrixf", (uintptr_t)load_matrix},
        {"_glMultMatrixf", (uintptr_t)multiply_matrix},
        {"_glTranslatef", (uintptr_t)translate_matrix}, {"_glScalef", (uintptr_t)scale_matrix},
        {"_glLoadIdentity", (uintptr_t)identity}, {"_glOrthof", (uintptr_t)guest_ortho}, {"_glFrustumf", (uintptr_t)guest_frustum}, {"_glRotatef", (uintptr_t)guest_rotate},
        {"_glDrawElements", (uintptr_t)draw_elements},
    };
    for (size_t i = 0; i < sizeof imports / sizeof imports[0]; ++i)
        if (!strcmp(name, imports[i].name))
            return imports[i].target;
    return 0;
}
