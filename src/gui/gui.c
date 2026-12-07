/* Nora - interactive GUI. MIT License.
 *
 * Docked layout (CUI dockspace): Viewport, Node Editor, Outliner, Properties,
 * Camera, Render Settings, Layouts, OSL Source and Log, under a File / Edit /
 * View / Render menu bar. Named layouts can be added, removed, applied and
 * customized (drag tabs/splitters, toggle panels); custom layouts persist.
 *
 * The viewport has two modes:
 *   Render  the progressive render as a texture drawn through a CUI canvas.
 *           While the camera moves a fast low-resolution path traced preview
 *           runs; once the camera is still Nora switches to progressive MLT.
 *   Edit    a rasterized solid (optionally wireframe) preview made by Nora's own
 *           software rasterizer (src/core/raster.c) into the same texture path,
 *           so it works with CUI's software renderer too. The path tracer never
 *           runs in this mode. Click picks an object (ID buffer), W / E / R pick
 *           the move / rotate / scale gizmo, dragging an axis handle transforms.
 *           The BVH is rebuilt when switching to Render or starting a render.
 *
 * Camera: left drag orbits (in Edit mode: on empty space), Shift+left or middle
 * drag pans, right drag (or Ctrl+left) dollies; + and - zoom, F frames the scene.
 * CUI 1.4 does not expose the mouse wheel to custom canvases, so zoom uses drags,
 * keys and a slider.
 */
#include "gui.h"
#include "render.h"
#include "image.h"
#include "scene.h"
#include "scenefile.h"
#include "edit.h"
#include "watch.h"
#include "raster.h"
#include "camanim.h"
#include "fsutil.h"
#include "graph.h"
#include "osl.h"
#include "nthread.h"
#include "tilenet.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdarg.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <direct.h>
#endif

#define LOG_LINES 256
#define SRC_CAP (64 * 1024)
#define MAX_DEPS 64
#define RING_PTS 48
#define PANEL_COUNT 10
#define MAX_LAYOUTS 32

enum { VIEW_EDIT = 0, VIEW_RENDER = 1 };
enum { GIZMO_MOVE = 0, GIZMO_ROTATE = 1, GIZMO_SCALE = 2 };

typedef struct gui_log {
    nmutex mu;
    char lines[LOG_LINES][400];
    int head, count;
} gui_log;

typedef struct mat_graph { ng_graph g; int used; } mat_graph;

typedef struct gui_layout {
    char name[64];
    char text[2048];
    int builtin;
} gui_layout;

static const char *const k_panels[PANEL_COUNT] = {
    "Viewport", "Node Editor", "Outliner", "Properties", "Render Settings",
    "OSL Source", "Log", "Camera", "Layouts", "Library"
};
static const char *const k_layout_default =
    "dock1 h0.19(v0.5([*Outliner],[*Properties]),h0.7(v0.6([*Viewport],[*Node Editor]),"
    "v0.48([*Render Settings,Camera,Layouts],[*OSL Source,Log])))";
static const char *const k_layout_modeling =
    "dock1 h0.18(v0.55([*Outliner],[*Properties]),h0.76([*Viewport],"
    "v0.5([*Camera,Layouts],[*Log,-Node Editor,-Render Settings,-OSL Source])))";
static const char *const k_layout_rendering =
    "dock1 h0.72(v0.72([*Viewport],[*Log]),v0.55([*Render Settings,Camera],"
    "[*Layouts,Outliner,Properties,-Node Editor,-OSL Source]))";
static const char *const k_layout_shading =
    "dock1 h0.55(v0.62([*Viewport],[*Node Editor]),v0.5([*Properties,Camera],"
    "[*OSL Source,Layouts,Outliner,Log,-Render Settings]))";

/* gizmo geometry in canvas pixels, recomputed every frame */
typedef struct gizmo_geo {
    int valid;
    cui_vec2 center;
    cui_vec2 tip[3];               /* move / scale handles */
    cui_vec2 ring[3][RING_PTS];    /* rotate rings */
    v3 axis[3];                    /* world axes the handles act along / around */
    float world_len;               /* world length of a handle */
} gizmo_geo;

struct nora_gui {
    nora_gui_host host;
    nora_scene *scene;
    char scene_arg[1024];
    char scene_file[1024];      /* .nora file of the scene, "" if it has none yet */

    /* render settings (UI side) */
    int mode_idx, integrator_idx;
    float p_large, sigma, exposure;
    double spp, time_limit, threads, max_depth, width, height;
    bool auto_mlt;
    bool denoise_guided, denoise_oidn;
    int preview_scale_idx;      /* 0 = 1/3, 1 = 1/2, 2 = full resolution */
    bool preview_denoise;
    int region_drag; float region_x0, region_y0;
    bool guiding, sms, sobol, adaptive, restir, embree;
    double bootstrap, chains, seed, shutter, gradient;
    int display_filter_idx;
    float display_filter_amt;
    double sky_elev, sky_azim, sky_turb;
    double tiles_nx, tiles_ny, frame_start, frame_end, temporal;
    double tile_port;
    char tile_host[512];
    bool profile;
    char lpe_expr[512], lpe_file[512];
    double anim_frame, anim_fps;
    int anim_playing, anim_ease;
    double anim_last;
    nora_tile_server *tile_server;
    double subdiv_levels, subdiv_disp, scatter_count, scatter_radius;
    double inst_count_x, inst_count_z, inst_spacing;
    int sel_light, add_light_type;
    int tonemap_idx;

    /* active render */
    nora_render *render;
    int render_kind;            /* 0 none, 1 preview, 2 progressive / final */
    int render_w, render_h;
    float *rgb;
    unsigned char *rgba;
    cui_texture tex;
    int tex_w, tex_h;
    double last_tex_update;
    int tex_dirty;
    int was_running;

    /* viewport mode and edit-mode raster */
    int view_mode;
    int shading_mode;           /* 0 wireframe, 1 solid, 2 material preview */
    bool wireframe;
    bool show_grid, orbit_selection;
    int fast_navigate;
    float ed_scale;             /* adaptive viewport resolution while navigating */
    double ed_ms;               /* last raster frame time */
    int maximized;
    bool saved_open[PANEL_COUNT];
    /* smooth view transition (Blender-style) */
    int view_anim;
    double view_anim_t0;
    float anim_yaw0, anim_pitch0, anim_dist0, anim_yaw1, anim_pitch1, anim_dist1;
    v3 anim_target0, anim_target1;
    bool fx_shadow, fx_ao, fx_ssr, fx_bloom, fx_taa;
    nora_viewport *vp;          /* TAA history for the edit viewport */
    int gizmo_mode;
    unsigned char *ed_rgba;
    float *ed_depth;
    int *ed_ids;
    int ed_w, ed_h, ed_dirty;
    cui_texture ed_tex;
    cui_rect vp_rect;           /* the viewport canvas, last frame */
    gizmo_geo giz;
    int giz_hover;              /* axis under the mouse, -1 none */
    int giz_drag;
    int modal;                  /* 0 none, 1 grab, 2 rotate, 3 scale (Blender G/R/S) */
    cui_vec2 modal_press;
    nora_xform modal_start;               /* axis being dragged, -1 none */
    nora_xform giz_start;
    cui_vec2 giz_press;
    int prev_left;
    int click_pending;          /* left press on empty space: pick on release unless it became a drag */
    cui_vec2 press_pos;

    /* camera */
    float yaw, pitch, dist;
    v3 target;
    double last_cam_change;
    int cam_pending;            /* camera moved: start MLT once it is still */
    int dragging;               /* 0 none, 1 orbit, 2 pan, 3 dolly */
    cui_vec2 drag_last;

    /* selection */
    int sel_mat, sel_mesh;

    /* editing */
    nora_history hist;
    double last_field_edit;
    int field_mesh;
    double f_t[3], f_r[3], f_s[3];

    /* hot reload */
    nora_watch watch;
    bool hot_reload;
    char deps[MAX_DEPS][1024];
    int ndeps;

    /* shader graph per material */
    mat_graph *graphs;
    int ngraphs;
    cui_node_view view;
    int add_type;
    char graph_path[512];
    char *src;                  /* OSL source in the code editor */
    int src_from_graph;         /* the editor shows the generated code */
    double src_edit_time;
    int src_needs_check;
    char compile_msg[512];
    int compile_ok;

    char save_path[512];        /* rendered image */
    char scene_path[512];       /* path fields used when there is no file dialog */
    char import_path[512];
    char export_path[512];
    char env_path[512];         /* equirectangular environment map */
    char aov_prefix[512], ocio_path[512], volume_path[512], materialx_path[512];
    char tex_path[512];
    char ckpt_path[512];
    char err[512];
    gui_log log;
    /* Phase 4: studios / configurator variants */
    struct {
        char name[64];
        nora_camera cam;
        int env_tex; float env_intensity, env_rotation, exposure;
        v3 env_color;
        int *mesh_mat; int *mesh_hidden; int nmeshes;
    } studios[16];
    int nstudios;
    char studio_name[64];
    /* Phase 5: object + environment keyframes */
    struct { int mesh; float frame; nora_xform x; } obj_keys[512];
    int nobj_keys;
    struct { float frame; float env_intensity; } env_keys[128];
    int nenv_keys;
    /* Phase 7: texture painting */
    int paint_mode, paint_tex;
    v3 brush_color;
    double brush_size, brush_opacity;

    /* dock state and named layouts */
    bool open[PANEL_COUNT];
    gui_layout layouts[MAX_LAYOUTS];
    int nlayouts, active_layout;
    char layout_name[64];
    char layouts_path[1024];
    char current_layout[2048];
    char pending_layout[2048];
    cui_ctx *last_ui;
    int frame;
};

static nora_gui *g_log_target = NULL;

static void gui_log_fn(void *user, const char *msg) {
    nora_gui *g = (nora_gui *)user;
    int i;
    if (!g) return;
    nmutex_lock(&g->log.mu);
    i = (g->log.head + g->log.count) % LOG_LINES;
    if (g->log.count == LOG_LINES) g->log.head = (g->log.head + 1) % LOG_LINES;
    else g->log.count++;
    snprintf(g->log.lines[i], sizeof g->log.lines[i], "%s", msg);
    nmutex_unlock(&g->log.mu);
}

static void logf_(nora_gui *g, const char *fmt, ...) {
    char buf[400];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    gui_log_fn(g, buf);
}


/* --------------------------------------------------------------- layouts */
static int layout_find(nora_gui *g, const char *name) {
    int i;
    for (i = 0; i < g->nlayouts; i++) if (!strcmp(g->layouts[i].name, name)) return i;
    return -1;
}
static void layout_add_builtin(nora_gui *g, const char *name, const char *text) {
    gui_layout *l;
    if (g->nlayouts >= MAX_LAYOUTS) return;
    l = &g->layouts[g->nlayouts++];
    snprintf(l->name, sizeof l->name, "%s", name);
    snprintf(l->text, sizeof l->text, "%s", text);
    l->builtin = 1;
}
static void layouts_path_init(nora_gui *g) {
    const char *env = getenv("NORA_LAYOUTS_FILE");
    const char *home;
    if (env && env[0]) { snprintf(g->layouts_path, sizeof g->layouts_path, "%s", env); return; }
#ifdef _WIN32
    home = getenv("APPDATA");
    if (home && home[0]) { snprintf(g->layouts_path, sizeof g->layouts_path, "%s/Nora/layouts.txt", home); return; }
#else
    home = getenv("XDG_CONFIG_HOME");
    if (home && home[0]) { snprintf(g->layouts_path, sizeof g->layouts_path, "%s/nora/layouts.txt", home); return; }
    home = getenv("HOME");
    if (home && home[0]) { snprintf(g->layouts_path, sizeof g->layouts_path, "%s/.config/nora/layouts.txt", home); return; }
#endif
    snprintf(g->layouts_path, sizeof g->layouts_path, "nora-layouts.txt");
}
static void ensure_parent_dir(const char *path) {
    char buf[1024];
    size_t i;
    snprintf(buf, sizeof buf, "%s", path);
    for (i = 1; buf[i]; i++) {
        if (buf[i] == '/' || buf[i] == '\\') {
            buf[i] = 0;
#ifdef _WIN32
            _mkdir(buf);
#else
            mkdir(buf, 0777);
#endif
            buf[i] = '/';
        }
    }
}
static int layouts_save(nora_gui *g) {
    char text[MAX_LAYOUTS * 2200];
    size_t n = 0;
    int i;
    text[0] = 0;
    for (i = 0; i < g->nlayouts; i++) {
        if (g->layouts[i].builtin) continue;
        n += (size_t)snprintf(text + n, sizeof text - n, "%s\t%s\n",
                              g->layouts[i].name, g->layouts[i].text);
        if (n >= sizeof text) return -1;
    }
    ensure_parent_dir(g->layouts_path);
    return nora_write_file_atomic(g->layouts_path, text, n);
}
static void layouts_load(nora_gui *g) {
    char *text, *p;
    layouts_path_init(g);
    layout_add_builtin(g, "Default", k_layout_default);
    layout_add_builtin(g, "Modeling", k_layout_modeling);
    layout_add_builtin(g, "Rendering", k_layout_rendering);
    layout_add_builtin(g, "Shading", k_layout_shading);
    g->active_layout = 0;
    snprintf(g->layout_name, sizeof g->layout_name, "My Layout");
    snprintf(g->current_layout, sizeof g->current_layout, "%s", k_layout_default);
    text = nora_read_file(g->layouts_path, NULL);
    if (!text) return;
    p = text;
    while (*p && g->nlayouts < MAX_LAYOUTS) {
        char *line = p, *tab;
        while (*p && *p != '\n') p++;
        if (*p) *p++ = 0;
        tab = strchr(line, '\t');
        if (!tab || tab == line || !tab[1]) continue;
        *tab = 0;
        if (layout_find(g, line) >= 0) continue;
        {
            gui_layout *l = &g->layouts[g->nlayouts++];
            snprintf(l->name, sizeof l->name, "%s", line);
            snprintf(l->text, sizeof l->text, "%s", tab + 1);
            l->builtin = 0;
        }
    }
    free(text);
}
static const char *layout_capture(nora_gui *g) {
    if (g->last_ui) {
        size_t n = cui_dock_save(g->last_ui, "nora_dock", g->current_layout, sizeof g->current_layout);
        if (n >= sizeof g->current_layout) g->current_layout[sizeof g->current_layout - 1] = 0;
    }
    return g->current_layout;
}
static int layout_apply(nora_gui *g, const char *name) {
    int i = layout_find(g, name);
    if (i < 0) return -1;
    g->active_layout = i;
    snprintf(g->current_layout, sizeof g->current_layout, "%s", g->layouts[i].text);
    if (g->last_ui) {
        if (!cui_dock_load(g->last_ui, "nora_dock", g->layouts[i].text)) return -1;
        g->pending_layout[0] = 0;
    } else {
        snprintf(g->pending_layout, sizeof g->pending_layout, "%s", g->layouts[i].text);
    }
    logf_(g, "layout: %s", name);
    return 0;
}
static int layout_add_current(nora_gui *g, const char *name) {
    char clean[64];
    size_t n;
    int i;
    if (!name) return -1;
    while (*name == ' ' || *name == '\t') name++;
    snprintf(clean, sizeof clean, "%s", name);
    n = strlen(clean);
    while (n && (clean[n - 1] == ' ' || clean[n - 1] == '\t' || clean[n - 1] == '\r')) clean[--n] = 0;
    if (!clean[0] || strchr(clean, '\t') || strchr(clean, '\n')) return -1;
    i = layout_find(g, clean);
    if (i >= 0 && g->layouts[i].builtin) {
        logf_(g, "layout: '%s' is built in; choose another name", clean);
        return -1;
    }
    if (i < 0) {
        if (g->nlayouts >= MAX_LAYOUTS) return -1;
        i = g->nlayouts++;
        snprintf(g->layouts[i].name, sizeof g->layouts[i].name, "%s", clean);
        g->layouts[i].builtin = 0;
    }
    snprintf(g->layouts[i].text, sizeof g->layouts[i].text, "%s", layout_capture(g));
    g->active_layout = i;
    if (layouts_save(g) != 0) logf_(g, "layout: cannot save %s", g->layouts_path);
    else logf_(g, "layout saved: %s", clean);
    return 0;
}
static int layout_update_current(nora_gui *g) {
    int i = g->active_layout;
    if (i < 0 || i >= g->nlayouts || g->layouts[i].builtin) return -1;
    snprintf(g->layouts[i].text, sizeof g->layouts[i].text, "%s", layout_capture(g));
    if (layouts_save(g) != 0) return -1;
    logf_(g, "layout updated: %s", g->layouts[i].name);
    return 0;
}
static int layout_remove(nora_gui *g, const char *name) {
    int i = layout_find(g, name);
    if (i < 0 || g->layouts[i].builtin) return -1;
    memmove(&g->layouts[i], &g->layouts[i + 1],
            sizeof(gui_layout) * (size_t)(g->nlayouts - i - 1));
    g->nlayouts--;
    if (g->active_layout >= g->nlayouts) g->active_layout = 0;
    if (layouts_save(g) != 0) return -1;
    logf_(g, "layout removed: %s", name);
    return 0;
}
static int layout_duplicate(nora_gui *g) {
    char name[64];
    int n = 1;
    if (g->active_layout < 0) return -1;
    do {
        snprintf(name, sizeof name, "%s.%03d", g->layouts[g->active_layout].name, n++);
    } while (layout_find(g, name) >= 0 && n < 100);
    return layout_add_current(g, name);
}
static int layout_rename(nora_gui *g, const char *name) {
    int i = g->active_layout;
    if (i < 0 || i >= g->nlayouts || g->layouts[i].builtin || !name || !name[0]) return -1;
    if (layout_find(g, name) >= 0) return -1;
    snprintf(g->layouts[i].name, sizeof g->layouts[i].name, "%s", name);
    return layouts_save(g);
}
static int layout_move(nora_gui *g, int dir) {
    int i = g->active_layout, j = i + dir;
    gui_layout tmp;
    if (i < 0 || j < 0 || j >= g->nlayouts) return -1;
    tmp = g->layouts[i]; g->layouts[i] = g->layouts[j]; g->layouts[j] = tmp;
    g->active_layout = j;
    return layouts_save(g);
}
static void toggle_maximize(nora_gui *g) {
    int i;
    if (!g->maximized) {
        for (i = 0; i < PANEL_COUNT; i++) { g->saved_open[i] = g->open[i]; g->open[i] = i == 0; }
        g->maximized = 1;
    } else {
        for (i = 0; i < PANEL_COUNT; i++) g->open[i] = g->saved_open[i];
        g->maximized = 0;
    }
    g->ed_dirty = 1;
}
static int panel_index(const char *name) {
    int i;
    for (i = 0; i < PANEL_COUNT; i++) if (!strcmp(k_panels[i], name)) return i;
    return -1;
}

/* --------------------------------------------------------------- camera */

static void cam_from_scene(nora_gui *g) {
    v3 d = v3_sub(g->scene->cam.pos, g->scene->cam.target);
    g->dist = v3_len(d);
    if (g->dist <= 0) g->dist = 1;
    g->target = g->scene->cam.target;
    g->yaw = atan2f(d.x, d.z);
    g->pitch = asinf(nclampf(d.y / g->dist, -1, 1));
}

static void cam_to_scene(nora_gui *g) {
    v3 d = v3_make(cosf(g->pitch) * sinf(g->yaw), sinf(g->pitch), cosf(g->pitch) * cosf(g->yaw));
    g->scene->cam.target = g->target;
    g->scene->cam.pos = v3_add(g->target, v3_scale(d, g->dist));
}

/* ------------------------------------------------------------ rendering */

static void stop_render(nora_gui *g) {
    if (!g->render) return;
    nora_render_request_stop(g->render);
    nora_render_wait(g->render);
    nora_render_destroy(g->render);
    g->render = NULL;
    g->render_kind = 0;
}

static void base_settings(nora_gui *g, nora_settings *st) {
    nora_settings_default(st);
    st->mode = g->mode_idx ? NORA_MODE_SPECTRAL : NORA_MODE_RGB;
    st->integrator = g->integrator_idx == 1 ? NORA_INT_PT : g->integrator_idx == 2 ? NORA_INT_BDPT
                     : g->integrator_idx == 3 ? NORA_INT_MMLT : NORA_INT_MLT;
    st->p_large = g->p_large;
    st->sigma = g->sigma;
    st->spp = (int)g->spp;
    st->time_limit = (float)g->time_limit;
    st->threads = (int)g->threads;
    st->max_depth = (int)g->max_depth;
    st->width = (int)g->width;
    st->height = (int)g->height;
    st->bootstrap = (int)g->bootstrap;
    st->chains = (int)g->chains;
    st->seed = (uint64_t)g->seed;
    st->guiding = g->guiding;
    st->sms = g->sms;
    st->sobol = g->sobol;
    st->adaptive = g->adaptive;
    st->restir = g->restir;
    st->shutter = (float)g->shutter;
    st->embree = g->embree;
}

static void settings_to_ui(nora_gui *g, const nora_settings *st) {
    g->mode_idx = st->mode == NORA_MODE_SPECTRAL;
    g->integrator_idx = st->integrator == NORA_INT_PT ? 1 : st->integrator == NORA_INT_BDPT ? 2
                        : st->integrator == NORA_INT_MMLT ? 3 : 0;
    g->p_large = st->p_large;
    g->sigma = st->sigma;
    g->spp = st->spp;
    g->time_limit = st->time_limit;
    g->max_depth = st->max_depth;
    g->width = st->width;
    g->height = st->height;
    g->bootstrap = st->bootstrap;
    g->chains = st->chains;
    g->seed = (double)st->seed;
    g->guiding = st->guiding != 0;
    g->sms = st->sms != 0;
    g->sobol = st->sobol != 0;
    g->adaptive = st->adaptive != 0;
    g->restir = st->restir != 0;
    g->shutter = st->shutter;
    g->embree = st->embree != 0;
}

static void gui_tile_server_toggle(nora_gui *g);
static int lib_apply_preset(nora_gui *g, int idx);
static int lib_apply_env(nora_gui *g, int kind);
static int studio_save(nora_gui *g, const char *name);
static int studio_apply(nora_gui *g, int idx);
static int obj_key_insert(nora_gui *g);
static int turntable_create(nora_gui *g, float frames);
static int bake_maps(nora_gui *g, int size, float cage);
static void paint_at(nora_gui *g, cui_vec2 p);
static void cam_anim_apply(nora_gui *g);
static void gui_write_lpe_expr(nora_gui *g);
static void gui_tile_client(nora_gui *g);
static int ensure_built(nora_gui *g) {
    if (g->scene->built) return 0;
    if (nora_scene_build(g->scene) != 0) { logf_(g, "error: scene build failed"); return -1; }
    return 0;
}

static void alloc_frame(nora_gui *g, int w, int h) {
    g->render_w = w;
    g->render_h = h;
    free(g->rgb); free(g->rgba);
    g->rgb = (float *)calloc((size_t)w * h * 3, sizeof(float));
    g->rgba = (unsigned char *)calloc((size_t)w * h * 4, 1);
    g->tex_dirty = 1;
}

static void start_render(nora_gui *g, int kind) {
    nora_settings st;
    stop_render(g);
    if (g->view_mode == VIEW_EDIT) return;   /* the path tracer never runs in Edit mode */
    if (ensure_built(g) != 0) return;        /* rebuilds the BVH after edits */
    base_settings(g, &st);
    if (kind == 1) {   /* realtime ray-traced preview: progressive PT */
        int div = g->preview_scale_idx == 2 ? 1 : g->preview_scale_idx == 1 ? 2 : 3;
        st.integrator = NORA_INT_PT;
        st.width = st.width / div > 16 ? st.width / div : 16;
        st.height = st.height / div > 16 ? st.height / div : 16;
        st.spp = 4096;
        st.time_limit = 0;
        st.max_depth = st.max_depth < 6 ? st.max_depth : 6;
    } else {
        st.bootstrap = st.width * st.height / 4 > 20000 ? st.width * st.height / 4 : 20000;
        if (st.bootstrap > 200000) st.bootstrap = 200000;
    }
    g->render = nora_render_create(g->scene, &st);
    if (!g->render) { logf_(g, "error: cannot create the renderer"); return; }
    g->render_kind = kind;
    alloc_frame(g, st.width, st.height);
    nora_render_start(g->render);
    if (kind == 2)
        logf_(g, "render: %s, %s, %dx%d, %d %s%s", nora_integrator_name(st.integrator), nora_mode_name(st.mode), st.width, st.height, st.spp,
              st.integrator == NORA_INT_MLT || st.integrator == NORA_INT_MMLT ? "mutations/px" : "spp", st.time_limit > 0 ? " (time limited)" : "");
}

static void restart_preview(nora_gui *g) {
    if (g->view_mode == VIEW_EDIT) { g->ed_dirty = 1; return; }
    start_render(g, 1);
    g->cam_pending = 1;
    g->last_cam_change = ntime_now();
}

/* geometry, materials or transforms changed */
static void scene_changed(nora_gui *g) {
    stop_render(g);
    nora_scene_apply_transforms(g->scene);
    nora_scene_invalidate(g->scene);
    if (g->view_mode == VIEW_RENDER) nora_scene_build(g->scene);
    restart_preview(g);
}

/* Material edit: in Render mode with a PT render, re-render only the
 * conservative screen rect of the meshes using the material (expanded for
 * indirect/shadow spill); everything else keeps its samples. Emissive
 * edits and non-PT renders fall back to a full restart. */
static void material_changed(nora_gui *g, int emission_changed) {
    const nora_material *m;
    float mnx = 1e30f, mny = 1e30f, mxx = -1e30f, mxy = -1e30f;
    int i, k, found = 0, x0, y0, x1, y1, mx, my;
    if (g->view_mode != VIEW_RENDER || !g->render || emission_changed ||
        g->sel_mat < 0 || g->sel_mat >= g->scene->nmats) { scene_changed(g); return; }
    m = &g->scene->mats[g->sel_mat];
    if (m->shader >= 0 || v3_maxc(m->emission) * m->emission_strength > 0.0f) { scene_changed(g); return; }
    for (i = 0; i < g->scene->ntris; i++) {
        if (g->scene->tris[i].mat != g->sel_mat) continue;
        if (g->scene->tris[i].mesh >= 0 && g->scene->meshes[g->scene->tris[i].mesh].hidden) continue;
        for (k = 0; k < 3; k++) {
            float px, py;
            if (!nora_project(&g->scene->cam, g->render_w, g->render_h,
                              g->scene->pos[g->scene->tris[i].v[k]], &px, &py, NULL)) {
                scene_changed(g);   /* partly behind the camera: be safe */
                return;
            }
            if (px < mnx) mnx = px;
            if (py < mny) mny = py;
            if (px > mxx) mxx = px;
            if (py > mxy) mxy = py;
            found = 1;
        }
    }
    if (!found) { scene_changed(g); return; }
    mx = (int)(0.30f * (mxx - mnx)) + 8;
    my = (int)(0.30f * (mxy - mny)) + 8;
    x0 = (int)mnx - mx; y0 = (int)mny - my;
    x1 = (int)mxx + mx + 1; y1 = (int)mxy + my + 1;
    if ((double)(x1 - x0) * (y1 - y0) > 0.8 * (double)g->render_w * g->render_h) {
        scene_changed(g);
        return;
    }
    if (nora_render_invalidate_region(g->render, x0, y0, x1, y1) != 0) { scene_changed(g); return; }
    g->cam_pending = 0;   /* do not escalate to a full MLT render */
    g->tex_dirty = 1;
    if (nora_render_resume(g->render) != 0) { scene_changed(g); return; }
    logf_(g, "material edit: re-rendering dirty region %dx%d of %dx%d",
          x1 - x0, y1 - y0, g->render_w, g->render_h);
}

