/* nora-cli - headless renderer.
 *   nora-cli scene.obj --mode spectral --spp 64 -o out.png
 *   nora-cli cornell --integrator pt --mode rgb --spp 256 -o out.exr
 *   nora-cli scene.nora --checkpoint run.nrck --checkpoint-interval 60
 *   nora-cli scene.nora --resume run.nrck --spp 1024 -o out.exr
 * MIT License. */
#include "render.h"
#include "image.h"
#include "scene.h"
#include "scenefile.h"
#include "graph.h"
#include "osl.h"
#include "nthread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <unistd.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static volatile sig_atomic_t g_interrupted = 0;
static void on_sigint(int sig) { (void)sig; g_interrupted = 1; }

static void usage(void) {
    printf(
        "Nora %s - physically based renderer (Metropolis light transport)\n\n"
        "usage: nora-cli [scene] [options]\n\n"
        "  scene                 cornell | cornell-glass | file.nora | file.obj/.stl/.ply/.off/.gltf/.glb\n"
        "                        a .nora file also sets the render settings; options below override them\n"
        "  -o, --output FILE     output image, .png / .exr / .pfm (repeatable; default nora.png)\n"
        "  --mode rgb|spectral   colour transport (default rgb)\n"
        "  --integrator mlt|pt|bdpt|mmlt  PSSMLT, path tracing, bidirectional PT, multiplexed MLT (default mlt)\n"
        "  --spp N               samples per pixel (pt) or mutations per pixel (mlt), default 64\n"
        "  --time SECONDS        stop after this many seconds\n"
        "  --threads N           worker threads (default: all cores)\n"
        "  --width W --height H  image size (default 512 x 512)\n"
        "  --max-depth N         maximum path length (default 10)\n"
        "  --plarge P            MLT large step probability (default 0.3)\n"
        "  --sigma S             MLT small-step Gaussian sigma (default 0.005)\n"
        "  --bootstrap N         MLT bootstrap paths (default 100000)\n"
        "  --chains N            MLT Markov chains (default 64)\n"
        "  --seed N              random seed\n"
        "  --guiding             practical path guiding (pt only)\n"
        "  --sms                 SMS caustic seed sampling (biased, off by default)\n"
        "  --sky ELEV,AZIM[,TURB] Nishita-style analytic sky environment\n"
        "  --sobol               Sobol low-discrepancy sampler (pt/bdpt)\n"
        "  --adaptive            variance-guided adaptive sampling (pt)\n"
        "  --restir              ReSTIR/RIS direct-light resampling preview (pt)\n"
        "  --no-embree           use the built-in BVH instead of Embree traversal\n"
        "  --gradient LAMBDA     gradient-domain screened-Poisson reconstruction\n"
        "  --denoise [STRENGTH]  guided a-trous denoiser using albedo/normal/depth AOVs\n"
        "  --oidn                Intel Open Image Denoise (OIDN) with albedo/normal AOVs\n"
        "  --shutter F           motion blur shutter fraction 0..1 (mesh velocity)\n"
        "  --medium SS,SA,G      medium scattering, absorption, HG g\n"
        "  --medium-hetero SCALE heterogeneous density noise scale (delta tracking)\n"
        "  --aov PREFIX          write AOV PFMs: albedo/normal/depth/position/uv/object-id/material-id + crypto manifest\n"
        "  --lpe PREFIX          write PREFIX-direct.pfm and PREFIX-indirect.pfm light-path passes\n"
        "  --aov-exr FILE.exr    multi-layer EXR: beauty+AOVs+Cryptomatte (OpenEXR builds)\n"
        "  --deep-exr FILE.exr   deep scanline EXR, one sample/pixel (OpenEXR builds)\n"
        "  --lpe-pass EXPR=FILE  LPE subset pass (C.*L, C<RD>L, C<RD>.*L), repeatable\n"
        "  --ocio FILE.ocio      OCIO subset: apply first gamma/matrix to output\n"
        "  --tile X,Y,W,H        render only this tile (distributed worker)\n"
        "  --tiles NX,NY         tile rendering: independent tiles composited\n"
        "  --display-filter KIND[:AMOUNT]  vignette|grain|sharpen\n"
        "  --profile             print profiling summary\n"
        "  --bake                bake lighting into UV space (bake camera)\n"
        "  --lightmix PREFIX     write PREFIX-base.pfm + PREFIX-groupN.pfm LightMix passes\n"
        "  --frames START,END    render animation sequence; -o pattern may contain %%04d\n"
        "  --temporal ALPHA      temporal accumulation blend for sequences (0..1)\n"
        "  --tile-server PORT    serve tile renders over TCP (distributed worker)\n"
        "  --tile-client H:P     render frame via remote tile server\n"
        "  --exposure EV         exposure for PNG output, in stops (default 0)\n"
        "  --tonemap clamp|reinhard|aces   PNG tone mapping (default clamp)\n"
        "  --shader FILE.osl     compile with the built-in OSL compiler and assign it ...\n"
        "  --graph FILE.json     ... or generate OSL from a shader graph and assign it ...\n"
        "  --material NAME       ... to this material (default: every material without emission)\n"
        "  --dump-osl            print the OSL generated from --graph and exit\n"
        "  --camera-pos X,Y,Z    override camera position\n"
        "  --camera-type perspective|ortho|spherical|fisheye\n"
        "  --materialx FILE.mtlx import MaterialX materials (assign by name in scene)\n"
        "  --volume FILE.vdb     OpenVDB density volume (needs --medium)\n"
        "  --camera-target X,Y,Z override camera target\n"
        "  --camera-up X,Y,Z     override camera up vector\n"
        "  --fov DEG             override the vertical field of view\n"
        "  --aperture R --focus D  thin lens: lens radius and focus distance (scene units)\n"
        "  --env R,G,B           constant environment light\n"
        "  --env-map FILE        equirectangular environment map (HDR/PNG/JPEG), importance sampled;\n"
        "                        replaces the constant environment unless --env is also given\n"
        "  --env-intensity F     environment map multiplier (default 1)\n"
        "  --env-rotation DEG    environment map yaw around +Y (default 0)\n"
        "  --real-osl            compile and run shaders with liboslcomp/liboslexec (NORA_WITH_OSL builds)\n"
        "  --checkpoint FILE     save a .nrck checkpoint at the end, on Ctrl+C (SIGINT) and every\n"
        "                        --checkpoint-interval seconds\n"
        "  --checkpoint-interval S   seconds between periodic checkpoints (default 0 = off)\n"
        "  --resume FILE         continue a checkpoint (refused if the scene differs); --spp is the\n"
        "                        new total, --time the time for this run; image settings come from the checkpoint\n"
        "  --save-scene FILE     write the scene (with these settings) as a .nora file\n"
        "  --export FILE         export by extension: .obj/.stl/.ply/.off/.gltf/.glb (transforms baked)\n"
        "  --export-obj FILE     write the scene as OBJ/MTL with the object transforms baked in\n"
        "  --no-render           stop after --save-scene / --export\n"
        "  --quiet               less output\n",
        "0.2.0");
}

