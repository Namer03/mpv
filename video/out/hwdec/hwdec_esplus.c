#include <dlfcn.h>

#include "options/m_config.h"
#include "options/options.h"
#include "video/out/gpu/hwdec.h"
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

static int overlay_frame(struct ra_hwdec *hw, struct mp_image *hw_image,
                         struct mp_rect *src, struct mp_rect *dst, bool newframe)
{
    struct priv *p = hw->priv;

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