static void watch_update(nora_gui *g);

static void load_env_map(nora_gui *g, const char *path) {
    if (nora_scene_set_env_map(g->scene, path, g->scene->env_intensity, g->scene->env_rotation) != 0) {
        logf_(g, "environment map: cannot load %s", path);
        snprintf(g->err, sizeof g->err, "cannot load environment map %.400s", path);
        return;
    }
    g->scene->env_color = v3_make(0, 0, 0);   /* the map replaces the constant environment */
    logf_(g, "environment map %s (%dx%d)", path,
          g->scene->texs[g->scene->env_tex].w, g->scene->texs[g->scene->env_tex].h);
    scene_changed(g);
    if (g->hot_reload) watch_update(g);
}

static void camera_changed(nora_gui *g) {
    if (g->view_mode == VIEW_EDIT) { cam_to_scene(g); g->ed_dirty = 1; return; }
    stop_render(g);
    cam_to_scene(g);
    restart_preview(g);
}

/* Post-render denoising of the resolved final image (Render panel toggles).
 * Applied after each resolve of a finished/paused final render, so the
 * viewport and Save image both show the denoised result. */
static void apply_denoise(nora_gui *g) {
    size_t np;
    float *alb, *nrm, *dep;
    if (!g->render) return;
    if (g->render_kind == 1) {
        /* realtime preview denoise: guided filter on the resolved frame */
        size_t np;
        float *alb, *nrm, *dep;
        if (!g->preview_denoise) return;
        np = (size_t)g->render_w * g->render_h;
        alb = (float *)malloc(sizeof(float) * 3 * np);
        nrm = (float *)malloc(sizeof(float) * 3 * np);
        dep = (float *)malloc(sizeof(float) * 3 * np);
        if (alb && nrm && dep &&
            nora_render_aovs(g->scene, nora_render_settings(g->render), alb, nrm, dep) == 0)
            nora_denoise_guided(g->rgb, alb, nrm, dep, g->render_w, g->render_h, 1.0f);
        free(alb); free(nrm); free(dep);
        return;
    }
    if (g->render_kind != 2 || nora_render_is_running(g->render)) return;
    if (!g->denoise_guided && !g->denoise_oidn && g->gradient <= 0 &&
        g->display_filter_idx == 0 && !g->ocio_path[0]) return;
    np = (size_t)g->render_w * g->render_h;
    alb = (float *)malloc(sizeof(float) * 3 * np);
    nrm = (float *)malloc(sizeof(float) * 3 * np);
    dep = (float *)malloc(sizeof(float) * 3 * np);
    if (alb && nrm && dep &&
        nora_render_aovs(g->scene, nora_render_settings(g->render), alb, nrm, dep) == 0) {
        if (g->denoise_guided)
            nora_denoise_guided(g->rgb, alb, nrm, dep, g->render_w, g->render_h, 1.0f);
        if (g->denoise_oidn && nora_denoise_oidn(g->rgb, alb, nrm, g->render_w, g->render_h) != 0)
            logf_(g, "OIDN: not compiled in (install OpenImageDenoise and rebuild)");
    }
    free(alb); free(nrm); free(dep);
    if (g->gradient > 0)
        nora_gradient_reconstruct(g->rgb, g->render_w, g->render_h, (float)g->gradient);
    if (g->display_filter_idx > 0) {
        static const char *const kinds[] = { "", "vignette", "grain", "sharpen" };
        nora_display_filter(g->rgb, g->render_w, g->render_h,
                            kinds[g->display_filter_idx], g->display_filter_amt);
    }
    if (g->ocio_path[0] &&
        nora_ocio_apply(g->ocio_path, g->rgb, g->render_w * g->render_h) != 0)
        logf_(g, "OCIO: %s has no usable transform", g->ocio_path);
}

static void update_texture(nora_gui *g, cui_ctx *ui, int force) {
    double now = ntime_now();
    if (!g->render) return;
    if (!force && !g->tex_dirty && (now - g->last_tex_update < 0.25 || !nora_render_is_running(g->render))) return;
    nora_render_resolve(g->render, g->rgb);
    apply_denoise(g);
    nora_image_to_srgb8(g->rgb, g->render_w, g->render_h, g->exposure, (nora_tonemap)g->tonemap_idx, g->rgba);
    if (g->tex) cui_image_destroy(ui, g->tex);
    g->tex = cui_image_create(ui, g->render_w, g->render_h, g->rgba);
    g->tex_w = g->render_w;
    g->tex_h = g->render_h;
    g->last_tex_update = now;
    g->tex_dirty = 0;
}

static int save_image(nora_gui *g, const char *path) {
    if (!g->render || !g->rgb) { logf_(g, "save: nothing rendered yet"); return -1; }
    nora_render_resolve(g->render, g->rgb);
    apply_denoise(g);
    if (nora_write_image(path, g->rgb, g->render_w, g->render_h, g->exposure, (nora_tonemap)g->tonemap_idx) != 0) {
        logf_(g, "save: cannot write %s", path);
        return -1;
    }
    logf_(g, "saved %s (%dx%d)", path, g->render_w, g->render_h);
    return 0;
}

static int pause_render(nora_gui *g) {
    if (!g->render || !nora_render_is_running(g->render)) return -1;
    nora_render_pause(g->render);
    g->cam_pending = 0;
    g->tex_dirty = 1;
    logf_(g, "render paused");
    return 0;
}

static int resume_render(nora_gui *g) {
    int rc;
    if (!g->render || nora_render_is_running(g->render)) return -1;
    if (g->view_mode == VIEW_EDIT) { logf_(g, "resume: switch to Render mode first"); return -1; }
    rc = nora_render_resume(g->render);
    if (rc == 1) { logf_(g, "resume: the render is complete (raise the samples and resume)"); return -1; }
    if (rc == 0) logf_(g, "render resumed");
    return rc;
}

static int save_checkpoint(nora_gui *g, const char *path) {
    char err[512];
    if (!g->render || g->render_kind != 2) { logf_(g, "checkpoint: start a render first"); return -1; }
    if (nora_render_is_running(g->render)) pause_render(g);
    if (nora_render_save_checkpoint(g->render, nora_scene_hash(g->scene), path, err, sizeof err) != 0) {
        logf_(g, "checkpoint: %s", err);
        return -1;
    }
    logf_(g, "saved checkpoint %s", path);
    return 0;
}

static int load_checkpoint(nora_gui *g, const char *path) {
    char err[512];
    nora_render *r;
    const nora_settings *st;
    if (ensure_built(g) != 0) return -1;
    r = nora_render_load_checkpoint(g->scene, nora_scene_hash(g->scene), path, (int)g->threads, err, sizeof err);
    if (!r) { logf_(g, "checkpoint: %s", err); snprintf(g->err, sizeof g->err, "%s", err); return -1; }   /* the current render goes on */
    stop_render(g);
    if (g->view_mode == VIEW_EDIT) { g->view_mode = VIEW_RENDER; logf_(g, "Render mode"); }
    g->render = r;
    g->render_kind = 2;
    g->cam_pending = 0;
    st = nora_render_settings(r);
    settings_to_ui(g, st);
    alloc_frame(g, st->width, st->height);
    logf_(g, "loaded checkpoint %s (%dx%d, %s)", path, st->width, st->height, nora_integrator_name(st->integrator));
    if (nora_render_set_spp(r, (int)g->spp) == 0 && nora_render_can_resume(r)) nora_render_resume(r);
    return 0;
}

/* --------------------------------------------------------------- scene */

static void graphs_reset(nora_gui *g) {
    int i;
    for (i = 0; i < g->ngraphs; i++) ng_free(&g->graphs[i].g);
    free(g->graphs);
    g->graphs = NULL;
    g->ngraphs = 0;
}

static void ensure_graphs(nora_gui *g) {
    int i;
    if (g->ngraphs >= g->scene->nmats) return;
    g->graphs = (mat_graph *)realloc(g->graphs, sizeof(mat_graph) * (size_t)g->scene->nmats);
    for (i = g->ngraphs; i < g->scene->nmats; i++) {
        const nora_material *m = &g->scene->mats[i];
        char err[256];
        ng_init(&g->graphs[i].g);
        g->graphs[i].used = 0;
        /* a material whose shader came from a graph opens that graph */
        if (m->shader >= 0 && m->shader < g->scene->nshaders) {
            const nora_shader_slot *sl = &g->scene->shaders[m->shader];
            if (sl->graph_json && ng_from_json(&g->graphs[i].g, sl->graph_json, err, sizeof err) == 0) { g->graphs[i].used = 1; continue; }
            if (sl->graph_file[0] && ng_load_file(&g->graphs[i].g, sl->graph_file, err, sizeof err) == 0) { g->graphs[i].used = 1; continue; }
        }
        ng_default_graph(&g->graphs[i].g);
    }
    g->ngraphs = g->scene->nmats;
}

static void watch_update(nora_gui *g) {
    g->ndeps = nora_scene_dependencies(g->scene, g->deps, MAX_DEPS);
    nora_watch_set(&g->watch, g->deps, g->ndeps, ntime_now());
}

static void select_material(nora_gui *g, int m);

static int find_mesh(const nora_scene *s, const char *name) {
    int i;
    for (i = 0; i < s->nmeshes; i++) if (!s->meshes[i].hidden && !strcmp(s->meshes[i].name, name)) return i;
    return -1;
}

static void select_mesh(nora_gui *g, int m) {
    if (m < 0 || m >= g->scene->nmeshes || g->scene->meshes[m].hidden) m = -1;
    g->sel_mesh = m;
    g->field_mesh = -2;   /* refresh the numeric fields */
    g->ed_dirty = 1;
    if (m >= 0 && g->scene->meshes[m].tri_count > 0) {
        int mat = g->scene->tris[g->scene->meshes[m].first_tri].mat;
        if (mat >= 0 && mat != g->sel_mat) select_material(g, mat);
    }
}

/* takes ownership of s */
static void set_scene(nora_gui *g, nora_scene *s, const char *arg, int keep_camera) {
    nora_camera cam;
    int had = g->scene != NULL;
    memset(&cam, 0, sizeof cam);
    stop_render(g);
    if (had) cam = g->scene->cam;
    if (g->scene) nora_scene_destroy(g->scene);
    g->scene = s;
    if (had && keep_camera) s->cam = cam;
    if (arg != g->scene_arg) snprintf(g->scene_arg, sizeof g->scene_arg, "%s", arg ? arg : "cornell-glass");
    snprintf(g->scene_file, sizeof g->scene_file, "%s", s->file_path);
    cam_from_scene(g);
    graphs_reset(g);
    ensure_graphs(g);
    g->sel_mat = s->nmats > 0 ? 0 : -1;
    g->sel_mesh = -1;
    g->field_mesh = -2;
    nora_history_clear(&g->hist);
    nora_scene_apply_transforms(s);
    if (g->view_mode == VIEW_RENDER) nora_scene_build(s);
    watch_update(g);
    g->ed_dirty = 1;
}

static int load_scene(nora_gui *g, const char *arg) {
    nora_scene *s;
    nora_settings st;
    int has_st = 0;
    char err[512];
    s = nora_scene_open(arg ? arg : "cornell-glass", &st, &has_st, err, sizeof err);
    if (!s) { logf_(g, "error: %s", err); snprintf(g->err, sizeof g->err, "%s", err); return -1; }
    if (has_st) settings_to_ui(g, &st);
    set_scene(g, s, arg, 0);
    if (g->view_mode == VIEW_RENDER && !s->built) { logf_(g, "error: scene build failed"); return -1; }
    logf_(g, "scene: %s, %d objects, %d triangles, %d materials%s%s", s->name, nora_scene_live_mesh_count(s), s->ntris, s->nmats,
          s->file_path[0] ? " - " : "", s->file_path);
    return 0;
}

static int open_scene(nora_gui *g, const char *path) {
    if (load_scene(g, path) != 0) return -1;
    if (g->sel_mat >= 0) select_material(g, g->sel_mat);
    restart_preview(g);
    return 0;
}

static int import_object(nora_gui *g, const char *path) {
    char err[512];
    int first, n0 = g->scene->nmeshes;
    stop_render(g);
    first = nora_edit_import(&g->hist, g->scene, path, err, sizeof err);
    if (first < 0) { logf_(g, "import: %s", err); snprintf(g->err, sizeof g->err, "%s", err); restart_preview(g); return -1; }
    ensure_graphs(g);
    logf_(g, "imported %s: %d objects", path, g->scene->nmeshes - n0);
    select_mesh(g, first);
    watch_update(g);
    scene_changed(g);
    return 0;
}

static int save_scene(nora_gui *g, const char *path) {
    char err[512];
    nora_settings st;
    base_settings(g, &st);
    if (!path || !path[0]) path = g->scene_file;
    if (!path[0]) { logf_(g, "save: no file name"); return -1; }
    if (nora_scenefile_save(g->scene, &st, path, err, sizeof err) != 0) { logf_(g, "save: %s", err); return -1; }
    snprintf(g->scene_file, sizeof g->scene_file, "%s", g->scene->file_path);
    nora_strlcpy(g->scene_path, path, sizeof g->scene_path);
    watch_update(g);   /* our own write is not a change */
    logf_(g, "saved scene %s", path);
    return 0;
}

static int export_mesh_file(nora_gui *g, const char *path) {
    char err[512];
    int rc = nora_scene_export_mesh(g->scene, path, err, sizeof err);
    if (rc != 0) { logf_(g, "export: %s", err); return -1; }
    g->scene->built = 0;
    if (g->view_mode == VIEW_RENDER && !g->render) nora_scene_build(g->scene);
    logf_(g, "exported %s (transforms baked in)", path);
    return 0;
}

/* copies material settings of a freshly loaded source over same-name materials */
static void refresh_materials(nora_scene *dst, const nora_scene *src) {
    int i;
    for (i = 0; i < src->nmats; i++) {
        int k = nora_scene_find_material(dst, src->mats[i].name);
        nora_material *d;
        const nora_material *m = &src->mats[i];
        if (k < 0) continue;
        d = &dst->mats[k];
        d->type = m->type; d->color = m->color; d->edge_tint = m->edge_tint; d->roughness = m->roughness;
        d->ior = m->ior; d->abbe = m->abbe; d->emission = m->emission; d->emission_strength = m->emission_strength;
        d->two_sided = m->two_sided;
        if (m->color_tex >= 0 && m->color_tex < src->ntexs) {
            char full[1024];
            nora_path_join(src->base_dir, src->texs[m->color_tex].path, full, sizeof full);
            d->color_tex = nora_scene_load_texture(dst, full);
        } else {
            d->color_tex = -1;
        }
    }
}

/* hot reload: rebuild the scene from its files, keeping the selection and camera */
static int reload_scene(nora_gui *g, const char *changed) {
    char err[512], sel[64], dir[1024];
    nora_scene *s = NULL;
    nora_settings st;
    int has_st = 0, i, k, was_rendering = g->render_kind == 2 && g->render && nora_render_is_running(g->render);
    sel[0] = 0;
    if (g->sel_mesh >= 0) snprintf(sel, sizeof sel, "%s", g->scene->meshes[g->sel_mesh].name);
    if (g->scene_file[0] && !strcmp(changed, g->scene_file)) {
        s = nora_scenefile_load(g->scene_file, &st, &has_st, err, sizeof err);
    } else {
        /* a referenced file changed: write the current scene out and read it back, which re-reads
         * every OBJ / OSL / graph file and keeps the transforms and edits */
        char *text;
        nora_settings cur;
        base_settings(g, &cur);
        if (g->scene_file[0]) nora_path_dir(g->scene_file, dir, sizeof dir);
        else nora_path_abs(".", dir, sizeof dir);
        text = nora_scenefile_write_string(g->scene, &cur, dir);
        s = text ? nora_scenefile_read_string(text, dir, NULL, NULL, err, sizeof err) : NULL;
        free(text);
        if (s) {
            snprintf(s->file_path, sizeof s->file_path, "%s", g->scene_file);
            /* edits to an MTL library win over the materials kept in memory */
            for (i = 0; i < s->nsources; i++) {
                int hit = !strcmp(s->sources[i].path, changed);
                for (k = 0; k < s->sources[i].ndeps; k++) if (!strcmp(s->sources[i].deps[k], changed)) hit = 1;
                if (hit && (s->sources[i].kind == NORA_SRC_OBJ || s->sources[i].kind == NORA_SRC_MESH)) {
                    nora_scene *fresh = nora_scene_load_mesh(s->sources[i].path, err, sizeof err);
                    if (fresh) { refresh_materials(s, fresh); nora_scene_destroy(fresh); }
                }
            }
        }
    }
    if (!s) {
        logf_(g, "hot reload: %s (keeping the current scene)", err);
        return -1;
    }
    if (has_st) settings_to_ui(g, &st);
    set_scene(g, s, g->scene_arg, 1);
    cam_to_scene(g);
    if (sel[0]) select_mesh(g, find_mesh(g->scene, sel));
    if (g->sel_mat >= 0) select_material(g, g->sel_mat);
    logf_(g, "hot reload: %s changed, scene reloaded", nora_path_base(changed));
    if (was_rendering) { start_render(g, 2); }
    else restart_preview(g);
    return 0;
}

static void poll_files(nora_gui *g, int force) {
    int changed[8], n;
    if (!g->hot_reload || g->ndeps == 0) return;
    if (force) g->watch.last = -1e30;
    n = nora_watch_poll(&g->watch, ntime_now(), changed, 8);
    if (n > 0) {
        char path[1024];
        snprintf(path, sizeof path, "%s", g->watch.paths[changed[0]]);
        reload_scene(g, path);
    }
}

/* ---------------------------------------------------------- shader graph */

static void regenerate_source(nora_gui *g) {
    char err[256];
    if (g->sel_mat < 0 || g->sel_mat >= g->ngraphs) return;
    if (ng_generate_osl(&g->graphs[g->sel_mat].g, g->src, SRC_CAP, err, sizeof err) != 0) {
        snprintf(g->compile_msg, sizeof g->compile_msg, "graph: %s", err);
        g->compile_ok = 0;
        return;
    }
    g->src_from_graph = 1;
    g->src_needs_check = 1;
    g->src_edit_time = 0;
}

static void check_source(nora_gui *g) {
    char err[512];
    osl_program *p = osl_compile(g->src, err, sizeof err);
    if (p) {
        snprintf(g->compile_msg, sizeof g->compile_msg, "OK: shader '%s', %d instructions, %d parameters", osl_program_name(p),
                 osl_program_instruction_count(p), osl_param_count(p));
        g->compile_ok = 1;
        osl_program_free(p);
    } else {
        snprintf(g->compile_msg, sizeof g->compile_msg, "%s", err);
        g->compile_ok = 0;
    }
    g->src_needs_check = 0;
}

static int assign_source(nora_gui *g) {
    char err[512];
    nora_material *m;
    nora_shader_slot *sl;
    int slot;
    if (g->sel_mat < 0 || g->sel_mat >= g->scene->nmats) return -1;
    stop_render(g);
    m = &g->scene->mats[g->sel_mat];
    if (m->shader >= 0) slot = nora_scene_replace_shader(g->scene, m->shader, g->src, err, sizeof err);
    else slot = nora_scene_add_shader(g->scene, m->name, g->src, err, sizeof err);
    if (slot < 0) {
        snprintf(g->compile_msg, sizeof g->compile_msg, "%s", err);
        g->compile_ok = 0;
        logf_(g, "OSL error: %s", err);
        restart_preview(g);
        return -1;
    }
    m->shader = slot;
    /* remember where the shader came from, for scene files */
    sl = &g->scene->shaders[slot];
    free(sl->graph_json);
    sl->graph_json = NULL;
    sl->file[0] = 0;
    sl->graph_file[0] = 0;
    if (g->src_from_graph) sl->graph_json = ng_to_json(&g->graphs[g->sel_mat].g);
    g->graphs[g->sel_mat].used = g->src_from_graph;
    logf_(g, "assigned OSL shader to material '%s'", m->name);
    watch_update(g);
    scene_changed(g);
    return 0;
}

static void select_material(nora_gui *g, int m) {
    if (m < 0 || m >= g->scene->nmats) return;
    g->sel_mat = m;
    ensure_graphs(g);
    if (g->scene->mats[m].shader >= 0 && !g->graphs[m].used) {
        /* a shader that did not come from the graph: show its source */
        const nora_shader_slot *sl = &g->scene->shaders[g->scene->mats[m].shader];
        snprintf(g->src, SRC_CAP, "%s", sl->source ? sl->source : "");
        g->src_from_graph = 0;
        g->src_needs_check = 1;
    } else {
        regenerate_source(g);
    }
}

/* ---------------------------------------------------------------- edits */

static void set_view_mode(nora_gui *g, int mode) {
    if (mode == g->view_mode) return;
    g->view_mode = mode;
    if (mode == VIEW_EDIT) {
        stop_render(g);          /* no path tracing while editing */
        g->cam_pending = 0;
        g->ed_dirty = 1;
        logf_(g, "Edit mode");
    } else {
        nora_scene_apply_transforms(g->scene);
        nora_scene_invalidate(g->scene);
        if (nora_scene_build(g->scene) != 0) logf_(g, "error: scene build failed");   /* BVH over the edited instances */
        logf_(g, "Render mode: BVH rebuilt (%d nodes)", g->scene->nnodes);
        restart_preview(g);
    }
}

static void after_edit(nora_gui *g) {
    nora_scene_apply_transforms(g->scene);
    g->field_mesh = -2;
    if (g->sel_mesh >= 0 && g->scene->meshes[g->sel_mesh].hidden) g->sel_mesh = -1;
    scene_changed(g);
}

static int do_undo(nora_gui *g) {
    const char *label = NULL;
    stop_render(g);
    if (!nora_history_undo(&g->hist, g->scene, &label)) { logf_(g, "nothing to undo"); restart_preview(g); return -1; }
    logf_(g, "undo: %s", label);
    after_edit(g);
    return 0;
}

static int do_redo(nora_gui *g) {
    const char *label = NULL;
    stop_render(g);
    if (!nora_history_redo(&g->hist, g->scene, &label)) { logf_(g, "nothing to redo"); restart_preview(g); return -1; }
    logf_(g, "redo: %s", label);
    after_edit(g);
    return 0;
}

static int do_delete(nora_gui *g) {
    char name[64];
    if (g->sel_mesh < 0) return -1;
    stop_render(g);
    snprintf(name, sizeof name, "%s", g->scene->meshes[g->sel_mesh].name);
    if (nora_edit_delete(&g->hist, g->scene, g->sel_mesh) != 0) { restart_preview(g); return -1; }
    logf_(g, "deleted %s", name);
    g->sel_mesh = -1;
    after_edit(g);
    return 0;
}

static int do_duplicate(nora_gui *g) {
    int nm;
    if (g->sel_mesh < 0) return -1;
    stop_render(g);
    nm = nora_edit_duplicate(&g->hist, g->scene, g->sel_mesh);
    if (nm < 0) { restart_preview(g); return -1; }
    logf_(g, "duplicated %s as %s", g->scene->meshes[g->sel_mesh].name, g->scene->meshes[nm].name);
    g->sel_mesh = nm;
    after_edit(g);
    return 0;
}

/* a transform typed into Properties; consecutive edits of one object within a second are one undo step */
static void field_transform(nora_gui *g, const nora_xform *x) {
    nora_history *h = &g->hist;
    double now = ntime_now();
    int m = g->sel_mesh;
    if (m < 0) return;
    if (h->pos == h->n && h->n > 0 && h->ops[h->n - 1].kind == NORA_EDIT_TRANSFORM && h->ops[h->n - 1].mesh == m &&
        !strcmp(h->ops[h->n - 1].label, "Edit transform") && now - g->last_field_edit < 1.0) {
        nora_xform_set(&g->scene->meshes[m], x);
        h->ops[h->n - 1].after = *x;
    } else {
        nora_edit_transform(h, g->scene, m, x, "Edit transform");
    }
    g->last_field_edit = now;
    stop_render(g);
    nora_scene_apply_transforms(g->scene);
    scene_changed(g);
}

static int set_transform_cmd(nora_gui *g, int what, v3 v) {
    nora_xform x;
    if (g->sel_mesh < 0) return -1;
    nora_xform_get(&g->scene->meshes[g->sel_mesh], &x);
    if (what == 0) x.translate = v;
    else if (what == 1) { x.euler_deg = v; x.rot = quat_from_euler_deg(v); }
    else x.scale = v;
    stop_render(g);
    nora_edit_transform(&g->hist, g->scene, g->sel_mesh, &x, what == 0 ? "Move" : (what == 1 ? "Rotate" : "Scale"));
    g->field_mesh = -2;
    scene_changed(g);
    return 0;
}

/* ---------------------------------------------------------------- gizmo */

static cui_vec2 to_canvas(nora_gui *g, float px, float py) {
    cui_vec2 v;
    v.x = g->vp_rect.x + px * (g->vp_rect.w / (float)(g->ed_w > 0 ? g->ed_w : 1));
    v.y = g->vp_rect.y + py * (g->vp_rect.h / (float)(g->ed_h > 0 ? g->ed_h : 1));
    return v;
}

static int project(nora_gui *g, v3 p, cui_vec2 *out) {
    float px, py;
    if (g->ed_w <= 0 || g->ed_h <= 0) return 0;
    if (!nora_project(&g->scene->cam, g->ed_w, g->ed_h, p, &px, &py, NULL)) return 0;
    *out = to_canvas(g, px, py);
    return 1;
}

static void gizmo_update_geo(nora_gui *g) {
    gizmo_geo *z = &g->giz;
    const nora_mesh *m;
    v3 c;
    int a, k;
    z->valid = 0;
    if (g->view_mode != VIEW_EDIT || g->sel_mesh < 0 || g->ed_w <= 0) return;
    m = &g->scene->meshes[g->sel_mesh];
    c = nora_mesh_center(m);
    z->world_len = 0.16f * v3_len(v3_sub(c, g->scene->cam.pos)) * tanf(0.5f * g->scene->cam.vfov_deg * NORA_PI / 180.0f) * 2.0f;
    if (!project(g, c, &z->center)) return;
    for (a = 0; a < 3; a++) {
        v3 ax = v3_make(a == 0, a == 1, a == 2);
        if (g->gizmo_mode == GIZMO_SCALE) ax = quat_rotate(m->rot, ax);   /* scale acts along the object's own axes */
        z->axis[a] = ax;
        if (!project(g, v3_add(c, v3_scale(ax, z->world_len)), &z->tip[a])) return;
        {
            v3 t, b;
            onb_from(ax, &t, &b);
            for (k = 0; k < RING_PTS; k++) {
                float ang = 2.0f * NORA_PI * (float)k / (float)RING_PTS;
                v3 p = v3_add(c, v3_scale(v3_add(v3_scale(t, cosf(ang)), v3_scale(b, sinf(ang))), z->world_len * 0.9f));
                if (!project(g, p, &z->ring[a][k])) z->ring[a][k] = z->center;
            }
        }
    }
    z->valid = 1;
}

static float seg_dist(cui_vec2 p, cui_vec2 a, cui_vec2 b) {
    float dx = b.x - a.x, dy = b.y - a.y, l2 = dx * dx + dy * dy, t;
    t = l2 > 0 ? ((p.x - a.x) * dx + (p.y - a.y) * dy) / l2 : 0;
    t = nclampf(t, 0, 1);
    dx = a.x + t * dx - p.x;
    dy = a.y + t * dy - p.y;
    return sqrtf(dx * dx + dy * dy);
}

