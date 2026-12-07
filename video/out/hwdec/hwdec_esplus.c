#include <dlfcn.h>

#include <stdio.h>

#include "config.h"
#include "options/m_config.h"
#include "options/options.h"
#include "osdep/timer.h"
#include "video/out/gpu/hwdec.h"
#if HAVE_GL
#include "video/out/opengl/ra_gl.h"
#endif
#include "video/out/tizen_esplus.h"

struct priv {
    struct esplus_sink sink;
};

static void window_size(void *window, int *w, int *h)
{
    *w = 1920;
    *h = 1080;
    void *lib = dlopen("libecore_wl2.so.1", RTLD_LAZY | RTLD_NOLOAD);
    if (!lib)
        return;
    void (*geometry)(void *, int *, int *, int *, int *) =
        (void (*)(void *, int *, int *, int *, int *))dlsym(lib, "ecore_wl2_window_geometry_get");
    int x, y, gw = 0, gh = 0;
    if (geometry)
        geometry(window, &x, &y, &gw, &gh);
    if (gw > 0 && gh > 0) {
        *w = gw;
        *h = gh;
    }
    dlclose(lib);
}

static int init(struct ra_hwdec *hw)
{
    struct priv *p = hw->priv;

    struct mp_vo_opts *opts = mp_get_config_group(NULL, hw->global, &vo_sub_opts);
    int64_t wid = opts->WinID;
    talloc_free(opts);
    if (wid <= 0) {
        MP_VERBOSE(hw, "No window given (--wid), not using the video plane\n");
        return -1;
    }

    p->sink.session = esplus_get(hw->log);
    if (!p->sink.session)
        return -1;

    void *window = (void *)(intptr_t)wid;
    int w, h;
    window_size(window, &w, &h);
    esplus_set_window(p->sink.session, window, w, h);
    MP_VERBOSE(hw, "Video plane on window %p (%dx%d)\n", window, w, h);

    p->sink.hwctx = (struct mp_hwdec_ctx){
        .driver_name = hw->driver->name,
        .hw_imgfmt = IMGFMT_ESPLUS,
    };
    hwdec_devices_add(hw->devs, &p->sink.hwctx);
    return 0;
}

static void uninit(struct ra_hwdec *hw)
{
    struct priv *p = hw->priv;

    if (!p->sink.session)
        return;
    hwdec_devices_remove(hw->devs, &p->sink.hwctx);
    esplus_put(p->sink.session);
    p->sink.session = NULL;
}

/* Decoded-frame probe (MPV_ESPLUS_DECODED): turn one decoded tbm surface into
 * a GL texture on this (render) thread and log the outcome. Test only: nothing
 * is drawn with it. EGL is looked up at run time, not linked. */
#define P_EGL_NO_CONTEXT ((void *)0)
#define P_EGL_NATIVE_SURFACE_TIZEN 0x32A1
#define P_EGL_IMAGE_PRESERVED_KHR 0x30D2
#define P_EGL_NONE 0x3038
#define P_GL_TEXTURE_EXTERNAL_OES 0x8D65

static void probe_gl(struct ra_hwdec *hw, struct esplus *s)
{
    void *surf = esplus_probe_take(s);
    if (!surf)
        return;
    char res[200];
#if HAVE_GL
    if (!hw->ra_ctx || !ra_is_gl(hw->ra_ctx->ra)) {
        esplus_probe_done(s, "renderer is not GL");
        return;
    }
    GL *gl = ra_gl_get(hw->ra_ctx->ra);
    void *lib = dlopen("libEGL.so.1", RTLD_LAZY);
    if (!lib)
        lib = dlopen("libEGL.so", RTLD_LAZY);
    void *(*get_dpy)(void) = lib ? (void *(*)(void))dlsym(lib, "eglGetCurrentDisplay") : NULL;
    void *(*get_proc)(const char *) = lib ? (void *(*)(const char *))dlsym(lib, "eglGetProcAddress") : NULL;
    int (*get_err)(void) = lib ? (int (*)(void))dlsym(lib, "eglGetError") : NULL;
    if (!get_dpy || !get_proc || !get_err) {
        esplus_probe_done(s, "libEGL not found");
        return;
    }
    void *(*create)(void *, void *, unsigned, void *, const int *) =
        (void *(*)(void *, void *, unsigned, void *, const int *))get_proc("eglCreateImageKHR");
    unsigned (*destroy)(void *, void *) =
        (unsigned (*)(void *, void *))get_proc("eglDestroyImageKHR");
    void (*target)(unsigned, void *) =
        (void (*)(unsigned, void *))get_proc("glEGLImageTargetTexture2DOES");
    void *dpy = get_dpy();
    if (!create || !destroy || !target || !dpy) {
        snprintf(res, sizeof(res), "missing EGL image calls (create %p destroy %p "
                 "target %p display %p)", create, destroy, target, dpy);
        esplus_probe_done(s, res);
        return;
    }
    while (gl->GetError()) {}
    const int attrs[] = {P_EGL_IMAGE_PRESERVED_KHR, 1, P_EGL_NONE};
    int64_t t0 = mp_time_ns();
    void *img = create(dpy, P_EGL_NO_CONTEXT, P_EGL_NATIVE_SURFACE_TIZEN, surf, attrs);
    if (!img) {
        snprintf(res, sizeof(res), "eglCreateImageKHR(NATIVE_SURFACE_TIZEN) failed, "
                 "egl error 0x%x", get_err());
        esplus_probe_done(s, res);
        return;
    }
    GLuint tex = 0;
    gl->GenTextures(1, &tex);
    gl->BindTexture(P_GL_TEXTURE_EXTERNAL_OES, tex);
    target(P_GL_TEXTURE_EXTERNAL_OES, img);
    GLenum err = gl->GetError();
    gl->BindTexture(P_GL_TEXTURE_EXTERNAL_OES, 0);
    gl->DeleteTextures(1, &tex);
    destroy(dpy, img);
    snprintf(res, sizeof(res), "%s (EGLImage made, texture target error 0x%x, %.2f ms)",
             err ? "FAILED" : "OK", (unsigned)err, (mp_time_ns() - t0) / 1e6);
#else
    snprintf(res, sizeof(res), "mpv built without GL");
#endif
    esplus_probe_done(s, res);
}

static int overlay_frame(struct ra_hwdec *hw, struct mp_image *hw_image,
                         struct mp_rect *src, struct mp_rect *dst, bool newframe)
{
    struct priv *p = hw->priv;

    probe_gl(hw, p->sink.session);
    if (hw_image && dst)
        esplus_set_roi(p->sink.session, dst->x0, dst->y0,
                       dst->x1 - dst->x0, dst->y1 - dst->y0);
    return 0;
}

const struct ra_hwdec_driver ra_hwdec_esplus = {
    .name = "esplus",
    .priv_size = sizeof(struct priv),
    .imgfmts = {IMGFMT_ESPLUS, 0},
    .device_type = AV_HWDEVICE_TYPE_NONE,
    .init = init,
    .uninit = uninit,
    .overlay_frame = overlay_frame,
};