static char *read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    long n;
    char *buf;
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (buf) buf[fread(buf, 1, (size_t)n, f)] = 0;
    fclose(f);
    return buf;
}

static int assign_shader(nora_scene *s, const char *name, const char *src, const char *material) {
    char err[512];
    int slot = nora_scene_add_shader(s, name, src, err, sizeof err), i, n = 0;
    if (slot < 0) { fprintf(stderr, "nora-cli: shader error: %s\n", err); return -1; }
    for (i = 0; i < s->nmats; i++) {
        nora_material *m = &s->mats[i];
        if (material ? strcmp(m->name, material) == 0 : (m->emission_strength <= 0.0f)) { m->shader = slot; n++; }
    }
    if (n == 0) { fprintf(stderr, "nora-cli: no material named '%s'\n", material ? material : "?"); return -1; }
    return 0;
}

static int save_ckpt(nora_render *r, uint64_t hash, const char *path, int quiet) {
    char err[512];
    if (nora_render_save_checkpoint(r, hash, path, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: checkpoint: %s\n", err); return -1; }
    if (!quiet) {
        nora_render_stats rs;
        nora_render_get_stats(r, &rs);
        printf("nora: checkpoint %s (%lld %s)\n", path, (long long)rs.samples,
               nora_render_settings(r)->integrator == NORA_INT_MLT || nora_render_settings(r)->integrator == NORA_INT_MMLT ? "mutations" : "samples");
    }
    return 0;
}

int main(int argc, char **argv) {
    nora_settings st, cli;
    int have_spp = 0, have_time = 0, have_threads = 0, have_w = 0, have_h = 0, have_mode = 0, have_int = 0, have_depth = 0;
    int have_plarge = 0, have_sigma = 0, have_boot = 0, have_chains = 0, have_seed = 0, have_guiding = 0, have_sms = 0, have_sky = 0, have_sobol = 0, have_adaptive = 0, have_restir = 0, have_no_embree = 0, have_gradient = 0, have_denoise = 0, have_oidn = 0, no_render = 0, interrupted = 0;
    const char *ckpt = NULL, *resume = NULL, *save_scene = NULL, *export_obj = NULL, *export_mesh = NULL, *env_map = NULL, *aov_prefix = NULL, *lpe_prefix = NULL;
    double ckpt_interval = 0.0;
    nora_render *r;
    uint64_t hash;
    const char *scene_arg = "cornell", *outputs[8], *shader = NULL, *graph = NULL, *material = NULL;
    int nout = 0, i, quiet = 0, dump_osl = 0;
    const char *cam_type = NULL, *materialx = NULL, *volume = NULL;
    const char *aov_exr = NULL, *deep_exr = NULL, *ocio = NULL, *lpe_passes[8];
    int nlpe_passes = 0, profile = 0, tiles_nx = 0, tiles_ny = 0, bake = 0;
    const char *lightmix = NULL;
    int frame_start = -1, frame_end = -1;
    float temporal = 0.0f;
    int tile_server = 0;
    const char *tile_client = NULL;
    const char *display_filter = NULL;
    float exposure = 0.0f, fov = 0.0f, aperture = -1.0f, focus = -1.0f;
    float env_intensity = 1.0f, env_rotation = 0.0f, gradient_lambda = 0.0f, denoise_strength = 1.0f;
    int have_env_intensity = 0, have_env_rotation = 0, have_medium = 0, have_hetero = 0;
    float medium_ss = 0, medium_sa = 0, medium_g = 0, medium_hetero = 0, sky_el = 45, sky_az = 0, sky_turb = 2;
    nora_tonemap tm = NORA_TONEMAP_CLAMP;
    int have_env = 0;
    v3 env = { 0, 0, 0 };
    v3 cam_pos = { 0, 0, 0 }, cam_target = { 0, 0, 0 }, cam_up = { 0, 1, 0 };
    int have_cam_pos = 0, have_cam_target = 0, have_cam_up = 0;
    nora_scene *s;
    float *img;
    nora_render_stats stats;
    nora_settings_default(&cli);
    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
#define NEXT() (i + 1 < argc ? argv[++i] : (fprintf(stderr, "nora-cli: %s needs a value\n", a), exit(2), ""))
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) { usage(); return 0; }
        else if (!strcmp(a, "-o") || !strcmp(a, "--output")) { if (nout < 8) outputs[nout++] = NEXT(); }
        else if (!strcmp(a, "--mode")) {
            const char *m = NEXT();
            have_mode = 1;
            if (!strcmp(m, "rgb")) cli.mode = NORA_MODE_RGB;
            else if (!strcmp(m, "spectral")) cli.mode = NORA_MODE_SPECTRAL;
            else { fprintf(stderr, "nora-cli: unknown mode '%s'\n", m); return 2; }
        } else if (!strcmp(a, "--integrator")) {
            const char *m = NEXT();
            have_int = 1;
            if (!strcmp(m, "mlt") || !strcmp(m, "pssmlt")) cli.integrator = NORA_INT_MLT;
            else if (!strcmp(m, "pt") || !strcmp(m, "path")) cli.integrator = NORA_INT_PT;
            else if (!strcmp(m, "bdpt")) cli.integrator = NORA_INT_BDPT;
            else if (!strcmp(m, "mmlt")) cli.integrator = NORA_INT_MMLT;
            else { fprintf(stderr, "nora-cli: unknown integrator '%s' (mlt, pt, bdpt, mmlt)\n", m); return 2; }
        }
        else if (!strcmp(a, "--spp")) { cli.spp = atoi(NEXT()); have_spp = 1; }
        else if (!strcmp(a, "--time")) { cli.time_limit = (float)atof(NEXT()); have_time = 1; }
        else if (!strcmp(a, "--threads")) { cli.threads = atoi(NEXT()); have_threads = 1; }
        else if (!strcmp(a, "--width")) { cli.width = atoi(NEXT()); have_w = 1; }
        else if (!strcmp(a, "--height")) { cli.height = atoi(NEXT()); have_h = 1; }
        else if (!strcmp(a, "--max-depth")) { cli.max_depth = atoi(NEXT()); have_depth = 1; }
        else if (!strcmp(a, "--plarge")) { cli.p_large = (float)atof(NEXT()); have_plarge = 1; }
        else if (!strcmp(a, "--sigma")) { cli.sigma = (float)atof(NEXT()); have_sigma = 1; }
        else if (!strcmp(a, "--bootstrap")) { cli.bootstrap = atoi(NEXT()); have_boot = 1; }
        else if (!strcmp(a, "--chains")) { cli.chains = atoi(NEXT()); have_chains = 1; }
        else if (!strcmp(a, "--seed")) { cli.seed = (uint64_t)strtoull(NEXT(), NULL, 10); have_seed = 1; }
        else if (!strcmp(a, "--checkpoint")) ckpt = NEXT();
        else if (!strcmp(a, "--checkpoint-interval")) ckpt_interval = atof(NEXT());
        else if (!strcmp(a, "--resume")) resume = NEXT();
        else if (!strcmp(a, "--save-scene")) save_scene = NEXT();
        else if (!strcmp(a, "--export-obj")) export_obj = NEXT();
        else if (!strcmp(a, "--export")) export_mesh = NEXT();
        else if (!strcmp(a, "--no-render")) no_render = 1;
        else if (!strcmp(a, "--exposure")) exposure = (float)atof(NEXT());
        else if (!strcmp(a, "--tonemap")) {
            const char *t = NEXT();
            tm = !strcmp(t, "aces") ? NORA_TONEMAP_ACES : (!strcmp(t, "reinhard") ? NORA_TONEMAP_REINHARD : NORA_TONEMAP_CLAMP);
        }
        else if (!strcmp(a, "--shader")) shader = NEXT();
        else if (!strcmp(a, "--graph")) graph = NEXT();
        else if (!strcmp(a, "--material")) material = NEXT();
        else if (!strcmp(a, "--guiding")) have_guiding = 1;
        else if (!strcmp(a, "--sms")) have_sms = 1;
        else if (!strcmp(a, "--sobol")) have_sobol = 1;
        else if (!strcmp(a, "--adaptive")) have_adaptive = 1;
        else if (!strcmp(a, "--restir")) have_restir = 1;
        else if (!strcmp(a, "--no-embree")) have_no_embree = 1;
        else if (!strcmp(a, "--gradient")) { gradient_lambda = (float)atof(NEXT()); have_gradient = 1; }
        else if (!strcmp(a, "--shutter")) st.shutter = (float)atof(NEXT());
        else if (!strcmp(a, "--denoise")) {
            have_denoise = 1;
            if (i + 1 < argc && argv[i + 1][0] != '-') denoise_strength = (float)atof(NEXT());
        }
        else if (!strcmp(a, "--oidn")) have_oidn = 1;
        else if (!strcmp(a, "--sky")) { const char *e = NEXT(); have_sky = 1; sscanf(e, "%f,%f,%f", &sky_el, &sky_az, &sky_turb); }
        else if (!strcmp(a, "--dump-osl")) dump_osl = 1;
        else if (!strcmp(a, "--camera-pos")) { const char *e = NEXT(); have_cam_pos = sscanf(e, "%f,%f,%f", &cam_pos.x, &cam_pos.y, &cam_pos.z) == 3; if (!have_cam_pos) { fprintf(stderr, "nora-cli: --camera-pos needs X,Y,Z\n"); return 2; } }
        else if (!strcmp(a, "--camera-target")) { const char *e = NEXT(); have_cam_target = sscanf(e, "%f,%f,%f", &cam_target.x, &cam_target.y, &cam_target.z) == 3; if (!have_cam_target) { fprintf(stderr, "nora-cli: --camera-target needs X,Y,Z\n"); return 2; } }
        else if (!strcmp(a, "--camera-up")) { const char *e = NEXT(); have_cam_up = sscanf(e, "%f,%f,%f", &cam_up.x, &cam_up.y, &cam_up.z) == 3; if (!have_cam_up) { fprintf(stderr, "nora-cli: --camera-up needs X,Y,Z\n"); return 2; } }
        else if (!strcmp(a, "--fov")) fov = (float)atof(NEXT());
        else if (!strcmp(a, "--camera-type")) cam_type = NEXT();
        else if (!strcmp(a, "--materialx")) materialx = NEXT();
        else if (!strcmp(a, "--volume")) volume = NEXT();
        else if (!strcmp(a, "--aperture")) aperture = (float)atof(NEXT());
        else if (!strcmp(a, "--focus")) focus = (float)atof(NEXT());
        else if (!strcmp(a, "--env")) { const char *e = NEXT(); have_env = 1; if (sscanf(e, "%f,%f,%f", &env.x, &env.y, &env.z) == 1) env.y = env.z = env.x; }
        else if (!strcmp(a, "--aov")) aov_prefix = NEXT();
        else if (!strcmp(a, "--lpe")) lpe_prefix = NEXT();
        else if (!strcmp(a, "--aov-exr")) aov_exr = NEXT();
        else if (!strcmp(a, "--deep-exr")) deep_exr = NEXT();
        else if (!strcmp(a, "--ocio")) ocio = NEXT();
        else if (!strcmp(a, "--lpe-pass")) { if (nlpe_passes < 8) lpe_passes[nlpe_passes++] = NEXT(); else NEXT(); }
        else if (!strcmp(a, "--tile")) {
            int tx, ty, tw, th;
            if (sscanf(NEXT(), "%d,%d,%d,%d", &tx, &ty, &tw, &th) == 4) {
                cli.crop_x0 = tx; cli.crop_y0 = ty; cli.crop_x1 = tx + tw; cli.crop_y1 = ty + th;
            }
        }
        else if (!strcmp(a, "--tiles")) sscanf(NEXT(), "%d,%d", &tiles_nx, &tiles_ny);
        else if (!strcmp(a, "--display-filter")) display_filter = NEXT();
        else if (!strcmp(a, "--profile")) profile = 1;
        else if (!strcmp(a, "--bake")) bake = 1;
        else if (!strcmp(a, "--lightmix")) lightmix = NEXT();
        else if (!strcmp(a, "--frames")) sscanf(NEXT(), "%d,%d", &frame_start, &frame_end);
        else if (!strcmp(a, "--temporal")) temporal = (float)atof(NEXT());
        else if (!strcmp(a, "--tile-server")) tile_server = atoi(NEXT());
        else if (!strcmp(a, "--tile-client")) tile_client = NEXT();
        else if (!strcmp(a, "--medium-hetero")) { medium_hetero = (float)atof(NEXT()); have_hetero = 1; }
        else if (!strcmp(a, "--medium")) { const char *e = NEXT(); have_medium = 1; sscanf(e, "%f,%f,%f", &medium_ss, &medium_sa, &medium_g); }
        else if (!strcmp(a, "--env-map")) env_map = NEXT();
        else if (!strcmp(a, "--env-intensity")) { env_intensity = (float)atof(NEXT()); have_env_intensity = 1; }
        else if (!strcmp(a, "--env-rotation")) { env_rotation = (float)atof(NEXT()); have_env_rotation = 1; }
        else if (!strcmp(a, "--quiet") || !strcmp(a, "-q")) quiet = 1;
        else if (!strcmp(a, "--real-osl")) {
            if (!nora_use_real_osl(1)) fprintf(stderr, "nora-cli: --real-osl: the real OpenShadingLanguage is not available in this build (configure with -DNORA_WITH_OSL=ON and OSL installed); using the built-in compiler\n");
        }
        else if (a[0] == '-') { fprintf(stderr, "nora-cli: unknown option '%s' (try --help)\n", a); return 2; }
        else scene_arg = a;
#undef NEXT
    }
    if (nout == 0) outputs[nout++] = "nora.png";

    if (graph && dump_osl) {
        ng_graph g;
        char err[512];
        static char src[65536];
        ng_init(&g);
        if (ng_load_file(&g, graph, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (ng_generate_osl(&g, src, sizeof src, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        fputs(src, stdout);
        ng_free(&g);
        return 0;
    }

    spectrum_init();
    {
        char err[512];
        s = nora_scene_open(scene_arg, &st, NULL, err, sizeof err);
        if (!s) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
    }
    /* command line options override the scene file's render settings */
    if (have_spp) st.spp = cli.spp;
    if (have_time) st.time_limit = cli.time_limit;
    if (have_threads) st.threads = cli.threads;
    if (have_w) st.width = cli.width;
    if (have_h) st.height = cli.height;
    if (have_mode) st.mode = cli.mode;
    if (have_int) st.integrator = cli.integrator;
    if (have_depth) st.max_depth = cli.max_depth;
    if (have_plarge) st.p_large = cli.p_large;
    if (have_sigma) st.sigma = cli.sigma;
    if (have_boot) st.bootstrap = cli.bootstrap;
    if (have_chains) st.chains = cli.chains;
    if (have_seed) st.seed = cli.seed;
    if (have_guiding) st.guiding = 1;
    if (have_sms) st.sms = 1;
    if (have_sobol) st.sobol = 1;
    if (have_adaptive) st.adaptive = 1;
    if (have_restir) st.restir = 1;
    st.crop_x0 = cli.crop_x0; st.crop_y0 = cli.crop_y0;
    st.crop_x1 = cli.crop_x1; st.crop_y1 = cli.crop_y1;
    if (have_no_embree) st.embree = 0;
    if (st.width <= 0 || st.height <= 0 || st.width > 16384 || st.height > 16384) { fprintf(stderr, "nora-cli: bad image size\n"); return 2; }
    if (shader) {
        char *src = read_file(shader);
        if (!src) { fprintf(stderr, "nora-cli: cannot read %s\n", shader); return 1; }
        if (assign_shader(s, shader, src, material) != 0) return 1;
        free(src);
    }
    if (graph) {
        ng_graph g;
        char err[512];
        static char src[65536];
        ng_init(&g);
        if (ng_load_file(&g, graph, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (ng_generate_osl(&g, src, sizeof src, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (assign_shader(s, graph, src, material) != 0) return 1;
        ng_free(&g);
    }
    if (have_cam_pos) s->cam.pos = cam_pos;
    if (have_cam_target) s->cam.target = cam_target;
    if (have_cam_up) s->cam.up = cam_up;
    if (fov > 0.0f) s->cam.vfov_deg = fov;
    if (materialx) {
        char err[512];
        if (nora_scene_load_materialx(s, materialx, err, sizeof err) < 0) {
            fprintf(stderr, "nora-cli: %s\n", err); return 1;
        }
    }
    if (volume) {
        char err[512];
        if (nora_scene_load_vdb(s, volume, 1.0f, err, sizeof err) != 0) {
            fprintf(stderr, "nora-cli: %s\n", err); return 1;
        }
    }
    if (cam_type) {
        if (!strcmp(cam_type, "ortho")) s->cam.type = NORA_CAM_ORTHO;
        else if (!strcmp(cam_type, "spherical")) s->cam.type = NORA_CAM_SPHERICAL;
        else if (!strcmp(cam_type, "fisheye")) s->cam.type = NORA_CAM_FISHEYE;
        else if (!strcmp(cam_type, "perspective")) s->cam.type = NORA_CAM_PERSPECTIVE;
        else { fprintf(stderr, "nora-cli: unknown camera type %s\n", cam_type); return 2; }
    }
    if (aperture >= 0.0f) s->cam.aperture = aperture;
    if (focus > 0.0f) s->cam.focus_dist = focus;
    if (have_env) s->env_color = env;
    if (have_medium) { s->medium_ss = medium_ss; s->medium_sa = medium_sa; s->medium_g = medium_g; }
    if (have_hetero) s->medium_hetero = medium_hetero;
    if (have_sky) { if (nora_scene_set_sky(s, sky_el, sky_az, sky_turb) != 0) { fprintf(stderr, "nora-cli: sky failed\n"); return 1; } if (!have_env) s->env_color = v3_make(0, 0, 0); }
    if (env_map) {
        if (nora_scene_set_env_map(s, env_map, env_intensity, env_rotation) != 0) {
            fprintf(stderr, "nora-cli: cannot load environment map %s\n", env_map);
            return 1;
        }
        if (!have_env) s->env_color = v3_make(0, 0, 0);   /* the map replaces the constant environment */
    } else {
        if (have_env_intensity) s->env_intensity = env_intensity > 0.0f ? env_intensity : 0.0f;
        if (have_env_rotation) s->env_rotation = env_rotation;
    }
    if (save_scene) {
        char err[512];
        if (nora_scenefile_save(s, &st, save_scene, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (!quiet) printf("nora: wrote %s\n", save_scene);
    }
    if (export_obj) {
        char err[512];
        if (nora_scene_export_obj(s, export_obj, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (!quiet) printf("nora: wrote %s\n", export_obj);
    }
    if (export_mesh) {
        char err[512];
        if (nora_scene_export_mesh(s, export_mesh, err, sizeof err) != 0) { fprintf(stderr, "nora-cli: %s\n", err); return 1; }
        if (!quiet) printf("nora: wrote %s\n", export_mesh);
    }
    if (no_render) { nora_scene_destroy(s); return 0; }
    if (nora_scene_build(s) != 0) { fprintf(stderr, "nora-cli: scene build failed\n"); return 1; }
    hash = nora_scene_hash(s);
    if (tile_server > 0) {
        int ls = socket(AF_INET, SOCK_STREAM, 0), one = 1;
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET; addr.sin_port = htons((unsigned short)tile_server);
        addr.sin_addr.s_addr = INADDR_ANY;
        setsockopt(ls, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        if (bind(ls, (struct sockaddr *)&addr, sizeof addr) != 0 || listen(ls, 4) != 0) {
            fprintf(stderr, "nora-cli: tile server bind failed\n"); return 1;
        }
        if (!quiet) printf("nora: tile server on port %d\n", tile_server);
        for (;;) {
            int cs = accept(ls, NULL, NULL);
            char buf[128];
            int n, tx, ty, tw, th;
            float *img;
            nora_settings tst = st;
            if (cs < 0) break;
            n = (int)recv(cs, buf, sizeof buf - 1, 0);
            if (n <= 0) { close(cs); continue; }
            buf[n] = 0;
            if (sscanf(buf, "%d %d %d %d", &tx, &ty, &tw, &th) != 4) { close(cs); continue; }
            tst.crop_x0 = tx; tst.crop_y0 = ty; tst.crop_x1 = tx + tw; tst.crop_y1 = ty + th;
            tst.integrator = NORA_INT_PT;
            img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
            if (img && nora_render_blocking(s, &tst, img, NULL) == 0) {
                size_t total = sizeof(float) * 3 * (size_t)st.width * st.height, sent = 0;
                while (sent < total) {
                    ssize_t w = send(cs, (char *)img + sent, total - sent, 0);
                    if (w <= 0) break;
                    sent += (size_t)w;
                }
            }
            free(img); close(cs);
        }
        return 0;
    }
    if (tile_client) {
        char host[256];
        int port = 0, cs, oi;
        struct sockaddr_in addr;
        char req[128];
        float *img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
        size_t total = sizeof(float) * 3 * (size_t)st.width * st.height, got = 0;
        if (sscanf(tile_client, "%255[^:]:%d", host, &port) != 2 || !img) return 1;
        cs = socket(AF_INET, SOCK_STREAM, 0);
        memset(&addr, 0, sizeof addr);
        addr.sin_family = AF_INET; addr.sin_port = htons((unsigned short)port);
        inet_pton(AF_INET, host, &addr.sin_addr);
        if (connect(cs, (struct sockaddr *)&addr, sizeof addr) != 0) {
            fprintf(stderr, "nora-cli: tile client connect failed\n"); return 1;
        }
        snprintf(req, sizeof req, "0 0 %d %d\n", st.width, st.height);
        send(cs, req, strlen(req), 0);
        while (got < total) {
            ssize_t r = recv(cs, (char *)img + got, total - got, 0);
            if (r <= 0) break;
            got += (size_t)r;
        }
        close(cs);
        if (got != total) { fprintf(stderr, "nora-cli: tile client short read\n"); return 1; }
        for (oi = 0; oi < nout; oi++) nora_write_image(outputs[oi], img, st.width, st.height, exposure, tm);
        if (!quiet) printf("nora: frame from tile server %s\n", tile_client);
        free(img); nora_scene_destroy(s); return 0;
    }
    if (frame_start >= 0 && frame_end >= frame_start) {
        size_t npix = (size_t)st.width * st.height;
        float *accum = (float *)calloc(3 * npix, sizeof(float));
        float *frame = (float *)malloc(sizeof(float) * 3 * npix);
        int fr;
        if (!accum || !frame) return 1;
        for (fr = frame_start; fr <= frame_end; fr++) {
            char path[1024];
            nora_settings fst = st;
            fst.seed = st.seed + (uint64_t)fr;
            if (nora_render_blocking(s, &fst, frame, NULL) != 0) return 1;
            if (temporal > 0.0f && fr > frame_start) {
                nora_temporal_blend(accum, frame, st.width, st.height, temporal);
            } else {
                memcpy(accum, frame, sizeof(float) * 3 * npix);
            }
            if (nout > 0 && strstr(outputs[0], "%04d")) {
                const char *pct = strstr(outputs[0], "%04d");
                snprintf(path, sizeof path, "%.*s%04d%s", (int)(pct - outputs[0]), outputs[0], fr, pct + 4);
            }
            else
                snprintf(path, sizeof path, "nora_%04d.png", fr);
            nora_write_image(path, accum, st.width, st.height, exposure, tm);
            if (!quiet) printf("nora: frame %d -> %s\n", fr, path);
        }
        free(accum); free(frame); nora_scene_destroy(s); return 0;
    }
    if (lightmix) {
        int groups[64], ng = 0, gi, li;
        float *passes;
        char path[1024];
        for (li = 0; li < s->nalights; li++) {
            int g = s->alights[li].group, seen = 0, k;
            for (k = 0; k < ng; k++) if (groups[k] == g) seen = 1;
            if (!seen && ng < 64) groups[ng++] = g;
        }
        passes = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height * (ng + 1));
        if (!passes || nora_render_lightmix(s, &st, groups, ng, passes) != 0) {
            fprintf(stderr, "nora-cli: lightmix failed\n"); return 1;
        }
        snprintf(path, sizeof path, "%s-base.pfm", lightmix);
        nora_write_image(path, passes, st.width, st.height, exposure, tm);
        for (gi = 0; gi < ng; gi++) {
            snprintf(path, sizeof path, "%s-group%d.pfm", lightmix, groups[gi]);
            nora_write_image(path, passes + (size_t)(gi + 1) * 3 * st.width * st.height,
                             st.width, st.height, exposure, tm);
        }
        if (!quiet) printf("nora: lightmix base + %d group passes\n", ng);
        free(passes); nora_scene_destroy(s); return 0;
    }
    if (bake) {
        float *bimg = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
        int oi;
        if (!bimg || nora_render_bake(s, &st, bimg) != 0) { fprintf(stderr, "nora-cli: bake failed\n"); return 1; }
        for (oi = 0; oi < nout; oi++) nora_write_image(outputs[oi], bimg, st.width, st.height, exposure, tm);
        if (!quiet) printf("nora: baked %dx%d UV lighting\n", st.width, st.height);
        free(bimg); nora_scene_destroy(s); return 0;
    }
    if (tiles_nx > 0 && tiles_ny > 0) {
        float *timg = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * st.height);
        double t0 = ntime_now();
        int oi;
        if (!timg || nora_render_tiles(s, &st, tiles_nx, tiles_ny, timg) != 0) {
            fprintf(stderr, "nora-cli: tile rendering failed\n");
            return 1;
        }
        if (display_filter) {
            char kind[32]; float amt = 0.5f;
            if (sscanf(display_filter, "%31[^:]:%f", kind, &amt) >= 1)
                nora_display_filter(timg, st.width, st.height, kind, amt);
        }
        for (oi = 0; oi < nout; oi++) nora_write_image(outputs[oi], timg, st.width, st.height, exposure, tm);
        if (!quiet) printf("nora: %dx%d tiles in %.2f s\n", tiles_nx, tiles_ny, ntime_now() - t0);
        if (profile) printf("profile: tiles=%dx%d spp=%d threads=%d elapsed=%.3fs\n",
                            tiles_nx, tiles_ny, st.spp, st.threads, ntime_now() - t0);
        free(timg);
        nora_scene_destroy(s);
        return 0;
    }
    if (resume) {
        char err[512];
        r = nora_render_load_checkpoint(s, hash, resume, have_threads ? cli.threads : st.threads, err, sizeof err);
        if (!r) { fprintf(stderr, "nora-cli: cannot resume: %s\n", err); return 1; }
        if (have_spp && nora_render_settings(r)->spp != st.spp) nora_render_set_spp(r, st.spp);
        nora_render_set_time_limit(r, have_time ? st.time_limit : 0.0f);
        st = *nora_render_settings(r);
    } else {
        r = nora_render_create(s, &st);
        if (!r) { fprintf(stderr, "nora-cli: cannot create the renderer\n"); return 1; }
    }
    if (!quiet)
        printf("nora: %s, %d triangles, %d emitters, %dx%d, %s, %s, %d %s\n", s->name, s->ntris, s->nlights, st.width, st.height,
               nora_mode_name(st.mode), nora_integrator_name(st.integrator), st.spp,
               st.integrator == NORA_INT_MLT || st.integrator == NORA_INT_MMLT ? "mutations/pixel" : "spp");
    if (resume && !quiet) {
        nora_render_get_stats(r, &stats);
        printf("nora: resuming %s at %lld %s\n", resume, (long long)stats.samples, st.integrator == NORA_INT_MLT || st.integrator == NORA_INT_MMLT ? "mutations" : "samples");
    }
    img = (float *)malloc(sizeof(float) * 3 * (size_t)st.width * (size_t)st.height);
    if (!img) return 1;
    signal(SIGINT, on_sigint);
    if (resume) nora_render_resume(r);
    else nora_render_start(r);
    {
        double last = ntime_now();
        while (nora_render_is_running(r)) {
            nsleep_ms(20);
            if (g_interrupted) {
                nora_render_pause(r);
                interrupted = 1;
                fprintf(stderr, "nora-cli: interrupted%s\n", ckpt ? ", saving the checkpoint" : "");
                break;
            }
            if (ckpt && ckpt_interval > 0.0 && ntime_now() - last >= ckpt_interval) {
                nora_render_pause(r);
                save_ckpt(r, hash, ckpt, quiet);
                last = ntime_now();
                if (nora_render_can_resume(r)) nora_render_resume(r);
            }
        }
        nora_render_wait(r);
    }
    if (ckpt && save_ckpt(r, hash, ckpt, quiet) != 0) return 1;
    nora_render_resolve(r, img);
    if (have_gradient) nora_gradient_reconstruct(img, st.width, st.height, gradient_lambda);
    if (have_denoise) {
        size_t np = (size_t)st.width * st.height;
        float *alb = (float *)malloc(sizeof(float) * 3 * np);
        float *nrm = (float *)malloc(sizeof(float) * 3 * np);
        float *dep = (float *)malloc(sizeof(float) * 3 * np);
        if (alb && nrm && dep && nora_render_aovs(s, &st, alb, nrm, dep) == 0)
            nora_denoise_guided(img, alb, nrm, dep, st.width, st.height, denoise_strength);
        free(alb); free(nrm); free(dep);
    }
    if (have_oidn) {
        size_t np = (size_t)st.width * st.height;
        float *alb = (float *)malloc(sizeof(float) * 3 * np);
        float *nrm = (float *)malloc(sizeof(float) * 3 * np);
        if (!nora_oidn_available()) { fprintf(stderr, "nora-cli: OIDN not compiled in (install OpenImageDenoise and rebuild)\n"); return 1; }
        if (alb && nrm && nora_render_aovs(s, &st, alb, nrm, NULL) == 0 &&
            nora_denoise_oidn(img, alb, nrm, st.width, st.height) != 0) {
            fprintf(stderr, "nora-cli: OIDN denoising failed\n"); return 1;
        }
        free(alb); free(nrm);
    }
    nora_render_get_stats(r, &stats);
    nora_render_destroy(r);
    if (!quiet) {
        printf("nora: %.2f s, %lld %s", stats.elapsed, (long long)stats.samples, st.integrator == NORA_INT_MLT || st.integrator == NORA_INT_MMLT ? "mutations" : "samples");
        if (st.integrator == NORA_INT_MLT || st.integrator == NORA_INT_MMLT)
            printf(", acceptance %.1f%% (large %.1f%%, small %.1f%%), b = %.5g, %.0f mutations/s",
                   100.0 * stats.acceptance, 100.0 * stats.acceptance_large, 100.0 * stats.acceptance_small,
                   stats.b, stats.elapsed > 0.0 ? (double)stats.samples / stats.elapsed : 0.0);
        printf("\n");
    }
    if (display_filter) {
        char kind[32]; float amt = 0.5f;
        if (sscanf(display_filter, "%31[^:]:%f", kind, &amt) < 1 ||
            nora_display_filter(img, st.width, st.height, kind, amt) != 0) {
            fprintf(stderr, "nora-cli: unknown display filter %s\n", display_filter);
            return 2;
        }
    }
    if (profile) {
        printf("profile: integrator=%s %dx%d spp=%d threads=%d elapsed=%.3fs samples=%lld samples/s=%.0f\n",
               nora_integrator_name(st.integrator), st.width, st.height, st.spp, st.threads,
               stats.elapsed, (long long)stats.samples,
               stats.elapsed > 0.0 ? (double)stats.samples / stats.elapsed : 0.0);
    }
    if (ocio && nora_ocio_apply(ocio, img, st.width * st.height) != 0) {
        fprintf(stderr, "nora-cli: OCIO config %s has no gamma/matrix transform\n", ocio);
        return 1;
    }
    for (i = 0; i < nout; i++) {
        if (nora_write_image(outputs[i], img, st.width, st.height, exposure, tm) != 0) {
            fprintf(stderr, "nora-cli: cannot write %s\n", outputs[i]);
            return 1;
        }
        if (!quiet) printf("nora: wrote %s\n", outputs[i]);
    }
    if (aov_prefix) {
        size_t np = (size_t)st.width * st.height;
        float *bufs[7];
        const char *names[7] = { "albedo", "normal", "depth", "position", "uv", "object-id", "material-id" };
        nora_aov_set set;
        char path[1024];
        int bi;
        for (bi = 0; bi < 7; bi++) bufs[bi] = (float *)malloc(sizeof(float) * 3 * np);
        set.albedo = bufs[0]; set.normal = bufs[1]; set.depth = bufs[2];
        set.position = bufs[3]; set.uv = bufs[4]; set.object_id = bufs[5]; set.material_id = bufs[6];
        if (!bufs[0] || nora_render_aovs_ex(s, &st, &set) != 0) {
            fprintf(stderr, "nora-cli: AOV render failed\n");
            return 1;
        }
        for (bi = 0; bi < 7; bi++) {
            snprintf(path, sizeof path, "%s-%s.pfm", aov_prefix, names[bi]);
            nora_write_pfm(path, bufs[bi], st.width, st.height);
            free(bufs[bi]);
        }
        /* Cryptomatte-lite manifest: hash colour -> object/material name */
        snprintf(path, sizeof path, "%s-crypto.txt", aov_prefix);
        {
            FILE *mf = fopen(path, "w");
            if (mf) {
                int mi;
                for (mi = 0; mi < s->nmeshes; mi++) {
                    v3 c = nora_id_color(s->meshes[mi].name);
                    fprintf(mf, "object %.6f %.6f %.6f %s\n", c.x, c.y, c.z, s->meshes[mi].name);
                }
                for (mi = 0; mi < s->nmats; mi++) {
                    v3 c = nora_id_color(s->mats[mi].name);
                    fprintf(mf, "material %.6f %.6f %.6f %s\n", c.x, c.y, c.z, s->mats[mi].name);
                }
                fclose(mf);
            }
        }
        if (!quiet) printf("nora: wrote AOVs %s-{albedo,normal,depth,position,uv,object-id,material-id}.pfm + crypto manifest\n", aov_prefix);
    }
    if (lpe_prefix) {
        /* light-path passes: direct = depth<=1 render, indirect = beauty - direct */
        size_t np = (size_t)st.width * st.height;
        float *direct = (float *)malloc(sizeof(float) * 3 * np);
        float *indirect = (float *)malloc(sizeof(float) * 3 * np);
        nora_settings dst = st;
        char path[1024];
        size_t k;
        dst.max_depth = 1;
        dst.integrator = NORA_INT_PT;
        if (!direct || !indirect || nora_render_blocking(s, &dst, direct, NULL) != 0) {
            fprintf(stderr, "nora-cli: LPE render failed\n");
            return 1;
        }
        for (k = 0; k < 3 * np; k++) {
            indirect[k] = img[k] - direct[k];
            if (indirect[k] < 0.0f) indirect[k] = 0.0f;
        }
        snprintf(path, sizeof path, "%s-direct.pfm", lpe_prefix);
        nora_write_pfm(path, direct, st.width, st.height);
        snprintf(path, sizeof path, "%s-indirect.pfm", lpe_prefix);
        nora_write_pfm(path, indirect, st.width, st.height);
        if (!quiet) printf("nora: wrote LPE passes %s-{direct,indirect}.pfm\n", lpe_prefix);
        free(direct); free(indirect);
    }
    if (aov_exr || deep_exr) {
        size_t np = (size_t)st.width * st.height;
        float *bufs[7];
        nora_aov_set set;
        int bi;
        for (bi = 0; bi < 7; bi++) bufs[bi] = (float *)malloc(sizeof(float) * 3 * np);
        set.albedo = bufs[0]; set.normal = bufs[1]; set.depth = bufs[2];
        set.position = bufs[3]; set.uv = bufs[4]; set.object_id = bufs[5]; set.material_id = bufs[6];
        if (!bufs[0] || nora_render_aovs_ex(s, &st, &set) != 0) {
            fprintf(stderr, "nora-cli: AOV render failed\n");
            return 1;
        }
        if (aov_exr) {
            nora_exr_layer layers[8];
            float *crypto = (float *)malloc(sizeof(float) * np);
            char manifest[4096];
            size_t mo = 0, px;
            int mi;
            layers[0].name = ""; layers[0].rgb = img;
            layers[1].name = "albedo"; layers[1].rgb = bufs[0];
            layers[2].name = "normal"; layers[2].rgb = bufs[1];
            layers[3].name = "depth"; layers[3].rgb = bufs[2];
            layers[4].name = "position"; layers[4].rgb = bufs[3];
            layers[5].name = "uv"; layers[5].rgb = bufs[4];
            layers[6].name = "object_id"; layers[6].rgb = bufs[5];
            layers[7].name = "material_id"; layers[7].rgb = bufs[6];
            /* crypto id per pixel from object-id colour match is lossy;
             * use first-hit object index encoded in object_id R channel
             * via nearest manifest colour is skipped: id from depth-free
             * hash of pixel object colour. */
            for (px = 0; px < np; px++) {
                /* standard Cryptomatte: id = MurmurHash3(mesh name) */
                int best = -1, k;
                float bestd = 1e30f;
                for (k = 0; k < s->nmeshes; k++) {
                    v3 c = nora_id_color(s->meshes[k].name);
                    float dx = bufs[5][3*px] - c.x, dy = bufs[5][3*px+1] - c.y, dz = bufs[5][3*px+2] - c.z;
                    float d = dx*dx + dy*dy + dz*dz;
                    if (d < bestd) { bestd = d; best = k; }
                }
                crypto[px] = best >= 0 && bestd < 0.01f ? nora_crypto_id(s->meshes[best].name) : 0.0f;
            }
            mo += (size_t)snprintf(manifest + mo, sizeof manifest - mo, "{");
            for (mi = 0; mi < s->nmeshes && mo < sizeof manifest - 128; mi++) {
                uint32_t bits;
                float id = nora_crypto_id(s->meshes[mi].name);
                memcpy(&bits, &id, 4);
                mo += (size_t)snprintf(manifest + mo, sizeof manifest - mo,
                                       "%s\"%s\":\"%08x\"", mi ? "," : "", s->meshes[mi].name, bits);
            }
            snprintf(manifest + mo, sizeof manifest - mo, "}");
            if (nora_write_exr_layers(aov_exr, layers, 8, crypto, manifest, st.width, st.height) != 0) {
                fprintf(stderr, "nora-cli: multi-layer EXR unavailable (OpenEXR not compiled in)\n");
                return 1;
            }
            if (!quiet) printf("nora: wrote multi-layer EXR %s\n", aov_exr);
            free(crypto);
        }
        if (deep_exr) {
            float *dep = (float *)malloc(sizeof(float) * np);
            size_t px;
            for (px = 0; px < np; px++) dep[px] = bufs[2][3 * px];
            if (nora_write_exr_deep(deep_exr, img, dep, st.width, st.height) != 0) {
                fprintf(stderr, "nora-cli: deep EXR unavailable (OpenEXR not compiled in)\n");
                return 1;
            }
            if (!quiet) printf("nora: wrote deep EXR %s\n", deep_exr);
            free(dep);
        }
        for (bi = 0; bi < 7; bi++) free(bufs[bi]);
    }
    if (nlpe_passes > 0) {
        size_t np = (size_t)st.width * st.height;
        float *direct = (float *)malloc(sizeof(float) * 3 * np);
        nora_settings dst = st;
        int pi;
        dst.max_depth = 1;
        dst.integrator = NORA_INT_PT;
        if (!direct || nora_render_blocking(s, &dst, direct, NULL) != 0) {
            fprintf(stderr, "nora-cli: LPE render failed\n");
            return 1;
        }
        for (pi = 0; pi < nlpe_passes; pi++) {
            const char *eq = strchr(lpe_passes[pi], '=');
            char expr[128];
            nora_lpe_kind kind;
            size_t el, k;
            if (!eq) { fprintf(stderr, "nora-cli: --lpe-pass needs EXPR=FILE\n"); return 2; }
            el = (size_t)(eq - lpe_passes[pi]);
            if (el >= sizeof expr) el = sizeof expr - 1;
            memcpy(expr, lpe_passes[pi], el); expr[el] = 0;
            kind = nora_lpe_parse(expr);
            if (kind == NORA_LPE_INVALID) {
                fprintf(stderr, "nora-cli: unsupported LPE expression %s\n", expr);
                return 2;
            }
            if (kind == NORA_LPE_BEAUTY) {
                nora_write_image(eq + 1, img, st.width, st.height, exposure, tm);
            } else if (kind == NORA_LPE_DIRECT) {
                nora_write_image(eq + 1, direct, st.width, st.height, exposure, tm);
            } else {
                float *ind = (float *)malloc(sizeof(float) * 3 * np);
                for (k = 0; k < 3 * np; k++) {
                    ind[k] = img[k] - direct[k];
                    if (ind[k] < 0.0f) ind[k] = 0.0f;
                }
                nora_write_image(eq + 1, ind, st.width, st.height, exposure, tm);
                free(ind);
            }
            if (!quiet) printf("nora: wrote LPE pass %s -> %s\n", expr, eq + 1);
        }
        free(direct);
    }
    free(img);
    nora_scene_destroy(s);
    return interrupted ? 130 : 0;
}