static int gizmo_hit(nora_gui *g, cui_vec2 p) {
    const gizmo_geo *z = &g->giz;
    int a, k, best = -1;
    float bd = 8.0f;
    if (!z->valid) return -1;
    for (a = 0; a < 3; a++) {
        float d = NORA_INFF;
        if (g->gizmo_mode == GIZMO_ROTATE) {
            for (k = 0; k < RING_PTS; k++) d = fminf(d, seg_dist(p, z->ring[a][k], z->ring[a][(k + 1) % RING_PTS]));
        } else {
            d = seg_dist(p, z->center, z->tip[a]);
        }
        if (d < bd) { bd = d; best = a; }
    }
    return best;
}

static void gizmo_begin(nora_gui *g, int axis, cui_vec2 p) {
    g->giz_drag = axis;
    g->giz_press = p;
    nora_xform_get(&g->scene->meshes[g->sel_mesh], &g->giz_start);
}

static void gizmo_drag(nora_gui *g, cui_vec2 p) {
    const gizmo_geo *z = &g->giz;
    nora_mesh *m = &g->scene->meshes[g->sel_mesh];
    int a = g->giz_drag;
    nora_xform x = g->giz_start;
    float ax = z->tip[a].x - z->center.x, ay = z->tip[a].y - z->center.y, l2 = ax * ax + ay * ay;
    float dx = p.x - g->giz_press.x, dy = p.y - g->giz_press.y;
    if (g->gizmo_mode == GIZMO_MOVE) {
        float t = l2 > 1e-3f ? (dx * ax + dy * ay) / l2 : 0.0f;
        x.translate = v3_add(g->giz_start.translate, v3_scale(z->axis[a], t * z->world_len));
    } else if (g->gizmo_mode == GIZMO_SCALE) {
        float t = l2 > 1e-3f ? (dx * ax + dy * ay) / l2 : 0.0f, f = fmaxf(0.01f, 1.0f + t);
        if (a == 0) x.scale.x *= f; else if (a == 1) x.scale.y *= f; else x.scale.z *= f;
    } else {
        float a0 = atan2f(g->giz_press.y - z->center.y, g->giz_press.x - z->center.x);
        float a1 = atan2f(p.y - z->center.y, p.x - z->center.x);
        float ang = a1 - a0;
        v3 f, r, u;
        nora_camera_basis(&g->scene->cam, &f, &r, &u);
        /* screen y points down: the object follows the mouse around the ring */
        if (v3_dot(z->axis[a], f) < 0.0f) ang = -ang;
        x.rot = quat_normalize(quat_mul(quat_axis_angle(z->axis[a], ang), g->giz_start.rot));
        x.euler_deg = quat_to_euler_deg(x.rot);
    }
    nora_xform_set(m, &x);
    nora_scene_apply_transforms(g->scene);
    g->field_mesh = -2;
    g->ed_dirty = 1;
}

static void gizmo_end(nora_gui *g) {
    nora_xform now;
    static const char *const labels[3] = { "Move", "Rotate", "Scale" };
    if (g->giz_drag < 0) return;
    nora_xform_get(&g->scene->meshes[g->sel_mesh], &now);
    nora_history_push_transform(&g->hist, g->sel_mesh, &g->giz_start, &now, labels[g->gizmo_mode]);
    g->giz_drag = -1;
    g->scene->built = 0;
}

/* picks the object under canvas point p: ID buffer in Edit mode, a BVH ray in Render mode */
static int pick_at(nora_gui *g, cui_vec2 p) {
    float u = (p.x - g->vp_rect.x) / (g->vp_rect.w > 0 ? g->vp_rect.w : 1);
    float v = (p.y - g->vp_rect.y) / (g->vp_rect.h > 0 ? g->vp_rect.h : 1);
    if (u < 0 || v < 0 || u >= 1 || v >= 1) return -1;
    if (g->view_mode == VIEW_EDIT) {
        int x = (int)(u * g->ed_w), y = (int)(v * g->ed_h);
        if (!g->ed_ids || x < 0 || y < 0 || x >= g->ed_w || y >= g->ed_h) return -1;
        return g->ed_ids[(size_t)y * g->ed_w + x];
    } else {
        /* the render is letterboxed into the canvas at its own aspect */
        float s, ix, iy;
        nora_hit hit;
        ray3 ray = {0};
        int w = (int)g->width, h = (int)g->height;
        if (ensure_built(g) != 0) return -1;
        s = fminf(g->vp_rect.w / (float)w, g->vp_rect.h / (float)h);
        ix = (p.x - (g->vp_rect.x + (g->vp_rect.w - w * s) * 0.5f)) / s;
        iy = (p.y - (g->vp_rect.y + (g->vp_rect.h - h * s) * 0.5f)) / s;
        if (ix < 0 || iy < 0 || ix >= w || iy >= h) return -1;
        ray = nora_camera_ray(&g->scene->cam, w, h, ix, iy, 0.5f, 0.5f);
        if (!nora_intersect(g->scene, &ray, &hit)) return -1;
        return g->scene->tris[hit.tri].mesh;
    }
}

/* Blender modal transform: G grab / R rotate / S scale, mouse moves,
 * click or Enter confirms, Esc/right-click cancels. X/Y/Z constrain axis. */
static int modal_axis;
static void modal_begin(nora_gui *g, int mode, cui_vec2 p) {
    if (g->sel_mesh < 0) return;
    g->modal = mode;
    modal_axis = -1;
    g->modal_press = p;
    g->gizmo_mode = mode - 1;
    nora_xform_get(&g->scene->meshes[g->sel_mesh], &g->modal_start);
}
static void modal_update(nora_gui *g, cui_vec2 p) {
    nora_mesh *m = &g->scene->meshes[g->sel_mesh];
    nora_xform x = g->modal_start;
    float dx = p.x - g->modal_press.x, dy = p.y - g->modal_press.y;
    v3 f, r, u;
    nora_camera_basis(&g->scene->cam, &f, &r, &u);
    if (g->modal == 1) {
        float k = g->dist * 0.0016f;
        v3 d = v3_add(v3_scale(r, dx * k), v3_scale(u, -dy * k));
        if (modal_axis == 0) d = v3_make(d.x, 0, 0);
        else if (modal_axis == 1) d = v3_make(0, d.y, 0);
        else if (modal_axis == 2) d = v3_make(0, 0, d.z);
        x.translate = v3_add(g->modal_start.translate, d);
    } else if (g->modal == 2) {
        float ang = dx * 0.01f;
        v3 axis = modal_axis == 0 ? v3_make(1,0,0) : modal_axis == 1 ? v3_make(0,1,0)
                : modal_axis == 2 ? v3_make(0,0,1) : f;
        x.rot = quat_normalize(quat_mul(quat_axis_angle(axis, ang), g->modal_start.rot));
        x.euler_deg = quat_to_euler_deg(x.rot);
    } else if (g->modal == 3) {
        float s = fmaxf(0.01f, 1.0f + dx * 0.005f);
        if (modal_axis == 0) x.scale.x *= s;
        else if (modal_axis == 1) x.scale.y *= s;
        else if (modal_axis == 2) x.scale.z *= s;
        else x.scale = v3_scale(x.scale, s);
    }
    nora_xform_set(m, &x);
    nora_scene_apply_transforms(g->scene);
    g->field_mesh = -2;
    g->ed_dirty = 1;
}
static void modal_end(nora_gui *g, int confirm) {
    static const char *const labels[3] = { "Grab", "Rotate", "Scale" };
    if (!g->modal) return;
    if (confirm) {
        nora_xform now;
        nora_xform_get(&g->scene->meshes[g->sel_mesh], &now);
        nora_history_push_transform(&g->hist, g->sel_mesh, &g->modal_start, &now, labels[g->modal - 1]);
        scene_changed(g);
    } else {
        nora_xform_set(&g->scene->meshes[g->sel_mesh], &g->modal_start);
        nora_scene_apply_transforms(g->scene);
        g->ed_dirty = 1;
    }
    g->modal = 0;
}

static void update_raster(nora_gui *g, cui_ctx *ui) {
    int w = (int)(g->vp_rect.w * g->ed_scale), h = (int)(g->vp_rect.h * g->ed_scale);
    nora_raster_opts o;
    if (g->view_mode != VIEW_EDIT) return;
    if (w < 16) w = 16;
    if (h < 16) h = 16;
    if (w > 2048) w = 2048;
    if (h > 2048) h = 2048;
    if (w != g->ed_w || h != g->ed_h) {
        free(g->ed_rgba); free(g->ed_depth); free(g->ed_ids);
        nora_viewport_destroy(g->vp); g->vp = NULL;
        g->ed_rgba = (unsigned char *)malloc((size_t)w * h * 4);
        g->ed_depth = (float *)malloc(sizeof(float) * (size_t)w * h);
        g->ed_ids = (int *)malloc(sizeof(int) * (size_t)w * h);
        g->ed_w = w; g->ed_h = h;
        g->ed_dirty = 1;
    }
    if (!g->ed_dirty || !g->ed_rgba) return;
    /* ed_dirty == 1: scene/camera/options changed, restart TAA.
     * ed_dirty == 2: TAA accumulation frame, keep going until converged. */
    if (g->ed_dirty == 1 && g->vp) nora_viewport_reset(g->vp);
    memset(&o, 0, sizeof o);
    o.wireframe = g->wireframe || g->shading_mode == 0;
    o.fast_navigate = g->fast_navigate;
    o.navigating = g->dragging || g->view_anim || g->anim_playing;
    o.selected = g->sel_mesh;
    o.effects = g->shading_mode == 2
        ? (NORA_FX_SHADOW | NORA_FX_AO | NORA_FX_SSR | NORA_FX_BLOOM | NORA_FX_TAA | NORA_FX_GI)
        : (g->fx_shadow ? NORA_FX_SHADOW : 0) | (g->fx_ao ? NORA_FX_AO : 0) |
          (g->fx_ssr ? NORA_FX_SSR : 0) | (g->fx_bloom ? NORA_FX_BLOOM : 0) |
          (g->fx_taa ? NORA_FX_TAA : 0);
    if (!o.effects) o.effects = NORA_FX_NONE;   /* 0 would mean "all" */
    if (!g->vp) g->vp = nora_viewport_create();
    {
        double t0 = ntime_now();
        nora_viewport_render(g->vp, g->scene, &g->scene->cam, w, h, &o, g->ed_rgba, g->ed_depth, g->ed_ids);
        g->ed_ms = (ntime_now() - t0) * 1000.0;
    }
    if (g->ed_tex) cui_image_destroy(ui, g->ed_tex);
    g->ed_tex = cui_image_create(ui, w, h, g->ed_rgba);
    g->ed_dirty = (g->fx_taa && g->vp && nora_viewport_frames(g->vp) < 16) ? 2 : 0;
}

/* ------------------------------------------------------------- creation */

nora_gui *nora_gui_create(const char *scene, const nora_gui_host *host) {
    nora_gui *g = (nora_gui *)calloc(1, sizeof *g);
    int i;
    if (!g) return NULL;
    if (host) g->host = *host;
    nmutex_init(&g->log.mu);
    g_log_target = g;
    nora_set_log(gui_log_fn, g);
    spectrum_init();
    g->src = (char *)calloc(SRC_CAP, 1);
    g->mode_idx = 0;
    g->integrator_idx = 0;
    g->p_large = 0.3f;
    g->sigma = 0.005f;
    g->spp = 256;
    g->time_limit = 0;
    g->threads = 0;
    g->max_depth = 10;
    g->width = 512;
    g->height = 512;
    g->auto_mlt = true;
    g->embree = true;
    g->bootstrap = 100000; g->chains = 64; g->seed = 0; g->shutter = 0;
    g->display_filter_amt = 0.5f;
    g->sky_elev = 45; g->sky_azim = 0; g->sky_turb = 2;
    g->tiles_nx = 2; g->tiles_ny = 2; g->frame_start = 1; g->frame_end = 1;
    g->subdiv_levels = 1; g->scatter_count = 100; g->scatter_radius = 5;
    g->paint_tex = -1; g->brush_color = v3_make(1,0,0); g->brush_size = 24; g->brush_opacity = 0.8;
    g->inst_count_x = 5; g->inst_count_z = 5; g->inst_spacing = 2;
    g->sel_light = -1;
    snprintf(g->aov_prefix, sizeof g->aov_prefix, "nora_aov");
    g->tile_port = 7357;
    snprintf(g->tile_host, sizeof g->tile_host, "127.0.0.1:7357");
    snprintf(g->lpe_expr, sizeof g->lpe_expr, "C<RD>.*L");
    snprintf(g->lpe_file, sizeof g->lpe_file, "nora_lpe.pfm");
    g->anim_fps = 24.0;
    g->exposure = 0.0f;
    g->view_mode = VIEW_EDIT;
    g->shading_mode = 1;
    g->show_grid = true;
    g->orbit_selection = true;
    g->fast_navigate = 1;
    g->ed_scale = 1.0f;   /* solid editor by default; realtime/render is opt-in */
    g->gizmo_mode = GIZMO_MOVE;
    g->giz_drag = -1;
    g->giz_hover = -1;
    g->hot_reload = true;
    g->fx_shadow = g->fx_ao = g->fx_ssr = g->fx_bloom = g->fx_taa = false;   /* solid shading by default */
    g->add_type = ng_type_by_id("diffuse");
    nora_history_init(&g->hist);
    nora_watch_init(&g->watch, 0.5);
    snprintf(g->save_path, sizeof g->save_path, "nora_render.png");
    snprintf(g->graph_path, sizeof g->graph_path, "graph.json");
    snprintf(g->scene_path, sizeof g->scene_path, "scene.nora");
    snprintf(g->import_path, sizeof g->import_path, "model.obj");
    snprintf(g->export_path, sizeof g->export_path, "export.obj");
    snprintf(g->env_path, sizeof g->env_path, "sky.hdr");
    snprintf(g->ckpt_path, sizeof g->ckpt_path, "render.nrck");
    for (i = 0; i < PANEL_COUNT; i++) g->open[i] = true;
    layouts_load(g);
    logf_(g, "Nora 0.2.0 - Metropolis light transport, RGB and spectral");
    if (load_scene(g, scene) != 0 && load_scene(g, "cornell-glass") != 0) { nora_gui_destroy(g); return NULL; }
    select_material(g, 0);
    g->ed_dirty = 1;   /* solid viewport; no path tracing until Render mode */
    g->last_cam_change = ntime_now();
    return g;
}

void nora_gui_destroy(nora_gui *g) {
    if (!g) return;
    stop_render(g);
    nora_tile_server_stop(g->tile_server);
    nora_set_log(NULL, NULL);
    if (g_log_target == g) g_log_target = NULL;
    graphs_reset(g);
    if (g->scene) nora_scene_destroy(g->scene);
    nora_history_free(&g->hist);
    nora_watch_free(&g->watch);
    free(g->rgb); free(g->rgba); free(g->src);
    free(g->ed_rgba); free(g->ed_depth); free(g->ed_ids);
    nora_viewport_destroy(g->vp);
    nmutex_destroy(&g->log.mu);
    free(g);
}

int nora_gui_is_rendering(nora_gui *g) { return g && g->render && nora_render_is_running(g->render); }
float nora_gui_progress(nora_gui *g) { return g && g->render ? nora_render_progress(g->render) : 0.0f; }
const char *nora_gui_last_error(nora_gui *g) { return g ? g->err : ""; }
nora_scene *nora_gui_scene(nora_gui *g) { return g ? g->scene : NULL; }
int nora_gui_selected_object(nora_gui *g) { return g ? g->sel_mesh : -1; }
int nora_gui_view_mode(nora_gui *g) { return g ? g->view_mode : 0; }
int nora_gui_layout_count(nora_gui *g) { return g ? g->nlayouts : 0; }
const char *nora_gui_active_layout(nora_gui *g) {
    return g && g->active_layout >= 0 && g->active_layout < g->nlayouts
               ? g->layouts[g->active_layout].name : "";
}
int nora_gui_panel_open(nora_gui *g, const char *name) {
    int i = g && name ? panel_index(name) : -1;
    return i >= 0 && g->open[i] ? 1 : 0;
}
int nora_gui_is_paused(nora_gui *g) { return g && g->render && nora_render_is_paused(g->render); }
int nora_gui_render_samples(nora_gui *g, long long *samples) {
    nora_render_stats rs;
    if (!g || !g->render) return -1;
    nora_render_get_stats(g->render, &rs);
    *samples = (long long)rs.samples;
    return 0;
}
int nora_gui_viewport_rect(nora_gui *g, float *x, float *y, float *w, float *h) {
    if (!g || g->vp_rect.w <= 0) return -1;
    *x = g->vp_rect.x; *y = g->vp_rect.y; *w = g->vp_rect.w; *h = g->vp_rect.h;
    return 0;
}
int nora_gui_project(nora_gui *g, int mesh, float *x, float *y) {
    cui_vec2 p;
    if (!g || mesh < 0 || mesh >= g->scene->nmeshes || !project(g, nora_mesh_center(&g->scene->meshes[mesh]), &p)) return -1;
    *x = p.x; *y = p.y;
    return 0;
}
int nora_gui_gizmo_handle(nora_gui *g, int axis, float *x, float *y) {
    if (!g || !g->giz.valid || axis < 0 || axis > 2) return -1;
    if (g->gizmo_mode == GIZMO_ROTATE) { *x = g->giz.ring[axis][RING_PTS / 8].x; *y = g->giz.ring[axis][RING_PTS / 8].y; }
    else { *x = 0.25f * g->giz.center.x + 0.75f * g->giz.tip[axis].x; *y = 0.25f * g->giz.center.y + 0.75f * g->giz.tip[axis].y; }
    return 0;
}

static int parse_v3(const char *s, v3 *v) { return sscanf(s, "%f %f %f", &v->x, &v->y, &v->z) == 3 ? 0 : -1; }

int nora_gui_command(nora_gui *g, const char *cmd) {
    char a[512];
    int x, y;
    float fx, fy;
    v3 v;
    if (!g || !cmd) return -1;
    if (!strcmp(cmd, "render")) { g->cam_pending = 0; if (g->view_mode == VIEW_EDIT) set_view_mode(g, VIEW_RENDER); start_render(g, 2); return g->render ? 0 : -1; }
    if (!strcmp(cmd, "stop")) { if (g->render) nora_render_request_stop(g->render); return 0; }
    if (!strcmp(cmd, "pause")) return pause_render(g);
    if (!strcmp(cmd, "resume")) return resume_render(g);
    if (!strcmp(cmd, "preview")) { start_render(g, 1); return 0; }
    if (!strcmp(cmd, "assign")) return assign_source(g);
    if (!strcmp(cmd, "undo")) return do_undo(g);
    if (!strcmp(cmd, "redo")) return do_redo(g);
    if (!strcmp(cmd, "delete")) return do_delete(g);
    if (!strcmp(cmd, "duplicate")) return do_duplicate(g);
    if (!strcmp(cmd, "poll")) { poll_files(g, 1); return 0; }
    if (!strcmp(cmd, "view edit")) { set_view_mode(g, VIEW_EDIT); return 0; }
    if (!strcmp(cmd, "view render")) { set_view_mode(g, VIEW_RENDER); return 0; }
    if (!strcmp(cmd, "wireframe on") || !strcmp(cmd, "wireframe off")) { g->wireframe = !strcmp(cmd, "wireframe on"); g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "hotreload on") || !strcmp(cmd, "hotreload off")) { g->hot_reload = !strcmp(cmd, "hotreload on"); if (g->hot_reload) watch_update(g); return 0; }
    if (!strcmp(cmd, "gizmo move")) { g->gizmo_mode = GIZMO_MOVE; return 0; }
    if (!strcmp(cmd, "gizmo rotate")) { g->gizmo_mode = GIZMO_ROTATE; return 0; }
    if (!strcmp(cmd, "gizmo scale")) { g->gizmo_mode = GIZMO_SCALE; return 0; }
    if (!strncmp(cmd, "matcolor ", 9) && parse_v3(cmd + 9, &v) == 0) {
        if (g->sel_mat < 0 || g->sel_mat >= g->scene->nmats) return -1;
        g->scene->mats[g->sel_mat].color = v;
        material_changed(g, 0);
        return 0;
    }
    if (!strncmp(cmd, "move ", 5) && parse_v3(cmd + 5, &v) == 0) return set_transform_cmd(g, 0, v);
    if (!strncmp(cmd, "rotate ", 7) && parse_v3(cmd + 7, &v) == 0) return set_transform_cmd(g, 1, v);
    if (!strncmp(cmd, "scale ", 6) && parse_v3(cmd + 6, &v) == 0) return set_transform_cmd(g, 2, v);
    if (sscanf(cmd, "mode %511s", a) == 1) { g->mode_idx = !strcmp(a, "spectral"); return 0; }
    if (sscanf(cmd, "integrator %511s", a) == 1) { g->integrator_idx = !strcmp(a, "pt") ? 1 : !strcmp(a, "bdpt") ? 2 : !strcmp(a, "mmlt") ? 3 : 0; return 0; }
    if (!strncmp(cmd, "feature ", 8)) {
        char name[64], onoff[16];
        bool *slot = NULL;
        if (sscanf(cmd + 8, "%63s %15s", name, onoff) != 2) return -1;
        if (!strcmp(name, "guiding")) slot = &g->guiding;
        else if (!strcmp(name, "sms")) slot = &g->sms;
        else if (!strcmp(name, "sobol")) slot = &g->sobol;
        else if (!strcmp(name, "adaptive")) slot = &g->adaptive;
        else if (!strcmp(name, "restir")) slot = &g->restir;
        else if (!strcmp(name, "embree")) slot = &g->embree;
        else if (!strcmp(name, "oidn")) slot = &g->denoise_oidn;
        else if (!strcmp(name, "denoise")) slot = &g->denoise_guided;
        if (!slot) return -1;
        *slot = !strcmp(onoff, "on");
        g->tex_dirty = 1;
        return 0;
    }
    if (!strncmp(cmd, "tileserver ", 11)) {
        if (!strcmp(cmd + 11, "stop")) { if (g->tile_server) gui_tile_server_toggle(g); return 0; }
        if (sscanf(cmd + 11, "%d", &x) == 1) {
            g->tile_port = x;
            if (!g->tile_server) gui_tile_server_toggle(g);
            return g->tile_server ? 0 : -1;
        }
        return -1;
    }
    if (sscanf(cmd, "tileclient %511s", a) == 1) {
        snprintf(g->tile_host, sizeof g->tile_host, "%s", a);
        gui_tile_client(g);
        return 0;
    }
    {
        int cx, cz; float sp;
        if (sscanf(cmd, "distribute %d %d %f", &cx, &cz, &sp) == 3 && g->sel_mesh >= 0) {
            nora_scene_distribute_instances(g->scene, g->sel_mesh, cx, cz, sp);
            scene_changed(g);
            return 0;
        }
    }
    if (!strncmp(cmd, "preview scale ", 14)) {
        g->preview_scale_idx = atoi(cmd + 14);
        if (g->preview_scale_idx < 0) g->preview_scale_idx = 0;
        if (g->preview_scale_idx > 2) g->preview_scale_idx = 2;
        restart_preview(g);
        return 0;
    }
    if (!strcmp(cmd, "preview denoise on")) { g->preview_denoise = 1; g->tex_dirty = 1; return 0; }
    if (!strcmp(cmd, "preview denoise off")) { g->preview_denoise = 0; g->tex_dirty = 1; return 0; }
    {
        int pi;
        if (sscanf(cmd, "preset %d", &pi) == 1) return lib_apply_preset(g, pi);
        if (sscanf(cmd, "envpreset %d", &pi) == 1) return lib_apply_env(g, pi);
    }
    if (!strncmp(cmd, "studio save", 11)) return studio_save(g, cmd[11] == ' ' ? cmd + 12 : "");
    {
        int si;
        if (sscanf(cmd, "studio apply %d", &si) == 1) return studio_apply(g, si);
    }
    if (!strcmp(cmd, "objkey")) return obj_key_insert(g);
    if (!strcmp(cmd, "turntable")) return turntable_create(g, 96);
    if (!strcmp(cmd, "bake maps")) return bake_maps(g, 512, 0.5f);
    if (!strcmp(cmd, "paint on")) { g->paint_mode = 1; return 0; }
    if (!strcmp(cmd, "paint off")) { g->paint_mode = 0; return 0; }
    if (!strcmp(cmd, "fastnav on")) { g->fast_navigate = 1; g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "fastnav off")) { g->fast_navigate = 0; g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "camkey")) {
        nora_cam_key_set(g->scene, (float)g->anim_frame, &g->scene->cam, g->anim_ease);
        return 0;
    }
    if (sscanf(cmd, "camframe %lf", &g->anim_frame) == 1) { cam_anim_apply(g); return 0; }
    if (!strcmp(cmd, "camplay")) { g->anim_playing = 1; g->anim_last = 0.0; return 0; }
    if (!strcmp(cmd, "campause")) { g->anim_playing = 0; return 0; }
    if (!strcmp(cmd, "profile on")) { g->profile = true; return 0; }
    if (!strcmp(cmd, "profile off")) { g->profile = false; return 0; }
    if (sscanf(cmd, "lpepass %511s %511s", a, g->lpe_file) == 2) {
        snprintf(g->lpe_expr, sizeof g->lpe_expr, "%s", a);
        gui_write_lpe_expr(g);
        return 0;
    }
    if (!strcmp(cmd, "denoise oidn on")) { g->denoise_oidn = true; g->tex_dirty = 1; return 0; }
    if (!strcmp(cmd, "denoise oidn off")) { g->denoise_oidn = false; g->tex_dirty = 1; return 0; }
    if (!strcmp(cmd, "denoise guided on")) { g->denoise_guided = true; g->tex_dirty = 1; return 0; }
    if (!strcmp(cmd, "denoise guided off")) { g->denoise_guided = false; g->tex_dirty = 1; return 0; }
    if (sscanf(cmd, "spp %d", &x) == 1) { g->spp = x; if (g->render && !nora_render_is_running(g->render)) nora_render_set_spp(g->render, x); return 0; }
    if (sscanf(cmd, "size %d %d", &x, &y) == 2) { g->width = x; g->height = y; return 0; }
    if (sscanf(cmd, "selectobj %511[^\n]", a) == 1) { int m = find_mesh(g->scene, a); if (m < 0) return -1; select_mesh(g, m); return 0; }
    if (sscanf(cmd, "select %511[^\n]", a) == 1) {
        int m = nora_scene_find_material(g->scene, a);
        if (m < 0) return -1;
        select_material(g, m);
        return 0;
    }
    if (sscanf(cmd, "graph %511[^\n]", a) == 1) {
        if (g->sel_mat < 0) return -1;
        if (!strcmp(a, "default")) ng_default_graph(&g->graphs[g->sel_mat].g);
        else if (ng_load_file(&g->graphs[g->sel_mat].g, a, g->err, sizeof g->err) != 0) return -1;
        regenerate_source(g);
        return 0;
    }
    if (sscanf(cmd, "open %511[^\n]", a) == 1) return open_scene(g, a);
    if (sscanf(cmd, "import %511[^\n]", a) == 1) return import_object(g, a);
    if (sscanf(cmd, "savescene %511[^\n]", a) == 1) return save_scene(g, a);
    if (!strcmp(cmd, "savescene")) return save_scene(g, NULL);
    if (sscanf(cmd, "exportobj %511[^\n]", a) == 1) return export_mesh_file(g, a);
    if (sscanf(cmd, "export %511[^\n]", a) == 1) return export_mesh_file(g, a);
    if (!strncmp(cmd, "camera pos ", 11) && parse_v3(cmd + 11, &v) == 0) {
        g->scene->cam.pos = v; cam_from_scene(g); camera_changed(g); return 0;
    }
    if (!strncmp(cmd, "camera target ", 14) && parse_v3(cmd + 14, &v) == 0) {
        g->scene->cam.target = v; cam_from_scene(g); camera_changed(g); return 0;
    }
    if (!strncmp(cmd, "camera up ", 10) && parse_v3(cmd + 10, &v) == 0) {
        if (v3_len(v) <= 0) return -1;
        g->scene->cam.up = v3_norm(v); camera_changed(g); return 0;
    }
    if (sscanf(cmd, "camera fov %f", &fx) == 1) {
        if (fx <= 1.0f || fx >= 179.0f) return -1;
        g->scene->cam.vfov_deg = fx; camera_changed(g); return 0;
    }
    if (sscanf(cmd, "camera aperture %f", &fx) == 1) {
        if (fx < 0.0f) return -1;
        g->scene->cam.aperture = fx; camera_changed(g); return 0;
    }
    if (sscanf(cmd, "camera focus %f", &fx) == 1) {
        if (fx < 0.0f) return -1;
        g->scene->cam.focus_dist = fx; camera_changed(g); return 0;
    }
    if (!strcmp(cmd, "camera frame")) {
        nora_scene_frame_camera(g->scene); cam_from_scene(g); camera_changed(g); return 0;
    }
    if (sscanf(cmd, "layout apply %511[^\n]", a) == 1) return layout_apply(g, a);
    if (sscanf(cmd, "layout add %511[^\n]", a) == 1) return layout_add_current(g, a);
    if (sscanf(cmd, "layout remove %511[^\n]", a) == 1) return layout_remove(g, a);
    if (!strcmp(cmd, "layout update")) return layout_update_current(g);
    if (!strcmp(cmd, "layout reset")) return layout_apply(g, "Default");
    if (!strcmp(cmd, "layout duplicate")) return layout_duplicate(g);
    if (sscanf(cmd, "layout rename %511[^\n]", a) == 1) return layout_rename(g, a);
    if (!strcmp(cmd, "layout move left")) return layout_move(g, -1);
    if (!strcmp(cmd, "layout move right")) return layout_move(g, 1);
    if (!strcmp(cmd, "maximize")) { toggle_maximize(g); return 0; }
    if (!strcmp(cmd, "shading wireframe")) { g->shading_mode = 0; g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "shading solid")) { g->shading_mode = 1; g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "shading material") || !strcmp(cmd, "shading lookdev")) { g->shading_mode = 2; g->ed_dirty = 1; return 0; }
    if (!strcmp(cmd, "grid on") || !strcmp(cmd, "grid off")) { g->show_grid = !strcmp(cmd, "grid on"); g->ed_dirty = 1; return 0; }
    if (sscanf(cmd, "panel %511[^\n]", a) == 1) {
        char *sp = strrchr(a, ' ');
        int pi;
        if (!sp) return -1;
        *sp = 0;
        pi = panel_index(a);
        if (pi < 0) return -1;
        if (!strcmp(sp + 1, "on")) g->open[pi] = true;
        else if (!strcmp(sp + 1, "off")) g->open[pi] = false;
        else return -1;
        return 0;
    }
    if (sscanf(cmd, "checkpoint %511[^\n]", a) == 1) return save_checkpoint(g, a);
    if (sscanf(cmd, "loadcheckpoint %511[^\n]", a) == 1) return load_checkpoint(g, a);
    if (sscanf(cmd, "save %511[^\n]", a) == 1) return save_image(g, a);
    if (sscanf(cmd, "orbit %f %f", &fx, &fy) == 2) { g->yaw += fx; g->pitch = nclampf(g->pitch + fy, -1.5f, 1.5f); camera_changed(g); return 0; }
    return -1;
}

