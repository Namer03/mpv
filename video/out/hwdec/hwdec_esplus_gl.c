/*
 * mpv draws the video from the Tizen TV player's decoded frames
 * (MPV_ESPLUS_VIDEO=gl, vd_esplus GL mode). Each frame is a tbm surface the
 * TV player hands back; it becomes an EGLImage (EGL_NATIVE_SURFACE_TIZEN) and
 * an external OES texture, which the GL driver samples as RGB. Same scheme as
 * hwdec_aimagereader on Android. EGL is looked up at run time (mpv is built
 * without EGL on Tizen; the embedding app's context is current here).
 *
 * The TV player cycles through a few buffers (2-3 in REFERENCE mode), so the
 * EGLImage of each surface is kept and reused while the player lives.
 */

#include <dlfcn.h>

#include "config.h"
#include "common/common.h"
#include "osdep/timer.h"
#include "video/out/gpu/hwdec.h"
#include "video/out/opengl/ra_gl.h"
#include "video/out/opengl/utils.h"
#include "video/out/tizen_esplus.h"

#define P_EGL_NO_CONTEXT ((void *)0)
#define P_EGL_NATIVE_SURFACE_TIZEN 0x32A1
#define P_EGL_IMAGE_PRESERVED_KHR 0x30D2
#define P_EGL_NONE 0x3038
#define P_EGL_EXTENSIONS 0x3055

#define IMG_CACHE 8

struct egl_fns {
    void *(*GetCurrentDisplay)(void);
    void *(*GetProcAddress)(const char *);
    int (*GetError)(void);
    const char *(*QueryString)(void *, int);
    void *(*CreateImageKHR)(void *, void *, unsigned, void *, const int *);
    unsigned (*DestroyImageKHR)(void *, void *);
    void (*ImageTargetTexture2DOES)(unsigned, void *);
};

struct priv_owner {
    struct esplus_sink sink;
    struct egl_fns egl;
};

struct cached_image {
    void *surf;
    unsigned gen;
    void *img;
    int64_t used;
};

struct priv {
    GLuint gl_texture;
    struct cached_image cache[IMG_CACHE];
    int64_t n_maps, n_creates, n_fails;
    double create_ms;
};

static bool load_egl(struct ra_hwdec *hw, struct egl_fns *f)
{
    void *lib = dlopen("libEGL.so.1", RTLD_LAZY);
    if (!lib)
        lib = dlopen("libEGL.so", RTLD_LAZY);
    if (!lib)
        return false;
    *(void **)&f->GetCurrentDisplay = dlsym(lib, "eglGetCurrentDisplay");
    *(void **)&f->GetProcAddress = dlsym(lib, "eglGetProcAddress");
    *(void **)&f->GetError = dlsym(lib, "eglGetError");
    *(void **)&f->QueryString = dlsym(lib, "eglQueryString");
    if (!f->GetCurrentDisplay || !f->GetProcAddress || !f->GetError || !f->QueryString)
        return false;
    *(void **)&f->CreateImageKHR = f->GetProcAddress("eglCreateImageKHR");
    *(void **)&f->DestroyImageKHR = f->GetProcAddress("eglDestroyImageKHR");
    *(void **)&f->ImageTargetTexture2DOES = f->GetProcAddress("glEGLImageTargetTexture2DOES");
    return f->CreateImageKHR && f->DestroyImageKHR && f->ImageTargetTexture2DOES;
}

static int init(struct ra_hwdec *hw)
{
    struct priv_owner *p = hw->priv;

    if (!hw->ra_ctx || !ra_is_gl(hw->ra_ctx->ra))
        return -1;
    if (!load_egl(hw, &p->egl)) {
        MP_VERBOSE(hw, "no EGL image calls\n");
        return -1;
    }
    void *dpy = p->egl.GetCurrentDisplay();
    const char *exts = dpy ? p->egl.QueryString(dpy, P_EGL_EXTENSIONS) : NULL;
    if (!exts || !gl_check_extension(exts, "EGL_TIZEN_image_native_surface"))
        MP_VERBOSE(hw, "EGL_TIZEN_image_native_surface not listed, trying anyway\n");

    static const char *es2_exts[] = {"GL_OES_EGL_image_external", 0};
    static const char *es3_exts[] = {"GL_OES_EGL_image_external_essl3", 0};
    GL *gl = ra_gl_get(hw->ra_ctx->ra);
    if (gl_check_extension(gl->extensions, es3_exts[0]))
        hw->glsl_extensions = es3_exts;
    else if (gl_check_extension(gl->extensions, es2_exts[0]))
        hw->glsl_extensions = es2_exts;
    else {
        MP_VERBOSE(hw, "no GL_OES_EGL_image_external\n");
        return -1;
    }

    p->sink.session = esplus_get(hw->log);
    if (!p->sink.session)
        return -1;
    p->sink.hwctx = (struct mp_hwdec_ctx){
        .driver_name = hw->driver->name,
        .hw_imgfmt = IMGFMT_ESPLUS_GL,
    };
    hwdec_devices_add(hw->devs, &p->sink.hwctx);
    MP_VERBOSE(hw, "mpv can draw the TV player's frames (%s)\n", hw->glsl_extensions[0]);
    return 0;
}

static void uninit(struct ra_hwdec *hw)
{
    struct priv_owner *p = hw->priv;

    if (!p->sink.session)
        return;
    hwdec_devices_remove(hw->devs, &p->sink.hwctx);
    esplus_put(p->sink.session);
    p->sink.session = NULL;
}

