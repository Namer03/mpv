/*
 * This file is part of mpv.
 *
 * mpv is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * mpv is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with mpv.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <stdlib.h>
#include <assert.h>
#include <string.h>
#include <math.h>
#include <limits.h>

#include <libavutil/common.h>
#include <ass/ass.h>

#include "mpv_talloc.h"

#include "config.h"
#if HAVE_POSIX
#include <unistd.h>
#endif
#include "options/m_config.h"
#include "options/options.h"
#include "options/path.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/demux.h"
#include "demux/packet_pool.h"
#include "video/csputils.h"
#include "video/mp_image.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "dec_sub.h"
#include "ass_mp.h"
#include "packer.h"
#include "nv_engine.h"
#include "sd.h"

#define MAX_QUEUE 24
#define MAX_WORKERS 4
#define ASYNC_ENABLE_SEC 0.020
#define LATE_AUTO_SYNC_SEC 0.060
#define LATE_AUTO_SEC 0.25
#define MAX_PENDING 4096
#define PENDING_URGENT_MS 100
#define PENDING_DUE_MS 600

struct render_entry {
    double pts;
    long long ts;
    uint64_t serial;
    bool dep;
    struct sub_bitmaps *bm;
};

struct async_cfg {
    struct mp_osd_res dim;
    int format;
    double scale;
    int storage_w, storage_h;
    bool converted;
    double render_scale;
    unsigned gen;
    bool split;         // Nuvio split: the workers render the soft pass too
    bool nv_on;         // Nuvio engine (sub/nv_engine.c)
    unsigned nv_gen;    // styles/fonts configured anew
    unsigned nv_events; // the track's events flushed
};

struct sub_worker {
    struct sd *sd;
    mp_thread thread;
    ASS_Renderer *renderer;
    ASS_Renderer *renderer_b;   // Nuvio split: the soft pass
    bool split_on;
#ifdef HAVE_NV_ENGINE
    struct nv_engine *nv;
    struct nv_frame nv_frame;
#endif
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *cache;
    struct async_cfg cfg;
    bool cfg_valid;
};

struct pending_chunk {
    char *data;
    int len;
    long long start, duration;
};

struct sd_ass_priv {
    struct ass_library *ass_library;
    struct ass_renderer *ass_renderer;
    struct ass_track *ass_track;
    struct ass_track *shadow_track; // for --sub-ass=no rendering
    bool ass_configured;
    bool is_converted;
    struct lavc_conv *converter;
    struct sd_filter **filters;
    int num_filters;
    bool clear_once;
    struct mp_sub_packer *packer;
    struct sub_bitmap_copy_cache *copy_cache;
    bstr last_text;
    struct mp_image_params video_params;
    struct mp_image_params last_params;
    struct mp_osd_res osd;
    struct seen_packet *seen_packets;
    int num_seen_packets;
    int *seen_table;
    int seen_table_size;
    bool check_animated;

    mp_mutex mu;
    mp_cond cv;
    struct sub_worker *workers;
    int num_workers;
    bool stop;
    int busy;
    int paused;
    bool draining;
    struct pending_chunk *pending;
    int num_pending;
    long long pending_start;
    int64_t resume_at;
    unsigned epoch;
    struct async_cfg cfg;
    bool cfg_valid;
    double req_pts;
    int64_t req_time;
    double step;
    double sync_ema;
    double async_ema;
    double sched;
    double render_scale;
    double applied_scale;
    int64_t scale_changed;
    int stat_hits, stat_misses;
    int64_t stat_time;
    uint64_t serial;
    struct render_entry queue[MAX_QUEUE];
    int num_queue;
    int last_kind;
    uint64_t last_val;
    struct sub_bitmaps *hold;
    bool hold_valid;
    double hold_pts;
#ifdef ASS_NV_SPLIT
    // Nuvio "Optimized" subtitles (MPV_NV_ASS_SPLIT=1, Tizen app): the sharp
    // pass on ass_renderer at the OSD size, the soft pass (blurred borders,
    // glows, drawings) on ass_renderer_b at half size, drawn 2x. Unset: one
    // renderer, as stock.
    struct ass_renderer *ass_renderer_b;
    bool nv_split;
    bool nv_split_off; // BGRA output asked: back to one pass on ass_renderer
#endif
#ifdef HAVE_NV_ENGINE
    // Nuvio's engine (sub/nv_engine.c): the snapshot of the lines on screen
    // and the moving-sign cache, shared with the render-ahead workers.
    // MPV_NV_ENGINE=0 turns it off; MPV_NV_PHASES: sub-pixel steps of a
    // moving sign (8 = libass's own, exact); MPV_NV_SIGN_CACHE_MB.
    bool nv_engine_on;
    int nv_phases;
    struct nv_rigid_cache *nv_cache;
    struct nv_engine *nv_main;
    struct nv_frame nv_frame;
    bool nv_last;
    int64_t nv_stat_time;
#endif
    unsigned nv_gen, nv_events;
};

#ifdef ASS_NV_SPLIT
#define NV_SPLIT_K 2
#endif

#ifdef HAVE_NV_ENGINE
// sdim: the OSD size the renderers were configured with (render scale in).
static struct nv_layout nv_layout_for(int phases, const struct mp_osd_res *sdim,
                                      bool split, double par, int storage_w,
                                      int storage_h, unsigned gen, unsigned events)
{
    uint64_t k = UINT64_C(1469598103934665603);
    uint64_t parts[] = {(uint64_t)llrint(par * 1e6), storage_w, storage_h, gen};
    for (int i = 0; i < MP_ARRAY_SIZE(parts); i++)
        k = (k ^ parts[i]) * UINT64_C(1099511628211);
    return (struct nv_layout){
        .w = sdim->w, .h = sdim->h,
        .ml = sdim->ml, .mt = sdim->mt, .mr = sdim->mr, .mb = sdim->mb,
        .k = split ? NV_SPLIT_K : 1,
        .phases = phases,
        .key = k,
        .events_gen = events,
    };
}
#endif

struct seen_packet {
    int64_t sig;
    double pts;
    int animated; // -1 is unknown
};

#undef OPT_BASE_STRUCT
#define OPT_BASE_STRUCT struct mp_sub_filter_opts

const struct m_sub_options mp_sub_filter_opts = {
    .opts = (const struct m_option[]){
        {"sdh", OPT_BOOL(sub_filter_SDH)},
        {"sdh-harder", OPT_BOOL(sub_filter_SDH_harder)},
        {"sdh-enclosures", OPT_STRINGLIST(sub_filter_SDH_enclosures)},
        {"regex-enable", OPT_BOOL(rf_enable)},
        {"regex-plain", OPT_BOOL(rf_plain)},
        {"regex", OPT_STRINGLIST(rf_items)},
        {"jsre", OPT_STRINGLIST(jsre_items)},
        {"regex-warn", OPT_BOOL(rf_warn)},
        {0}
    },
    .size = sizeof(OPT_BASE_STRUCT),
    .defaults = &(OPT_BASE_STRUCT){
        .sub_filter_SDH_enclosures = (char *[]) {
            "()",
            "[]",
            "\uFF08\uFF09",
            NULL
        },
        .rf_enable = true,
    },
    .change_flags = UPDATE_SUB_FILT,
};

static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts);
static void async_pause(struct sd *sd);
static void async_resume(struct sd *sd);
static void sync_events(struct sd *sd, long long until);
static void workers_stop(struct sd *sd);
static void fill_plaintext(struct sd *sd, double pts);

static const struct sd_filter_functions *const filters[] = {
    // Note: list order defines filter order.
    &sd_filter_sdh,
#if HAVE_POSIX
    &sd_filter_regex,
#endif
#if HAVE_JAVASCRIPT
    &sd_filter_jsre,
#endif
    NULL,
};

// Add default styles, if the track does not have any styles yet.
// Apply style overrides if the user provides any.
static void mp_ass_add_default_styles(struct sd *sd, ASS_Track *track, struct mp_subtitle_opts *opts,
                                      struct mp_subtitle_shared_opts *shared_opts)
{
    if (opts->ass_styles_file && shared_opts->ass_style_override[sd->order]) {
        char *file = mp_get_user_path(NULL, sd->global, opts->ass_styles_file);
        ass_read_styles(track, file, NULL);
        talloc_free(file);
    }

    if (track->n_styles == 0) {
        if (!track->PlayResY) {
            track->PlayResX = MP_ASS_FONT_PLAYRESX;
            track->PlayResY = MP_ASS_FONT_PLAYRESY;
        }
        track->Kerning = true;
        int sid = ass_alloc_style(track);
        track->default_style = sid;
        ASS_Style *style = track->styles + sid;
        style->Name = strdup("Default");
        mp_ass_set_style(style, track->PlayResY, opts->sub_style);
    }

    if (shared_opts->ass_style_override[sd->order])
        ass_process_force_style(track);
}

static const char *const font_mimetypes[] = {
    "application/x-truetype-font",
    "application/vnd.ms-opentype",
    "application/x-font-otf",
    "application/x-font-ttf",
    "application/x-font", // probably incorrect
    "application/font-sfnt",
    "font/collection",
    "font/otf",
    "font/sfnt",
    "font/ttf",
    NULL
};

static const char *const font_exts[] = {".ttf", ".ttc", ".otf", ".otc", NULL};

static bool attachment_is_font(struct mp_log *log, struct demux_attachment *f)
{
    if (!f->name || !f->type || !f->data || !f->data_size)
        return false;
    for (int n = 0; font_mimetypes[n]; n++) {
        if (strcmp(font_mimetypes[n], f->type) == 0)
            return true;
    }
    // fallback: match against file extension
    char *ext = strlen(f->name) > 4 ? f->name + strlen(f->name) - 4 : "";
    for (int n = 0; font_exts[n]; n++) {
        if (strcasecmp(ext, font_exts[n]) == 0) {
            mp_warn(log, "Loading font attachment '%s' with MIME type %s. "
                    "Assuming this is a broken Matroska file, which was "
                    "muxed without setting a correct font MIME type.\n",
                    f->name, f->type);
            return true;
        }
    }
    return false;
}

static void add_subtitle_fonts(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    if (!opts->ass_enabled || !opts->use_embedded_fonts || !sd->attachments)
        return;
    for (int i = 0; i < sd->attachments->num_entries; i++) {
        struct demux_attachment *f = &sd->attachments->entries[i];
        if (attachment_is_font(sd->log, f))
            ass_add_font(ctx->ass_library, f->name, f->data, f->data_size);
    }
}

static void filters_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        if (ft->driver->uninit)
            ft->driver->uninit(ft);
        talloc_free(ft);
    }
    ctx->num_filters = 0;
}

static void filters_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);

    for (int n = 0; filters[n]; n++) {
        struct sd_filter *ft = talloc_ptrtype(ctx, ft);
        *ft = (struct sd_filter){
            .global = sd->global,
            .log = sd->log,
            .packet_pool = demux_packet_pool_get(sd->global),
            .opts = mp_get_config_group(ft, sd->global, &mp_sub_filter_opts),
            .driver = filters[n],
            .codec = "ass",
            .event_format = talloc_strdup(ft, ctx->ass_track->event_format),
        };
        if (ft->driver->init(ft)) {
            MP_TARRAY_APPEND(ctx, ctx->filters, ctx->num_filters, ft);
        } else {
            talloc_free(ft);
        }
    }
}

static void set_frame_threads(ASS_Renderer *renderer, struct sd *sd, bool main)
{
#if HAVE_ASS_THREADS
    int n = sd->opts->ass_frame_threads;
    if (n < 0) {
        int cpus = 1;
#if HAVE_POSIX && defined(_SC_NPROCESSORS_ONLN)
        cpus = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        n = main ? MPCLAMP(cpus, 1, 4) : 1;
    }
    ass_set_threads(renderer, n);
#endif
}

static const double render_scales[] = {1.0, 0.75, 0.5, 0.35};

static struct mp_osd_res scale_dim(struct mp_osd_res dim, double s)
{
    if (s >= 1.0)
        return dim;
    dim.w = MPMAX(1, lrint(dim.w * s));
    dim.h = MPMAX(1, lrint(dim.h * s));
    dim.mt = lrint(dim.mt * s);
    dim.mb = lrint(dim.mb * s);
    dim.ml = lrint(dim.ml * s);
    dim.mr = lrint(dim.mr * s);
    return dim;
}

static void upscale_parts(struct sub_bitmaps *bm, double s)
{
    if (!bm || s >= 1.0)
        return;
    for (int n = 0; n < bm->num_parts; n++) {
        struct sub_bitmap *b = &bm->parts[n];
        int x0 = floor(b->x / s);
        int y0 = floor(b->y / s);
        int x1 = ceil((b->x + b->w) / s);
        int y1 = ceil((b->y + b->h) / s);
        b->x = x0;
        b->y = y0;
        b->dw = x1 - x0;
        b->dh = y1 - y0;
    }
}

static void adapt_render_scale(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    double floor_scale = sd->opts->ass_min_render_scale;
    int64_t now = mp_time_ns();

    mp_mutex_lock(&ctx->mu);
    double cost = ctx->num_workers && ctx->async_ema > 0
                  ? ctx->async_ema / ctx->num_workers : ctx->sync_ema;
    int cur = 0;
    while (cur < MP_ARRAY_SIZE(render_scales) - 1 && render_scales[cur] > ctx->render_scale + 1e-6)
        cur++;
    int next = cur;
    double dwell = (now - ctx->scale_changed) / 1e9;
    if (cost > 0.85 * ctx->step && dwell > 0.7) {
        if (cur + 1 < MP_ARRAY_SIZE(render_scales) && render_scales[cur + 1] >= floor_scale - 1e-6)
            next = cur + 1;
    } else if (cur > 0 && dwell > 1.5) {
        double r = render_scales[cur - 1] / render_scales[cur];
        if (cost * r * r < 0.55 * ctx->step)
            next = cur - 1;
    }
    if (next != cur) {
        double r = render_scales[next] / render_scales[cur];
        ctx->render_scale = render_scales[next];
        ctx->scale_changed = now;
        ctx->sync_ema *= r * r;
        ctx->async_ema *= r * r;
        MP_VERBOSE(sd, "subtitle render scale %.2f (cost %.1f ms, frame %.1f ms)\n",
                   ctx->render_scale, cost * 1000, ctx->step * 1000);
    }
    mp_mutex_unlock(&ctx->mu);
}

static void enable_output(struct sd *sd, bool enable)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (enable == !!ctx->ass_renderer)
        return;
    if (ctx->ass_renderer) {
        workers_stop(sd);
        ass_renderer_done(ctx->ass_renderer);
        ctx->ass_renderer = NULL;
#ifdef ASS_NV_SPLIT
        if (ctx->ass_renderer_b) {
            ass_renderer_done(ctx->ass_renderer_b);
            ctx->ass_renderer_b = NULL;
        }
#endif
    } else {
        ctx->ass_renderer = ass_renderer_init(ctx->ass_library);
        set_frame_threads(ctx->ass_renderer, sd, true);

        mp_ass_configure_fonts(ctx->ass_renderer, sd->opts->sub_style,
                               sd->global, sd->log);
#ifdef ASS_NV_SPLIT
        if (ctx->nv_split) {
            ctx->ass_renderer_b = ass_renderer_init(ctx->ass_library);
            if (ctx->ass_renderer_b) {
                mp_ass_configure_fonts(ctx->ass_renderer_b, sd->opts->sub_style,
                                       sd->global, sd->log);
                ass_nv_set_split(ctx->ass_renderer, 1, 0);
                ass_nv_set_split(ctx->ass_renderer_b, 2, 1);
                ctx->nv_split_off = false;
#ifdef ASS_NV_API_OUTLINE_LOD
                // Nuvio's own engine, fixed since its logs 5-6: outlines
                // simplified to 1/8 px (rough fonts were rasterized from
                // ~2000 sub-pixel points per glyph every animated frame).
                // Optimized only: Full stays libass as mpvNova runs it.
                ass_nv_set_outline_lod(ctx->ass_renderer, 8);
                ass_nv_set_outline_lod(ctx->ass_renderer_b, 8);
#endif
                MP_INFO(sd, "libass split render: sharp pass 100%%, soft pass %d%%, "
                        "outlines 1/8 px\n", 100 / NV_SPLIT_K);
            }
        }
#endif
    }
}

static void assobjects_init(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;

    ctx->ass_library = mp_ass_init(sd->global, sd->opts->sub_style, sd->log);
    ass_set_extract_fonts(ctx->ass_library, opts->use_embedded_fonts);

    add_subtitle_fonts(sd);

    if (shared_opts->ass_style_override[sd->order])
        ass_set_style_overrides(ctx->ass_library, opts->ass_style_override_list);

    ctx->ass_track = ass_new_track(ctx->ass_library);
    ctx->ass_track->track_type = TRACK_TYPE_ASS;

    ctx->shadow_track = ass_new_track(ctx->ass_library);
    ctx->shadow_track->PlayResX = MP_ASS_FONT_PLAYRESX;
    ctx->shadow_track->PlayResY = MP_ASS_FONT_PLAYRESY;
    mp_ass_add_default_styles(sd, ctx->shadow_track, opts, shared_opts);

    char *extradata = sd->codec->extradata;
    int extradata_size = sd->codec->extradata_size;
    if (ctx->converter) {
        extradata = lavc_conv_get_extradata(ctx->converter);
        extradata_size = extradata ? strlen(extradata) : 0;
    }
    if (extradata)
        ass_process_codec_private(ctx->ass_track, extradata, extradata_size);

    mp_ass_add_default_styles(sd, ctx->ass_track, opts, shared_opts);

#if LIBASS_VERSION >= 0x01302000
    ass_set_check_readorder(ctx->ass_track, sd->opts->sub_clear_on_seek ? 0 : 1);
#endif

#if LIBASS_VERSION >= 0x01703010
    ass_configure_prune(ctx->ass_track, sd->opts->ass_prune_delay * 1000.0);
#endif

#ifdef ASS_NV_SPLIT
    const char *split = getenv("MPV_NV_ASS_SPLIT");
    ctx->nv_split = split && !strcmp(split, "1");
#endif
#ifdef HAVE_NV_ENGINE
    const char *eng = getenv("MPV_NV_ENGINE");
    const char *phases = getenv("MPV_NV_PHASES");
    const char *cache_mb = getenv("MPV_NV_SIGN_CACHE_MB");
    ctx->nv_engine_on = !eng || strcmp(eng, "0");
    ctx->nv_phases = phases ? MPCLAMP(atoi(phases), 1, 8) : 8;
    int sign_mb = cache_mb ? MPCLAMP(atoi(cache_mb), 8, 512) : 64;
    if (ctx->nv_engine_on)
        ctx->nv_cache = nv_rigid_cache_create((size_t)sign_mb << 20);
    ctx->nv_engine_on = !!ctx->nv_cache;
    MP_INFO(sd, "Nuvio subtitle engine: %s (moving signs in 1/%d px steps, "
            "sign cache %d MB)\n", ctx->nv_engine_on ? "on" : "off",
            ctx->nv_phases, sign_mb);
#endif
    enable_output(sd, true);
    ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, sd->opts->sub_bitmap_max_size);
#ifdef ASS_NV_SPLIT
    if (ctx->ass_renderer_b) {
        // Optimized: Nuvio's own engine's bitmap caches, 96 MB sharp + 64 MB
        // soft, unless set by hand (libass's default is larger, per renderer:
        // a busy sign scene took mpv from 500 to 620 MB on a 1.7 GB TV).
        int mb = sd->opts->sub_bitmap_max_size;
        ass_set_cache_limits(ctx->ass_renderer, sd->opts->sub_glyph_limit, mb ? mb : 96);
        ass_set_cache_limits(ctx->ass_renderer_b, sd->opts->sub_glyph_limit, mb ? mb : 64);
    }
#endif
}

static void assobjects_destroy(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    workers_stop(sd);
#ifdef HAVE_NV_ENGINE
    nv_frame_free(&ctx->nv_frame);
    nv_engine_destroy(ctx->nv_main);
    ctx->nv_main = NULL;
    nv_rigid_cache_destroy(ctx->nv_cache);
    ctx->nv_cache = NULL;
#endif
    ass_free_track(ctx->ass_track);
    ass_free_track(ctx->shadow_track);
    enable_output(sd, false);
    ass_library_done(ctx->ass_library);
}

static int init(struct sd *sd)
{
    struct sd_ass_priv *ctx = talloc_zero(sd, struct sd_ass_priv);
    sd->priv = ctx;
    mp_mutex_init(&ctx->mu);
    mp_cond_init(&ctx->cv);
    ctx->step = 1.0 / 24;
    ctx->render_scale = 1.0;

    // Note: accept "null" as alias for "ass", so EDL delay_open subtitle
    //       streams work.
    if (strcmp(sd->codec->codec, "ass") != 0 &&
        strcmp(sd->codec->codec, "null") != 0)
    {
        ctx->is_converted = true;
        ctx->converter = lavc_conv_create(sd);
        if (!ctx->converter)
            return -1;
    }

    assobjects_init(sd);
    filters_init(sd);

    ctx->packer = mp_sub_packer_alloc(ctx);

    // Subtitles does not have any profile value, so put the converted type as a profile.
    const char *_Atomic *desc = ctx->converter ? &sd->codec->codec_profile : &sd->codec->codec_desc;
    switch (ctx->ass_track->track_type) {
    case TRACK_TYPE_ASS:
        *desc = "Advanced Sub Station Alpha";
        break;
    case TRACK_TYPE_SSA:
        *desc = "Sub Station Alpha";
        break;
    }

    return 0;
}

// Check if subtitle has events that would cause it to be animated inside {}
static bool is_animated(const char *str)
{
    const char *begin = str;
    while ((str = strchr(str, '{'))) {
        if (str++ > begin && str[-2] == '\\')
            continue;

        const char *end = strchr(str, '}');
        if (!end)
            return false;

        while ((str = memchr(str, '\\', end - str))) {
            while (str[0] == '\\')
                ++str;
            while (str[0] == ' ' || str[0] == '\t')
                ++str;
            if (str[0] == 'k' || str[0] == 'K' || str[0] == 't' ||
                (str[0] == 'f' && str[1] == 'a' && str[2] == 'd') ||
                (str[0] == 'm' && str[1] == 'o' && str[2] == 'v' && str[3] == 'e'))
            {
                return true;
            }
        }

        str = end + 1;
    }

    return false;
}

static bool can_defer(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    return ctx->num_workers && !ctx->converter && !ctx->check_animated;
}

static void defer_chunk(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct pending_chunk chunk = {
        .data = talloc_memdup(ctx, pkt->buffer, pkt->len),
        .len = pkt->len,
        .start = floor(pkt->pts * 1000 + 1e-6),
        .duration = floor(pkt->duration * 1000 + 1e-6),
    };
    if (!ctx->num_pending || chunk.start < ctx->pending_start)
        ctx->pending_start = chunk.start;
    MP_TARRAY_APPEND(ctx, ctx->pending, ctx->num_pending, chunk);
}

static void apply_pending(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    for (int n = 0; n < ctx->num_pending; n++) {
        struct pending_chunk *c = &ctx->pending[n];
        ass_process_chunk(ctx->ass_track, c->data, c->len, c->start, c->duration);
        talloc_free(c->data);
    }
    ctx->num_pending = 0;
    ctx->draining = false;
}

static bool has_effect(bstr chunk)
{
    for (int n = 0; n < 7; n++) {
        int comma = bstrchr(chunk, ',');
        if (comma < 0)
            return false;
        chunk = bstr_cut(chunk, comma + 1);
    }
    return chunk.len && chunk.start[0] != ',';
}

// Note: pkt is not necessarily a fully valid refcounted packet.
static void filter_and_add(struct sd *sd, struct demux_packet *pkt)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct demux_packet *orig_pkt = pkt;
    ASS_Track *track = ctx->ass_track;
    int old_n_events = track->n_events;

    for (int n = 0; n < ctx->num_filters; n++) {
        struct sd_filter *ft = ctx->filters[n];
        struct demux_packet *npkt = ft->driver->filter(ft, pkt);
        if (pkt != npkt && pkt != orig_pkt)
            talloc_free(pkt);
        pkt = npkt;
        if (!pkt)
            return;
    }

    bool deferred = can_defer(sd);
    bool effect = false;
    if (deferred) {
        effect = has_effect((bstr){pkt->buffer, pkt->len});
        defer_chunk(sd, pkt);
    } else {
        ass_process_chunk(ctx->ass_track, pkt->buffer, pkt->len,
                          floor(pkt->pts * 1000 + 1e-6),
                          floor(pkt->duration * 1000 + 1e-6));
    }
    if (pkt != orig_pkt)
        talloc_free(pkt);
    // the seen and animated state is kept on the original packet
    pkt = orig_pkt;

    // This bookkeeping only has any practical use for ASS subs
    // over a VO with no video.
    if (deferred) {
        if (!pkt->seen) {
            pkt->animated = effect ? 1 : -1;
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
        }
    } else if (!ctx->is_converted) {
        if (!pkt->seen) {
            for (int n = track->n_events - 1; n >= 0; n--) {
                if (n + 1 == old_n_events || pkt->animated == 1)
                    break;
                ASS_Event *event = &track->events[n];
                // Might as well mark pkt->animated here with effects if we can.
                pkt->animated = (event->Effect && event->Effect[0]) ? 1 : -1;
                if (ctx->check_animated && pkt->animated != 1)
                    pkt->animated = is_animated(event->Text);
            }
            ctx->seen_packets[pkt->seen_pos].animated = pkt->animated;
        } else {
            if (ctx->check_animated && ctx->seen_packets[pkt->seen_pos].animated == -1) {
                for (int n = track->n_events - 1; n >= 0; n--) {
                    if (n + 1 == old_n_events || pkt->animated == 1)
                        break;
                    ASS_Event *event = &track->events[n];
                    ctx->seen_packets[pkt->seen_pos].animated = is_animated(event->Text);
                    pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
                }
            } else {
                pkt->animated = ctx->seen_packets[pkt->seen_pos].animated;
            }
        }
    }
}

// 64-bit FNV-1a
static inline uint64_t hash_data(const unsigned char *data, size_t len)
{
    uint64_t hash = 0xcbf29ce484222325; // offset basis
    for (size_t n = 0; n < len; n++)
        hash = (hash ^ data[n]) * 0x100000001b3; // FNV prime
    return hash;
}

// Test if the packet with the given file position and pts was already consumed.
// Return false if the packet is new (and add it to the internal list), and
// return true if it was already seen. Packets without a file position are
// identified by a hash of their contents instead.
static uint32_t seen_hash(int64_t sig, double pts)
{
    uint64_t pts_bits;
    memcpy(&pts_bits, &pts, sizeof(pts_bits));
    uint64_t h = (uint64_t)sig * 0x9E3779B97F4A7C15ull ^
                 pts_bits * 0xC2B2AE3D27D4EB4Full;
    return h >> 32;
}

static void seen_table_grow(struct sd_ass_priv *priv)
{
    int size = priv->seen_table_size ? priv->seen_table_size * 2 : 1024;
    int *table = talloc_zero_array(priv, int, size);
    for (int n = 0; n < priv->num_seen_packets; n++) {
        struct seen_packet *sp = &priv->seen_packets[n];
        uint32_t i = seen_hash(sp->sig, sp->pts) & (size - 1);
        while (table[i])
            i = (i + 1) & (size - 1);
        table[i] = n + 1;
    }
    talloc_free(priv->seen_table);
    priv->seen_table = table;
    priv->seen_table_size = size;
}

static bool check_packet_seen(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *priv = sd->priv;
    if ((priv->num_seen_packets + 1) * 2 > priv->seen_table_size)
        seen_table_grow(priv);
    int64_t sig = packet->pos >= 0 ? packet->pos
                                   : hash_data(packet->buffer, packet->len);
    uint32_t mask = priv->seen_table_size - 1;
    uint32_t i = seen_hash(sig, packet->pts) & mask;
    while (priv->seen_table[i]) {
        struct seen_packet *sp = &priv->seen_packets[priv->seen_table[i] - 1];
        if (sp->sig == sig && sp->pts == packet->pts) {
            packet->seen_pos = priv->seen_table[i] - 1;
            return true;
        }
        i = (i + 1) & mask;
    }
    packet->seen_pos = priv->num_seen_packets;
    MP_TARRAY_APPEND(priv, priv->seen_packets, priv->num_seen_packets,
                     (struct seen_packet){sig, packet->pts, -1});
    priv->seen_table[i] = priv->num_seen_packets;
    return false;
}

#define UNKNOWN_DURATION (INT_MAX / 1000)

static void decode_inner(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    packet->sub_duration = packet->duration;

    if (ctx->converter) {
        if (!sd->opts->sub_clear_on_seek && check_packet_seen(sd, packet))
            return;

        double sub_pts = 0;
        double sub_duration = 0;
        char **r = lavc_conv_decode(ctx->converter, packet, &sub_pts,
                                    &sub_duration);
        if (sd->opts->sub_stretch_durations ||
            packet->duration < 0 || sub_duration == UINT32_MAX) {
            MP_VERBOSE(sd, "Subtitle with unknown duration.\n");
            sub_duration = UNKNOWN_DURATION;
        }

        for (int n = 0; r && r[n]; n++) {
            struct demux_packet pkt2 = {
                .pts = sub_pts,
                .duration = sub_duration,
                .buffer = r[n],
                .len = strlen(r[n]),
            };
            filter_and_add(sd, &pkt2);
        }
        for (int n = track->n_events - 1; n >= 0; n--) {
            if (track->events[track->n_events - 1].Start == track->events[n].Start)
                continue;
            if (track->events[n].Duration == UNKNOWN_DURATION * 1000) {
                if (track->events[n].Start < track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Start -
                                                track->events[n].Start;
                } else if (track->events[n].Start == track->events[n + 1].Start) {
                    track->events[n].Duration = track->events[n + 1].Duration;
                }
            }
            if (n > 0 && track->events[n].Start != track->events[n - 1].Start)
                break;
        }
    } else {
        // Note that for this packet format, libass has an internal mechanism
        // for discarding duplicate (already seen) packets but we check this
        // anyways for our purposes for ASS subtitles.
        packet->seen = check_packet_seen(sd, packet);
        filter_and_add(sd, packet);
    }
}

static void decode(struct sd *sd, struct demux_packet *packet)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (can_defer(sd)) {
        decode_inner(sd, packet);
        if (ctx->num_pending >= MAX_PENDING)
            sync_events(sd, LLONG_MAX);
        return;
    }
    async_pause(sd);
    decode_inner(sd, packet);
    async_resume(sd);
}

// Calculate the height used for scaling subtitle text size so --sub-scale-with-window
// can undo this scale and use frame size instead. The algorithm used is the following:
// - If use_margins is disabled, the text is scaled with the visual size of the video.
// - If use_margins is enabled, the text is scaled with the size of the video
//   as if the video is resized to "fit" the size of the frame.
static float get_libass_scale_height(struct mp_osd_res *dim, bool use_margins)
{
    float vidw = dim->w - (dim->ml + dim->mr);
    float vidh = dim->h - (dim->mt + dim->mb);
    if (!use_margins || vidw < 1.0)
        return vidh;
    else
        return MPMIN(dim->h, dim->w / vidw * vidh);
}

// k: frame size of `priv` relative to `dim` (1, or 1/NV_SPLIT_K for the Nuvio
// soft pass). Only the main renderer changes the track itself.
static void configure_ass(struct sd *sd, struct mp_osd_res *dim,
                          bool converted, ASS_Track *track, ASS_Renderer *priv,
                          double k)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    struct sd_ass_priv *ctx = sd->priv;
    bool main = priv == ctx->ass_renderer;

    if (k == 1) {
        ass_set_frame_size(priv, dim->w, dim->h);
        ass_set_margins(priv, dim->mt, dim->mb, dim->ml, dim->mr);
    } else {
        ass_set_frame_size(priv, lrint(dim->w * k), lrint(dim->h * k));
        ass_set_margins(priv, lrint(dim->mt * k), lrint(dim->mb * k),
                        lrint(dim->ml * k), lrint(dim->mr * k));
    }

    bool set_use_margins = false;
    float set_sub_pos = 0.0f;
    float set_line_spacing = 0;
    float set_font_scale = 1;
    int set_hinting = 0;
    bool set_scale_with_window = false;
    bool set_scale_by_window = true;
    bool total_override = false;

    // With forced overrides, apply the --sub-* specific options
    if (converted || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_FORCE) {
        set_scale_with_window = opts->sub_scale_with_window;
        set_use_margins = opts->sub_use_margins;
        set_scale_by_window = opts->sub_scale_by_window;
        total_override = true;
    } else {
        set_scale_with_window = opts->ass_scale_with_window;
        set_use_margins = opts->ass_use_margins;
    }
    if (converted || shared_opts->ass_style_override[sd->order]) {
        set_sub_pos = 100.0f - shared_opts->sub_pos[sd->order];
        set_line_spacing = opts->sub_line_spacing;
        set_hinting = opts->sub_hinting;
    }
    if (total_override || shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE) {
        set_font_scale = shared_opts->sub_scale[sd->order];
    }
    if (set_scale_with_window) {
        set_font_scale *= dim->h / MPMAX(get_libass_scale_height(dim, set_use_margins), 1);
    }
    if (!set_scale_by_window) {
        double factor = dim->h / 720.0;
        if (factor != 0.0)
            set_font_scale /= factor;
    }
    ass_set_use_margins(priv, set_use_margins);
    ass_set_line_position(priv, set_sub_pos);
    ass_set_shaper(priv, opts->sub_shaper);
    int set_force_flags = 0;
    if (total_override) {
        set_force_flags |= ASS_OVERRIDE_BIT_FONT_NAME
                            | ASS_OVERRIDE_BIT_FONT_SIZE_FIELDS
                            | ASS_OVERRIDE_BIT_COLORS
                            | ASS_OVERRIDE_BIT_BORDER;
        if (!opts->sub_scale_signs)
            set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
#if LIBASS_VERSION >= 0x01703020
        set_force_flags |= ASS_OVERRIDE_BIT_BLUR;
#endif
    }
    if (shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_SCALE &&
        !opts->sub_scale_signs)
        set_force_flags |= ASS_OVERRIDE_BIT_SELECTIVE_FONT_SCALE;
    if (converted)
        set_force_flags |= ASS_OVERRIDE_BIT_ALIGNMENT;
#if LIBASS_VERSION >= 0x01306000
    if ((converted || shared_opts->ass_style_override[sd->order]) && opts->ass_justify)
        set_force_flags |= ASS_OVERRIDE_BIT_JUSTIFY;
#endif
    ass_set_selective_style_override_enabled(priv, set_force_flags);
    ASS_Style style = {0};
    mp_ass_set_style(&style, MP_ASS_FONT_PLAYRESY, opts->sub_style);
    ass_set_selective_style_override(priv, &style);
    free(style.FontName);
    if (main && converted && track->default_style < track->n_styles) {
        mp_ass_set_style(track->styles + track->default_style,
                         track->PlayResY, opts->sub_style);
    }
    ass_set_font_scale(priv, set_font_scale);
    ass_set_hinting(priv, set_hinting);
    ass_set_line_spacing(priv, set_line_spacing * k);
#if LIBASS_VERSION >= 0x01600010
    if (main && converted) {
        ass_track_set_feature(track, ASS_FEATURE_WRAP_UNICODE, 1);
        if (!opts->sub_vsfilter_bidi_compat) {
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].Encoding = -1;
            }
            ass_track_set_feature(track, ASS_FEATURE_BIDI_BRACKETS, 1);
            ass_track_set_feature(track, ASS_FEATURE_WHOLE_TEXT_LAYOUT, 1);
        }
    }
#endif
    if (main && converted) {
        bool override_playres = true;
        char **ass_style_override_list = opts->ass_style_override_list;
        for (int i = 0; ass_style_override_list && ass_style_override_list[i]; i++) {
            if (bstr_find0(bstr0(ass_style_override_list[i]), "PlayResX") >= 0)
                override_playres = false;
        }

        // srt to ass conversion from ffmpeg has fixed PlayResX of 384 with an
        // aspect of 4:3. Starting with libass f08f8ea5 (pre 0.17) PlayResX
        // affects shadow and border widths, among others, so to render borders
        // and shadows correctly, we adjust PlayResX according to the DAR.
        // But PlayResX also affects margins, so we adjust those too.
        // This should ensure basic srt-to-ass ffmpeg conversion has correct
        // borders, but there could be other issues with some srt extensions
        // and/or different source formats which would be exposed over time.
        // Make these adjustments only if the user didn't set PlayResX.
        if (override_playres) {
            int vidw = dim->w - (dim->ml + dim->mr);
            int vidh = dim->h - (dim->mt + dim->mb);
            track->PlayResX = track->PlayResY * (double)vidw / MPMAX(vidh, 1);
            // ffmpeg and mpv use a default PlayResX of 384 when it is not known,
            // this comes from VSFilter.
            double fix_margins = track->PlayResX / (double)MP_ASS_FONT_PLAYRESX;
            for (int n = 0; n < track->n_styles; n++) {
                track->styles[n].MarginL = lrint(track->styles[n].MarginL * fix_margins);
                track->styles[n].MarginR = lrint(track->styles[n].MarginR * fix_margins);
                track->styles[n].MarginV = lrint(track->styles[n].MarginV * set_font_scale);
            }
        }
    }
}

static bool has_overrides(char *s)
{
    if (!s)
        return false;
    return strstr(s, "\\pos") || strstr(s, "\\move") || strstr(s, "\\clip") ||
           strstr(s, "\\iclip") || strstr(s, "\\org") || strstr(s, "\\p");
}

#define END(ev) ((ev)->Start + (ev)->Duration)

static long long find_timestamp(struct sd *sd, double pts)
{
    struct sd_ass_priv *priv = sd->priv;
    if (pts == MP_NOPTS_VALUE)
        return 0;

    long long ts = floor(pts * 1000 + 1e-6);

    if (!sd->opts->sub_fix_timing ||
        sd->shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_NONE)
        return ts;

    // Try to fix small gaps and overlaps.
    ASS_Track *track = priv->ass_track;
    int threshold = sd->opts->sub_fix_timing_threshold;
    int keep = sd->opts->sub_fix_timing_keep;

    // Find the "current" event.
    ASS_Event *ev[2] = {0};
    int n_ev = 0;
    for (int n = 0; n < track->n_events; n++) {
        ASS_Event *event = &track->events[n];
        if (ts >= event->Start - threshold && ts <= END(event) + threshold) {
            if (n_ev >= MP_ARRAY_SIZE(ev))
                return ts; // multiple overlaps - give up (probably complex subs)
            ev[n_ev++] = event;
        }
    }

    if (n_ev != 2)
        return ts;

    // Simple/minor heuristic against destroying typesetting.
    if (ev[0]->Style != ev[1]->Style || has_overrides(ev[0]->Text) ||
        has_overrides(ev[1]->Text))
        return ts;

    // Sort by start timestamps.
    if (ev[0]->Start > ev[1]->Start)
        MPSWAP(ASS_Event*, ev[0], ev[1]);

    // We want to fix partial overlaps only.
    if (END(ev[0]) >= END(ev[1]))
        return ts;

    if (ev[0]->Duration < keep || ev[1]->Duration < keep)
        return ts;

    // Gap between the events -> move ts to show the end of the first event.
    if (ts >= END(ev[0]) && ts < ev[1]->Start && END(ev[0]) < ev[1]->Start &&
        END(ev[0]) + threshold >= ev[1]->Start)
        return END(ev[0]) - 1;

    // Overlap -> move ts to the (exclusive) end of the first event.
    // Relies on the fact that the ASS_Renderer has no overlap registered, even
    // if there is one. This happens to work because we never render the
    // overlapped state, and libass never resolves a collision.
    if (ts >= ev[1]->Start && ts <= END(ev[0]) && END(ev[0]) > ev[1]->Start &&
        END(ev[0]) <= ev[1]->Start + threshold)
        return END(ev[0]);

    return ts;
}

#undef END

static void entry_free(struct render_entry *e)
{
    talloc_free(e->bm);
    *e = (struct render_entry){0};
}

static void queue_drop(struct sd_ass_priv *ctx, int n)
{
    entry_free(&ctx->queue[n]);
    ctx->queue[n] = ctx->queue[--ctx->num_queue];
    ctx->queue[ctx->num_queue] = (struct render_entry){0};
}

static void queue_clear(struct sd_ass_priv *ctx)
{
    while (ctx->num_queue)
        queue_drop(ctx, ctx->num_queue - 1);
    talloc_free(ctx->hold);
    ctx->hold = NULL;
    ctx->hold_valid = false;
}

static double late_window(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    double late = sd->opts->ass_late_frames;
    if (late < 0)
        late = ctx->sync_ema > LATE_AUTO_SYNC_SEC ? LATE_AUTO_SEC : 0;
    return late;
}

static void worker_configure(struct sd *sd, struct sub_worker *w,
                             const struct async_cfg *cfg, ASS_Track *track)
{
    bool split = cfg->split && w->renderer_b;
#ifdef ASS_NV_SPLIT
    if (split != w->split_on) {
        ass_nv_set_split(w->renderer, split ? 1 : 0, 0);
        w->split_on = split;
        w->cfg_valid = false;
    }
#endif
    if (!w->cfg_valid || w->cfg.gen != cfg->gen ||
        !osd_res_equals(w->cfg.dim, cfg->dim) ||
        w->cfg.render_scale != cfg->render_scale)
    {
        struct mp_osd_res dim = scale_dim(cfg->dim, cfg->render_scale);
        configure_ass(sd, &dim, cfg->converted, track, w->renderer, 1);
#ifdef ASS_NV_SPLIT
        if (split)
            configure_ass(sd, &dim, cfg->converted, track, w->renderer_b,
                          1.0 / NV_SPLIT_K);
#endif
    }
    ass_set_pixel_aspect(w->renderer, cfg->scale);
    ass_set_storage_size(w->renderer, cfg->storage_w, cfg->storage_h);
    if (split) {
        ass_set_pixel_aspect(w->renderer_b, cfg->scale);
        ass_set_storage_size(w->renderer_b, cfg->storage_w, cfg->storage_h);
    }
    w->cfg = *cfg;
    w->cfg_valid = true;
}

static MP_THREAD_VOID worker_main(void *arg)
{
    struct sub_worker *w = arg;
    struct sd *sd = w->sd;
    struct sd_ass_priv *ctx = sd->priv;
    mp_thread_set_name("sub/ass");

    w->renderer = ass_renderer_init(ctx->ass_library);
    set_frame_threads(w->renderer, sd, false);
    mp_ass_configure_fonts(w->renderer, sd->opts->sub_style, sd->global, sd->log);
    int bitmaps = sd->opts->sub_bitmap_max_size;
    ass_set_cache_limits(w->renderer, sd->opts->sub_glyph_limit,
                         bitmaps > 0 ? MPMAX(bitmaps / 4, 16) : 32);
#if HAVE_ASS_RENDER_AHEAD
    ass_set_stateless(w->renderer, 1);
#endif
#ifdef ASS_NV_SPLIT
    // The Optimized split here too: a soft-pass renderer of its own (set up
    // as the main one in enable_output). The main thread made ass_renderer_b
    // before the workers started and keeps it until they stop.
    if (ctx->ass_renderer_b && !ctx->nv_split_off) {
        w->renderer_b = ass_renderer_init(ctx->ass_library);
        if (w->renderer_b) {
            mp_ass_configure_fonts(w->renderer_b, sd->opts->sub_style, sd->global, sd->log);
            ass_set_cache_limits(w->renderer_b, sd->opts->sub_glyph_limit,
                                 bitmaps > 0 ? MPMAX(bitmaps / 4, 16) : 24);
#if HAVE_ASS_RENDER_AHEAD
            ass_set_stateless(w->renderer_b, 1);
#endif
            ass_nv_set_split(w->renderer, 1, 0);
            ass_nv_set_split(w->renderer_b, 2, 1);
            w->split_on = true;
#ifdef ASS_NV_API_OUTLINE_LOD
            ass_nv_set_outline_lod(w->renderer, 8);
            ass_nv_set_outline_lod(w->renderer_b, 8);
#endif
        }
    }
#endif
#ifdef HAVE_NV_ENGINE
    if (ctx->nv_cache)
        w->nv = nv_engine_create(ctx->ass_library, ctx->nv_cache);
#endif
    w->packer = mp_sub_packer_alloc(NULL);

    mp_mutex_lock(&ctx->mu);
    while (!ctx->stop) {
        int64_t now = mp_time_ns();
        if (!ctx->cfg_valid || ctx->paused || ctx->draining || now < ctx->resume_at ||
            now - ctx->req_time > 1500000000LL || ctx->num_queue >= MAX_QUEUE - 2)
        {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 20000000LL);
            continue;
        }

        double r = ctx->async_ema > 0 ? ctx->async_ema : ctx->sync_ema;
        double base = ctx->req_pts + MPMIN((now - ctx->req_time) / 1e9, 0.5);
        double lo = base + r;
        double hi = lo + MAX_WORKERS * ctx->step + 0.1;
        if (ctx->sched < lo - ctx->step || ctx->sched > hi + 1.0)
            ctx->sched = lo;
        if (ctx->sched > hi) {
            mp_cond_timedwait(&ctx->cv, &ctx->mu, 10000000LL);
            continue;
        }
        double pts = ctx->req_pts + round((ctx->sched - ctx->req_pts) / ctx->step) * ctx->step;
        ctx->sched = pts + ctx->step;

        struct async_cfg cfg = ctx->cfg;
        ASS_Track *track = ctx->ass_track;
        unsigned epoch = ctx->epoch;
        bool converted = cfg.converted;
        ctx->busy++;
        mp_mutex_unlock(&ctx->mu);

        int64_t t0 = mp_time_ns();
        worker_configure(sd, w, &cfg, track);
        int changed;
        long long ts = find_timestamp(sd, pts + 5e-5);
        ASS_Renderer *rb = w->split_on ? w->renderer_b : NULL;
        struct sub_bitmaps *bm = NULL;
        bool dep = true, done = false;
#ifdef HAVE_NV_ENGINE
        if (w->nv && cfg.nv_on) {
            struct mp_osd_res sdim = scale_dim(cfg.dim, cfg.render_scale);
            struct nv_layout lay = nv_layout_for(ctx->nv_phases, &sdim, !!rb, cfg.scale,
                                                 cfg.storage_w, cfg.storage_h,
                                                 cfg.nv_gen, cfg.nv_events);
            if (nv_engine_render(w->nv, track, ts, w->renderer, rb, &lay, &w->nv_frame)) {
#if HAVE_ASS_RENDER_AHEAD
                dep = ass_frame_history_dependent(w->renderer) ||
                      (rb && ass_frame_history_dependent(rb));
#endif
                if (!dep) {
                    struct sub_bitmaps res = {0};
                    mp_sub_packer_pack_nv(w->packer, w->nv_frame.parts,
                                          w->nv_frame.num_parts, true, !converted, &res);
                    bm = sub_bitmaps_copy(&w->cache, &res);
                    upscale_parts(bm, cfg.render_scale);
                }
                nv_frame_release(&w->nv_frame);
                done = true;
            }
        }
#endif
        if (!done) {
            ASS_Image *imgs = ass_render_frame(w->renderer, track, ts, &changed);
            ASS_Image *imgs_b = rb ? ass_render_frame(rb, track, ts, &changed) : NULL;
#if HAVE_ASS_RENDER_AHEAD
            dep = ass_frame_history_dependent(w->renderer) ||
                  (rb && ass_frame_history_dependent(rb));
#endif
            if (!dep) {
                struct sub_bitmaps res = {0};
#ifdef ASS_NV_SPLIT
                if (rb)
                    mp_sub_packer_pack_ass_split(w->packer, imgs, imgs_b, NV_SPLIT_K,
                                                 true, !converted, &res);
                else
#endif
                mp_sub_packer_pack_ass(w->packer, &imgs, 1, 2, !converted, cfg.format, &res);
                bm = sub_bitmaps_copy(&w->cache, &res);
                upscale_parts(bm, cfg.render_scale);
            }
        }
        double took = (mp_time_ns() - t0) / 1e9;

        mp_mutex_lock(&ctx->mu);
        ctx->busy--;
        if (ctx->epoch == epoch && !ctx->paused) {
            ctx->async_ema = ctx->async_ema > 0 ? ctx->async_ema * 0.9 + took * 0.1 : took;
            if (ctx->num_queue == MAX_QUEUE)
                queue_drop(ctx, 0);
            ctx->queue[ctx->num_queue++] = (struct render_entry){
                .pts = pts, .ts = ts, .serial = ++ctx->serial, .dep = dep, .bm = bm,
            };
        } else {
            talloc_free(bm);
        }
        mp_cond_broadcast(&ctx->cv);
    }
    mp_mutex_unlock(&ctx->mu);

    talloc_free(w->cache);
    talloc_free(w->packer);
#ifdef HAVE_NV_ENGINE
    nv_frame_free(&w->nv_frame);
    nv_engine_destroy(w->nv);
#endif
    if (w->renderer_b)
        ass_renderer_done(w->renderer_b);
    ass_renderer_done(w->renderer);
    MP_THREAD_RETURN();
}

static void workers_stop(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->stop = true;
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
    for (int n = 0; n < ctx->num_workers; n++)
        mp_thread_join(ctx->workers[n].thread);
    talloc_free(ctx->workers);
    ctx->workers = NULL;
    ctx->num_workers = 0;
    ctx->stop = false;
    ctx->paused = 0;
    apply_pending(sd);
    queue_clear(ctx);
    ctx->async_ema = 0;
    ctx->cfg_valid = false;
}

static void workers_start(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
#if !HAVE_ASS_RENDER_AHEAD
    return;
#endif
    int want = sd->opts->ass_render_threads;
    if (want < 0) {
        int cpus = 1;
#if HAVE_POSIX && defined(_SC_NPROCESSORS_ONLN)
        cpus = sysconf(_SC_NPROCESSORS_ONLN);
#endif
        want = MPMIN(3, cpus - 1);
#ifdef HAVE_NV_ENGINE
        // Nuvio's engine: one render-ahead thread. Each thread has its own
        // libass renderers and caches; with three, every frame met a cold
        // cache (libass 22 ms per frame on the S95C, the 4 cores at 90-97%,
        // 85 video frames dropped in a busy scene), where one thread renders
        // the frames in order on warm caches, as Nuvio's own renderer does.
        // MPV_NV_WORKERS=1..3 overrides it (tests).
        if (ctx->nv_engine_on) {
            const char *nw = getenv("MPV_NV_WORKERS");
            want = nw && atoi(nw) > 0 ? atoi(nw) : 1;
        }
#endif
    }
    want = MPMIN(want, MAX_WORKERS);
    if (want <= 0)
        return;
    ctx->workers = talloc_zero_array(ctx, struct sub_worker, want);
    for (int n = 0; n < want; n++) {
        ctx->workers[n].sd = sd;
        if (mp_thread_create(&ctx->workers[n].thread, worker_main, &ctx->workers[n]))
            break;
        ctx->num_workers++;
    }
}

static void async_pause(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->paused++;
    ctx->epoch++;
    queue_clear(ctx);
    while (ctx->busy)
        mp_cond_wait(&ctx->cv, &ctx->mu);
    apply_pending(sd);
    mp_mutex_unlock(&ctx->mu);
}

static void async_resume(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_workers)
        return;
    mp_mutex_lock(&ctx->mu);
    ctx->paused--;
    ctx->resume_at = mp_time_ns() + 30000000LL;
    ctx->cfg.gen++;
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
}

static void merge_pending(struct sd *sd, bool wait)
{
    struct sd_ass_priv *ctx = sd->priv;
    mp_mutex_lock(&ctx->mu);
    ctx->draining = true;
    while (wait && ctx->busy)
        mp_cond_wait(&ctx->cv, &ctx->mu);
    if (!ctx->busy) {
        long long from = ctx->pending_start - sd->opts->sub_fix_timing_threshold;
        for (int n = ctx->num_queue - 1; n >= 0; n--) {
            if (ctx->queue[n].ts >= from)
                queue_drop(ctx, n);
        }
        apply_pending(sd);
        mp_cond_broadcast(&ctx->cv);
    }
    mp_mutex_unlock(&ctx->mu);
}

static void sync_events(struct sd *sd, long long until)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (ctx->num_pending && ctx->pending_start <= until)
        merge_pending(sd, true);
}

static void drain_events(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (!ctx->num_pending)
        return;
    long long ahead = ctx->pending_start - llrint(pts * 1000);
    if (ahead <= PENDING_URGENT_MS)
        merge_pending(sd, true);
    else if (ahead <= PENDING_DUE_MS || ctx->draining)
        merge_pending(sd, false);
}

static void prune_queue(struct sd_ass_priv *ctx, double pts, double late)
{
    double behind = pts - ctx->step / 2;
    double fallback = pts - late;
    for (int n = 0; n < ctx->num_queue; n++) {
        double at = ctx->queue[n].pts;
        if (at < behind && at > fallback)
            fallback = at;
    }
    for (int n = ctx->num_queue - 1; n >= 0; n--) {
        double at = ctx->queue[n].pts;
        if ((at < behind && at < fallback) || at - pts > 4.0)
            queue_drop(ctx, n);
    }
}

static struct sub_bitmaps *async_lookup(struct sd *sd, const struct async_cfg *cfg,
                                        double pts, long long req_ts, bool *hit)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct sub_bitmaps *res = NULL;
    *hit = false;

    mp_mutex_lock(&ctx->mu);
    int64_t now = mp_time_ns();
    if (ctx->cfg_valid && ctx->req_time && pts > ctx->req_pts && pts - ctx->req_pts < 0.1) {
        double d = pts - ctx->req_pts;
        if (d > 0.005 && d < ctx->step * 1.3)
            ctx->step += (d - ctx->step) / 16;
    }
    if (!ctx->cfg_valid || ctx->cfg.format != cfg->format ||
        !osd_res_equals(ctx->cfg.dim, cfg->dim) || ctx->cfg.scale != cfg->scale ||
        ctx->cfg.converted != cfg->converted ||
        ctx->cfg.render_scale != cfg->render_scale ||
        ctx->cfg.storage_w != cfg->storage_w || ctx->cfg.storage_h != cfg->storage_h ||
        ctx->cfg.split != cfg->split || ctx->cfg.nv_on != cfg->nv_on ||
        ctx->cfg.nv_gen != cfg->nv_gen || ctx->cfg.nv_events != cfg->nv_events)
    {
        unsigned gen = ctx->cfg.gen + 1;
        ctx->cfg = *cfg;
        ctx->cfg.gen = gen;
        ctx->cfg_valid = true;
        ctx->epoch++;
        queue_clear(ctx);
    }
    ctx->req_pts = pts;
    ctx->req_time = now;

    double tol = 1.5 * ctx->step;
    double late = MPMAX(late_window(sd), 3 * ctx->step);
    int best = -1;
    double best_score = 0;
    prune_queue(ctx, pts, late);
    for (int n = 0; n < ctx->num_queue; n++) {
        double score = ctx->queue[n].ts == req_ts ? -1 : fabs(ctx->queue[n].pts - pts);
        if (score <= tol && (best < 0 || score < best_score)) {
            best = n;
            best_score = score;
        }
    }
    if (best < 0) {
        double newest = 0;
        for (int n = 0; n < ctx->num_queue; n++) {
            double lag = pts - ctx->queue[n].pts;
            if (lag > 0 && lag <= late &&
            (best < 0 || lag < newest))
        {
                best = n;
                newest = lag;
            }
        }
    }
    if (best >= 0 && !ctx->queue[best].dep) {
        struct render_entry *e = &ctx->queue[best];
        res = sub_bitmaps_copy(&ctx->copy_cache, e->bm);
        bool same = ctx->last_kind == 1 && ctx->last_val == e->serial;
        if (res)
            res->change_id = !same;
        ctx->last_kind = 1;
        ctx->last_val = e->serial;
        *hit = true;
    } else if (best < 0 && ctx->hold_valid && ctx->busy) {
        double age = pts - ctx->hold_pts;
        if (age >= 0 && age <= late_window(sd)) {
            res = sub_bitmaps_copy(&ctx->copy_cache, ctx->hold);
            if (res)
                res->change_id = ctx->last_kind != 2 && ctx->last_kind != 3;
            ctx->last_kind = 3;
            *hit = true;
        }
    }
    mp_cond_broadcast(&ctx->cv);
    mp_mutex_unlock(&ctx->mu);
    return res;
}

static struct sub_bitmaps *get_bitmaps(struct sd *sd, struct mp_osd_res dim,
                                       int format, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    struct mp_subtitle_opts *opts = sd->opts;
    struct mp_subtitle_shared_opts *shared_opts = sd->shared_opts;
    bool no_ass = !opts->ass_enabled ||
        shared_opts->ass_style_override[sd->order] == ASS_STYLE_OVERRIDE_STRIP;
    bool converted = (ctx->is_converted && !lavc_conv_is_styled(ctx->converter)) || no_ass;
    ASS_Track *track = no_ass ? ctx->shadow_track : ctx->ass_track;
    ASS_Renderer *renderer = ctx->ass_renderer;
    struct sub_bitmaps *res = &(struct sub_bitmaps){0};
    double rs = 1.0;
    bool synced = false;

    // Always update the osd_res
    struct mp_osd_res old_osd = ctx->osd;
    ctx->osd = dim;

    if (pts == MP_NOPTS_VALUE || !renderer)
        goto done;

    // Currently no supported text sub formats support a distinction between forced
    // and unforced lines, so we just assume everything's unforced and discard everything.
    // If we ever see a format that makes this distinction, we can add support here.
    if (opts->sub_forced_events_only)
        goto done;

    drain_events(sd, pts);

    double scale = dim.display_par;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 1))
    {
        // Let's factor in video PAR for vsfilter compatibility:
        double par = opts->ass_video_aspect > 0 ?
                opts->ass_video_aspect :
                ctx->video_params.p_w / (double)ctx->video_params.p_h;
        if (isnormal(par))
            scale *= par;
    }
    bool nv_split = false;
#ifdef ASS_NV_SPLIT
    ASS_Renderer *renderer_b = ctx->nv_split_off ? NULL : ctx->ass_renderer_b;
    if (renderer_b && format == SUBBITMAP_BGRA) {
        // The split needs scaled parts, which only the libass format has.
        ass_nv_set_split(renderer, 0, 0);
        ctx->nv_split_off = true;
        renderer_b = NULL;
        MP_INFO(sd, "libass split render off: BGRA subtitle output\n");
    }
    nv_split = renderer_b && !no_ass;
#endif
    bool nv_on = false;
#ifdef HAVE_NV_ENGINE
    nv_on = ctx->nv_engine_on && !converted && !no_ass && format != SUBBITMAP_BGRA;
#endif
    if (sd->opts->ass_adaptive_scale && !no_ass)
        adapt_render_scale(sd);
    else
        ctx->render_scale = sd->opts->ass_render_scale;
    rs = ctx->render_scale;
    if (!ctx->ass_configured || !osd_res_equals(old_osd, ctx->osd) ||
        ctx->applied_scale != rs)
    {
        struct mp_osd_res sdim = scale_dim(dim, rs);
        async_pause(sd);
        configure_ass(sd, &sdim, converted, track, renderer, 1);
#ifdef ASS_NV_SPLIT
        if (renderer_b)
            configure_ass(sd, &sdim, converted, track, renderer_b,
                          1.0 / NV_SPLIT_K);
#endif
        async_resume(sd);
        ctx->ass_configured = true;
        ctx->applied_scale = rs;
        ctx->nv_gen++;
    }
    ass_set_pixel_aspect(renderer, scale);
    int storage_w = 0, storage_h = 0;
    if (!converted && (!shared_opts->ass_style_override[sd->order] ||
                       opts->ass_use_video_data >= 2))
    {
        storage_w = ctx->video_params.w;
        storage_h = ctx->video_params.h;
    }
    ass_set_storage_size(renderer, storage_w, storage_h);
#ifdef ASS_NV_SPLIT
    if (renderer_b) {
        ass_set_pixel_aspect(renderer_b, scale);
        ass_set_storage_size(renderer_b, storage_w, storage_h);
    }
#endif

    // The render-ahead workers run the Nuvio split and engine too.
    bool async_ok = !no_ass && opts->ass_prune_delay < 0 && opts->ass_render_threads != 0 &&
                    (ctx->num_workers || opts->ass_render_threads > 0 ||
                     !converted || ctx->sync_ema > ASYNC_ENABLE_SEC);
    if (async_ok && !ctx->num_workers)
        workers_start(sd);
    if (async_ok && ctx->num_workers) {
        struct async_cfg cfg = {
            .dim = dim, .format = format, .scale = scale,
            .storage_w = storage_w, .storage_h = storage_h, .converted = converted,
            .render_scale = rs, .split = nv_split, .nv_on = nv_on,
            .nv_gen = ctx->nv_gen, .nv_events = ctx->nv_events,
        };
        bool hit;
        struct sub_bitmaps *r = async_lookup(sd, &cfg, pts, find_timestamp(sd, pts), &hit);
        ctx->stat_hits += hit;
        ctx->stat_misses += !hit;
        if (hit) {
            if (r && !converted)
                mangle_colors(sd, r);
            return r;
        }
    }

    long long ts = find_timestamp(sd, pts);

    if (no_ass)
        fill_plaintext(sd, pts);

    int changed;
    int64_t t0 = mp_time_ns();
#ifdef HAVE_NV_ENGINE
    if (nv_on) {
        if (!ctx->nv_main)
            ctx->nv_main = nv_engine_create(ctx->ass_library, ctx->nv_cache);
        struct mp_osd_res sdim = scale_dim(dim, rs);
        struct nv_layout lay = nv_layout_for(ctx->nv_phases, &sdim, nv_split, scale,
                                             storage_w, storage_h, ctx->nv_gen,
                                             ctx->nv_events);
        if (ctx->nv_main && nv_engine_render(ctx->nv_main, track, ts, renderer,
                                             nv_split ? renderer_b : NULL, &lay,
                                             &ctx->nv_frame))
        {
            mp_sub_packer_pack_nv(ctx->packer, ctx->nv_frame.parts, ctx->nv_frame.num_parts,
                                  ctx->nv_frame.changed || !ctx->nv_last, !converted, res);
            nv_frame_release(&ctx->nv_frame);
            ctx->nv_last = true;
            goto rendered;
        }
    }
    // the packer's cached picture came from the other path
    changed = ctx->nv_last;
    ctx->nv_last = false;
    {
    int changed_plain;
    ASS_Image *imgs = ass_render_frame(renderer, track, ts, &changed_plain);
    changed |= changed_plain;
#else
    {
    ASS_Image *imgs = ass_render_frame(renderer, track, ts, &changed);
#endif
#ifdef ASS_NV_SPLIT
    if (renderer_b) {
        int changed_b;
        ASS_Image *imgs_b = ass_render_frame(renderer_b, track, ts, &changed_b);
        mp_sub_packer_pack_ass_split(ctx->packer, imgs, imgs_b, NV_SPLIT_K,
                                     changed || changed_b, !converted, res);
    } else
#endif
    mp_sub_packer_pack_ass(ctx->packer, &imgs, 1, changed, !converted, format, res);
    }
#ifdef HAVE_NV_ENGINE
rendered:;
#endif
    double took = (mp_time_ns() - t0) / 1e9;
    ctx->sync_ema = ctx->sync_ema > 0 ? ctx->sync_ema * 0.9 + took * 0.1 : took;
    if (ctx->last_kind != 2)
        res->change_id = 1;
    ctx->last_kind = 2;
    synced = true;

done:
    // mangle_colors() modifies the color field, so copy the thing _before_.
    res = sub_bitmaps_copy(&ctx->copy_cache, res);
    upscale_parts(res, rs);

    if (synced && ctx->num_workers) {
        talloc_free(ctx->hold);
        ctx->hold = sub_bitmaps_copy(NULL, res);
        talloc_steal(ctx, ctx->hold);
        ctx->hold_valid = true;
        ctx->hold_pts = pts;
    }

    if (!converted && res)
        mangle_colors(sd, res);

    int64_t now = mp_time_ns();
    if (now - ctx->stat_time > 2000000000LL) {
        if (ctx->stat_time)
            MP_VERBOSE(sd, "subtitle stats: %d hits, %d misses, sync %.1f ms, async %.1f ms, scale %.2f\n",
                       ctx->stat_hits, ctx->stat_misses, ctx->sync_ema * 1000,
                       ctx->async_ema * 1000, rs);
        ctx->stat_hits = ctx->stat_misses = 0;
        ctx->stat_time = now;
    }
#ifdef HAVE_NV_ENGINE
    if (ctx->nv_cache && now - ctx->nv_stat_time > 10000000000LL) {
        struct nv_stats st;
        nv_rigid_cache_take_stats(ctx->nv_cache, &st);
        if (ctx->nv_stat_time && st.frames)
            MP_VERBOSE(sd, "nv engine 10s: %ld frames | lines %.1f/frame, libass got %.1f | "
                       "signs from cache %ld, stored %ld, refused %ld | libass %.1f ms/frame, "
                       "engine %.1f ms/frame | sign cache %.1f MB (peak %.1f) in %d\n",
                       st.frames, (double)st.lines / st.frames,
                       (double)st.snapshot / st.frames, st.sign_hits, st.sign_stored,
                       st.sign_refused, st.libass_ms / st.frames, st.total_ms / st.frames,
                       st.cache_bytes / 1048576.0, st.cache_peak / 1048576.0,
                       st.cache_entries);
        ctx->nv_stat_time = now;
    }
#endif

    return res;
}

#define MAX_BUF_SIZE 1024 * 1024
#define MIN_EXPAND_SIZE 4096

static void append(bstr *b, char c)
{
    bstr_xappend(NULL, b, (bstr){&c, 1});
}

static void ass_to_plaintext(bstr *b, const char *in)
{
    const char *open_tag_pos = NULL;
    bool in_drawing = false;
    while (*in) {
        if (open_tag_pos) {
            if (in[0] == '}') {
                in += 1;
                open_tag_pos = NULL;
            } else if (in[0] == '\\' && in[1] == 'p' && in[2] != 'o') {
                in += 2;
                // Skip text between \pN and \p0 tags. A \p without a number
                // is the same as \p0, and leading 0s are also allowed.
                in_drawing = false;
                while (in[0] >= '0' && in[0] <= '9') {
                    if (in[0] != '0')
                        in_drawing = true;
                    in += 1;
                }
            } else {
                in += 1;
            }
        } else {
            if (in[0] == '\\' && (in[1] == 'N' || in[1] == 'n')) {
                in += 2;
                append(b, '\n');
            } else if (in[0] == '\\' && in[1] == 'h') {
                in += 2;
                append(b, ' ');
            } else if (in[0] == '{') {
                open_tag_pos = in;
                in += 1;
            } else {
                if (!in_drawing)
                    append(b, in[0]);
                in += 1;
            }
        }
    }
    // A '{' without a closing '}' is always visible.
    if (open_tag_pos) {
        bstr_xappend(NULL, b, bstr0(open_tag_pos));
    }
}

// Empty string counts as whitespace.
static bool is_whitespace_only(bstr b)
{
    for (int n = 0; n < b.len; n++) {
        if (b.start[n] != ' ' && b.start[n] != '\t')
            return false;
    }
    return true;
}

static bstr get_text_buf(struct sd *sd, double pts, enum sd_text_type type)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;

    if (pts == MP_NOPTS_VALUE)
        return (bstr){0};
    sync_events(sd, llrint(pts * 1000));
    long long ipts = find_timestamp(sd, pts);

    bstr *b = &ctx->last_text;

    if (!b->start)
        b->start = talloc_size(ctx, 4096);

    b->len = 0;

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            if (event->Text) {
                int start = b->len;
                if (type == SD_TEXT_TYPE_PLAIN) {
                    ass_to_plaintext(b, event->Text);
                } else if (type == SD_TEXT_TYPE_ASS_FULL) {
                    long long s = event->Start;
                    long long e = s + event->Duration;

                    ASS_Style *style = (event->Style < 0 || event->Style >= track->n_styles) ? NULL : &track->styles[event->Style];

                    int sh = (s / 60 / 60 / 1000);
                    int sm = (s / 60 / 1000) % 60;
                    int ss = (s / 1000) % 60;
                    int sc = (s / 10) % 100;
                    int eh = (e / 60 / 60 / 1000);
                    int em = (e / 60 / 1000) % 60;
                    int es = (e / 1000) % 60;
                    int ec = (e / 10) % 100;

                    bstr_xappend_asprintf(NULL, b, "Dialogue: %d,%d:%02d:%02d.%02d,%d:%02d:%02d.%02d,%s,%s,%04d,%04d,%04d,%s,%s",
                        event->Layer,
                        sh, sm, ss, sc,
                        eh, em, es, ec,
                        (style && style->Name) ? style->Name : "", event->Name,
                        event->MarginL, event->MarginR, event->MarginV,
                        event->Effect, event->Text);
                } else {
                    bstr_xappend(NULL, b, bstr0(event->Text));
                }
                if (is_whitespace_only(bstr_cut(*b, start))) {
                    b->len = start;
                } else {
                    append(b, '\n');
                }
            }
        }
    }

    bstr_eatend(b, (bstr)bstr0_lit("\n"));

    return *b;
}

static char *get_text(struct sd *sd, double pts, enum sd_text_type type)
{
    return bstrto0(NULL, get_text_buf(sd, pts, type));
}

static struct sd_times get_times(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sd_times res = { .start = MP_NOPTS_VALUE, .end = MP_NOPTS_VALUE };

    if (pts == MP_NOPTS_VALUE)
        return res;

    sync_events(sd, llrint(pts * 1000));
    long long ipts = find_timestamp(sd, pts);

    for (int i = 0; i < track->n_events; ++i) {
        ASS_Event *event = track->events + i;
        if (ipts >= event->Start && ipts < event->Start + event->Duration) {
            double start = event->Start / 1000.0;
            double end = event->Duration == UNKNOWN_DURATION ?
                MP_NOPTS_VALUE : (event->Start + event->Duration) / 1000.0;

            if (res.start == MP_NOPTS_VALUE || res.start > start)
                res.start = start;

            if (res.end == MP_NOPTS_VALUE || res.end < end)
                res.end = end;
        }
    }

    return res;
}

static void fill_plaintext(struct sd *sd, double pts)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->shadow_track;

    ass_flush_events(track);

    bstr text = get_text_buf(sd, pts, SD_TEXT_TYPE_PLAIN);
    if (!text.len)
        return;

    bstr dst = {0};

    while (text.len) {
        if (*text.start == '{') {
            bstr_xappend(NULL, &dst, bstr0("\\{"));
            text = bstr_cut(text, 1);
        } else if (*text.start == '\\') {
            bstr_xappend(NULL, &dst, bstr0("\\"));
            // Break ASS escapes with U+2060 WORD JOINER
            mp_append_utf8_bstr(NULL, &dst, 0x2060);
            text = bstr_cut(text, 1);
        }

        int i = bstrcspn(text, "{\\");
        bstr_xappend(NULL, &dst, (bstr){text.start, i});
        text = bstr_cut(text, i);
    }

    if (!dst.start)
        return;

    int n = ass_alloc_event(track);
    ASS_Event *event = track->events + n;
    event->Start = 0;
    event->Duration = INT_MAX;
    event->Style = track->default_style;
    event->Text = strdup(dst.start);

    talloc_free(dst.start);
}

static void reset_inner(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    if (sd->opts->sub_clear_on_seek || ctx->clear_once) {
        ass_flush_events(ctx->ass_track);
        ctx->nv_events++;
        ctx->num_seen_packets = 0;
        if (ctx->seen_table_size)
            memset(ctx->seen_table, 0, ctx->seen_table_size * sizeof(int));
        sd->preload_ok = false;
        ctx->clear_once = false;
    }
    if (ctx->converter)
        lavc_conv_reset(ctx->converter);
}

static void reset(struct sd *sd)
{
    async_pause(sd);
    reset_inner(sd);
    async_resume(sd);
}

static void uninit(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;

    filters_destroy(sd);
    if (ctx->converter)
        lavc_conv_uninit(ctx->converter);
    assobjects_destroy(sd);
    queue_clear(ctx);
    mp_cond_destroy(&ctx->cv);
    mp_mutex_destroy(&ctx->mu);
    talloc_free(ctx->copy_cache);
}

static struct sub_lines *get_lines(struct sd *sd)
{
    struct sd_ass_priv *ctx = sd->priv;
    ASS_Track *track = ctx->ass_track;
    struct sub_lines *res = talloc_zero(NULL, struct sub_lines);

    sync_events(sd, LLONG_MAX);
    for (int i = 0; i < track->n_events; i++) {
        ASS_Event *event = &track->events[i];
        if (!event->Text)
            continue;

        char *plain = NULL;
        bstr result = sd_ass_to_plaintext(&plain, event->Text);

        // ASS subtitle lines can have many empty lines after stripping tags,
        // but empty lines are useful in LRC.
        if (is_whitespace_only(result)) {
            talloc_free(plain);
            if (!strcmp(sd->codec->codec, "ass"))
                continue;
            plain = talloc_strdup(res, "");
        } else {
            talloc_steal(res, plain);
        }

        struct sub_line line = {
            .text  = plain,
            .start = event->Start / 1000.0,
            .end   = event->Duration == UNKNOWN_DURATION * 1000
                         ? MP_NOPTS_VALUE
                         : (event->Start + event->Duration) / 1000.0,
        };
        MP_TARRAY_APPEND(res, res->entries, res->num_entries, line);
    }

    return res;
}

static int control(struct sd *sd, enum sd_ctrl cmd, void *arg)
{
    struct sd_ass_priv *ctx = sd->priv;
    switch (cmd) {
    case SD_CTRL_SUB_STEP: {
        double *a = arg;
        long long ts = floor(a[0] * 1000.0 + 1e-6);
        sync_events(sd, LLONG_MAX);
        long long res = ass_step_sub(ctx->ass_track, ts, a[1]);
        if (!res)
            return false;
        // Try to account for overlapping durations
        a[0] += res / 1000.0 + SUB_SEEK_OFFSET;
        return true;
    }
    case SD_CTRL_SET_ANIMATED_CHECK:
        ctx->check_animated = *(bool *)arg;
        return CONTROL_OK;
    case SD_CTRL_RESET_SOFT:
        ctx->clear_once = true;
        reset(sd);
        return CONTROL_OK;
    case SD_CTRL_SET_VIDEO_PARAMS:
        ctx->video_params = *(struct mp_image_params *)arg;
        return CONTROL_OK;
    case SD_CTRL_UPDATE_OPTS: {
        uint64_t flags = *(uint64_t *)arg;
        async_pause(sd);
        if (flags & UPDATE_SUB_FILT) {
            filters_destroy(sd);
            filters_init(sd);
            ctx->clear_once = true; // allow reloading on seeks
            reset(sd);
        }
        if (flags & UPDATE_SUB_HARD) {
            // ass_track will be recreated, so clear duplicate cache
            ctx->clear_once = true;
            reset(sd);
            assobjects_destroy(sd);
            assobjects_init(sd);
        }
        ctx->ass_configured = false; // ass always needs to be reconfigured
        async_resume(sd);
        return CONTROL_OK;
    }
    default:
        return CONTROL_UNKNOWN;
    }
}

const struct sd_functions sd_ass = {
    .name = "ass",
    .accept_packets_in_advance = true,
    .init = init,
    .decode = decode,
    .get_bitmaps = get_bitmaps,
    .get_text = get_text,
    .get_times = get_times,
    .get_lines = get_lines,
    .control = control,
    .reset = reset,
    .select = enable_output,
    .uninit = uninit,
};

// Disgusting hack for (xy-)vsfilter color compatibility.
static void mangle_colors(struct sd *sd, struct sub_bitmaps *parts)
{
    struct mp_subtitle_opts *opts = sd->opts;
    struct sd_ass_priv *ctx = sd->priv;
    enum pl_color_system csp = 0;
    enum pl_color_levels levels = 0;
    if (opts->ass_vsfilter_color_compat == 0) // "no"
        return;
    bool force_601 = opts->ass_vsfilter_color_compat == 3;
    ASS_Track *track = ctx->ass_track;
    static const int ass_csp[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT601_PC]        = PL_COLOR_SYSTEM_BT_601,
        [YCBCR_BT709_TV]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_BT709_PC]        = PL_COLOR_SYSTEM_BT_709,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_SYSTEM_SMPTE_240M,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_SYSTEM_SMPTE_240M,
    };
    static const int ass_levels[] = {
        [YCBCR_BT601_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT601_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_BT709_TV]        = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_BT709_PC]        = PL_COLOR_LEVELS_FULL,
        [YCBCR_SMPTE240M_TV]    = PL_COLOR_LEVELS_LIMITED,
        [YCBCR_SMPTE240M_PC]    = PL_COLOR_LEVELS_FULL,
    };
    int trackcsp = track->YCbCrMatrix;
    if (force_601)
        trackcsp = YCBCR_BT601_TV;
    // NONE is a bit random, but the intention is: don't modify colors.
    if (trackcsp == YCBCR_NONE)
        return;
    if (trackcsp < MP_ARRAY_SIZE(ass_csp))
        csp = ass_csp[trackcsp];
    if (trackcsp <  MP_ARRAY_SIZE(ass_levels))
        levels = ass_levels[trackcsp];
    if (trackcsp == YCBCR_DEFAULT) {
        csp = PL_COLOR_SYSTEM_BT_601;
        levels = PL_COLOR_LEVELS_LIMITED;
    }
    // Unknown colorspace (either YCBCR_UNKNOWN, or a valid value unknown to us)
    if (!csp || !levels)
        return;

    struct mp_image_params params = ctx->video_params;

    if (force_601) {
        params.repr = (struct pl_color_repr){
            .sys = PL_COLOR_SYSTEM_BT_709,
            .levels = PL_COLOR_LEVELS_LIMITED,
        };
    }

    if ((csp == params.repr.sys && levels == params.repr.levels) ||
            params.repr.sys == PL_COLOR_SYSTEM_RGB) // Even VSFilter doesn't mangle on RGB video
        return;

    bool basic_conv = params.repr.sys == PL_COLOR_SYSTEM_BT_709 &&
                      params.repr.levels == PL_COLOR_LEVELS_LIMITED &&
                      csp == PL_COLOR_SYSTEM_BT_601 &&
                      levels == PL_COLOR_LEVELS_LIMITED;

    // With "basic", only do as much as needed for basic compatibility.
    if (opts->ass_vsfilter_color_compat == 1 && !basic_conv)
        return;

    if (params.repr.sys != ctx->last_params.repr.sys ||
        params.repr.levels != ctx->last_params.repr.levels)
    {
        int msgl = basic_conv ? MSGL_V : MSGL_WARN;
        ctx->last_params = params;
        MP_MSG(sd, msgl, "mangling colors like vsfilter: "
               "RGB -> %s %s -> %s %s -> RGB\n",
               m_opt_choice_str(pl_csp_names, csp),
               m_opt_choice_str(pl_csp_levels_names, levels),
               m_opt_choice_str(pl_csp_names, params.repr.sys),
               m_opt_choice_str(pl_csp_names, params.repr.levels));
    }

    // Conversion that VSFilter would use
    struct mp_csp_params vs_params = MP_CSP_PARAMS_DEFAULTS;
    vs_params.repr.sys = csp;
    vs_params.repr.levels = levels;
    struct pl_transform3x3 vs_yuv2rgb;
    mp_get_csp_matrix(&vs_params, &vs_yuv2rgb);
    pl_transform3x3_invert(&vs_yuv2rgb);

    // Proper conversion to RGB
    struct mp_csp_params rgb_params = MP_CSP_PARAMS_DEFAULTS;
    rgb_params.repr = params.repr;
    rgb_params.color = params.color;
    struct pl_transform3x3 vs2rgb;
    mp_get_csp_matrix(&rgb_params, &vs2rgb);

    for (int n = 0; n < parts->num_parts; n++) {
        struct sub_bitmap *sb = &parts->parts[n];
        uint32_t color = sb->libass.color;
        int r = (color >> 24u) & 0xff;
        int g = (color >> 16u) & 0xff;
        int b = (color >>  8u) & 0xff;
        int a = 0xff - (color & 0xff);
        int rgb[3] = {r, g, b}, yuv[3];
        mp_map_fixp_color(&vs_yuv2rgb, 8, rgb, 8, yuv);
        mp_map_fixp_color(&vs2rgb, 8, yuv, 8, rgb);
        sb->libass.color = MP_ASS_RGBA(rgb[0], rgb[1], rgb[2], a);
    }
}

int sd_ass_fmt_offset(const char *evt_fmt)
{
    // "Text" is always last (as it's arbitrary content in buf), e.g. format:
    // "Layer, Start, End, Style, Name, MarginL, MarginR, MarginV, Effect, Text"
    int n = 0;
    while (evt_fmt && (evt_fmt = strchr(evt_fmt, ',')))
         evt_fmt++, n++;
    return n-1;  // buffer is without the format's Start/End, with ReadOrder
}

bstr sd_ass_pkt_text(struct sd_filter *ft, struct demux_packet *pkt, int offset)
{
    // e.g. pkt->buffer ("4" is ReadOrder): "4,0,Default,,0,0,0,,fifth line"
    bstr txt = {(char *)pkt->buffer, pkt->len}, t0 = txt;
    while (offset-- > 0) {
        int n = bstrchr(txt, ',');
        if (n < 0) {  // shouldn't happen
            MP_WARN(ft, "Malformed event '%.*s'\n", BSTR_P(t0));
            return (bstr){NULL, 0};
        }
        txt = bstr_cut(txt, n+1);
    }
    return txt;
}

bstr sd_ass_to_plaintext(char **out, const char *in)
{
    bstr b = {*out};
    ass_to_plaintext(&b, in);
    *out = b.start;
    return b;
}