/* --------------------------------------------------------- file actions */

static int ask_path(nora_gui *g, int save, const char *name, const char *filter, char *field, size_t cap) {
    char path[1024];
    if (g->host.file_dialog) {
        if (!g->host.file_dialog(g->host.user, save, name, filter, path, sizeof path)) return 0;
        nora_strlcpy(field, path, cap);
    }
    return field[0] != 0;   /* without a dialog the path field in Render Settings is used */
}

static void menu_open(nora_gui *g) {
    if (ask_path(g, 0, "Scenes and 3D models", "nora;obj;stl;ply;off;gltf;glb", g->scene_path, sizeof g->scene_path)) open_scene(g, g->scene_path);
}
static void menu_import(nora_gui *g) {
    if (ask_path(g, 0, "3D models", nora_mesh_format_extensions(), g->import_path, sizeof g->import_path)) import_object(g, g->import_path);
}
static void menu_save(nora_gui *g, int as) {
    if (!as && g->scene_file[0]) { save_scene(g, g->scene_file); return; }
    if (ask_path(g, 1, "Nora scenes", "nora", g->scene_path, sizeof g->scene_path)) save_scene(g, g->scene_path);
}
static void menu_export(nora_gui *g) {
    if (ask_path(g, 1, "3D models", nora_mesh_format_extensions(), g->export_path, sizeof g->export_path)) export_mesh_file(g, g->export_path);
}
static void menu_save_image(nora_gui *g) {
    if (ask_path(g, 1, "Images", "png;exr;pfm", g->save_path, sizeof g->save_path)) save_image(g, g->save_path);
}
static void menu_checkpoint(nora_gui *g, int load) {
    if (ask_path(g, !load, "Nora checkpoints", "nrck", g->ckpt_path, sizeof g->ckpt_path)) {
        if (load) load_checkpoint(g, g->ckpt_path);
        else save_checkpoint(g, g->ckpt_path);
    }
}

static void menu_bar(nora_gui *g, cui_ctx *ui) {
    int rendering = nora_gui_is_rendering(g);
    cui_menu_bar(ui, "menubar") {
        cui_menu_bar_menu(ui, "File") {
            if (cui_menu_item(ui, "Open Scene...", .icon = CUI_ICON_FOLDER_OPEN, .shortcut = "Ctrl+O")) menu_open(g);
            if (cui_menu_item(ui, "Import Object...", .icon = CUI_ICON_DOWNLOAD, .shortcut = "Ctrl+I")) menu_import(g);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "Save Scene", .icon = CUI_ICON_SAVE, .shortcut = "Ctrl+S")) menu_save(g, 0);
            if (cui_menu_item(ui, "Save Scene As...", .shortcut = "Ctrl+Shift+S")) menu_save(g, 1);
            if (cui_menu_item(ui, "Export 3D Model...", .icon = CUI_ICON_UPLOAD)) menu_export(g);
            if (cui_menu_item(ui, "Save Image...", .icon = CUI_ICON_IMAGE)) menu_save_image(g);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "Save Checkpoint...", .disabled = !g->render || g->render_kind != 2)) menu_checkpoint(g, 0);
            if (cui_menu_item(ui, "Resume from Checkpoint...")) menu_checkpoint(g, 1);
        }
        cui_menu_bar_menu(ui, "Edit") {
            if (cui_menu_item(ui, "Undo", .icon = CUI_ICON_UNDO_2, .shortcut = "Ctrl+Z", .disabled = !nora_history_can_undo(&g->hist))) do_undo(g);
            if (cui_menu_item(ui, "Redo", .icon = CUI_ICON_REDO_2, .shortcut = "Ctrl+Y", .disabled = !nora_history_can_redo(&g->hist))) do_redo(g);
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "Duplicate", .icon = CUI_ICON_COPY, .shortcut = "Shift+D", .disabled = g->sel_mesh < 0)) do_duplicate(g);
            if (cui_menu_item(ui, "Duplicate linked (instance)", .shortcut = "Alt+D", .disabled = g->sel_mesh < 0)) {
                int ni = nora_scene_add_instance(g->scene, g->sel_mesh, v3_make(2, 0, 0),
                                                 v3_make(1, 1, 1), v3_make(0, 0, 0), -1, NULL);
                if (ni >= 0) { select_mesh(g, ni); scene_changed(g); }
            }
            if (cui_menu_item(ui, "Delete", .icon = CUI_ICON_TRASH_2, .shortcut = "Del", .disabled = g->sel_mesh < 0, .danger = true)) do_delete(g);
        }
        cui_menu_bar_menu(ui, "View") {
            if (cui_menu_item(ui, "Edit mode", .shortcut = "Tab", .checked = g->view_mode == VIEW_EDIT)) set_view_mode(g, VIEW_EDIT);
            if (cui_menu_item(ui, "Render mode", .shortcut = "Tab", .checked = g->view_mode == VIEW_RENDER)) set_view_mode(g, VIEW_RENDER);
            cui_menu_separator(ui);
            cui_menu_label(ui, "Shading");
            if (cui_menu_item(ui, "Wireframe", .checked = g->shading_mode == 0)) { g->shading_mode = 0; g->ed_dirty = 1; }
            if (cui_menu_item(ui, "Solid", .checked = g->shading_mode == 1)) { g->shading_mode = 1; g->ed_dirty = 1; }
            if (cui_menu_item(ui, "LookDev (realtime)", .checked = g->shading_mode == 2)) { g->shading_mode = 2; g->ed_dirty = 1; }
            if (cui_menu_item(ui, "Grid", .checked = g->show_grid)) { g->show_grid = !g->show_grid; g->ed_dirty = 1; }
            if (cui_menu_item(ui, "Fast navigate (low-poly proxy)", .checked = g->fast_navigate)) { g->fast_navigate = !g->fast_navigate; g->ed_dirty = 1; }
            if (cui_menu_item(ui, "Global illumination (SSGI)", .checked = g->shading_mode == 2)) { g->shading_mode = g->shading_mode == 2 ? 1 : 2; g->ed_dirty = 1; }
            cui_menu_separator(ui);
            if (cui_menu_item(ui, "Move gizmo", .shortcut = "W", .checked = g->gizmo_mode == GIZMO_MOVE)) g->gizmo_mode = GIZMO_MOVE;
            if (cui_menu_item(ui, "Rotate gizmo", .shortcut = "E", .checked = g->gizmo_mode == GIZMO_ROTATE)) g->gizmo_mode = GIZMO_ROTATE;
            if (cui_menu_item(ui, "Scale gizmo", .shortcut = "R", .checked = g->gizmo_mode == GIZMO_SCALE)) g->gizmo_mode = GIZMO_SCALE;
            cui_menu_separator(ui);
            if (cui_menu_item(ui, g->maximized ? "Restore panels" : "Maximize viewport")) toggle_maximize(g);
            if (cui_menu_item(ui, "Frame scene", .shortcut = "F")) { nora_scene_frame_camera(g->scene); cam_from_scene(g); camera_changed(g); }
            if (cui_menu_item(ui, "Layouts panel...")) g->open[panel_index("Layouts")] = true;
        }
        cui_menu_bar_menu(ui, "Render") {
            if (cui_menu_item(ui, "Render", .icon = CUI_ICON_PLAY, .shortcut = "F12")) nora_gui_command(g, "render");
            if (cui_menu_item(ui, "Pause", .icon = CUI_ICON_PAUSE, .disabled = !rendering || g->render_kind != 2)) pause_render(g);
            if (cui_menu_item(ui, "Resume", .icon = CUI_ICON_PLAY, .disabled = !g->render || rendering || !nora_render_can_resume(g->render))) resume_render(g);
            if (cui_menu_item(ui, "Stop", .icon = CUI_ICON_SQUARE, .disabled = !rendering)) { nora_render_request_stop(g->render); g->cam_pending = 0; }
        }
    }
}

/* global shortcuts */
static void shortcuts(nora_gui *g, cui_ctx *ui) {
    if (cui_wants_keyboard(ui)) return;
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_Z)) do_undo(g);
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_Y) || cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_Z)) do_redo(g);
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_O)) menu_open(g);
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_I)) menu_import(g);
    if (cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_S)) menu_save(g, 0);
    if (cui_shortcut(ui, CUI_MOD_PRIMARY | CUI_MOD_SHIFT, CUI_KEY_S)) menu_save(g, 1);
    if (cui_key_pressed(ui, CUI_KEY_F12)) nora_gui_command(g, "render");
}

/* ------------------------------------------------------------- panels */

typedef struct vp_paint {
    cui_texture tex;
    int w, h, fill;
    char overlay[160];
    cui_vec2 grid[64][2];
    int ngrid;
    gizmo_geo giz;
    int gizmo_mode, hot;
} vp_paint;

static void paint_viewport(cui_ctx *ui, cui_rect r, void *user) {
    vp_paint *p = (vp_paint *)user;
    static const cui_color axis_col[3] = { { 235, 70, 70, 255 }, { 90, 210, 90, 255 }, { 80, 140, 255, 255 } };
    cui_draw_rect(ui, r, (cui_corners){ 0, 0, 0, 0 }, CUI_RGB(0x16181c));
    if (p->tex && p->w > 0 && p->h > 0) {
        if (p->fill) {
            cui_draw_image(ui, p->tex, r, (cui_rect){ 0, 0, 1, 1 }, (cui_corners){ 0, 0, 0, 0 }, CUI_RGB(0xffffff));
        } else {
            float s = fminf(r.w / (float)p->w, r.h / (float)p->h);
            cui_rect img = { r.x + (r.w - p->w * s) * 0.5f, r.y + (r.h - p->h * s) * 0.5f, p->w * s, p->h * s };
            cui_draw_image(ui, p->tex, img, (cui_rect){ 0, 0, 1, 1 }, (cui_corners){ 0, 0, 0, 0 }, CUI_RGB(0xffffff));
        }
    }
    {
        int gi;
        for (gi = 0; gi < p->ngrid; gi++)
            cui_draw_line(ui, p->grid[gi][0], p->grid[gi][1], 1.0f, CUI_RGBA(0xffffff22));
    }
    if (p->giz.valid) {
        int a;
        for (a = 0; a < 3; a++) {
            cui_color c = a == p->hot ? CUI_RGB(0xffe040) : axis_col[a];
            if (p->gizmo_mode == 1) {
                cui_draw_polyline(ui, p->giz.ring[a], RING_PTS, a == p->hot ? 3.0f : 2.0f, c, true);
            } else {
                cui_draw_line(ui, p->giz.center, p->giz.tip[a], a == p->hot ? 3.5f : 2.5f, c);
                if (p->gizmo_mode == 2) cui_draw_rect(ui, (cui_rect){ p->giz.tip[a].x - 5, p->giz.tip[a].y - 5, 10, 10 }, CUI_CORNERS(1), c);
                else cui_draw_circle(ui, p->giz.tip[a], 5.5f, c);
            }
        }
        cui_draw_circle(ui, p->giz.center, 3.5f, CUI_RGB(0xffffff));
    }
    if (p->overlay[0])
        cui_draw_text(ui, CUI_FONT_MONO, 12, (cui_vec2){ r.x + 10, r.y + 8 }, CUI_RGBA(0xffffffd0), p->overlay, -1);
}

static void viewport_toolbar(nora_gui *g, cui_ctx *ui) {
    static const char *const modes[] = { "Edit", "Render" };
    static const char *const gizmos[] = { "Grab (G)", "Rotate (R)", "Scale (S)" };
    static const char *const shading[] = { "Wireframe", "Solid", "LookDev" };
    int mode = g->view_mode;
    cui_row(ui, .gap = 8, .pad = 4, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
        if (cui_segmented(ui, "viewmode", modes, 2, &mode)) set_view_mode(g, mode);
        if (g->view_mode == VIEW_EDIT) {
            if (cui_segmented(ui, "shading", shading, 3, &g->shading_mode)) g->ed_dirty = 1;
            if (cui_switch(ui, "Grid", &g->show_grid)) g->ed_dirty = 1;
            if (cui_switch(ui, "Fast Nav", &g->fast_navigate)) g->ed_dirty = 1;
            cui_segmented(ui, "gizmo", gizmos, 3, &g->gizmo_mode);
        } else {
            static const char *const scales[] = { "Preview 1/3", "1/2", "Full" };
            if (cui_segmented(ui, "previewscale", scales, 3, &g->preview_scale_idx))
                restart_preview(g);
            if (cui_switch(ui, "Denoise", &g->preview_denoise)) g->tex_dirty = 1;
            if (g->render) {
                if (nora_render_is_running(g->render)) {
                    if (cui_button(ui, "Pause", .icon = CUI_ICON_PAUSE, .size = CUI_SIZE_SM)) pause_render(g);
                } else if (nora_render_can_resume(g->render)) {
                    if (cui_button(ui, "Resume", .icon = CUI_ICON_PLAY, .size = CUI_SIZE_SM)) resume_render(g);
                }
            }
        }
    }
}

/* Blender-style smooth view transition to a yaw/pitch/dist/target. */
static void view_animate_to(nora_gui *g, float yaw, float pitch, float dist, v3 target) {
    g->view_anim = 1;
    g->view_anim_t0 = ntime_now();
    g->anim_yaw0 = g->yaw; g->anim_pitch0 = g->pitch; g->anim_dist0 = g->dist;
    g->anim_target0 = g->target;
    /* shortest yaw path */
    while (yaw - g->yaw > 3.14159f) yaw -= 6.28318f;
    while (yaw - g->yaw < -3.14159f) yaw += 6.28318f;
    g->anim_yaw1 = yaw; g->anim_pitch1 = pitch; g->anim_dist1 = dist;
    g->anim_target1 = target;
}
static void obj_anim_apply(nora_gui *g) {
    int i, j, changed = 0;
    float f = (float)g->anim_frame;
    for (i = 0; i < g->scene->nmeshes; i++) {
        int a = -1, b = -1;
        for (j = 0; j < g->nobj_keys; j++) {
            if (g->obj_keys[j].mesh != i) continue;
            if (g->obj_keys[j].frame <= f && (a < 0 || g->obj_keys[j].frame > g->obj_keys[a].frame)) a = j;
            if (g->obj_keys[j].frame >= f && (b < 0 || g->obj_keys[j].frame < g->obj_keys[b].frame)) b = j;
        }
        if (a < 0 && b < 0) continue;
        if (a < 0) a = b;
        if (b < 0) b = a;
        {
            float span = g->obj_keys[b].frame - g->obj_keys[a].frame;
            float k = span > 1e-6f ? (f - g->obj_keys[a].frame) / span : 0.0f;
            nora_xform x;
            x.translate = v3_lerp(g->obj_keys[a].x.translate, g->obj_keys[b].x.translate, k);
            x.scale = v3_lerp(g->obj_keys[a].x.scale, g->obj_keys[b].x.scale, k);
            x.euler_deg = v3_lerp(g->obj_keys[a].x.euler_deg, g->obj_keys[b].x.euler_deg, k);
            x.rot = g->obj_keys[a].x.rot;
            nora_xform_set(&g->scene->meshes[i], &x);
            changed = 1;
        }
    }
    /* environment intensity keys */
    {
        int a = -1, b = -1;
        for (j = 0; j < g->nenv_keys; j++) {
            if (g->env_keys[j].frame <= f && (a < 0 || g->env_keys[j].frame > g->env_keys[a].frame)) a = j;
            if (g->env_keys[j].frame >= f && (b < 0 || g->env_keys[j].frame < g->env_keys[b].frame)) b = j;
        }
        if (a >= 0 || b >= 0) {
            if (a < 0) a = b;
            if (b < 0) b = a;
            {
                float span = g->env_keys[b].frame - g->env_keys[a].frame;
                float k = span > 1e-6f ? (f - g->env_keys[a].frame) / span : 0.0f;
                g->scene->env_intensity = g->env_keys[a].env_intensity +
                    (g->env_keys[b].env_intensity - g->env_keys[a].env_intensity) * k;
                changed = 1;
            }
        }
    }
    if (changed) scene_changed(g);
}
static void cam_anim_apply(nora_gui *g) {
    nora_camera out;
    obj_anim_apply(g);
    if (nora_cam_eval(g->scene, (float)g->anim_frame, &g->scene->cam, &out)) {
        g->scene->cam = out;
        cam_from_scene(g);
        camera_changed(g);
    }
}
static int obj_key_insert(nora_gui *g) {
    int i;
    if (g->sel_mesh < 0) { logf_(g, "object key: select a model first"); return -1; }
    for (i = 0; i < g->nobj_keys; i++)
        if (g->obj_keys[i].mesh == g->sel_mesh &&
            fabsf(g->obj_keys[i].frame - (float)g->anim_frame) < 1e-4f) break;
    if (i >= g->nobj_keys) {
        if (g->nobj_keys >= 512) return -1;
        i = g->nobj_keys++;
    }
    g->obj_keys[i].mesh = g->sel_mesh;
    g->obj_keys[i].frame = (float)g->anim_frame;
    nora_xform_get(&g->scene->meshes[g->sel_mesh], &g->obj_keys[i].x);
    logf_(g, "object keyframe: %s at frame %.1f (%d keys)",
          g->scene->meshes[g->sel_mesh].name, g->anim_frame, g->nobj_keys);
    return 0;
}
static int turntable_create(nora_gui *g, float frames) {
    int i, n = 9;
    v3 target = g->scene->cam.target;
    v3 off = v3_sub(g->scene->cam.pos, target);
    float dist = v3_len(off);
    float yaw0 = atan2f(off.x, off.z);
    if (frames < 2) frames = 96;
    nora_cam_keys_clear(g->scene);
    for (i = 0; i < n; i++) {
        float k = (float)i / (n - 1);
        float yaw = yaw0 + k * 6.2831853f;
        nora_camera c = g->scene->cam;
        c.pos = v3_make(target.x + sinf(yaw) * dist * cosf(0.0f),
                        g->scene->cam.pos.y,
                        target.z + cosf(yaw) * dist);
        /* keep height, orbit in XZ plane */
        c.pos.y = g->scene->cam.pos.y;
        nora_cam_key_set(g->scene, k * frames, &c, 0);
    }
    g->anim_frame = 0;
    logf_(g, "turntable: %.0f frames, %d camera keys", (double)frames, g->scene->ncam_keys);
    cam_anim_apply(g);
    return 0;
}
static void cam_anim_step(nora_gui *g) {
    double now;
    if (!g->anim_playing || (g->scene->ncam_keys == 0 && g->nobj_keys == 0)) return;
    now = ntime_now();
    if (g->anim_last > 0.0) {
        float last = g->scene->cam_keys[g->scene->ncam_keys - 1].frame;
        float first = g->scene->cam_keys[0].frame;
        g->anim_frame += (now - g->anim_last) * (g->anim_fps > 0 ? g->anim_fps : 24.0);
        if (g->anim_frame > last) g->anim_frame = first;   /* loop */
        cam_anim_apply(g);
    }
    g->anim_last = now;
}
static void view_anim_step(nora_gui *g) {
    double t;
    float k;
    if (!g->view_anim) return;
    t = (ntime_now() - g->view_anim_t0) / 0.25;
    if (t >= 1.0) { t = 1.0; g->view_anim = 0; }
    k = (float)(t * t * (3.0 - 2.0 * t));   /* smoothstep */
    g->yaw = g->anim_yaw0 + (g->anim_yaw1 - g->anim_yaw0) * k;
    g->pitch = g->anim_pitch0 + (g->anim_pitch1 - g->anim_pitch0) * k;
    g->dist = expf(logf(fmaxf(g->anim_dist0, 1e-4f)) +
                   (logf(fmaxf(g->anim_dist1, 1e-4f)) - logf(fmaxf(g->anim_dist0, 1e-4f))) * k);
    g->target = v3_lerp(g->anim_target0, g->anim_target1, k);
    camera_changed(g);
}