static void cache_drop(struct priv_owner *o, struct cached_image *c)
{
    if (c->img)
        o->egl.DestroyImageKHR(o->egl.GetCurrentDisplay(), c->img);
    *c = (struct cached_image){0};
}

static int mapper_init(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    GL *gl = ra_gl_get(mapper->ra);

    mapper->dst_params = mapper->src_params;
    mapper->dst_params.imgfmt = IMGFMT_RGB0;
    mapper->dst_params.hw_subfmt = 0;

    gl->GenTextures(1, &p->gl_texture);
    gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, p->gl_texture);
    gl->TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    gl->TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    gl->TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    gl->TexParameteri(GL_TEXTURE_EXTERNAL_OES, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, 0);

    struct ra_tex_params params = {
        .dimensions = 2,
        .w = mapper->src_params.w,
        .h = mapper->src_params.h,
        .d = 1,
        .format = ra_find_unorm_format(mapper->ra, 1, 4),
        .render_src = true,
        .src_linear = true,
        .external_oes = true,
    };
    if (!params.format || params.format->ctype != RA_CTYPE_UNORM)
        return -1;
    mapper->tex[0] = ra_create_wrapped_tex(mapper->ra, &params, p->gl_texture);
    if (!mapper->tex[0])
        return -1;
    MP_INFO(mapper, "mpv draws the TV's frames: %dx%d\n",
            mapper->src_params.w, mapper->src_params.h);
    return 0;
}

static void mapper_uninit(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;
    GL *gl = ra_gl_get(mapper->ra);

    for (int n = 0; n < IMG_CACHE; n++)
        cache_drop(o, &p->cache[n]);
    if (p->n_maps)
        MP_INFO(mapper, "mpv video: %lld frames drawn, %lld EGL images made "
                "(%.2f ms each), %lld not drawable\n", (long long)p->n_maps,
                (long long)p->n_creates,
                p->n_creates ? p->create_ms / p->n_creates : 0.0,
                (long long)p->n_fails);
    ra_tex_free(mapper->ra, &mapper->tex[0]);
    gl->DeleteTextures(1, &p->gl_texture);
    p->gl_texture = 0;
}

static void mapper_unmap(struct ra_hwdec_mapper *mapper)
{
    // The EGLImages stay in the cache; the frame goes back to the TV when
    // mpv frees the mp_image.
}

static int mapper_map(struct ra_hwdec_mapper *mapper)
{
    struct priv *p = mapper->priv;
    struct priv_owner *o = mapper->owner->priv;
    GL *gl = ra_gl_get(mapper->ra);

    if (mapper->src->imgfmt != IMGFMT_ESPLUS_GL)
        return -1;
    struct esplus_frame *fr = (struct esplus_frame *)mapper->src->planes[3];
    if (fr && !fr->e && !fr->surf)
        return 0;   // vd_esplus's stand-in picture: nothing new to show
    if (!fr || !fr->surf || !esplus_frame_valid(fr)) {
        p->n_fails++;
        return -1;   // the player went away (seek past the end, next file)
    }

    int64_t now = mp_time_ns();
    struct cached_image *c = NULL, *oldest = &p->cache[0];
    for (int n = 0; n < IMG_CACHE; n++) {
        struct cached_image *e = &p->cache[n];
        if (e->img && e->gen != fr->gen)
            cache_drop(o, e);   // an older player's surface
        if (e->img && e->surf == fr->surf)
            c = e;
        if (!e->img || (oldest->img && e->used < oldest->used))
            oldest = e;
    }
    if (!c) {
        c = oldest;
        cache_drop(o, c);
        const int attrs[] = {P_EGL_IMAGE_PRESERVED_KHR, 1, P_EGL_NONE};
        int64_t t0 = mp_time_ns();
        void *img = o->egl.CreateImageKHR(o->egl.GetCurrentDisplay(), P_EGL_NO_CONTEXT,
                                          P_EGL_NATIVE_SURFACE_TIZEN, fr->surf, attrs);
        p->create_ms += (mp_time_ns() - t0) / 1e6;
        if (!img) {
            MP_ERR(mapper, "eglCreateImageKHR(NATIVE_SURFACE_TIZEN) failed: 0x%x\n",
                   o->egl.GetError());
            p->n_fails++;
            return -1;
        }
        *c = (struct cached_image){.surf = fr->surf, .gen = fr->gen, .img = img};
        p->n_creates++;
    }
    c->used = now;

    if (fr->w > 0 && fr->h > 0 &&
        (mapper->tex[0]->params.w != fr->w || mapper->tex[0]->params.h != fr->h)) {
        MP_VERBOSE(mapper, "TV frame size %dx%d\n", fr->w, fr->h);
        mapper->tex[0]->params.w = fr->w;
        mapper->tex[0]->params.h = fr->h;
    }

    gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, p->gl_texture);
    o->egl.ImageTargetTexture2DOES(GL_TEXTURE_EXTERNAL_OES, c->img);
    gl->BindTexture(GL_TEXTURE_EXTERNAL_OES, 0);
    p->n_maps++;
    return 0;
}

const struct ra_hwdec_driver ra_hwdec_esplus_gl = {
    .name = "esplus-gl",
    .priv_size = sizeof(struct priv_owner),
    .imgfmts = {IMGFMT_ESPLUS_GL, 0},
    .device_type = AV_HWDEVICE_TYPE_NONE,
    .init = init,
    .uninit = uninit,
    .mapper = &(const struct ra_hwdec_mapper_driver){
        .priv_size = sizeof(struct priv),
        .init = mapper_init,
        .uninit = mapper_uninit,
        .map = mapper_map,
        .unmap = mapper_unmap,
    },
};