static void viewport_panel(nora_gui *g, cui_ctx *ui) {
    vp_paint vp;
    cui_canvas_result cr;
    cui_vec2 m = cui_mouse_pos(ui);
    int mods = cui_key_mods(ui), left = cui_mouse_down(ui, CUI_MOUSE_LEFT), pressed = left && !g->prev_left;
    int edit = g->view_mode == VIEW_EDIT;
    nora_render_stats rs;
    viewport_toolbar(g, ui);
    memset(&vp, 0, sizeof vp);
    if (edit) {
        update_raster(g, ui);
        gizmo_update_geo(g);
        vp.tex = g->ed_tex; vp.w = g->ed_w; vp.h = g->ed_h; vp.fill = 1;
        vp.giz = g->giz;
        vp.gizmo_mode = g->gizmo_mode;
        vp.hot = g->giz_drag >= 0 ? g->giz_drag : g->giz_hover;
        snprintf(vp.overlay, sizeof vp.overlay, "%sedit  %d objects  %.1f ms%s%s%s",
                 g->modal ? (g->modal == 1 ? "GRAB (X/Y/Z axis, click confirm, Esc cancel)  " : g->modal == 2 ? "ROTATE (X/Y/Z axis, click confirm, Esc cancel)  " : "SCALE (X/Y/Z axis, click confirm, Esc cancel)  ") : "",
                 nora_scene_live_mesh_count(g->scene), g->ed_ms,
                 (g->fast_navigate && (g->dragging || g->view_anim) && g->vp &&
                  nora_viewport_proxy_tris(g->vp) > 0) ? "  (fast nav proxy)" :
                 g->ed_scale < 1.0f ? "  (adaptive res)" : "",
                 g->sel_mesh >= 0 ? "  selected: " : "", g->sel_mesh >= 0 ? g->scene->meshes[g->sel_mesh].name : "");
        if (g->show_grid && g->vp_rect.w > 10) {
            /* Blender-style floor grid + axes, projected over the raster */
            v3 bmn, bmx;
            float ext, step;
            int gi;
            nora_scene_bounds(g->scene, &bmn, &bmx);
            ext = fmaxf(bmx.x - bmn.x, bmx.z - bmn.z);
            step = powf(10.0f, floorf(log10f(fmaxf(ext, 1e-3f)))) * 0.5f;
            vp.ngrid = 0;
            for (gi = -10; gi <= 10 && vp.ngrid < 62; gi++) {
                float a = gi * step;
                v3 p1 = v3_make(g->target.x + a, bmn.y, g->target.z - 10 * step);
                v3 p2 = v3_make(g->target.x + a, bmn.y, g->target.z + 10 * step);
                v3 p3 = v3_make(g->target.x - 10 * step, bmn.y, g->target.z + a);
                v3 p4 = v3_make(g->target.x + 10 * step, bmn.y, g->target.z + a);
                float x1, y1, x2, y2;
                if (nora_project(&g->scene->cam, (int)g->vp_rect.w, (int)g->vp_rect.h, p1, &x1, &y1, NULL) &&
                    nora_project(&g->scene->cam, (int)g->vp_rect.w, (int)g->vp_rect.h, p2, &x2, &y2, NULL)) {
                    vp.grid[vp.ngrid][0] = (cui_vec2){ g->vp_rect.x + x1, g->vp_rect.y + y1 };
                    vp.grid[vp.ngrid][1] = (cui_vec2){ g->vp_rect.x + x2, g->vp_rect.y + y2 };
                    vp.ngrid++;
                }
                if (vp.ngrid < 62 &&
                    nora_project(&g->scene->cam, (int)g->vp_rect.w, (int)g->vp_rect.h, p3, &x1, &y1, NULL) &&
                    nora_project(&g->scene->cam, (int)g->vp_rect.w, (int)g->vp_rect.h, p4, &x2, &y2, NULL)) {
                    vp.grid[vp.ngrid][0] = (cui_vec2){ g->vp_rect.x + x1, g->vp_rect.y + y1 };
                    vp.grid[vp.ngrid][1] = (cui_vec2){ g->vp_rect.x + x2, g->vp_rect.y + y2 };
                    vp.ngrid++;
                }
            }
        }
    } else {
        vp.tex = g->tex; vp.w = g->tex_w; vp.h = g->tex_h;
        vp.hot = -1;
        if (g->render) {
            nora_render_get_stats(g->render, &rs);
            snprintf(vp.overlay, sizeof vp.overlay, "%s  %s  %dx%d  %.0f%%  %.1fs%s%s",
                     g->render_kind == 1 ? "preview (PT)" : nora_integrator_name(nora_render_settings(g->render)->integrator),
                     nora_mode_name(nora_render_settings(g->render)->mode), g->render_w, g->render_h, 100.0 * nora_render_progress(g->render),
                     rs.elapsed, rs.phase == 1 ? "  bootstrapping" : "", rs.phase == 4 ? "  paused" : "");
        }
    }
    cr = cui_canvas(ui, "viewport", CUI_FILL, CUI_FILL, paint_viewport, &vp, sizeof vp);
    if (cr.rect.w != g->vp_rect.w || cr.rect.h != g->vp_rect.h) g->ed_dirty = 1;
    g->vp_rect = cr.rect;
    if (edit) g->giz_hover = g->giz_drag < 0 && cr.hovered ? gizmo_hit(g, m) : -1;

    /* Alt+drag in Render mode: re-render only that region */
    if (!edit && pressed && cr.hovered && (mods & CUI_MOD_ALT) && g->render) {
        g->region_drag = 1; g->region_x0 = m.x; g->region_y0 = m.y;
    }
    if (g->region_drag && !left) {
        float rx0 = g->region_x0 < m.x ? g->region_x0 : m.x;
        float ry0 = g->region_y0 < m.y ? g->region_y0 : m.y;
        float rx1 = g->region_x0 < m.x ? m.x : g->region_x0;
        float ry1 = g->region_y0 < m.y ? m.y : g->region_y0;
        int x0, y0, x1, y1;
        g->region_drag = 0;
        if (g->vp_rect.w > 0 && g->vp_rect.h > 0 && rx1 - rx0 > 4 && ry1 - ry0 > 4) {
            x0 = (int)((rx0 - g->vp_rect.x) / g->vp_rect.w * g->render_w);
            y0 = (int)((ry0 - g->vp_rect.y) / g->vp_rect.h * g->render_h);
            x1 = (int)((rx1 - g->vp_rect.x) / g->vp_rect.w * g->render_w);
            y1 = (int)((ry1 - g->vp_rect.y) / g->vp_rect.h * g->render_h);
            if (nora_render_invalidate_region(g->render, x0, y0, x1, y1) == 0) {
                nora_render_resume(g->render);
                g->tex_dirty = 1;
                logf_(g, "region re-render %dx%d", x1 - x0, y1 - y0);
            }
        }
    }
    /* left button: gizmo drag, pick (click) or orbit (drag) */
    if (pressed && cr.hovered && !g->dragging && g->giz_drag < 0 && !g->modal && !g->region_drag) {
        if (edit && g->giz_hover >= 0) gizmo_begin(g, g->giz_hover, m);
        else if (!(mods & (CUI_MOD_SHIFT | CUI_MOD_CTRL))) { g->click_pending = 1; g->press_pos = m; g->dragging = 1; g->drag_last = m; }
    }
    if (g->giz_drag >= 0) {
        if (left) { if (m.x != g->giz_press.x || m.y != g->giz_press.y) gizmo_drag(g, m); }
        else { gizmo_end(g); scene_changed(g); }
    }
    if (g->paint_mode && left && cr.hovered) paint_at(g, m);
    if (g->click_pending && left && (fabsf(m.x - g->press_pos.x) > 3 || fabsf(m.y - g->press_pos.y) > 3)) g->click_pending = 0;
    if (g->click_pending && !left) {
        int hit = pick_at(g, g->press_pos);
        g->click_pending = 0;
        g->dragging = 0;
        select_mesh(g, hit);
        if (hit >= 0) logf_(g, "selected %s", g->scene->meshes[hit].name);
    }
    /* camera controls */
    if (!g->dragging && g->giz_drag < 0 && cr.hovered && !g->modal) {
        if (pressed) g->dragging = (mods & CUI_MOD_SHIFT) ? 2 : ((mods & CUI_MOD_CTRL) ? 3 : 1);
        else if (cui_mouse_down(ui, CUI_MOUSE_MIDDLE))
            g->dragging = (mods & CUI_MOD_SHIFT) ? 2 : ((mods & CUI_MOD_CTRL) ? 3 : 1);  /* Blender MMB orbit */
        else if (cui_mouse_down(ui, CUI_MOUSE_RIGHT)) g->dragging = 3;
        if (g->dragging) {
            g->drag_last = m;
            g->view_anim = 0;
            if (g->dragging == 1 && g->orbit_selection && g->sel_mesh >= 0 &&
                g->sel_mesh < g->scene->nmeshes) {
                /* orbit around selection: retarget, keep camera position */
                v3 c = nora_mesh_center(&g->scene->meshes[g->sel_mesh]);
                g->dist = v3_len(v3_sub(g->scene->cam.pos, c));
                g->target = c;
                cam_from_scene(g);
                g->target = c;
            }
        }
    }
    if (g->dragging) {
        int held = left || cui_mouse_down(ui, CUI_MOUSE_MIDDLE) || cui_mouse_down(ui, CUI_MOUSE_RIGHT);
        float dx = m.x - g->drag_last.x, dy = m.y - g->drag_last.y;
        if (!held) {
            g->dragging = 0;
            if (g->ed_scale < 1.0f) { g->ed_scale = 1.0f; g->ed_dirty = 1; }  /* full res on release */
        } else if (edit && g->ed_scale == 1.0f && g->ed_ms > 24.0) {
            g->ed_scale = 0.5f;   /* adaptive resolution while navigating */
            g->ed_dirty = 1;
        }
        else if (!g->click_pending && (dx != 0 || dy != 0)) {
            if (g->dragging == 1) {
                g->yaw -= dx * 0.008f;
                g->pitch = nclampf(g->pitch + dy * 0.008f, -1.5f, 1.5f);
            } else if (g->dragging == 2) {
                v3 f = v3_norm(v3_sub(g->scene->cam.target, g->scene->cam.pos));
                v3 rt = v3_norm(v3_cross(f, v3_make(0, 1, 0)));
                v3 up = v3_cross(rt, f);
                float k = g->dist * 0.0015f;
                g->target = v3_add(g->target, v3_add(v3_scale(rt, -dx * k), v3_scale(up, dy * k)));
            } else {
                /* zoom to cursor: move target toward the cursor ray point */
                float f = expf(dy * 0.01f);
                v3 fwd = v3_norm(v3_sub(g->scene->cam.target, g->scene->cam.pos));
                v3 rt = v3_norm(v3_cross(fwd, v3_make(0, 1, 0)));
                v3 up = v3_cross(rt, fwd);
                float nx = g->vp_rect.w > 0 ? (2.0f * (m.x - g->vp_rect.x) / g->vp_rect.w - 1.0f) : 0.0f;
                float ny = g->vp_rect.h > 0 ? (1.0f - 2.0f * (m.y - g->vp_rect.y) / g->vp_rect.h) : 0.0f;
                float th = tanf(0.5f * g->scene->cam.vfov_deg * 3.14159f / 180.0f);
                float aspect = g->vp_rect.h > 0 ? g->vp_rect.w / g->vp_rect.h : 1.0f;
                v3 hit = v3_add(g->target, v3_add(v3_scale(rt, nx * th * aspect * g->dist),
                                                  v3_scale(up, ny * th * g->dist)));
                g->target = v3_lerp(hit, g->target, f);
                g->dist *= f;
                if (g->dist < 1e-3f) g->dist = 1e-3f;
            }
            g->drag_last = m;
            camera_changed(g);
        }
    }
    g->prev_left = left;
    if (cr.hovered && !cui_wants_keyboard(ui)) {
        int no_mods = !(mods & (CUI_MOD_CTRL | CUI_MOD_ALT | CUI_MOD_SUPER));
        if (cui_key_pressed(ui, CUI_KEY_EQUAL)) { g->dist *= 0.9f; camera_changed(g); }
        if (cui_key_pressed(ui, CUI_KEY_MINUS)) { g->dist /= 0.9f; camera_changed(g); }
        if (cui_key_pressed(ui, CUI_KEY_LEFT)) { g->yaw += 0.08f; camera_changed(g); }
        if (cui_key_pressed(ui, CUI_KEY_RIGHT)) { g->yaw -= 0.08f; camera_changed(g); }
        if (cui_key_pressed(ui, CUI_KEY_UP)) { g->pitch = nclampf(g->pitch + 0.08f, -1.5f, 1.5f); camera_changed(g); }
        if (cui_key_pressed(ui, CUI_KEY_DOWN)) { g->pitch = nclampf(g->pitch - 0.08f, -1.5f, 1.5f); camera_changed(g); }
        if (no_mods && cui_key_pressed(ui, CUI_KEY_F)) { nora_scene_frame_camera(g->scene); cam_from_scene(g); camera_changed(g); }
        if (no_mods && cui_key_pressed(ui, CUI_KEY_1)) view_animate_to(g, 0.0f, 0.0f, g->dist, g->target);        /* front */
        if (no_mods && cui_key_pressed(ui, CUI_KEY_3)) view_animate_to(g, 1.5708f, 0.0f, g->dist, g->target);   /* right */
        if (no_mods && cui_key_pressed(ui, CUI_KEY_7)) view_animate_to(g, g->yaw, 1.45f, g->dist, g->target);    /* top */
        if (no_mods && cui_key_pressed(ui, CUI_KEY_PERIOD) && g->sel_mesh >= 0) {
            v3 c = nora_mesh_center(&g->scene->meshes[g->sel_mesh]);
            v3 bmn, bmx;
            nora_mesh_world_bounds(g->scene, g->sel_mesh, &bmn, &bmx);
            view_animate_to(g, g->yaw, g->pitch, fmaxf(v3_len(v3_sub(bmx, bmn)) * 1.8f, 0.1f), c);
        }
        if (no_mods && cui_key_pressed(ui, CUI_KEY_HOME)) {
            v3 bmn, bmx;
            nora_scene_bounds(g->scene, &bmn, &bmx);
            view_animate_to(g, g->yaw, g->pitch, fmaxf(v3_len(v3_sub(bmx, bmn)) * 1.2f, 0.1f),
                            v3_scale(v3_add(bmn, bmx), 0.5f));
        }
        if (no_mods && cui_key_pressed(ui, CUI_KEY_TAB)) set_view_mode(g, edit ? VIEW_RENDER : VIEW_EDIT);
        if (g->modal) {
            modal_update(g, m);
            if (cui_key_pressed(ui, CUI_KEY_X)) modal_axis = modal_axis == 0 ? -1 : 0;
            if (cui_key_pressed(ui, CUI_KEY_Y)) modal_axis = modal_axis == 1 ? -1 : 1;
            if (cui_key_pressed(ui, CUI_KEY_Z)) modal_axis = modal_axis == 2 ? -1 : 2;
            if (pressed || cui_key_pressed(ui, CUI_KEY_ENTER)) modal_end(g, 1);
            else if (cui_key_pressed(ui, CUI_KEY_ESCAPE) || cui_mouse_down(ui, CUI_MOUSE_RIGHT)) modal_end(g, 0);
        }
        if (no_mods && !(mods & CUI_MOD_SHIFT) && !g->modal) {
            if (cui_key_pressed(ui, CUI_KEY_W)) g->gizmo_mode = GIZMO_MOVE;
            if (cui_key_pressed(ui, CUI_KEY_E)) g->gizmo_mode = GIZMO_ROTATE;
            if (cui_key_pressed(ui, CUI_KEY_G)) modal_begin(g, 1, m);
            if (cui_key_pressed(ui, CUI_KEY_R)) modal_begin(g, 2, m);
            if (cui_key_pressed(ui, CUI_KEY_S)) modal_begin(g, 3, m);
            if (cui_key_pressed(ui, CUI_KEY_DELETE) || cui_key_pressed(ui, CUI_KEY_X)) do_delete(g);
            if (cui_key_pressed(ui, CUI_KEY_ESCAPE)) select_mesh(g, -1);
        }
        if (cui_shortcut(ui, CUI_MOD_ALT, CUI_KEY_D)) {
            if (g->sel_mesh >= 0) {
                int ni = nora_scene_add_instance(g->scene, g->sel_mesh, v3_make(2, 0, 0),
                                                 v3_make(1, 1, 1), v3_make(0, 0, 0), -1, NULL);
                if (ni >= 0) { select_mesh(g, ni); scene_changed(g); }
            }
        }
        else if (cui_shortcut(ui, CUI_MOD_SHIFT, CUI_KEY_D) || cui_shortcut(ui, CUI_MOD_PRIMARY, CUI_KEY_D)) do_duplicate(g);
    }
}

static void gui_assign_material(nora_gui *g, int mat);
static void outliner_panel(nora_gui *g, cui_ctx *ui) {
    int i;
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "outliner_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 2 });
    cui_text(ui, g->scene->name, .font = CUI_FONT_MEDIUM);
    cui_muted(ui, "Objects");
    for (i = 0; i < g->scene->nmeshes; i++) {
        const nora_mesh *me = &g->scene->meshes[i];
        char tr[32];
        if (me->hidden) continue;
        snprintf(tr, sizeof tr, "%d tris", me->tri_count);
        cui_push_id_int(ui, i);
        if (cui_list_item(ui, me->name, .icon = CUI_ICON_BOX, .trailing = tr, .selected = g->sel_mesh == i)) select_mesh(g, i);
        cui_pop_id(ui);
    }
    cui_gap(ui, 6);
    cui_muted(ui, "Materials");
    for (i = 0; i < g->scene->nmats; i++) {
        const nora_material *m = &g->scene->mats[i];
        cui_push_id_int(ui, 10000 + i);
        if (cui_list_item(ui, m->name, .icon = m->shader >= 0 ? CUI_ICON_CODE : CUI_ICON_PALETTE,
                          .trailing = m->shader >= 0 ? "OSL" : nora_mat_type_names[m->type], .selected = g->sel_mat == i)) {
            select_material(g, i);
            if (g->sel_mesh >= 0) gui_assign_material(g, i);
        }
        cui_pop_id(ui);
    }
    cui_gap(ui, 6);
    cui_muted(ui, "Lights");
    for (i = 0; i < g->scene->nalights; i++) {
        static const char *const lnames[] = { "Point", "Spot", "Distant", "Rect", "Disk", "Cylinder" };
        char nm[64];
        snprintf(nm, sizeof nm, "%s light %d", lnames[g->scene->alights[i].type], i);
        cui_push_id_int(ui, 20000 + i);
        if (cui_list_item(ui, nm, .icon = CUI_ICON_SUN, .selected = g->sel_light == i)) g->sel_light = i;
        cui_pop_id(ui);
    }
    {
        static const char *const ltypes[] = { "Point", "Spot", "Distant", "Rect", "Disk", "Cylinder" };
        cui_select(ui, "add_light_type", ltypes, 6, &g->add_light_type, .label = "New light type");
        if (cui_button(ui, "Add light", .size = CUI_SIZE_SM)) {
            nora_light l;
            memset(&l, 0, sizeof l);
            l.type = (nora_light_type)g->add_light_type;
            l.position = v3_make(0, 5, 0);
            l.direction = v3_make(0, -1, 0);
            l.color = v3_make(1, 1, 1);
            l.intensity = 10.0f;
            l.cone_deg = 45.0f;
            l.width = 1.0f; l.height = 1.0f;
            g->sel_light = nora_scene_add_light(g->scene, &l);
            scene_changed(g);
        }
    }
    cui_scroll_end(ui);
}

static cui_color to_ui_color(v3 c) {
    cui_color r;
    r.r = (uint8_t)(nclampf(nora_linear_to_srgb(c.x), 0, 1) * 255.0f + 0.5f);
    r.g = (uint8_t)(nclampf(nora_linear_to_srgb(c.y), 0, 1) * 255.0f + 0.5f);
    r.b = (uint8_t)(nclampf(nora_linear_to_srgb(c.z), 0, 1) * 255.0f + 0.5f);
    r.a = 255;
    return r;
}
static v3 from_ui_color(cui_color c) {
    return v3_make(nora_srgb_to_linear(c.r / 255.0f), nora_srgb_to_linear(c.g / 255.0f), nora_srgb_to_linear(c.b / 255.0f));
}

static int color_edit(cui_ctx *ui, const char *id, v3 *c) {
    cui_color cc = to_ui_color(*c);
    if (cui_color_picker(ui, id, &cc)) { *c = from_ui_color(cc); return 1; }
    return 0;
}


static void transform_fields(nora_gui *g, cui_ctx *ui) {
    nora_mesh *me = &g->scene->meshes[g->sel_mesh];
    static const char *const ax[3] = { "X", "Y", "Z" };
    int k, changed = 0;
    char id[16];
    if (g->field_mesh != g->sel_mesh) {
        g->f_t[0] = me->translate.x; g->f_t[1] = me->translate.y; g->f_t[2] = me->translate.z;
        g->f_r[0] = me->euler_deg.x; g->f_r[1] = me->euler_deg.y; g->f_r[2] = me->euler_deg.z;
        g->f_s[0] = me->scale.x; g->f_s[1] = me->scale.y; g->f_s[2] = me->scale.z;
        g->field_mesh = g->sel_mesh;
    }
    /* one row per axis: the number fields need the width for their value and - / + buttons */
    cui_label(ui, "Location");
    for (k = 0; k < 3; k++) cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
        snprintf(id, sizeof id, "t%d", k);
        cui_text(ui, ax[k], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        changed |= cui_number(ui, id, &g->f_t[k], -1e6, 1e6, .step = 1, .decimals = 3, .width = CUI_FILL);
    }
    cui_label(ui, "Rotation (degrees, XYZ order)");
    for (k = 0; k < 3; k++) cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
        snprintf(id, sizeof id, "r%d", k);
        cui_text(ui, ax[k], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        changed |= cui_number(ui, id, &g->f_r[k], -360, 360, .step = 5, .decimals = 2, .width = CUI_FILL);
    }
    cui_label(ui, "Scale");
    for (k = 0; k < 3; k++) cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
        snprintf(id, sizeof id, "s%d", k);
        cui_text(ui, ax[k], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        changed |= cui_number(ui, id, &g->f_s[k], -1e4, 1e4, .step = 0.1, .decimals = 3, .width = CUI_FILL);
    }
    if (changed) {
        nora_xform x;
        x.translate = v3_make((float)g->f_t[0], (float)g->f_t[1], (float)g->f_t[2]);
        x.euler_deg = v3_make((float)g->f_r[0], (float)g->f_r[1], (float)g->f_r[2]);
        x.rot = quat_from_euler_deg(x.euler_deg);
        x.scale = v3_make((float)g->f_s[0], (float)g->f_s[1], (float)g->f_s[2]);
        field_transform(g, &x);
        g->field_mesh = g->sel_mesh;   /* keep the typed values */
    }
    cui_row(ui, .gap = 6) {
        if (cui_button(ui, "Duplicate", .icon = CUI_ICON_COPY, .size = CUI_SIZE_SM)) do_duplicate(g);
        if (cui_button(ui, "Delete", .icon = CUI_ICON_TRASH_2, .size = CUI_SIZE_SM)) do_delete(g);
        if (cui_button(ui, "Reset", .icon = CUI_ICON_ROTATE_CCW, .size = CUI_SIZE_SM)) {
            nora_xform x;
            x.translate = v3_make(0, 0, 0); x.scale = v3_make(1, 1, 1); x.euler_deg = v3_make(0, 0, 0); x.rot = quat_identity();
            stop_render(g);
            nora_edit_transform(&g->hist, g->scene, g->sel_mesh, &x, "Reset transform");
            g->field_mesh = -2;
            scene_changed(g);
        }
    }
}

static int vec3_fields(cui_ctx *ui, const char *prefix, v3 *value);
static void gui_assign_material(nora_gui *g, int mat) {
    int i;
    if (g->sel_mesh < 0 || mat < 0 || mat >= g->scene->nmats) return;
    for (i = 0; i < g->scene->ntris; i++)
        if (g->scene->tris[i].mesh == g->sel_mesh) g->scene->tris[i].mat = mat;
    g->sel_mat = mat;
    scene_changed(g);
    logf_(g, "assigned material %s to %s", g->scene->mats[mat].name,
          g->scene->meshes[g->sel_mesh].name);
}

static void properties_panel(nora_gui *g, cui_ctx *ui) {
    nora_material *m;
    int changed = 0, type;
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "props_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 12, .gap = 10 });
    if (g->sel_mesh >= 0 && g->sel_mesh < g->scene->nmeshes) {
        static const char *mat_names[256];
        int cur = -1, i;
        for (i = 0; i < g->scene->ntris && cur < 0; i++)
            if (g->scene->tris[i].mesh == g->sel_mesh) cur = g->scene->tris[i].mat;
        for (i = 0; i < g->scene->nmats && i < 256; i++) mat_names[i] = g->scene->mats[i].name;
        cui_heading(ui, g->scene->meshes[g->sel_mesh].name, 4);
        cui_label(ui, "Material (assign to this model)");
        if (cur >= 0 && cui_select(ui, "mesh_material", mat_names,
                                   g->scene->nmats < 256 ? g->scene->nmats : 256, &cur))
            gui_assign_material(g, cur);
        cui_separator(ui);
    }
    if (g->sel_light >= 0 && g->sel_light < g->scene->nalights) {
        nora_light *l = &g->scene->alights[g->sel_light];
        static const char *const ltypes[] = { "Point", "Spot", "Distant", "Rect", "Disk", "Cylinder" };
        int lt = (int)l->type, lc = 0;
        double grp = l->group, sgrp = l->shadow_group;
        cui_heading(ui, "Light", 4);
        if (cui_select(ui, "light_type", ltypes, 6, &lt, .label = "Type")) { l->type = (nora_light_type)lt; lc = 1; }
        cui_label(ui, "Colour");
        lc |= color_edit(ui, "light_color", &l->color);
        lc |= cui_slider(ui, "Intensity", &l->intensity, 0, 1000, .show_value = true, .format = "%.1f");
        cui_label(ui, "Position");
        lc |= vec3_fields(ui, "light_pos", &l->position);
        cui_label(ui, "Direction");
        lc |= vec3_fields(ui, "light_dir", &l->direction);
        lc |= cui_slider(ui, "Spot cone (deg)", &l->cone_deg, 1, 180, .show_value = true, .format = "%.0f");
        lc |= cui_slider(ui, "Penumbra", &l->penumbra, 0, 1, .show_value = true, .format = "%.2f");
        lc |= cui_slider(ui, "Width / radius", &l->width, 0.01f, 100, .show_value = true, .format = "%.2f");
        lc |= cui_slider(ui, "Height", &l->height, 0.01f, 100, .show_value = true, .format = "%.2f");
        lc |= cui_slider(ui, "Gobo filter", &l->gobo, 0, 1, .show_value = true, .format = "%.2f");
        lc |= cui_slider(ui, "Barn-door cut (deg, 0 = off)", &l->barn_deg, 0, 180, .show_value = true, .format = "%.0f");
        lc |= cui_slider(ui, "Cookie filter", &l->cookie, 0, 1, .show_value = true, .format = "%.2f");
        if (cui_number(ui, "light_group", &grp, 0, 63, .label = "LightMix / linking group", .step = 1)) { l->group = (int)grp; lc = 1; }
        if (cui_number(ui, "light_sgroup", &sgrp, 0, 63, .label = "Shadow-link group", .step = 1)) { l->shadow_group = (int)sgrp; lc = 1; }
        if (lc) scene_changed(g);
        cui_separator(ui);
    }
    if (g->sel_mesh >= 0 && g->sel_mesh < g->scene->nmeshes && !g->scene->meshes[g->sel_mesh].hidden) {
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_icon(ui, CUI_ICON_BOX, 16, CUI_COLOR_ACCENT);
            cui_heading(ui, g->scene->meshes[g->sel_mesh].name, 4);
        }
        transform_fields(g, ui);
        cui_label(ui, "Geometry");
        cui_row(ui, .gap = 8) {
            cui_number(ui, "subdiv_levels", &g->subdiv_levels, 1, 4, .label = "Subdiv levels", .step = 1, .width = CUI_FILL);
            cui_number(ui, "subdiv_disp", &g->subdiv_disp, 0, 10, .label = "Displacement", .step = 0.1, .decimals = 2, .width = CUI_FILL);
        }
        if (cui_button(ui, "Subdivide (Loop)", .size = CUI_SIZE_SM)) {
            if (nora_scene_subdivide_mesh(g->scene, g->sel_mesh, (int)g->subdiv_levels, (float)g->subdiv_disp) == 0)
                scene_changed(g);
            else logf_(g, "subdivide failed");
        }
        cui_row(ui, .gap = 8) {
            cui_number(ui, "scatter_count", &g->scatter_count, 1, 100000, .label = "Scatter count", .step = 10, .width = CUI_FILL);
            cui_number(ui, "scatter_radius", &g->scatter_radius, 0.1, 1000, .label = "Scatter radius", .step = 0.5, .decimals = 1, .width = CUI_FILL);
        }
        if (cui_button(ui, "Scatter instances", .size = CUI_SIZE_SM)) {
            v3 c = nora_mesh_center(&g->scene->meshes[g->sel_mesh]);
            int n = nora_scene_scatter(g->scene, g->sel_mesh, (int)g->scatter_count, c,
                                       (float)g->scatter_radius, 0.8f, 1.2f, 12345);
            logf_(g, "scattered %d instances", n);
            scene_changed(g);
        }
        if (cui_button(ui, "Add instance (offset +X)", .size = CUI_SIZE_SM)) {
            int ni = nora_scene_add_instance(g->scene, g->sel_mesh, v3_make(2, 0, 0),
                                             v3_make(1, 1, 1), v3_make(0, 0, 0), -1, NULL);
            if (ni >= 0) { select_mesh(g, ni); scene_changed(g); }
            else logf_(g, "instance failed");
        }
        cui_heading(ui, "Distribute instances", 5);
        cui_row(ui, .gap = 8) {
            cui_number(ui, "inst_count_x", &g->inst_count_x, 1, 1000, .label = "Count X", .step = 1, .width = CUI_FILL);
            cui_number(ui, "inst_count_z", &g->inst_count_z, 1, 1000, .label = "Count Z", .step = 1, .width = CUI_FILL);
            cui_number(ui, "inst_spacing", &g->inst_spacing, 0.01, 10000, .label = "Spacing", .step = 0.5, .decimals = 2, .width = CUI_FILL);
        }
        if (cui_button(ui, "Distribute grid instances", .size = CUI_SIZE_SM)) {
            int n = nora_scene_distribute_instances(g->scene, g->sel_mesh,
                        (int)g->inst_count_x, (int)g->inst_count_z,
                        (float)g->inst_spacing);
            logf_(g, "distributed %d instances of %s", n,
                  g->scene->meshes[g->sel_mesh].name);
            scene_changed(g);
        }
        {
            int inst = 0, inst_tris = 0, shared = 0, shared_tris = 0;
            nora_scene_instance_stats(g->scene, &inst, &inst_tris);
            nora_scene_embree_instance_stats(g->scene, &shared, NULL, &shared_tris);
            cui_textf(ui, "Instances: %d (%d tris, %d shared in Embree)",
                      inst, inst_tris, shared);
            cui_muted(ui, "Instances share the original geometry when rendering; fast navigate shows the low-poly proxy.");
        }
        cui_separator(ui);
    }
    if (g->sel_mat < 0 || g->sel_mat >= g->scene->nmats) {
        cui_muted(ui, "Select an object or a material in the outliner.");
        cui_scroll_end(ui);
        return;
    }
    m = &g->scene->mats[g->sel_mat];
    cui_heading(ui, m->name, 4);
    if (m->shader >= 0) {
        cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
            cui_badge(ui, "OSL shader", .tone = CUI_TONE_ACCENT);
            cui_text(ui, g->scene->shaders[m->shader].name, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY, .nowrap = true);
        }
        if (cui_button(ui, "Use built-in material", .size = CUI_SIZE_SM, .icon = CUI_ICON_X)) { m->shader = -1; g->graphs[g->sel_mat].used = 0; changed = 1; }
    }
    type = (int)m->type;
    if (cui_select(ui, "mat_type", nora_mat_type_names, NORA_MAT_TYPE_COUNT, &type, .label = "Type")) { m->type = (nora_mat_type)type; changed = 1; }
    cui_label(ui, m->type == NORA_MAT_CONDUCTOR ? "Reflectance" : (m->type == NORA_MAT_DIELECTRIC ? "Tint" : "Base color"));
    changed |= color_edit(ui, "mat_color", &m->color);
    if (m->type == NORA_MAT_CONDUCTOR) { cui_label(ui, "Edge tint"); changed |= color_edit(ui, "mat_edge", &m->edge_tint); }
    if (m->type != NORA_MAT_DIFFUSE) changed |= cui_slider(ui, "Roughness", &m->roughness, 0, 1, .show_value = true, .format = "%.2f");
    if (m->type == NORA_MAT_DIELECTRIC || m->type == NORA_MAT_PLASTIC) changed |= cui_slider(ui, "IOR", &m->ior, 1.0f, 2.5f, .show_value = true, .format = "%.3f");
    if (m->type == NORA_MAT_DIELECTRIC) {
        changed |= cui_slider(ui, "Abbe number (0 = no dispersion)", &m->abbe, 0, 90, .show_value = true, .format = "%.0f");
        cui_muted(ui, "Dispersion is visible in spectral mode.");
    }
    if (m->type == NORA_MAT_DISNEY || m->type == NORA_MAT_OPENPBR) {
        changed |= cui_slider(ui, "Metallic", &m->metallic, 0, 1, .show_value = true, .format = "%.2f");
        changed |= cui_slider(ui, "Specular", &m->specular, 0, 1, .show_value = true, .format = "%.2f");
        changed |= cui_slider(ui, "Clearcoat", &m->clearcoat, 0, 1, .show_value = true, .format = "%.2f");
    }
    if (m->type == NORA_MAT_OPENPBR) {
        changed |= cui_slider(ui, "Transmission", &m->transmission, 0, 1, .show_value = true, .format = "%.2f");
        changed |= cui_slider(ui, "Sheen / fuzz", &m->sheen, 0, 1, .show_value = true, .format = "%.2f");
    }
    changed |= cui_slider(ui, "Thin-film thickness (nm, 0 = off)", &m->film_thickness, 0, 1000, .show_value = true, .format = "%.0f");
    {
        double prio = m->priority;
        if (cui_number(ui, "mat_priority", &prio, -100, 100, .label = "Nested-dielectric priority", .step = 1)) { m->priority = (int)prio; changed = 1; }
    }
    cui_label(ui, "Textures");
    cui_input(ui, "tex_path", g->tex_path, sizeof g->tex_path, .label = "Texture file (.png/.jpg/.hdr)");
    cui_row(ui, .gap = 8) {
        if (cui_button(ui, "Set colour map", .size = CUI_SIZE_SM)) {
            int ti = nora_scene_load_texture(g->scene, g->tex_path);
            if (ti >= 0) { m->color_tex = ti; changed = 1; } else logf_(g, "texture: cannot load %s", g->tex_path);
        }
        if (cui_button(ui, "Set normal map", .size = CUI_SIZE_SM)) {
            int ti = nora_scene_load_texture(g->scene, g->tex_path);
            if (ti >= 0) { m->normal_tex = ti; changed = 1; } else logf_(g, "texture: cannot load %s", g->tex_path);
        }
        if (cui_button(ui, "Clear maps", .size = CUI_SIZE_SM)) { m->color_tex = -1; m->normal_tex = -1; changed = 1; }
    }
    if (m->normal_tex >= 0)
        changed |= cui_slider(ui, "Normal strength", &m->normal_strength, 0, 4, .show_value = true, .format = "%.2f");
    cui_separator(ui);
    cui_label(ui, "Subsurface scattering");
    changed |= cui_slider(ui, "SSS weight", &m->sss_weight, 0, 1, .show_value = true, .format = "%.2f");
    if (m->sss_weight > 0.0f) {
        changed |= cui_slider(ui, "SSS radius", &m->sss_radius, 0.01f, 100.0f, .show_value = true, .format = "%.2f");
        changed |= color_edit(ui, "mat_sss", &m->sss_color);
    }
    cui_separator(ui);
    cui_label(ui, "Emission");
    {
        int emission_changed = 0;
        bool ts = m->two_sided != 0;
        emission_changed |= color_edit(ui, "mat_emit", &m->emission);
        emission_changed |= cui_slider(ui, "Strength", &m->emission_strength, 0, 50, .show_value = true, .format = "%.1f");
        if (cui_switch(ui, "Two-sided emission", &ts)) { m->two_sided = ts; emission_changed = 1; }
        if (changed || emission_changed) material_changed(g, emission_changed);
    }
    cui_scroll_end(ui);
}


/* ------------------------------------------------------- output actions */
/* Blocking exports mirroring the CLI passes, using current panel settings. */
static void gui_write_aovs(nora_gui *g) {
    nora_settings st; size_t np; float *bufs[7]; nora_aov_set set; int bi;
    const char *names[7] = { "albedo", "normal", "depth", "position", "uv", "object-id", "material-id" };
    char path[1024];
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    np = (size_t)st.width * st.height;
    for (bi = 0; bi < 7; bi++) bufs[bi] = (float *)malloc(sizeof(float) * 3 * np);
    set.albedo = bufs[0]; set.normal = bufs[1]; set.depth = bufs[2];
    set.position = bufs[3]; set.uv = bufs[4]; set.object_id = bufs[5]; set.material_id = bufs[6];
    if (!bufs[0] || nora_render_aovs_ex(g->scene, &st, &set) != 0) { logf_(g, "AOV render failed"); }
    else {
        for (bi = 0; bi < 7; bi++) {
            snprintf(path, sizeof path, "%s-%s.pfm", g->aov_prefix, names[bi]);
            nora_write_pfm(path, bufs[bi], st.width, st.height);
        }
        logf_(g, "wrote AOVs %s-{albedo,normal,depth,position,uv,object-id,material-id}.pfm", g->aov_prefix);
    }
    for (bi = 0; bi < 7; bi++) free(bufs[bi]);
}
static void gui_write_lpe(nora_gui *g) {
    nora_settings st, dst; size_t np, k; float *direct, *beauty; char path[1024];
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    np = (size_t)st.width * st.height;
    direct = (float *)malloc(sizeof(float) * 3 * np);
    beauty = (float *)malloc(sizeof(float) * 3 * np);
    dst = st; dst.max_depth = 1; dst.integrator = NORA_INT_PT;
    if (!direct || !beauty || nora_render_blocking(g->scene, &st, beauty, NULL) != 0 ||
        nora_render_blocking(g->scene, &dst, direct, NULL) != 0) { logf_(g, "LPE render failed"); }
    else {
        snprintf(path, sizeof path, "%s-direct.pfm", g->aov_prefix);
        nora_write_pfm(path, direct, st.width, st.height);
        for (k = 0; k < 3 * np; k++) { beauty[k] -= direct[k]; if (beauty[k] < 0) beauty[k] = 0; }
        snprintf(path, sizeof path, "%s-indirect.pfm", g->aov_prefix);
        nora_write_pfm(path, beauty, st.width, st.height);
        logf_(g, "wrote LPE passes %s-{direct,indirect}.pfm", g->aov_prefix);
    }
    free(direct); free(beauty);
}
static void gui_write_lpe_expr(nora_gui *g) {
    nora_lpe_kind kind = nora_lpe_parse(g->lpe_expr);
    nora_settings st, dst;
    size_t np, k;
    float *direct = NULL, *beauty = NULL;
    if (kind == NORA_LPE_INVALID) {
        logf_(g, "unsupported LPE expression %s (try C.*L, C<RD>L, C<RD>.*L)", g->lpe_expr);
        return;
    }
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    np = (size_t)st.width * st.height;
    beauty = (float *)malloc(sizeof(float) * 3 * np);
    if (!beauty || nora_render_blocking(g->scene, &st, beauty, NULL) != 0) {
        logf_(g, "LPE render failed");
        free(beauty);
        return;
    }
    if (kind == NORA_LPE_BEAUTY) {
        nora_write_image(g->lpe_file, beauty, st.width, st.height,
                         g->exposure, (nora_tonemap)g->tonemap_idx);
    } else {
        direct = (float *)malloc(sizeof(float) * 3 * np);
        dst = st; dst.max_depth = 1; dst.integrator = NORA_INT_PT;
        if (!direct || nora_render_blocking(g->scene, &dst, direct, NULL) != 0) {
            logf_(g, "LPE render failed");
            free(direct); free(beauty);
            return;
        }
        if (kind == NORA_LPE_INDIRECT)
            for (k = 0; k < 3 * np; k++) {
                direct[k] = beauty[k] - direct[k];
                if (direct[k] < 0) direct[k] = 0;
            }
        nora_write_image(g->lpe_file, direct, st.width, st.height,
                         g->exposure, (nora_tonemap)g->tonemap_idx);
    }
    logf_(g, "wrote LPE pass %s -> %s", g->lpe_expr, g->lpe_file);
    free(direct); free(beauty);
}
static void gui_write_exr(nora_gui *g, int deep) {
    nora_settings st; size_t np; float *img, *bufs[7]; nora_aov_set set; int bi, rc;
    if (!nora_exr_available()) { logf_(g, "EXR: OpenEXR not compiled in"); return; }
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    np = (size_t)st.width * st.height;
    img = (float *)malloc(sizeof(float) * 3 * np);
    for (bi = 0; bi < 7; bi++) bufs[bi] = (float *)malloc(sizeof(float) * 3 * np);
    set.albedo = bufs[0]; set.normal = bufs[1]; set.depth = bufs[2];
    set.position = bufs[3]; set.uv = bufs[4]; set.object_id = bufs[5]; set.material_id = bufs[6];
    if (!img || !bufs[0] || nora_render_blocking(g->scene, &st, img, NULL) != 0 ||
        nora_render_aovs_ex(g->scene, &st, &set) != 0) { logf_(g, "EXR render failed"); rc = -1; }
    else if (deep) {
        rc = nora_write_exr_deep(g->save_path, img, bufs[2], st.width, st.height);
        logf_(g, rc == 0 ? "wrote deep EXR %s" : "deep EXR failed", g->save_path);
    } else {
        nora_exr_layer layers[8];
        layers[0].name = ""; layers[0].rgb = img;
        layers[1].name = "albedo"; layers[1].rgb = bufs[0];
        layers[2].name = "normal"; layers[2].rgb = bufs[1];
        layers[3].name = "depth"; layers[3].rgb = bufs[2];
        layers[4].name = "position"; layers[4].rgb = bufs[3];
        layers[5].name = "uv"; layers[5].rgb = bufs[4];
        layers[6].name = "object_id"; layers[6].rgb = bufs[5];
        layers[7].name = "material_id"; layers[7].rgb = bufs[6];
        rc = nora_write_exr_layers(g->save_path, layers, 8, NULL, NULL, st.width, st.height);
        logf_(g, rc == 0 ? "wrote multi-layer EXR %s" : "multi-layer EXR failed", g->save_path);
    }
    free(img);
    for (bi = 0; bi < 7; bi++) free(bufs[bi]);
}
static void gui_lightmix(nora_gui *g) {
    nora_settings st; int groups[64], ng = 0, gi, li; float *passes; char path[1024];
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    for (li = 0; li < g->scene->nalights; li++) {
        int grp = g->scene->alights[li].group, seen = 0, k;
        for (k = 0; k < ng; k++) if (groups[k] == grp) seen = 1;
        if (!seen && ng < 64) groups[ng++] = grp;
    }
    passes = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height * (ng + 1));
    if (!passes || nora_render_lightmix(g->scene, &st, groups, ng, passes) != 0) { logf_(g, "LightMix failed"); }
    else {
        snprintf(path, sizeof path, "%s-base.pfm", g->aov_prefix);
        nora_write_image(path, passes, st.width, st.height, g->exposure, (nora_tonemap)g->tonemap_idx);
        for (gi = 0; gi < ng; gi++) {
            snprintf(path, sizeof path, "%s-group%d.pfm", g->aov_prefix, groups[gi]);
            nora_write_image(path, passes + (size_t)(gi + 1) * 3 * st.width * st.height,
                             st.width, st.height, g->exposure, (nora_tonemap)g->tonemap_idx);
        }
        logf_(g, "LightMix: base + %d group passes (%s-*.pfm)", ng, g->aov_prefix);
    }
    free(passes);
}
static void gui_bake(nora_gui *g) {
    nora_settings st; float *img;
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
    if (!img || nora_render_bake(g->scene, &st, img) != 0) logf_(g, "bake failed");
    else {
        nora_write_image(g->save_path, img, st.width, st.height, g->exposure, (nora_tonemap)g->tonemap_idx);
        logf_(g, "baked %dx%d UV lighting to %s", st.width, st.height, g->save_path);
    }
    free(img);
}
static void gui_tiles(nora_gui *g) {
    nora_settings st; float *img;
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
    if (!img || nora_render_tiles(g->scene, &st, (int)g->tiles_nx, (int)g->tiles_ny, img) != 0)
        logf_(g, "tile rendering failed");
    else {
        nora_write_image(g->save_path, img, st.width, st.height, g->exposure, (nora_tonemap)g->tonemap_idx);
        logf_(g, "rendered %dx%d tiles to %s", (int)g->tiles_nx, (int)g->tiles_ny, g->save_path);
    }
    free(img);
}
static void gui_tile_server_toggle(nora_gui *g) {
    if (g->tile_server) {
        int served = nora_tile_server_served(g->tile_server);
        nora_tile_server_stop(g->tile_server);
        g->tile_server = NULL;
        logf_(g, "tile server stopped (%d frames served)", served);
        return;
    }
    {
        nora_settings st;
        if (ensure_built(g) != 0) return;
        base_settings(g, &st);
        g->tile_server = nora_tile_server_start(g->scene, &st, (int)g->tile_port);
        if (g->tile_server)
            logf_(g, "tile server listening on port %d (scene/settings snapshot)",
                  nora_tile_server_port(g->tile_server));
        else
            logf_(g, "tile server failed to bind port %d", (int)g->tile_port);
    }
}
static void gui_tile_client(nora_gui *g) {
    char host[256];
    int port = 0;
    nora_settings st;
    float *img;
    base_settings(g, &st);
    if (sscanf(g->tile_host, "%255[^:]:%d", host, &port) != 2) {
        logf_(g, "tile client: use host:port");
        return;
    }
    img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
    if (!img || nora_tile_client_fetch(host, port, st.width, st.height, img) != 0)
        logf_(g, "tile client fetch from %s failed", g->tile_host);
    else {
        nora_write_image(g->save_path, img, st.width, st.height, g->exposure,
                         (nora_tonemap)g->tonemap_idx);
        logf_(g, "frame from tile server %s written to %s", g->tile_host, g->save_path);
    }
    free(img);
}
static void gui_frames(nora_gui *g) {
    nora_settings st; float *accum = NULL, *frame; int fr;
    if (ensure_built(g) != 0) return;
    base_settings(g, &st);
    frame = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
    if (!frame) return;
    {
        nora_camera saved_cam = g->scene->cam;
        for (fr = (int)g->frame_start; fr <= (int)g->frame_end; fr++) {
        char path[1024];
        const char *pct = strstr(g->save_path, "%04d");
        st.seed = (uint64_t)g->seed + (uint64_t)fr;
        if (g->scene->ncam_keys > 0) {
            nora_camera fc;
            if (nora_cam_eval(g->scene, (float)fr, &saved_cam, &fc))
                g->scene->cam = fc;
        }
        if (nora_render_blocking(g->scene, &st, frame, NULL) != 0) { logf_(g, "frame %d failed", fr); break; }
        if (g->temporal > 0 && accum) nora_temporal_blend(accum, frame, st.width, st.height, (float)g->temporal);
        else {
            if (!accum) accum = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
            memcpy(accum, frame, sizeof(float) * 3 * (size_t)st.width * st.height);
        }
        if (pct) snprintf(path, sizeof path, "%.*s%04d%s", (int)(pct - g->save_path), g->save_path, fr, pct + 4);
        else snprintf(path, sizeof path, "nora_%04d.png", fr);
        nora_write_image(path, accum, st.width, st.height, g->exposure, (nora_tonemap)g->tonemap_idx);
        logf_(g, "frame %d -> %s", fr, path);
        }
        g->scene->cam = saved_cam;
        cam_from_scene(g);
    }
    free(accum); free(frame);
}

static void render_panel(nora_gui *g, cui_ctx *ui) {
    static const char *const modes[] = { "RGB", "Spectral" };
    static const char *const ints[] = { "MLT (PSSMLT)", "Path tracer", "BDPT", "MMLT (multiplexed)" };
    static const char *const tms[] = { "Clamp", "Reinhard", "ACES" };
    nora_render_stats rs;
    int running = nora_gui_is_rendering(g);
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "render_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 12, .gap = 10 });
    cui_row(ui, .gap = 8) {
        if (cui_button(ui, "Render", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLAY, .shortcut = "F12")) nora_gui_command(g, "render");
        if (running && g->render_kind == 2) {
            if (cui_button(ui, "Pause", .icon = CUI_ICON_PAUSE)) pause_render(g);
        } else {
            if (cui_button(ui, "Resume", .icon = CUI_ICON_PLAY, .disabled = !g->render || g->render_kind != 2 || !nora_render_can_resume(g->render))) resume_render(g);
        }
        if (cui_button(ui, "Stop", .icon = CUI_ICON_SQUARE, .disabled = !running)) { if (g->render) nora_render_request_stop(g->render); g->cam_pending = 0; }
        if (cui_button(ui, "Save image", .icon = CUI_ICON_SAVE)) menu_save_image(g);
    }
    cui_input(ui, "save_path", g->save_path, sizeof g->save_path, .label = "Output file (.png, .exr, .pfm)");
    if (g->render) {
        nora_render_get_stats(g->render, &rs);
        cui_progress(ui, nora_render_progress(g->render), .show_value = true);
        if (rs.phase == 1) cui_muted(ui, "MLT bootstrap...");
        else if ((nora_render_settings(g->render)->integrator == NORA_INT_MLT ||
                  nora_render_settings(g->render)->integrator == NORA_INT_MMLT) && g->render_kind == 2)
            cui_textf(ui, "%.1f s  -  %lld mutations  -  acceptance %.0f%%%s", rs.elapsed, (long long)rs.samples, 100.0 * rs.acceptance, rs.phase == 4 ? "  -  paused" : "");
        else cui_textf(ui, "%.1f s  -  %lld samples%s", rs.elapsed, (long long)rs.samples, rs.phase == 4 ? "  -  paused" : "");
        if (g->profile) {
            const nora_settings *st = nora_render_settings(g->render);
            cui_textf(ui, "profile: %s %dx%d spp=%d threads=%d elapsed=%.3fs samples=%lld samples/s=%.0f",
                      nora_integrator_name(st->integrator), st->width, st->height,
                      st->spp, st->threads, rs.elapsed, (long long)rs.samples,
                      rs.elapsed > 0.0 ? (double)rs.samples / rs.elapsed : 0.0);
        }
    }
    cui_row(ui, .gap = 8) {
        if (cui_button(ui, "Save checkpoint", .icon = CUI_ICON_SAVE, .size = CUI_SIZE_SM, .disabled = !g->render || g->render_kind != 2)) menu_checkpoint(g, 0);
        if (cui_button(ui, "Resume from checkpoint", .icon = CUI_ICON_HISTORY, .size = CUI_SIZE_SM)) menu_checkpoint(g, 1);
    }
    cui_input(ui, "ckpt_path", g->ckpt_path, sizeof g->ckpt_path, .label = "Checkpoint file (.nrck)");
    cui_separator(ui);
    cui_label(ui, "Mode");
    cui_segmented(ui, "mode", modes, 2, &g->mode_idx, .full_width = true);
    cui_select(ui, "integrator", ints, 4, &g->integrator_idx, .label = "Integrator");
    cui_slider(ui, "Large step probability", &g->p_large, 0.01f, 1.0f, .show_value = true, .format = "%.2f");
    cui_slider(ui, "MLT sigma", &g->sigma, 0.0005f, 0.05f, .show_value = true, .format = "%.4f");
    if (cui_number(ui, "spp", &g->spp, 1, 1e6, .label = (g->integrator_idx == 1 || g->integrator_idx == 2) ? "Samples per pixel" : "Mutations per pixel", .step = 16)) {
        if (g->render && g->render_kind == 2 && !nora_render_is_running(g->render)) nora_render_set_spp(g->render, (int)g->spp);
    }
    cui_number(ui, "time", &g->time_limit, 0, 1e5, .label = "Time limit (s, 0 = none)", .step = 10);
    cui_number(ui, "threads", &g->threads, 0, 256, .label = "Threads (0 = all cores)", .step = 1);
    cui_number(ui, "depth", &g->max_depth, 1, 64, .label = "Max path depth", .step = 1);
    cui_row(ui, .gap = 8) {
        cui_number(ui, "w", &g->width, 16, 8192, .label = "Width", .step = 64, .width = CUI_FILL);
        cui_number(ui, "h", &g->height, 16, 8192, .label = "Height", .step = 64, .width = CUI_FILL);
    }
    cui_switch(ui, "Switch to MLT when the camera stops", &g->auto_mlt);
    cui_switch(ui, "Profiling summary", &g->profile);
    cui_label(ui, "Sampling");
    cui_switch(ui, "Path guiding (PT)", &g->guiding);
    cui_switch(ui, "SMS caustics (biased)", &g->sms);
    cui_switch(ui, "Sobol sampler (PT/BDPT)", &g->sobol);
    cui_switch(ui, "Adaptive sampling (PT)", &g->adaptive);
    cui_switch(ui, "ReSTIR direct-light resampling (PT)", &g->restir);
    cui_switch(ui, "Embree traversal (off = built-in BVH)", &g->embree);
    cui_number(ui, "bootstrap", &g->bootstrap, 0, 1e7, .label = "MLT bootstrap paths", .step = 1000);
    cui_number(ui, "chains", &g->chains, 1, 4096, .label = "MLT Markov chains", .step = 1);
    cui_number(ui, "seed", &g->seed, 0, 1e9, .label = "Random seed", .step = 1);
    cui_number(ui, "shutter", &g->shutter, 0, 1, .label = "Shutter fraction", .step = 0.05, .decimals = 2);
    cui_label(ui, "Denoising (applied to the finished render)");
    if (cui_switch(ui, "Guided a-trous denoise", &g->denoise_guided)) g->tex_dirty = 1;
    if (cui_switch(ui, "Intel OIDN denoise", &g->denoise_oidn)) g->tex_dirty = 1;
    if (!nora_oidn_available())
        cui_muted(ui, "OIDN not compiled in: install OpenImageDenoise and rebuild");
    if (cui_number(ui, "gradient", &g->gradient, 0, 100, .label = "Gradient-domain reconstruction lambda (0 = off)", .step = 0.1, .decimals = 2)) g->tex_dirty = 1;
    {
        static const char *const dfs[] = { "None", "Vignette", "Grain", "Sharpen" };
        if (cui_select(ui, "display_filter", dfs, 4, &g->display_filter_idx, .label = "Display filter")) g->tex_dirty = 1;
        if (g->display_filter_idx > 0 &&
            cui_slider(ui, "Display filter amount", &g->display_filter_amt, 0, 2, .show_value = true, .format = "%.2f")) g->tex_dirty = 1;
    }
    cui_input(ui, "ocio_path", g->ocio_path, sizeof g->ocio_path, .label = "OCIO config (.ocio, empty = off)");
    cui_separator(ui);
    if (cui_slider(ui, "Exposure (EV)", &g->exposure, -5, 5, .show_value = true, .format = "%.1f")) g->tex_dirty = 1;
    if (cui_select(ui, "tonemap", tms, 3, &g->tonemap_idx, .label = "Tone mapping")) g->tex_dirty = 1;
    cui_separator(ui);
    cui_label(ui, "Output passes (blocking, current settings)");
    cui_input(ui, "aov_prefix", g->aov_prefix, sizeof g->aov_prefix, .label = "Pass file prefix");
    cui_row(ui, .gap = 8) {
        if (cui_button(ui, "Write AOVs", .size = CUI_SIZE_SM)) gui_write_aovs(g);
        if (cui_button(ui, "Write LPE", .size = CUI_SIZE_SM)) gui_write_lpe(g);
        if (cui_button(ui, "LightMix", .size = CUI_SIZE_SM)) gui_lightmix(g);
    }
    cui_row(ui, .gap = 8) {
        cui_input(ui, "lpe_expr", g->lpe_expr, sizeof g->lpe_expr, .label = "LPE expression");
        cui_input(ui, "lpe_file", g->lpe_file, sizeof g->lpe_file, .label = "LPE output file");
        if (cui_button(ui, "Write LPE pass", .size = CUI_SIZE_SM)) gui_write_lpe_expr(g);
    }
    cui_row(ui, .gap = 8) {
        if (cui_button(ui, "Multi-layer EXR", .size = CUI_SIZE_SM)) gui_write_exr(g, 0);
        if (cui_button(ui, "Deep EXR", .size = CUI_SIZE_SM)) gui_write_exr(g, 1);
        if (cui_button(ui, "Bake UV lighting", .size = CUI_SIZE_SM)) gui_bake(g);
    }
    if (!nora_exr_available()) cui_muted(ui, "EXR passes need an OpenEXR build");
    cui_row(ui, .gap = 8) {
        cui_number(ui, "tiles_nx", &g->tiles_nx, 1, 64, .label = "Tiles X", .step = 1, .width = CUI_FILL);
        cui_number(ui, "tiles_ny", &g->tiles_ny, 1, 64, .label = "Tiles Y", .step = 1, .width = CUI_FILL);
        if (cui_button(ui, "Render tiles", .size = CUI_SIZE_SM)) gui_tiles(g);
    }
    cui_row(ui, .gap = 8) {
        cui_number(ui, "frame_start", &g->frame_start, 0, 100000, .label = "Frame start", .step = 1, .width = CUI_FILL);
        cui_number(ui, "frame_end", &g->frame_end, 0, 100000, .label = "Frame end", .step = 1, .width = CUI_FILL);
        cui_number(ui, "temporal", &g->temporal, 0, 1, .label = "Temporal blend", .step = 0.05, .decimals = 2, .width = CUI_FILL);
    }
    if (cui_button(ui, "Render sequence (output may contain %04d)", .size = CUI_SIZE_SM)) gui_frames(g);
    cui_label(ui, "Network tiles (distributed rendering)");
    cui_row(ui, .gap = 8) {
        cui_number(ui, "tile_port", &g->tile_port, 1, 65535, .label = "Server port", .step = 1, .width = CUI_FILL);
        if (cui_button(ui, g->tile_server ? "Stop tile server" : "Start tile server", .size = CUI_SIZE_SM))
            gui_tile_server_toggle(g);
    }
    if (g->tile_server)
        cui_textf(ui, "Serving on port %d - %d frames served",
                  nora_tile_server_port(g->tile_server),
                  nora_tile_server_served(g->tile_server));
    cui_input(ui, "tile_host", g->tile_host, sizeof g->tile_host, .label = "Tile server host:port");
    if (cui_button(ui, "Render via tile server", .size = CUI_SIZE_SM)) gui_tile_client(g);
    cui_separator(ui);
    cui_label(ui, "Environment");
    cui_input(ui, "env_path", g->env_path, sizeof g->env_path, .label = "Environment map (.hdr, .png, .jpg)");
    if (cui_button(ui, "Load environment map", .size = CUI_SIZE_SM)) load_env_map(g, g->env_path);
    if (g->scene->env_tex >= 0 && g->scene->env_tex < g->scene->ntexs) {
        cui_textf(ui, "%s (%dx%d)", g->scene->texs[g->scene->env_tex].path,
                  g->scene->texs[g->scene->env_tex].w, g->scene->texs[g->scene->env_tex].h);
        if (cui_slider(ui, "Environment intensity", &g->scene->env_intensity, 0.0f, 4.0f,
                       .show_value = true, .format = "%.2f")) scene_changed(g);
        if (cui_slider(ui, "Environment rotation", &g->scene->env_rotation, -180.0f, 180.0f,
                       .show_value = true, .format = "%.0f deg")) scene_changed(g);
    }
    cui_label(ui, "Constant environment colour");
    if (color_edit(ui, "env_color", &g->scene->env_color)) scene_changed(g);
    cui_row(ui, .gap = 8) {
        cui_number(ui, "sky_elev", &g->sky_elev, -10, 90, .label = "Sky sun elevation", .step = 1, .width = CUI_FILL);
        cui_number(ui, "sky_azim", &g->sky_azim, -180, 360, .label = "Azimuth", .step = 1, .width = CUI_FILL);
        cui_number(ui, "sky_turb", &g->sky_turb, 1, 10, .label = "Turbidity", .step = 0.5, .decimals = 1, .width = CUI_FILL);
    }
    if (cui_button(ui, "Apply Nishita sky", .size = CUI_SIZE_SM)) {
        if (nora_scene_set_sky(g->scene, (float)g->sky_elev, (float)g->sky_azim, (float)g->sky_turb) == 0) {
            g->scene->env_color = v3_make(0, 0, 0);
            scene_changed(g);
        } else logf_(g, "sky failed");
    }
    cui_label(ui, "Volume medium");
    {
        double ss = g->scene->medium_ss, sa = g->scene->medium_sa, gg = g->scene->medium_g, het = g->scene->medium_hetero;
        int mc = 0;
        cui_row(ui, .gap = 8) {
            mc |= cui_number(ui, "med_ss", &ss, 0, 100, .label = "Scattering", .step = 0.1, .decimals = 3, .width = CUI_FILL);
            mc |= cui_number(ui, "med_sa", &sa, 0, 100, .label = "Absorption", .step = 0.1, .decimals = 3, .width = CUI_FILL);
            mc |= cui_number(ui, "med_g", &gg, -0.99, 0.99, .label = "HG g", .step = 0.05, .decimals = 2, .width = CUI_FILL);
            mc |= cui_number(ui, "med_het", &het, 0, 100, .label = "Hetero scale", .step = 0.1, .decimals = 2, .width = CUI_FILL);
        }
        if (mc) {
            g->scene->medium_ss = (float)ss; g->scene->medium_sa = (float)sa;
            g->scene->medium_g = (float)gg; g->scene->medium_hetero = (float)het;
            scene_changed(g);
        }
    }
    cui_input(ui, "volume_path", g->volume_path, sizeof g->volume_path, .label = "OpenVDB volume (.vdb)");
    if (cui_button(ui, "Load volume", .size = CUI_SIZE_SM)) {
        char err[512];
        if (!nora_vdb_available()) logf_(g, "OpenVDB not compiled in");
        else if (nora_scene_load_vdb(g->scene, g->volume_path, 1.0f, err, sizeof err) != 0) logf_(g, "volume: %s", err);
        else { logf_(g, "loaded volume %s", g->volume_path); scene_changed(g); }
    }
    cui_input(ui, "materialx_path", g->materialx_path, sizeof g->materialx_path, .label = "MaterialX file (.mtlx)");
    if (cui_button(ui, "Import MaterialX materials", .size = CUI_SIZE_SM)) {
        char err[512];
        if (nora_scene_load_materialx(g->scene, g->materialx_path, err, sizeof err) != 0) logf_(g, "MaterialX: %s", err);
        else { logf_(g, "imported MaterialX %s", g->materialx_path); ensure_graphs(g); scene_changed(g); }
    }
    cui_separator(ui);
    cui_label(ui, "Files");
    if (cui_switch(ui, "Hot reload (watch the scene's files)", &g->hot_reload) && g->hot_reload) watch_update(g);
    cui_textf(ui, "%d watched file%s, polled every 0.5 s", g->ndeps, g->ndeps == 1 ? "" : "s");
    cui_input(ui, "scene_path", g->scene_path, sizeof g->scene_path, .label = "Scene / model file");
    cui_input(ui, "import_path", g->import_path, sizeof g->import_path, .label = "Import model (.obj/.stl/.ply/.off/.gltf/.glb/.usda/.usd/.usdc/.abc/.step/.iges)");
    cui_input(ui, "export_path", g->export_path, sizeof g->export_path, .label = "Export model (.obj/.stl/.ply/.off/.gltf/.glb)");
    cui_scroll_end(ui);
}


static int vec3_fields(cui_ctx *ui, const char *prefix, v3 *value) {
    static const char *const ax[3] = { "X", "Y", "Z" };
    double f[3] = { value->x, value->y, value->z };
    int k, changed = 0;
    char id[32];
    for (k = 0; k < 3; k++) cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
        snprintf(id, sizeof id, "%s_%d", prefix, k);
        cui_text(ui, ax[k], .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
        changed |= cui_number(ui, id, &f[k], -1e7, 1e7, .step = 1, .decimals = 3, .width = CUI_FILL);
    }
    if (changed) *value = v3_make((float)f[0], (float)f[1], (float)f[2]);
    return changed;
}
static void camera_panel(nora_gui *g, cui_ctx *ui) {
    nora_camera *cam = &g->scene->cam;
    int changed = 0;
    double fov = cam->vfov_deg, aperture = cam->aperture, focus = cam->focus_dist;
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "camera_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 12, .gap = 10 });
    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, CUI_ICON_CAMERA, 16, CUI_COLOR_ACCENT);
        cui_heading(ui, "Camera", 4);
    }
    {
        static const char *const ctypes[] = { "Perspective", "Orthographic", "Spherical", "Fisheye", "Bake (UV)" };
        int ct = (int)cam->type;
        if (cui_select(ui, "cam_type", ctypes, 5, &ct, .label = "Camera type")) { cam->type = (nora_camera_type)ct; changed = 1; }
    }
    cui_label(ui, "Position");
    if (vec3_fields(ui, "cam_pos", &cam->pos)) { cam_from_scene(g); changed = 1; }
    cui_label(ui, "Target");
    if (vec3_fields(ui, "cam_target", &cam->target)) { cam_from_scene(g); changed = 1; }
    cui_label(ui, "Up vector");
    if (vec3_fields(ui, "cam_up", &cam->up)) {
        if (v3_len(cam->up) > 0) cam->up = v3_norm(cam->up);
        changed = 1;
    }
    if (cui_number(ui, "cam_fov", &fov, 1, 179, .label = "Vertical FOV (degrees)", .step = 1, .decimals = 2)) {
        cam->vfov_deg = (float)fov; changed = 1;
    }
    if (cui_slider(ui, "FOV", &cam->vfov_deg, 5.0f, 150.0f, .show_value = true, .format = "%.1f deg")) changed = 1;
    if (cui_number(ui, "cam_aperture", &aperture, 0, 1e6, .label = "Aperture radius (0 = pinhole)", .step = 0.1, .decimals = 4)) {
        cam->aperture = (float)aperture; changed = 1;
    }
    if (cui_number(ui, "cam_focus", &focus, 0, 1e7, .label = "Focus distance (0 = target)", .step = 1, .decimals = 3)) {
        cam->focus_dist = (float)focus; changed = 1;
    }
    cui_row(ui, .gap = 6) {
        if (cui_button(ui, "Frame scene", .size = CUI_SIZE_SM)) {
            nora_scene_frame_camera(g->scene); cam_from_scene(g); changed = 1;
        }
        if (cui_button(ui, "Reset lens", .size = CUI_SIZE_SM)) {
            cam->vfov_deg = 40.0f; cam->aperture = 0.0f; cam->focus_dist = 0.0f;
            cam->up = v3_make(0, 1, 0); changed = 1;
        }
    }
    cui_heading(ui, "Camera animation", 5);
    {
        double max_frame = g->frame_end > g->anim_frame ? g->frame_end : g->anim_frame;
        int ki;
        if (g->scene->ncam_keys > 0 &&
            g->scene->cam_keys[g->scene->ncam_keys - 1].frame > max_frame)
            max_frame = g->scene->cam_keys[g->scene->ncam_keys - 1].frame;
        if (max_frame < 1.0) max_frame = 1.0;
        {
            float frame_f = (float)g->anim_frame;
            if (cui_slider(ui, "Frame", &frame_f, 0.0f, (float)max_frame,
                           .show_value = true, .format = "%.1f")) {
                g->anim_frame = frame_f;
                cam_anim_apply(g);
            }
        }
        cui_row(ui, .gap = 6) {
            cui_number(ui, "anim_frame", &g->anim_frame, 0, 1e6, .label = "Frame", .step = 1, .decimals = 1);
            cui_number(ui, "anim_fps", &g->anim_fps, 1, 240, .label = "FPS", .step = 1, .decimals = 0);
        }
        cui_switch(ui, "Ease (smoothstep) new keys", &g->anim_ease);
        cui_row(ui, .gap = 6) {
            if (cui_button(ui, "Insert keyframe (I)", .size = CUI_SIZE_SM)) {
                g->scene->cam_fps = (float)g->anim_fps;
                nora_cam_key_set(g->scene, (float)g->anim_frame, cam, g->anim_ease);
                logf_(g, "camera keyframe at frame %.1f (%d keys)",
                      g->anim_frame, g->scene->ncam_keys);
            }
            if (cui_button(ui, "Delete key", .size = CUI_SIZE_SM)) {
                if (nora_cam_key_remove(g->scene, (float)g->anim_frame) == 0)
                    logf_(g, "camera keyframe at frame %.1f deleted", g->anim_frame);
            }
            if (cui_button(ui, g->anim_playing ? "Pause" : "Play", .size = CUI_SIZE_SM)) {
                g->anim_playing = !g->anim_playing;
                g->anim_last = 0.0;
            }
        }
        cui_row(ui, .gap = 6) {
            if (cui_button(ui, "Prev key", .size = CUI_SIZE_SM)) {
                float best = -1.0f;
                for (ki = 0; ki < g->scene->ncam_keys; ki++)
                    if (g->scene->cam_keys[ki].frame < (float)g->anim_frame - 1e-4f)
                        best = g->scene->cam_keys[ki].frame;
                if (best >= 0.0f) { g->anim_frame = best; cam_anim_apply(g); }
            }
            if (cui_button(ui, "Next key", .size = CUI_SIZE_SM)) {
                for (ki = 0; ki < g->scene->ncam_keys; ki++)
                    if (g->scene->cam_keys[ki].frame > (float)g->anim_frame + 1e-4f) {
                        g->anim_frame = g->scene->cam_keys[ki].frame;
                        cam_anim_apply(g);
                        break;
                    }
            }
            if (cui_button(ui, "Clear keys", .size = CUI_SIZE_SM)) {
                nora_cam_keys_clear(g->scene);
                g->anim_playing = 0;
            }
        }
        cui_row(ui, .gap = 6) {
            if (cui_button(ui, "Insert object key", .size = CUI_SIZE_SM)) obj_key_insert(g);
            if (cui_button(ui, "Insert env key", .size = CUI_SIZE_SM)) {
                if (g->nenv_keys < 128) {
                    g->env_keys[g->nenv_keys].frame = (float)g->anim_frame;
                    g->env_keys[g->nenv_keys].env_intensity = g->scene->env_intensity;
                    g->nenv_keys++;
                    logf_(g, "env keyframe at %.1f", g->anim_frame);
                }
            }
            if (cui_button(ui, "Turntable 360", .size = CUI_SIZE_SM)) turntable_create(g, 96);
        }
        if (g->nobj_keys > 0)
            cui_textf(ui, "Object keys: %d, env keys: %d", g->nobj_keys, g->nenv_keys);
        for (ki = 0; ki < g->scene->ncam_keys; ki++) {
            char label[96];
            snprintf(label, sizeof label, "Key %.1f  pos %.2f %.2f %.2f  fov %.1f%s",
                     (double)g->scene->cam_keys[ki].frame,
                     (double)g->scene->cam_keys[ki].pos.x,
                     (double)g->scene->cam_keys[ki].pos.y,
                     (double)g->scene->cam_keys[ki].pos.z,
                     (double)g->scene->cam_keys[ki].vfov_deg,
                     g->scene->cam_keys[ki].ease ? "  ease" : "");
            if (cui_button(ui, label, .size = CUI_SIZE_SM)) {
                g->anim_frame = g->scene->cam_keys[ki].frame;
                cam_anim_apply(g);
            }
        }
        if (g->scene->ncam_keys == 0)
            cui_muted(ui, "No keyframes. Move the camera, set a frame, Insert keyframe. Sequence rendering follows the keys.");
    }
    cui_muted(ui, "Drag in the viewport to orbit, pan and dolly. Camera settings are saved in .nora scenes and exported to glTF/GLB.");
    if (changed) camera_changed(g);
    cui_scroll_end(ui);
}

/* ---- Phase 2: material + HDRI library (KeyShot/Marmoset style) ---- */
typedef struct lib_preset {
    const char *cat, *name;
    nora_mat_type type;
    float r, g, b, roughness, metallic, clearcoat, ior, transmission, sheen, sss;
} lib_preset;
static const lib_preset k_presets[] = {
    {"Metals","Polished chrome",NORA_MAT_CONDUCTOR,0.95f,0.95f,0.96f,0.03f,1,0,1.5f,0,0,0},
    {"Metals","Brushed aluminium",NORA_MAT_CONDUCTOR,0.91f,0.92f,0.92f,0.35f,1,0,1.5f,0,0,0},
    {"Metals","Gold",NORA_MAT_CONDUCTOR,1.0f,0.71f,0.29f,0.08f,1,0,1.5f,0,0,0},
    {"Metals","Copper",NORA_MAT_CONDUCTOR,0.95f,0.64f,0.54f,0.12f,1,0,1.5f,0,0,0},
    {"Metals","Blackened steel",NORA_MAT_CONDUCTOR,0.35f,0.35f,0.37f,0.4f,1,0,1.5f,0,0,0},
    {"Metals","Titanium",NORA_MAT_CONDUCTOR,0.62f,0.60f,0.58f,0.25f,1,0,1.5f,0,0,0},
    {"Plastics","Glossy white plastic",NORA_MAT_DISNEY,0.95f,0.95f,0.95f,0.15f,0,0.3f,1.46f,0,0,0},
    {"Plastics","Matte black plastic",NORA_MAT_DISNEY,0.03f,0.03f,0.03f,0.6f,0,0,1.46f,0,0,0},
    {"Plastics","Red plastic",NORA_MAT_DISNEY,0.7f,0.02f,0.02f,0.25f,0,0.5f,1.46f,0,0,0},
    {"Plastics","Blue plastic",NORA_MAT_DISNEY,0.02f,0.1f,0.7f,0.25f,0,0.5f,1.46f,0,0,0},
    {"Paint","Car paint red",NORA_MAT_DISNEY,0.6f,0.01f,0.01f,0.3f,0.6f,1.0f,1.5f,0,0,0},
    {"Paint","Car paint pearl white",NORA_MAT_DISNEY,0.95f,0.94f,0.92f,0.25f,0.3f,1.0f,1.5f,0,0,0},
    {"Paint","Matte paint grey",NORA_MAT_DISNEY,0.4f,0.4f,0.42f,0.7f,0,0,1.5f,0,0,0},
    {"Glass","Clear glass",NORA_MAT_DIELECTRIC,1,1,1,0.0f,0,0,1.52f,0,0,0},
    {"Glass","Frosted glass",NORA_MAT_DIELECTRIC,1,1,1,0.35f,0,0,1.52f,0,0,0},
    {"Glass","Tinted glass",NORA_MAT_DIELECTRIC,0.6f,0.8f,0.7f,0.05f,0,0,1.52f,0,0,0},
    {"Glass","Diamond",NORA_MAT_DIELECTRIC,1,1,1,0.0f,0,0,2.42f,0,0,0},
    {"Fabric","Cotton white",NORA_MAT_OPENPBR,0.9f,0.88f,0.85f,0.9f,0,0,1.4f,0,0.8f,0},
    {"Fabric","Denim blue",NORA_MAT_OPENPBR,0.08f,0.15f,0.35f,0.85f,0,0,1.4f,0,0.6f,0},
    {"Fabric","Velvet red",NORA_MAT_OPENPBR,0.35f,0.01f,0.03f,0.8f,0,0,1.4f,0,1.0f,0},
    {"Fabric","Leather brown",NORA_MAT_DISNEY,0.25f,0.12f,0.05f,0.55f,0,0.2f,1.45f,0,0,0},
    {"Wood","Oak",NORA_MAT_DISNEY,0.55f,0.38f,0.2f,0.6f,0,0.1f,1.45f,0,0,0},
    {"Wood","Walnut",NORA_MAT_DISNEY,0.3f,0.18f,0.1f,0.5f,0,0.2f,1.45f,0,0,0},
    {"Wood","Ebony",NORA_MAT_DISNEY,0.08f,0.05f,0.04f,0.4f,0,0.3f,1.45f,0,0,0},
    {"Stone","Marble white",NORA_MAT_DISNEY,0.92f,0.92f,0.9f,0.2f,0,0.4f,1.5f,0,0,0.2f},
    {"Stone","Concrete",NORA_MAT_DIFFUSE,0.5f,0.5f,0.48f,0.95f,0,0,1.5f,0,0,0},
    {"Stone","Granite dark",NORA_MAT_DISNEY,0.15f,0.15f,0.16f,0.35f,0,0.2f,1.5f,0,0,0},
    {"Skin","Skin",NORA_MAT_DISNEY,0.85f,0.6f,0.5f,0.5f,0,0,1.4f,0,0,0.7f},
    {"Skin","Wax",NORA_MAT_DISNEY,0.95f,0.9f,0.8f,0.4f,0,0,1.4f,0,0,0.9f},
    {"Rubber","Rubber black",NORA_MAT_DIFFUSE,0.02f,0.02f,0.02f,0.9f,0,0,1.5f,0,0,0},
    {"Ceramic","Glazed ceramic",NORA_MAT_DISNEY,0.95f,0.95f,0.96f,0.08f,0,0.8f,1.5f,0,0,0},
    {"Ceramic","Porcelain blue",NORA_MAT_DISNEY,0.2f,0.35f,0.8f,0.1f,0,0.8f,1.5f,0,0,0},
};
static int lib_apply_preset(nora_gui *g, int idx) {
    const lib_preset *pr;
    nora_material m;
    int mi, i;
    if (idx < 0 || idx >= (int)(sizeof k_presets / sizeof k_presets[0])) return -1;
    if (g->sel_mesh < 0 || g->sel_mesh >= g->scene->nmeshes) {
        logf_(g, "library: select a model first");
        return -1;
    }
    pr = &k_presets[idx];
    nora_material_default(&m, pr->name);
    m.type = pr->type;
    m.color = v3_make(pr->r, pr->g, pr->b);
    m.edge_tint = m.color;
    m.roughness = pr->roughness;
    m.metallic = pr->metallic;
    m.clearcoat = pr->clearcoat;
    m.ior = pr->ior;
    m.transmission = pr->transmission;
    m.sheen = pr->sheen;
    m.sss_weight = pr->sss;
    if (pr->sss > 0) { m.sss_color = m.color; m.sss_radius = 0.5f; }
    mi = nora_scene_add_material(g->scene, &m);
    if (mi < 0) return -1;
    for (i = 0; i < g->scene->ntris; i++)
        if (g->scene->tris[i].mesh == g->sel_mesh) g->scene->tris[i].mat = mi;
    g->sel_mat = mi;
    logf_(g, "library: %s applied to %s", pr->name, g->scene->meshes[g->sel_mesh].name);
    scene_changed(g);
    return 0;
}
/* Procedural studio HDRI: gradient + softbox pins, equirect 512x256. */
static int lib_apply_env(nora_gui *g, int kind) {
    static const char *names[] = {"Studio softbox", "Studio dark", "Outdoor sky", "Sunset", "Warehouse"};
    int W = 512, H = 256, x, y, ti;
    float *rgb = (float *)malloc(sizeof(float) * 3 * (size_t)W * H);
    nora_texture *nt;
    if (!rgb || kind < 0 || kind > 4) { free(rgb); return -1; }
    for (y = 0; y < H; y++) {
        float v = (float)y / (H - 1);          /* 0 top .. 1 bottom */
        for (x = 0; x < W; x++) {
            float u = (float)x / (W - 1);
            float r, gg, b;
            if (kind == 0) { r = gg = b = 0.25f + 0.75f * (1.0f - v); }
            else if (kind == 1) { r = gg = b = 0.02f + 0.1f * (1.0f - v); }
            else if (kind == 2) { r = 0.3f + 0.5f * (1 - v); gg = 0.5f + 0.4f * (1 - v); b = 0.9f; if (v > 0.55f) { r = gg = b = 0.3f; } }
            else if (kind == 3) { r = 0.9f; gg = 0.45f + 0.3f * (1 - v); b = 0.25f + 0.4f * (1 - v); if (v > 0.55f) { r = 0.15f; gg = 0.1f; b = 0.1f; } }
            else { r = gg = b = 0.15f + 0.3f * (1 - v); }
            /* softbox pins */
            {
                static const float pins[3][4] = {{0.25f,0.3f,0.18f,6.0f},{0.7f,0.35f,0.12f,4.0f},{0.5f,0.15f,0.3f,3.0f}};
                int k;
                for (k = 0; k < 3; k++) {
                    float du = fabsf(u - pins[k][0]); if (du > 0.5f) du = 1.0f - du;
                    float dv = v - pins[k][1];
                    float d = sqrtf(du * du * 4.0f + dv * dv);
                    float s = pins[k][3] * expf(-d * d / (pins[k][2] * pins[k][2]));
                    r += s; gg += s; b += s;
                }
            }
            rgb[((size_t)y * W + x) * 3 + 0] = r;
            rgb[((size_t)y * W + x) * 3 + 1] = gg;
            rgb[((size_t)y * W + x) * 3 + 2] = b;
        }
    }
    if (g->scene->ntexs >= g->scene->cap_texs) {
        int nc = g->scene->cap_texs ? g->scene->cap_texs * 2 : 16;
        nt = (nora_texture *)realloc(g->scene->texs, sizeof(nora_texture) * (size_t)nc);
        if (!nt) { free(rgb); return -1; }
        g->scene->texs = nt; g->scene->cap_texs = nc;
    }
    ti = g->scene->ntexs++;
    memset(&g->scene->texs[ti], 0, sizeof(nora_texture));
    snprintf(g->scene->texs[ti].path, sizeof g->scene->texs[ti].path, "library:%s", names[kind]);
    g->scene->texs[ti].w = W; g->scene->texs[ti].h = H;
    g->scene->texs[ti].rgb = rgb;
    g->scene->texs[ti].nmips = 1;
    g->scene->texs[ti].mip[0] = rgb;
    g->scene->texs[ti].mip_w[0] = W; g->scene->texs[ti].mip_h[0] = H;
    g->scene->env_tex = ti;
    g->scene->env_color = v3_make(0, 0, 0);
    if (g->scene->env_intensity <= 0) g->scene->env_intensity = 1.0f;
    logf_(g, "library: environment %s", names[kind]);
    scene_changed(g);
    return 0;
}

/* ---- Phase 4: studios + configurator ---- */
static int studio_save(nora_gui *g, const char *name) {
    int i;
    if (g->nstudios >= 16) { logf_(g, "studios: limit 16"); return -1; }
    i = g->nstudios++;
    snprintf(g->studios[i].name, sizeof g->studios[i].name, "%s",
             name && name[0] ? name : "Studio");
    if (!name || !name[0])
        snprintf(g->studios[i].name, sizeof g->studios[i].name, "Studio %d", i + 1);
    g->studios[i].cam = g->scene->cam;
    g->studios[i].env_tex = g->scene->env_tex;
    g->studios[i].env_intensity = g->scene->env_intensity;
    g->studios[i].env_rotation = g->scene->env_rotation;
    g->studios[i].env_color = g->scene->env_color;
    g->studios[i].exposure = g->exposure;
    g->studios[i].nmeshes = g->scene->nmeshes;
    g->studios[i].mesh_mat = (int *)malloc(sizeof(int) * (size_t)(g->scene->nmeshes > 0 ? g->scene->nmeshes : 1));
    g->studios[i].mesh_hidden = (int *)malloc(sizeof(int) * (size_t)(g->scene->nmeshes > 0 ? g->scene->nmeshes : 1));
    for (i = 0; i < g->scene->nmeshes; i++) {
        int m = g->scene->meshes[i].first_tri;
        g->studios[g->nstudios - 1].mesh_mat[i] =
            (m >= 0 && m < g->scene->ntris) ? g->scene->tris[m].mat : -1;
        g->studios[g->nstudios - 1].mesh_hidden[i] = g->scene->meshes[i].hidden;
    }
    logf_(g, "studio saved: %s", g->studios[g->nstudios - 1].name);
    return 0;
}
static int studio_apply(nora_gui *g, int idx) {
    int i, j;
    if (idx < 0 || idx >= g->nstudios) return -1;
    g->scene->cam = g->studios[idx].cam;
    cam_from_scene(g);
    g->scene->env_tex = g->studios[idx].env_tex;
    g->scene->env_intensity = g->studios[idx].env_intensity;
    g->scene->env_rotation = g->studios[idx].env_rotation;
    g->scene->env_color = g->studios[idx].env_color;
    g->exposure = g->studios[idx].exposure;
    for (i = 0; i < g->studios[idx].nmeshes && i < g->scene->nmeshes; i++) {
        g->scene->meshes[i].hidden = g->studios[idx].mesh_hidden[i];
        if (g->studios[idx].mesh_mat[i] >= 0)
            for (j = 0; j < g->scene->ntris; j++)
                if (g->scene->tris[j].mesh == i)
                    g->scene->tris[j].mat = g->studios[idx].mesh_mat[i];
    }
    logf_(g, "studio applied: %s", g->studios[idx].name);
    scene_changed(g);
    return 0;
}


/* ---- Phase 6: texture baking (high -> low) ---- */
static int bake_maps(nora_gui *g, int size, float cage) {
    int W = size, H = size, i, x, y, covered = 0;
    float *normal_map, *ao_map, *id_map;
    char path[600];
    if (g->sel_mesh < 0) { logf_(g, "bake: select the low-poly model first"); return -1; }
    if (ensure_built(g) != 0) return -1;
    normal_map = (float *)calloc((size_t)W * H * 3, sizeof(float));
    ao_map = (float *)calloc((size_t)W * H * 3, sizeof(float));
    id_map = (float *)calloc((size_t)W * H * 3, sizeof(float));
    if (!normal_map || !ao_map || !id_map) { free(normal_map); free(ao_map); free(id_map); return -1; }
    for (i = 0; i < g->scene->ntris; i++) {
        nora_tri *tr = &g->scene->tris[i];
        float u[3], v[3];
        v3 p[3], nrm;
        int k, minx, maxx, miny, maxy;
        if (tr->mesh != g->sel_mesh) continue;
        for (k = 0; k < 3; k++) {
            if (tr->t[k] < 0) { u[k] = 0; v[k] = 0; }
            else { u[k] = g->scene->uv[tr->t[k] * 2]; v[k] = g->scene->uv[tr->t[k] * 2 + 1]; }
            p[k] = g->scene->pos[tr->v[k]];
        }
        nrm = v3_norm(v3_cross(v3_sub(p[1], p[0]), v3_sub(p[2], p[0])));
        minx = (int)(fminf(u[0], fminf(u[1], u[2])) * W); maxx = (int)(fmaxf(u[0], fmaxf(u[1], u[2])) * W);
        miny = (int)(fminf(v[0], fminf(v[1], v[2])) * H); maxy = (int)(fmaxf(v[0], fmaxf(v[1], v[2])) * H);
        if (minx < 0) minx = 0; if (miny < 0) miny = 0;
        if (maxx >= W) maxx = W - 1; if (maxy >= H) maxy = H - 1;
        for (y = miny; y <= maxy; y++) for (x = minx; x <= maxx; x++) {
            float pu = (x + 0.5f) / W, pv = (y + 0.5f) / H;
            float d = (u[1] - u[0]) * (v[2] - v[0]) - (u[2] - u[0]) * (v[1] - v[0]);
            float b1, b2, b0;
            v3 pos, hn;
            ray3 r;
            nora_hit hit;
            size_t o;
            if (fabsf(d) < 1e-12f) continue;
            b1 = ((pu - u[0]) * (v[2] - v[0]) - (u[2] - u[0]) * (pv - v[0])) / d;
            b2 = ((u[1] - u[0]) * (pv - v[0]) - (pu - u[0]) * (v[1] - v[0])) / d;
            b0 = 1.0f - b1 - b2;
            if (b0 < 0 || b1 < 0 || b2 < 0) continue;
            pos = v3_add(v3_add(v3_scale(p[0], b0), v3_scale(p[1], b1)), v3_scale(p[2], b2));
            /* cast from cage offset toward low surface, hit high poly */
            r.o = v3_add(pos, v3_scale(nrm, cage));
            r.d = v3_scale(nrm, -1.0f);
            r.tmin = 1e-5f; r.tmax = cage * 2.0f + 1.0f; r.time = 0; r.vis = 0;
            hn = nrm;
            if (nora_intersect(g->scene, &r, &hit) && hit.tri >= 0 &&
                g->scene->tris[hit.tri].mesh != g->sel_mesh) {
                nora_tri *ht = &g->scene->tris[hit.tri];
                v3 hp0 = g->scene->pos[ht->v[0]], hp1 = g->scene->pos[ht->v[1]], hp2 = g->scene->pos[ht->v[2]];
                hn = v3_norm(v3_cross(v3_sub(hp1, hp0), v3_sub(hp2, hp0)));
                if (v3_dot(hn, nrm) < 0) hn = v3_scale(hn, -1.0f);
                pos = v3_add(r.o, v3_scale(r.d, hit.t));
            }
            o = ((size_t)(H - 1 - y) * W + x) * 3;
            normal_map[o] = hn.x * 0.5f + 0.5f;
            normal_map[o + 1] = hn.y * 0.5f + 0.5f;
            normal_map[o + 2] = hn.z * 0.5f + 0.5f;
            /* AO: hemisphere occlusion rays */
            {
                int s, occ = 0, ns = 16;
                v3 tang = fabsf(hn.y) < 0.9f ? v3_norm(v3_cross(v3_make(0,1,0), hn))
                                              : v3_norm(v3_cross(v3_make(1,0,0), hn));
                v3 bit = v3_cross(hn, tang);
                for (s = 0; s < ns; s++) {
                    float a = s * 2.399963f;
                    float rr = sqrtf((s + 0.5f) / ns);
                    v3 dir = v3_norm(v3_add(v3_add(v3_scale(tang, cosf(a) * rr),
                                                    v3_scale(bit, sinf(a) * rr)),
                                             v3_scale(hn, sqrtf(1.0f - rr * rr * 0.9f))));
                    ray3 ar;
                    ar.o = v3_add(pos, v3_scale(hn, 1e-4f));
                    ar.d = dir; ar.tmin = 1e-4f; ar.tmax = 2.0f; ar.time = 0; ar.vis = 0;
                    if (nora_occluded(g->scene, &ar)) occ++;
                }
                ao_map[o] = ao_map[o + 1] = ao_map[o + 2] = 1.0f - (float)occ / ns;
            }
            id_map[o] = (float)((g->sel_mesh * 37) % 256) / 255.0f;
            id_map[o + 1] = (float)((g->sel_mesh * 91 + 40) % 256) / 255.0f;
            id_map[o + 2] = (float)((g->sel_mesh * 53 + 120) % 256) / 255.0f;
            covered++;
        }
    }
    snprintf(path, sizeof path, "bake_normal.png");
    nora_write_image(path, normal_map, W, H, 1.0f, (nora_tonemap)0);
    nora_write_image("bake_ao.png", ao_map, W, H, 1.0f, (nora_tonemap)0);
    nora_write_image("bake_id.png", id_map, W, H, 1.0f, (nora_tonemap)0);
    logf_(g, "baked %dx%d normal/AO/ID (%d texels) to bake_normal.png bake_ao.png bake_id.png",
          W, H, covered);
    free(normal_map); free(ao_map); free(id_map);
    return covered > 0 ? 0 : -1;
}


/* ---- Phase 7: 3D texture painting ---- */
static int paint_ensure_texture(nora_gui *g) {
    int W = 1024, H = 1024, i;
    float *rgb;
    nora_texture *nt;
    if (g->paint_tex >= 0 && g->paint_tex < g->scene->ntexs) return g->paint_tex;
    rgb = (float *)malloc(sizeof(float) * 3 * (size_t)W * H);
    if (!rgb) return -1;
    for (i = 0; i < W * H; i++) { rgb[i*3] = rgb[i*3+1] = rgb[i*3+2] = 0.8f; }
    if (g->scene->ntexs >= g->scene->cap_texs) {
        int nc = g->scene->cap_texs ? g->scene->cap_texs * 2 : 16;
        nt = (nora_texture *)realloc(g->scene->texs, sizeof(nora_texture) * (size_t)nc);
        if (!nt) { free(rgb); return -1; }
        g->scene->texs = nt; g->scene->cap_texs = nc;
    }
    g->paint_tex = g->scene->ntexs++;
    memset(&g->scene->texs[g->paint_tex], 0, sizeof(nora_texture));
    snprintf(g->scene->texs[g->paint_tex].path, sizeof g->scene->texs[0].path, "paint:layer");
    g->scene->texs[g->paint_tex].w = W; g->scene->texs[g->paint_tex].h = H;
    g->scene->texs[g->paint_tex].rgb = rgb;
    g->scene->texs[g->paint_tex].nmips = 1;
    g->scene->texs[g->paint_tex].mip[0] = rgb;
    g->scene->texs[g->paint_tex].mip_w[0] = W; g->scene->texs[g->paint_tex].mip_h[0] = H;
    if (g->sel_mat >= 0 && g->sel_mat < g->scene->nmats)
        g->scene->mats[g->sel_mat].color_tex = g->paint_tex;
    return g->paint_tex;
}
static void paint_at(nora_gui *g, cui_vec2 p) {
    int ti, W, H, cx, cy, r, x, y;
    float u = (p.x - g->vp_rect.x) / (g->vp_rect.w > 0 ? g->vp_rect.w : 1);
    float v = (p.y - g->vp_rect.y) / (g->vp_rect.h > 0 ? g->vp_rect.h : 1);
    ray3 ray;
    nora_hit hit;
    nora_tri *tr;
    float pu, pv, b0;
    if (u < 0 || v < 0 || u >= 1 || v >= 1) return;
    if (ensure_built(g) != 0) return;
    ray = nora_camera_ray(&g->scene->cam, (int)g->vp_rect.w, (int)g->vp_rect.h,
                          u * g->vp_rect.w, v * g->vp_rect.h, 0.5f, 0.5f);
    if (!nora_intersect(g->scene, &ray, &hit) || hit.tri < 0) return;
    tr = &g->scene->tris[hit.tri];
    if (tr->t[0] < 0 || tr->t[1] < 0 || tr->t[2] < 0) return;
    b0 = 1.0f - hit.b1 - hit.b2;
    pu = b0 * g->scene->uv[tr->t[0]*2] + hit.b1 * g->scene->uv[tr->t[1]*2] + hit.b2 * g->scene->uv[tr->t[2]*2];
    pv = b0 * g->scene->uv[tr->t[0]*2+1] + hit.b1 * g->scene->uv[tr->t[1]*2+1] + hit.b2 * g->scene->uv[tr->t[2]*2+1];
    ti = paint_ensure_texture(g);
    if (ti < 0) return;
    if (tr->mat >= 0) g->scene->mats[tr->mat].color_tex = ti;
    W = g->scene->texs[ti].w; H = g->scene->texs[ti].h;
    cx = (int)(pu * W); cy = (int)((1.0f - pv) * H);
    r = (int)(g->brush_size > 1 ? g->brush_size : 16);
    for (y = cy - r; y <= cy + r; y++) for (x = cx - r; x <= cx + r; x++) {
        float d = sqrtf((float)((x-cx)*(x-cx) + (y-cy)*(y-cy))) / (r > 0 ? r : 1);
        float a;
        size_t o;
        int xx = ((x % W) + W) % W, yy = y;
        if (d > 1.0f || yy < 0 || yy >= H) continue;
        a = (float)g->brush_opacity * (1.0f - d * d);
        if (a > 1) a = 1;
        o = ((size_t)yy * W + xx) * 3;
        g->scene->texs[ti].rgb[o]   += (g->brush_color.x - g->scene->texs[ti].rgb[o]) * a;
        g->scene->texs[ti].rgb[o+1] += (g->brush_color.y - g->scene->texs[ti].rgb[o+1]) * a;
        g->scene->texs[ti].rgb[o+2] += (g->brush_color.z - g->scene->texs[ti].rgb[o+2]) * a;
    }
    g->ed_dirty = 1;
}

static void library_panel(nora_gui *g, cui_ctx *ui) {
    int i;
    const char *cat = "";
    cui_scroll_begin(ui, "library");
    cui_heading(ui, "Material library", 4);
    cui_muted(ui, "Select a model, then click a preset to apply it.");
    for (i = 0; i < (int)(sizeof k_presets / sizeof k_presets[0]); i++) {
        if (strcmp(cat, k_presets[i].cat)) {
            cat = k_presets[i].cat;
            cui_label(ui, cat);
        }
        cui_push_id(ui, i);
        if (cui_button(ui, k_presets[i].name, .size = CUI_SIZE_SM)) lib_apply_preset(g, i);
        cui_pop_id(ui);
    }
    cui_separator(ui);
    cui_heading(ui, "Environment library (HDRI)", 4);
    {
        static const char *envs[] = {"Studio softbox", "Studio dark", "Outdoor sky", "Sunset", "Warehouse"};
        for (i = 0; i < 5; i++) {
            cui_push_id(ui, 1000 + i);
            if (cui_button(ui, envs[i], .size = CUI_SIZE_SM)) lib_apply_env(g, i);
            cui_pop_id(ui);
        }
    }
    cui_label(ui, "HDRI editor");
    {
        double inten = g->scene->env_intensity, rot = g->scene->env_rotation;
        if (cui_number(ui, "env_inten", &inten, 0, 100, .label = "Intensity", .step = 0.1, .decimals = 2, .width = CUI_FILL)) {
            g->scene->env_intensity = (float)inten; scene_changed(g);
        }
        if (cui_number(ui, "env_rot", &rot, -360, 360, .label = "Rotation", .step = 5, .decimals = 0, .width = CUI_FILL)) {
            g->scene->env_rotation = (float)rot; scene_changed(g);
        }
    }
    cui_scroll_end(ui);
}

static void layouts_panel(nora_gui *g, cui_ctx *ui) {
    int i;
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "layouts_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 12, .gap = 8 });
    cui_row(ui, .gap = 8, .align = CUI_ALIGN_CENTER) {
        cui_icon(ui, CUI_ICON_LAYOUT_DASHBOARD, 16, CUI_COLOR_ACCENT);
        cui_heading(ui, "Layouts", 4);
    }
    cui_muted(ui, "Drag panel tabs to reposition, drag splitters between panels to resize. Add saves the current arrangement; custom layouts persist between runs.");
    cui_input(ui, "layout_name", g->layout_name, sizeof g->layout_name, .label = "New layout name");
    cui_row(ui, .gap = 6) {
        if (cui_button(ui, "Add layout", .icon = CUI_ICON_PLUS, .size = CUI_SIZE_SM))
            layout_add_current(g, g->layout_name);
        if (cui_button(ui, "Update active", .icon = CUI_ICON_SAVE, .size = CUI_SIZE_SM,
                       .disabled = g->active_layout < 0 || g->layouts[g->active_layout].builtin))
            layout_update_current(g);
        if (cui_button(ui, "Reset", .icon = CUI_ICON_ROTATE_CCW, .size = CUI_SIZE_SM))
            layout_apply(g, "Default");
    }
    cui_row(ui, .gap = 6) {
        if (cui_button(ui, "Duplicate active", .icon = CUI_ICON_COPY, .size = CUI_SIZE_SM)) layout_duplicate(g);
        if (cui_button(ui, "Rename active", .size = CUI_SIZE_SM,
                       .disabled = g->active_layout < 0 || g->layouts[g->active_layout].builtin))
            layout_rename(g, g->layout_name);
        if (cui_button(ui, "< Move", .size = CUI_SIZE_SM)) layout_move(g, -1);
        if (cui_button(ui, "Move >", .size = CUI_SIZE_SM)) layout_move(g, 1);
    }
    cui_separator(ui);
    cui_label(ui, "Saved layouts");
    for (i = 0; i < g->nlayouts; i++) {
        cui_push_id_int(ui, 30000 + i);
        cui_row(ui, .gap = 6, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
            if (cui_list_item(ui, g->layouts[i].name,
                              .trailing = g->layouts[i].builtin ? "built-in" : "custom",
                              .selected = i == g->active_layout))
                layout_apply(g, g->layouts[i].name);
            if (!g->layouts[i].builtin &&
                cui_button(ui, "Remove", .icon = CUI_ICON_TRASH_2, .size = CUI_SIZE_SM)) {
                char name[64];
                snprintf(name, sizeof name, "%s", g->layouts[i].name);
                layout_remove(g, name);
                cui_pop_id(ui);
                break;
            }
        }
        cui_pop_id(ui);
    }
    cui_separator(ui);
    cui_label(ui, "Panels");
    for (i = 0; i < PANEL_COUNT; i++) {
        bool open = g->open[i];
        if (cui_switch(ui, k_panels[i], &open)) g->open[i] = open;
    }
    cui_textf(ui, "Custom layouts: %s", g->layouts_path);
    cui_scroll_end(ui);
}

static void node_value_controls(nora_gui *g, cui_ctx *ui, ng_node *n, int slot, int *changed) {
    const ng_node_def *d = ng_def(n->type);
    const ng_pin_def *pd = &d->in[slot];
    char id[32];
    snprintf(id, sizeof id, "##v%d", slot);
    if (pd->type == NG_PIN_FLOAT) {
        float lo = pd->lo, hi = pd->hi;
        if (hi <= lo) hi = lo + 1;
        *changed |= cui_slider(ui, id, &n->vals[slot][0], lo, hi, .show_value = true, .format = "%.2f");
    } else if (pd->type == NG_PIN_COLOR && pd->default_expr == 0) {
        v3 c = v3_make(n->vals[slot][0], n->vals[slot][1], n->vals[slot][2]);
        if (color_edit(ui, id, &c)) { n->vals[slot][0] = c.x; n->vals[slot][1] = c.y; n->vals[slot][2] = c.z; *changed = 1; }
    }
    (void)g;
}

static void node_editor_panel(nora_gui *g, cui_ctx *ui) {
    static const char *names[64];
    ng_graph *gr;
    int i, changed = 0, k;
    if (g->sel_mat < 0 || g->sel_mat >= g->ngraphs) { cui_muted(ui, "Select a material."); return; }
    gr = &g->graphs[g->sel_mat].g;
    for (i = 0; i < ng_type_count() && i < 64; i++) names[i] = ng_def(i)->title;
    cui_row(ui, .gap = 8, .pad = 6, .align = CUI_ALIGN_CENTER) {
        cui_select(ui, "add_type", names, ng_type_count(), &g->add_type, .width = CUI_PX(170));
        if (cui_button(ui, "Add node", .icon = CUI_ICON_PLUS, .size = CUI_SIZE_SM)) {
            ng_add_node(gr, g->add_type, -g->view.x + 40 + 20 * (gr->nnodes % 5), -g->view.y + 40 + 20 * (gr->nnodes % 5));
            changed = 1;
        }
        if (cui_button(ui, "Reset", .icon = CUI_ICON_ROTATE_CCW, .size = CUI_SIZE_SM)) { ng_default_graph(gr); changed = 1; }
        cui_input(ui, "graph_path", g->graph_path, sizeof g->graph_path, .width = CUI_PX(160), .size = CUI_SIZE_SM);
        if (cui_button(ui, "Load", .icon = CUI_ICON_FOLDER_OPEN, .size = CUI_SIZE_SM)) {
            char path[512];
            if (g->host.file_dialog && g->host.file_dialog(g->host.user, 0, "Shader graphs", "json", path, sizeof path))
                snprintf(g->graph_path, sizeof g->graph_path, "%s", path);
            if (ng_load_file(gr, g->graph_path, g->err, sizeof g->err) == 0) { logf_(g, "loaded graph %s", g->graph_path); changed = 1; }
            else logf_(g, "graph: %s", g->err);
        }
        if (cui_button(ui, "Save", .icon = CUI_ICON_SAVE, .size = CUI_SIZE_SM)) {
            char path[512];
            if (g->host.file_dialog && g->host.file_dialog(g->host.user, 1, "Shader graphs", "json", path, sizeof path))
                snprintf(g->graph_path, sizeof g->graph_path, "%s", path);
            if (ng_save_file(gr, g->graph_path) == 0) logf_(g, "saved graph %s", g->graph_path);
            else logf_(g, "graph: cannot write %s", g->graph_path);
        }
        cui_spacer(ui);
        if (cui_button(ui, "Compile & assign", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_ZAP, .size = CUI_SIZE_SM)) {
            regenerate_source(g);
            assign_source(g);
        }
    }
    {
        /* Blender-style: hold middle mouse and move to pan the graph */
        static cui_vec2 last_m;
        static int mmb_pan;
        cui_vec2 m = cui_mouse_pos(ui);
        if (cui_mouse_down(ui, CUI_MOUSE_MIDDLE)) {
            if (mmb_pan) { g->view.x += m.x - last_m.x; g->view.y += m.y - last_m.y; }
            mmb_pan = 1;
        } else mmb_pan = 0;
        last_m = m;
    }
    if (cui_node_editor_begin(ui, "graph", &g->view, .height = CUI_FILL, .minimap = true)) {
        for (i = 0; i < gr->nnodes; i++) {
            ng_node *n = &gr->nodes[i];
            const ng_node_def *d = ng_def(n->type);
            cui_push_id_int(ui, n->id);
            cui_node_begin(ui, n->id, &n->x, &n->y, d->title, .width = 190);
            if (d->nops > 0) {
                cui_node_content_begin(ui);
                changed |= cui_select(ui, "op", d->ops, d->nops, &n->op);
                cui_node_content_end(ui);
            }
            if (d->has_text) {
                cui_node_content_begin(ui);
                if (cui_input(ui, "file", n->text, sizeof n->text, .placeholder = "image.png", .size = CUI_SIZE_SM) & CUI_CHANGED) changed = 1;
                cui_node_content_end(ui);
            }
            for (k = 0; k < d->nin; k++) {
                int linked = cui_node_input(ui, ng_pin_id(n->id, k, 0), d->in[k].name, .type = d->in[k].type);
                if (!linked && (d->in[k].type == NG_PIN_FLOAT || (d->in[k].type == NG_PIN_COLOR && d->in[k].default_expr == 0))) {
                    cui_node_content_begin(ui);
                    node_value_controls(g, ui, n, k, &changed);
                    cui_node_content_end(ui);
                }
            }
            for (k = 0; k < d->nout; k++) cui_node_output(ui, ng_pin_id(n->id, k, 1), d->out[k].name, .type = d->out[k].type);
            cui_node_end(ui);
            cui_pop_id(ui);
        }
        for (i = 0; i < gr->nlinks; i++) cui_node_link(ui, gr->links[i].id, gr->links[i].from_pin, gr->links[i].to_pin);
        {
            int from, to, id;
            while (cui_node_link_created(ui, &from, &to)) { if (ng_add_link(gr, from, to) >= 0) changed = 1; }
            while (cui_node_link_removed(ui, &id)) { ng_remove_link(gr, id); changed = 1; }
            while (cui_node_deleted(ui, &id)) { ng_remove_node(gr, id); changed = 1; }
        }
        cui_node_editor_end(ui);
    }
    if (changed) regenerate_source(g);
}

static void source_panel(nora_gui *g, cui_ctx *ui) {
    cui_code_editor_result r;
    cui_row(ui, .gap = 8, .pad = 6, .align = CUI_ALIGN_CENTER) {
        cui_badge(ui, g->src_from_graph ? "generated from graph" : "edited", .tone = g->src_from_graph ? CUI_TONE_INFO : CUI_TONE_WARNING);
        cui_spacer(ui);
        if (cui_button(ui, "Regenerate", .icon = CUI_ICON_REFRESH_CW, .size = CUI_SIZE_SM)) regenerate_source(g);
        if (cui_button(ui, "Assign to material", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_CHECK, .size = CUI_SIZE_SM, .disabled = !g->compile_ok))
            assign_source(g);
    }
    r = cui_code_editor(ui, "osl_src", g->src, SRC_CAP, .lang = "c", .height = -1);
    if (r.changed) { g->src_from_graph = 0; g->src_needs_check = 1; g->src_edit_time = ntime_now(); }
    if (g->src_needs_check && ntime_now() - g->src_edit_time > 0.3) check_source(g);
    if (g->src_needs_check) cui_request_wakeup(ui, 0.35f);
    cui_text(ui, g->compile_msg, .size = 12, .color = g->compile_ok ? CUI_COLOR_SUCCESS : CUI_COLOR_DANGER);
}

static void log_panel(nora_gui *g, cui_ctx *ui) {
    int i;
    cui_scroll_begin(ui, &(cui_scroll_opts){ ._ = 0, .id = "log_scroll", .width = CUI_FILL, .height = CUI_FILL, .pad = 8, .gap = 2 });
    nmutex_lock(&g->log.mu);
    for (i = 0; i < g->log.count; i++)
        cui_text(ui, g->log.lines[(g->log.head + i) % LOG_LINES], .font = CUI_FONT_MONO, .size = 12);
    nmutex_unlock(&g->log.mu);
    cui_scroll_end(ui);
}

/* ---------------------------------------------------------------- frame */


void nora_gui_frame(nora_gui *g, cui_ctx *ui) {
    int i;
    double now = ntime_now();
    g->last_ui = ui;
    if (g->pending_layout[0]) {
        cui_dock_load(ui, "nora_dock", g->pending_layout);
        g->pending_layout[0] = 0;
    }
    g->frame++;
    if (g->frame == 1) cui_set_theme(ui, CUI_THEME_DARK);
    poll_files(g, 0);
    /* switch from the preview to progressive MLT once the camera is still */
    if (g->cam_pending && !g->dragging && now - g->last_cam_change > 0.5) {
        g->cam_pending = 0;
        if (g->auto_mlt && g->view_mode == VIEW_RENDER) start_render(g, 2);
    }
    shortcuts(g, ui);
    update_texture(g, ui, 0);
    if (nora_gui_is_rendering(g)) { cui_request_wakeup(ui, 0.25f); g->was_running = 1; }
    else if (g->was_running) { update_texture(g, ui, 1); g->was_running = 0; }   /* final state of a finished or paused render */
    if (g->hot_reload) cui_request_wakeup(ui, 0.5f);
    view_anim_step(g);
    cam_anim_step(g);
    if (g->dragging || g->giz_drag >= 0 || g->click_pending || g->view_anim) cui_request_wakeup(ui, 0.016f);
    cui_column(ui, .width = CUI_FILL, .height = CUI_FILL) {
        menu_bar(g, ui);
        cui_row(ui, .gap = 10, .pad_x = 12, .pad_y = 6, .align = CUI_ALIGN_CENTER, .width = CUI_FILL) {
            cui_icon(ui, CUI_ICON_SPARKLES, 18, CUI_COLOR_ACCENT);
            cui_text(ui, "Nora", .font = CUI_FONT_MEDIUM, .size = 15);
            cui_text(ui, g->scene_file[0] ? nora_path_base(g->scene_file) : g->scene->name, .size = 12, .color = CUI_COLOR_TEXT_SECONDARY);
            /* Blender-style workspace tabs: switch / add / remove layouts */
            for (i = 0; i < g->nlayouts; i++) {
                cui_push_id_int(ui, 40000 + i);
                if (cui_button(ui, g->layouts[i].name, .size = CUI_SIZE_SM,
                               .variant = i == g->active_layout ? CUI_BUTTON_PRIMARY : CUI_BUTTON_GHOST))
                    layout_apply(g, g->layouts[i].name);
                cui_pop_id(ui);
            }
            if (cui_button(ui, "+", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_GHOST)) layout_duplicate(g);
            if (cui_button(ui, g->maximized ? "Restore" : "Maximize", .size = CUI_SIZE_SM, .variant = CUI_BUTTON_GHOST))
                toggle_maximize(g);
            cui_spacer(ui);
            if (g->render) cui_progress(ui, nora_render_progress(g->render), .width = CUI_PX(160));
            if (cui_button(ui, "Render", .variant = CUI_BUTTON_PRIMARY, .icon = CUI_ICON_PLAY, .size = CUI_SIZE_SM)) nora_gui_command(g, "render");
            if (nora_gui_is_rendering(g) && g->render_kind == 2) {
                if (cui_button(ui, "Pause", .icon = CUI_ICON_PAUSE, .size = CUI_SIZE_SM)) pause_render(g);
            } else if (g->render && g->render_kind == 2 && nora_render_can_resume(g->render)) {
                if (cui_button(ui, "Resume", .icon = CUI_ICON_PLAY, .size = CUI_SIZE_SM)) resume_render(g);
            }
            if (cui_button(ui, "Stop", .icon = CUI_ICON_SQUARE, .size = CUI_SIZE_SM, .disabled = !nora_gui_is_rendering(g))) {
                if (g->render) nora_render_request_stop(g->render);
                g->cam_pending = 0;
            }
            if (cui_button(ui, "Save", .icon = CUI_ICON_SAVE, .size = CUI_SIZE_SM)) save_image(g, g->save_path);
        }
        cui_separator(ui);
        cui_dockspace_begin(ui, "nora_dock", .layout = k_layout_default);
        for (i = 0; i < PANEL_COUNT; i++) {
            if (!cui_dock_panel_begin(ui, k_panels[i], &g->open[i])) continue;
            switch (i) {
            case 0: viewport_panel(g, ui); break;
            case 1: node_editor_panel(g, ui); break;
            case 2: outliner_panel(g, ui); break;
            case 3: properties_panel(g, ui); break;
            case 4: render_panel(g, ui); break;
            case 5: source_panel(g, ui); break;
            case 6: log_panel(g, ui); break;
            case 7: camera_panel(g, ui); break;
            case 8: layouts_panel(g, ui); break;
            default: library_panel(g, ui); break;
            }
            cui_dock_panel_end(ui);
        }
        cui_dockspace_end(ui);
    }
    layout_capture(g);
}
