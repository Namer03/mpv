#include <dlfcn.h>
#include <math.h>
#include <assert.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/threads.h"
#include "osdep/timer.h"
#include "video/mp_image.h"
#include "tizen_esplus.h"

// The webOS sysroot's headers predate AT_HWCAP2 (Linux: 26).
#ifndef AT_HWCAP2
#define AT_HWCAP2 26
#endif


enum {
    MODE_DST_ROI = 5,
    DISPLAY_NONE = 0,
    DISPLAY_OVERLAY = 1,
    SUBMIT_FULL = 3,
    SUBMIT_SUCCESS = 4,
    BUFFER_UNDERRUN = 0,
    // esplusplayer_audio_mime_type (checked in the S95C's libesplusplayer:
    // AudioStream::SetMimeType_ gives 8 signed 16-bit LE, 16 signed 32-bit LE).
    PCM_S16LE = 8,
    PCM_S32LE = 16,
};

// Multichannel PCM ladder: each step is tried until the TV prepares with it.
static const struct { int ch, bits; } audio_ladder[] = {
    {8, 32}, {6, 32}, {6, 16}, {2, 16},
};
static atomic_int audio_level;   // for the life of the process

typedef struct {
    uint32_t type;
    const char *buffer;
    uint32_t buffer_size;
    uint64_t pts;
    uint64_t duration;
    void *matroska_color;
    uint32_t hdr10p_size;
    void *hdr10p;
} es_packet;

// esplusplayer_matroska_color (S95C libesplusplayer: convert_espacket_ copies
// 144 bytes; GetStringFromMatroskaColor prints the fields in this order, the
// last one isHDR10p). Matroska Colour element codes and doubles.
typedef struct {
    uint32_t matrix_coefficients, bits_per_channel;
    uint32_t chroma_subsampling_horz, chroma_subsampling_vert;
    uint32_t cb_subsampling_horz, cb_subsampling_vert;
    uint32_t chroma_siting_horz, chroma_siting_vert;
    uint32_t range, transfer_characteristics, primaries;
    uint32_t max_cll, max_fall;
    double rx, ry, gx, gy, bx, by, wx, wy;
    double luminance_max, luminance_min;
    uint32_t is_hdr10p;
} es_matroska_color;
static_assert(offsetof(es_matroska_color, rx) == 56, "matroska colour layout");
static_assert(offsetof(es_matroska_color, is_hdr10p) == 136, "matroska colour layout");
static_assert(sizeof(es_matroska_color) == 144, "matroska colour size");
#if UINTPTR_MAX == 0xffffffff
static_assert(sizeof(es_packet) == 48, "es_packet size (32-bit ARM)");
#endif

typedef struct {
    const char *codec_data;
    uint32_t codec_data_length;
    uint32_t mime_type;
    uint32_t width;
    uint32_t height;
    uint32_t max_width;
    uint32_t max_height;
    uint32_t framerate_num;
    uint32_t framerate_den;
} es_video_info;

typedef struct {
    const char *codec_data;
    uint32_t codec_data_length;
    uint32_t mime_type;
    uint32_t bitrate;
    uint32_t channels;
    uint32_t sample_rate;
} es_audio_info;

static struct {
    void *(*create)(void);
    int (*destroy)(void *);
    int (*open)(void *);
    int (*close)(void *);
    int (*prepare_async)(void *);
    int (*start)(void *);
    int (*stop)(void *);
    int (*pause)(void *);
    int (*resume)(void *);
    int (*seek)(void *, uint64_t);
    int (*get_playing_time)(void *, uint64_t *);
    int (*set_ecore_display)(void *, int, void *, int, int, int, int);
    int (*set_display)(void *, int, void *);
    int (*set_display_mode)(void *, int);
    int (*set_display_roi)(void *, int, int, int, int);
    int (*set_display_visible)(void *, bool);
    int (*set_video_stream_info)(void *, es_video_info *);
    int (*set_audio_stream_info)(void *, es_audio_info *);
    int (*submit_packet)(void *, es_packet *);
    int (*submit_eos_packet)(void *, int);
    int (*activate)(void *, int);
    int (*deactivate)(void *, int);
    int (*set_error_cb)(void *, void (*)(int, void *), void *);
    int (*set_buffer_status_cb)(void *, void (*)(int, int, void *), void *);
    int (*set_eos_cb)(void *, void (*)(void *), void *);
    int (*set_resource_conflicted_cb)(void *, void (*)(void *), void *);
    int (*set_ready_to_prepare_cb)(void *, void (*)(int, void *), void *);
    int (*set_prepare_async_done_cb)(void *, void (*)(bool, void *), void *);
    int (*set_ready_to_seek_cb)(void *, void (*)(int, uint64_t, void *), void *);
    int (*set_seek_done_cb)(void *, void (*)(void *), void *);
    // Optional (decoded-frame probe, render time offset): NULL when missing.
    int (*set_video_frame_buffer_type)(void *, int);
    int (*set_media_packet_video_decoded_cb)(void *, void (*)(const void *, void *), void *);
    int (*decoded_buffer_destroy)(void *, void *);
    int (*get_render_time_offset)(void *, int, int64_t *);
    int (*set_video_frame_buffer_scale_resolution)(void *, uint32_t, uint32_t);
} fn;

// libtbm, for the probe's surface checks (optional).
typedef struct {
    unsigned char *ptr;
    uint32_t size, offset, stride;
    uint32_t reserved1, reserved2, reserved3;
} tbm_plane;
typedef struct {
    uint32_t width, height, format, bpp, size, num_planes;
    tbm_plane planes[4];
    uint32_t reserved4, reserved5, reserved6;
} tbm_info;
#define TBM_OPTION_READ 1
#define TBM_FMT_NV12 ('N' | ('V' << 8) | ('1' << 16) | ((uint32_t)'2' << 24))

static struct {
    int (*is_valid)(void *);
    uint32_t (*width)(void *);
    uint32_t (*height)(void *);
    uint32_t (*format)(void *);
    int (*map)(void *, int, tbm_info *);
    int (*unmap)(void *);
} tbm;

enum {
    FRAME_BUFFER_COPY = 1,
    FRAME_BUFFER_REFERENCE = 2,
    FRAME_BUFFER_SCALE = 3,
};

#define ESPLUS_FQ 16

struct esplus {
    struct mp_log *log;
    int refs;
    void *h;
    void *window;
    int win_w, win_h;
    int roi[4];
    int applied_roi[4];
    bool configured[2];
    bool preparing, prepared, started, play, paused;
    bool seek_pending;
    // mpv seeked (the app's jump to the saved point) while the TV was still
    // preparing: the TV still starts at 0, so it seeks once it is prepared.
    bool seek_after_prepare;
    // set_audio_stream_info refused while the TV was set up (track change).
    bool audio_lost;
    // HDR10+ from Dolby Vision: the colour info (isHDR10p) went with a packet
    // since the last setup or flush.
    bool color_sent;
    // The audio format given to the TV (esplus_audio_open).
    int audio_ch, audio_bits, audio_rate;
    // submit_packet runs without `lock` (it may block). Anything that changes
    // the player under it (seek, deactivate, stop/close/destroy) first waits
    // until no submit is in flight: plyn's verified Tizen 9 sink does every
    // call from one thread. `closing` stops new submits during a teardown.
    int inflight;
    bool closing;
    // One seek at a time: esplusplayer_seek -> ready_to_seek -> feed ->
    // seek_done. A second seek waits (bounded) for the first one's seek_done.
    atomic_bool seeking;
    // The in-flight waits and the one-seek-at-a-time rule above run only with
    // MPV_ESPLUS_SERIAL=1 (read when the first user takes the session).
    // Default: KhooLy's original feed, proven on Tizen 6.
    bool serial;
    int submitted[2];
    atomic_bool ready[2];
    atomic_int prepare_result;
    atomic_bool failed;
    mp_mutex cb_lock;
    mp_mutex roi_lock;
    void (*wakeup[2])(void *ctx);
    void *wakeup_ctx[2];
    // Decoded-frame probe (MPV_ESPLUS_DECODED, test only): 0 off, 1 frames
    // handed back with the video plane bound as usual, 2 frames handed back
    // and no plane bound. One frame is kept for the GL import test that
    // hwdec_esplus runs on the render thread (esplus_probe_take/_done).
    int probe;
    mp_mutex probe_lock;
    atomic_int probe_n;
    int probe_win_n;
    int64_t probe_win_t;
    uint64_t probe_last_pts;
    void *probe_keep, *probe_keep_surf;
    bool probe_kept, probe_tested, offset_logged;
    // mpv draws the video (MPV_ESPLUS_VIDEO=gl, vd_esplus decides per file):
    // esplusplayer hands every decoded frame back (no plane is bound), the
    // frames wait here for vd_esplus, and mpv's renderer draws them through
    // hwdec_esplus_gl. `gen` changes when the player goes away, so a frame
    // from an older player is never returned to (or drawn from) a new one.
    int gl;
    int glbuf;
    int gl_w, gl_h;
    atomic_uint gen;
    mp_mutex fq_lock;
    struct esplus_qframe {
        void *pkt, *surf;
        uint64_t pts, dur;
        int w, h;
        unsigned gen;
        struct mp_image *img;
    } fq[ESPLUS_FQ];
    // The TV's own buffers are its decoder's working memory: it writes the
    // next picture into one while mpv still shows it (frames half old, half
    // new, judder; S95C, Love is War, 2026-12-08). With `glcopy` each frame is
    // copied to mpv's memory as it arrives and the buffer goes straight back.
    bool glcopy;
    int64_t st_copy_ns;
    int st_copy_n, st_copy_fail;
    bool copy_logged;
    int fq_n;
    int gl_held;
    atomic_bool eos_seen;
    int st_in, st_out, st_drop_seek, st_drop_full, st_ret, st_out_win, st_in_win;
    int64_t st_t;
    uint64_t st_last_pts;
    // Pictures out of order on screen with the TV's own buffers (S95C, Love
    // is War, 2026-12-08): either the TV hands frames back in decode order, or
    // it writes a new picture into a buffer mpv still shows. Counted apart.
    uint64_t st_prev_pts;
    int st_back, st_reuse, st_logged;
    // After a seek the TV went quiet in "mpv draws" (no seek_done, no frames,
    // error 0xfe6c1008 ~20 s later; S95C 2026-12-08): what was fed after it.
    int64_t seek_t;
    atomic_int seek_sub[2];
    bool seek_frame_logged;
    void *held_surf[ESPLUS_FQ];
    int held_n;
    // Frames not kept (decoded before a seek, no room) go back to the TV from
    // mpv's threads, never from inside the TV's frame callback: given back
    // there they were lost, and after 15-17 of them the TV's decoder had no
    // buffer left, so a seek never finished in "mpv draws" (no frames, no
    // seek_done, error 0xfe6c1008; S95C, Love is War, 2026-12-08).
    void *giveback[ESPLUS_FQ * 4];
    int giveback_n, st_giveback;
    // The streams as last given to the TV, to set a new player up the same way.
    es_video_info vi;
    es_audio_info ai;
    void *vi_codec;
};

static mp_static_mutex lock = MP_STATIC_MUTEX_INITIALIZER;
static struct esplus *session;
static bool expected[2];
// vd_esplus's choice for the next player: -1 none (the environment decides),
// 0 the video plane, 1 mpv draws the video.
static int want_gl = -1;
static int gl_size_w = 1920, gl_size_h = 1080;   // MPV_ESPLUS_GLBUF=scale target
static int loaded;

// Opt-in switches for the embedding app, read from the environment. Unset
// means KhooLy's original behaviour (proven on Tizen 6):
//   MPV_ESPLUS_SIZECHECK=1  refuse esplusplayer on a struct size mismatch
//                           (read once, at the first load in the process)
//   MPV_ESPLUS_SERIAL=1     wait for in-flight submits, one seek at a time
//   MPV_ESPLUS_BIND=main    set_ecore_display through MPV_ESPLUS_RUNNER
static bool env_on(const char *name)
{
    const char *v = getenv(name);
    return v && (!strcmp(v, "1") || !strcmp(v, "yes"));
}

static bool load(struct mp_log *log)
{
    if (loaded)
        return loaded > 0;
    loaded = -1;
    void *lib = dlopen("libesplusplayer.so", RTLD_NOW | RTLD_GLOBAL);
    if (!lib) {
        mp_err(log, "esplus: %s\n", dlerror());
        return false;
    }
#define SYM(name) \
    if (!(*(void **)&fn.name = dlsym(lib, "esplusplayer_" #name))) { \
        mp_err(log, "esplus: missing esplusplayer_" #name "\n"); \
        return false; \
    }
    SYM(create) SYM(destroy) SYM(open) SYM(close) SYM(prepare_async)
    SYM(start) SYM(stop) SYM(pause) SYM(resume) SYM(seek) SYM(get_playing_time)
    SYM(set_ecore_display) SYM(set_display_mode) SYM(set_display_roi)
    SYM(set_display_visible) SYM(set_video_stream_info) SYM(set_audio_stream_info)
    SYM(submit_packet) SYM(submit_eos_packet) SYM(activate) SYM(deactivate)
    SYM(set_error_cb) SYM(set_buffer_status_cb) SYM(set_eos_cb)
    SYM(set_resource_conflicted_cb) SYM(set_ready_to_prepare_cb)
    SYM(set_prepare_async_done_cb) SYM(set_ready_to_seek_cb) SYM(set_seek_done_cb)
#undef SYM
#define OPT(name) *(void **)&fn.name = dlsym(lib, "esplusplayer_" #name);
    OPT(set_video_frame_buffer_type) OPT(set_media_packet_video_decoded_cb)
    OPT(decoded_buffer_destroy) OPT(get_render_time_offset)
    OPT(set_video_frame_buffer_scale_resolution) OPT(set_display)
#undef OPT
    void *tl = dlopen("libtbm.so.1", RTLD_LAZY);
    if (!tl)
        tl = dlopen("libtbm.so", RTLD_LAZY);
    if (tl) {
        *(void **)&tbm.is_valid = dlsym(tl, "tbm_surface_internal_is_valid");
        *(void **)&tbm.width = dlsym(tl, "tbm_surface_get_width");
        *(void **)&tbm.height = dlsym(tl, "tbm_surface_get_height");
        *(void **)&tbm.format = dlsym(tl, "tbm_surface_get_format");
        *(void **)&tbm.map = dlsym(tl, "tbm_surface_map");
        *(void **)&tbm.unmap = dlsym(tl, "tbm_surface_unmap");
    }
    // Struct layouts differ between esplusplayer versions. Where the library
    // states its own sizes, log them (retail Tizen 9 armv7: 48 / 36 / 24, as
    // plyn measured); with MPV_ESPLUS_SIZECHECK=1 refuse a mismatch rather
    // than corrupt memory. A library without these symbols (older firmware)
    // is accepted and logged.
    bool check = env_on("MPV_ESPLUS_SIZECHECK");
    static const struct { const char *sym; size_t ours; } sizes[] = {
        {"get_size_of_esplusplayer_es_packet", sizeof(es_packet)},
        {"get_size_of_esplusplayer_video_stream_info", sizeof(es_video_info)},
        {"get_size_of_esplusplayer_audio_stream_info", sizeof(es_audio_info)},
    };
    for (int n = 0; n < MP_ARRAY_SIZE(sizes); n++) {
        size_t (*get)(void) = (size_t (*)(void))dlsym(lib, sizes[n].sym);
        if (!get) {
            mp_info(log, "esplus: %s missing, layout %zu bytes unchecked\n",
                    sizes[n].sym, sizes[n].ours);
            continue;
        }
        size_t theirs = get();
        mp_info(log, "esplus: %s = %zu, ours %zu\n", sizes[n].sym, theirs, sizes[n].ours);
        if (theirs != sizes[n].ours) {
            if (check) {
                mp_err(log, "esplus: struct layout mismatch, refusing esplusplayer\n");
                return false;
            }
            mp_warn(log, "esplus: struct layout mismatch, continuing "
                    "(MPV_ESPLUS_SIZECHECK off)\n");
        }
    }
    loaded = 1;
    return true;
}

static void wake(struct esplus *e, int type)
{
    mp_mutex_lock(&e->cb_lock);
    for (int n = 0; n < 2; n++) {
        if ((type < 0 || type == n) && e->wakeup[n])
            e->wakeup[n](e->wakeup_ctx[n]);
    }
    mp_mutex_unlock(&e->cb_lock);
}

static void on_error(int code, void *ud)
{
    struct esplus *e = ud;
    mp_err(e->log, "error 0x%x (thread %lu)\n", code, (unsigned long)syscall(SYS_gettid));
    atomic_store(&e->failed, true);
    wake(e, -1);
}

static void on_buffer(int type, int status, void *ud)
{
    if (status == BUFFER_UNDERRUN)
        wake(ud, type);
}

static void on_eos(void *ud)
{
    struct esplus *e = ud;
    mp_verbose(e->log, "eos\n");
    atomic_store(&e->eos_seen, true);
    wake(e, ESPLUS_VIDEO);
}

static void on_conflict(void *ud)
{
    struct esplus *e = ud;
    mp_err(e->log, "lost the decoder to another player (thread %lu)\n", (unsigned long)syscall(SYS_gettid));
    atomic_store(&e->failed, true);
    wake(e, -1);
}

static void on_ready(int type, void *ud)
{
    struct esplus *e = ud;
    mp_verbose(e->log, "ready for %s data\n", type ? "video" : "audio");
    if (type < 0 || type > 1)
        return;
    atomic_store(&e->ready[type], true);
    wake(e, type);
}

static void on_prepared(bool ok, void *ud)
{
    struct esplus *e = ud;
    mp_verbose(e->log, "prepare done ok=%d (thread %lu)\n", ok, (unsigned long)syscall(SYS_gettid));
    atomic_store(&e->prepare_result, ok ? 1 : -1);
    if (!ok && e->audio_lost) {
        // The audio track changed while the TV prepared: not the format, not
        // the video (Nuvio reopens on the audio line already logged).
        mp_err(e->log, "prepare failed after the audio track change\n");
    } else if (!ok && e->configured[ESPLUS_AUDIO] &&
        (e->audio_ch > 2 || e->audio_bits != 16 || e->audio_rate != 48000)) {
        // More than stereo S16 first: step the audio down before blaming the
        // video. Nuvio reads this line and reopens at the same point.
        int lv = atomic_load(&audio_level);
        int n = MP_ARRAY_SIZE(audio_ladder);
        while (lv < n - 1 && audio_ladder[lv].ch >= e->audio_ch &&
               audio_ladder[lv].bits >= e->audio_bits)
            lv++;
        atomic_store(&audio_level, lv);
        mp_err(e->log, "prepare failed: the TV refused this audio (%d channels, %d-bit, %d Hz); "
               "next: up to %d channels, %d-bit\n", e->audio_ch, e->audio_bits, e->audio_rate,
               audio_ladder[lv].ch, audio_ladder[lv].bits);
    } else if (!ok) {
        // Nuvio reads this line: with video, it reopens the file with mpv
        // decoding the video itself (MPV_ESPLUS_VIDEO=soft).
        mp_err(e->log, "prepare failed%s\n",
               e->configured[ESPLUS_VIDEO] ? ": the TV refused this video" : "");
    } else if (e->configured[ESPLUS_AUDIO]) {
        mp_info(e->log, "audio to the TV: %d channels, %d-bit PCM, %d Hz\n",
                e->audio_ch, e->audio_bits, e->audio_rate);
    }
    wake(e, -1);
}

static void on_ready_to_seek(int type, uint64_t time, void *ud)
{
    struct esplus *e = ud;
    mp_verbose(e->log, "ready_to_seek %s at %llu ms (thread %lu)\n", type ? "video" : "audio",
               (unsigned long long)time, (unsigned long)syscall(SYS_gettid));
    on_ready(type, ud);
}

static void on_seek_done(void *ud)
{
    struct esplus *e = ud;
    atomic_store(&e->seeking, false);
    mp_verbose(e->log, "seek_done (thread %lu)\n", (unsigned long)syscall(SYS_gettid));
    if (e->gl) {
        mp_mutex_lock(&e->fq_lock);
        int64_t t = e->seek_t;
        mp_mutex_unlock(&e->fq_lock);
        mp_info(e->log, "mpv video: seek_done %.0f ms after the seek; fed since: %d audio, "
                "%d video packets\n", t ? (mp_time_ns() - t) / 1e6 : -1.0,
                atomic_load(&e->seek_sub[0]), atomic_load(&e->seek_sub[1]));
    }
    wake(ud, -1);
}

/* Decoded-frame probe. The packet layout is not in our headers; Tizen's
 * esplusplayer_decoded_video_packet is (24 bytes, from libesplusplayer.so)
 *   { uint64_t pts; uint64_t duration; void *surface_data; void *private_data; }
 * so the first packets are logged raw, and the tbm surface is found by asking
 * libtbm which word is a valid surface (tbm_surface_internal_is_valid looks
 * the pointer up in its own list, it does not dereference it). */
static void *probe_surface(const uint32_t *w, int *at)
{
    *at = -1;
    if (!tbm.is_valid) {
        *at = 4;
        return (void *)(uintptr_t)w[4];
    }
    static const int order[] = {4, 5, 0, 1, 2, 3};
    for (int n = 0; n < MP_ARRAY_SIZE(order); n++) {
        void *p = (void *)(uintptr_t)w[order[n]];
        if (p && tbm.is_valid(p)) {
            *at = order[n];
            return p;
        }
    }
    return NULL;
}

static void on_decoded(const void *pkt, void *ud)
{
    struct esplus *e = ud;
    void *h = e->h;
    uint32_t w[6];   // the packet is 24 bytes (checked in libesplusplayer.so)
    memcpy(w, pkt, sizeof(w));
    int at;
    void *surf = probe_surface(w, &at);
    uint64_t pts = w[0] | ((uint64_t)w[1] << 32);
    int n = atomic_fetch_add(&e->probe_n, 1);
    if (n < 5) {
        MP_INFO(e, "probe: frame %d words %08x %08x %08x %08x %08x %08x "
                "(thread %lu)\n", n, w[0], w[1], w[2], w[3], w[4], w[5],
                (unsigned long)syscall(SYS_gettid));
        if (surf && tbm.width && tbm.height && tbm.format) {
            uint32_t f = tbm.format(surf);
            MP_INFO(e, "probe: tbm surface %p (word %d) %ux%u format %c%c%c%c, "
                    "pts %.3f s if the layout is right\n", surf, at,
                    tbm.width(surf), tbm.height(surf),
                    (char)(f & 0xff), (char)((f >> 8) & 0xff),
                    (char)((f >> 16) & 0xff), (char)(f >> 24), pts / 1e3);
        } else {
            MP_INFO(e, "probe: no valid tbm surface in the packet%s\n",
                    tbm.is_valid ? "" : " (libtbm check missing, word 4 assumed)");
        }
    }
    bool keep = false;
    mp_mutex_lock(&e->probe_lock);
    e->probe_last_pts = pts;
    if (surf && n >= 30 && !e->probe_kept && !e->probe_tested) {
        e->probe_keep = (void *)pkt;
        e->probe_keep_surf = surf;
        e->probe_kept = keep = true;
    }
    mp_mutex_unlock(&e->probe_lock);
    if (!keep && h && fn.decoded_buffer_destroy)
        fn.decoded_buffer_destroy(h, (void *)pkt);
}

static void gl_report(struct esplus *e, int64_t now);

// Called with `lock` held, from mpv's threads (never the callback thread).
static void probe_report(struct esplus *e)
{
    if (!e->h || !e->started)
        return;
    int64_t now = mp_time_ns();
    if (!e->offset_logged && fn.get_render_time_offset) {
        int64_t v = 0, a = 0;
        int rv = fn.get_render_time_offset(e->h, ESPLUS_VIDEO, &v);
        int ra = fn.get_render_time_offset(e->h, ESPLUS_AUDIO, &a);
        MP_INFO(e, "render time offset: video %lld (%d), audio %lld (%d)\n",
                (long long)v, rv, (long long)a, ra);
        e->offset_logged = true;
    }
    if (e->gl)
        gl_report(e, now);
    if (!e->probe)
        return;
    if (!e->probe_win_t) {
        e->probe_win_t = now;
        e->probe_win_n = atomic_load(&e->probe_n);
        return;
    }
    if (now - e->probe_win_t < MP_TIME_S_TO_NS(5))
        return;
    int n = atomic_load(&e->probe_n);
    double secs = (now - e->probe_win_t) / 1e9;
    uint64_t ms = 0, last;
    fn.get_playing_time(e->h, &ms);
    mp_mutex_lock(&e->probe_lock);
    last = e->probe_last_pts;
    mp_mutex_unlock(&e->probe_lock);
    int64_t v = 0;
    if (fn.get_render_time_offset)
        fn.get_render_time_offset(e->h, ESPLUS_VIDEO, &v);
    MP_INFO(e, "probe: %d frames handed back in %.1f s (%.2f fps, %d in all); "
            "last frame pts %.3f, playing time %.3f (frame ahead by %lld ms); "
            "video render offset %lld\n", n - e->probe_win_n, secs,
            (n - e->probe_win_n) / secs, n, last / 1e3, ms / 1e3,
            (long long)last - (long long)ms, (long long)v);
    e->probe_win_t = now;
    e->probe_win_n = n;
}

void *esplus_probe_take(struct esplus *e)
{
    void *surf = NULL;
    if (!e || !e->probe)
        return NULL;
    mp_mutex_lock(&e->probe_lock);
    if (e->probe_kept && !e->probe_tested)
        surf = e->probe_keep_surf;
    mp_mutex_unlock(&e->probe_lock);
    return surf;
}

static void probe_release(struct esplus *e)
{
    void *pkt = NULL;
    mp_mutex_lock(&e->probe_lock);
    if (e->probe_kept) {
        pkt = e->probe_keep;
        e->probe_kept = false;
        e->probe_keep = e->probe_keep_surf = NULL;
    }
    mp_mutex_unlock(&e->probe_lock);
    if (pkt && e->h && fn.decoded_buffer_destroy)
        fn.decoded_buffer_destroy(e->h, pkt);
}

void esplus_probe_done(struct esplus *e, const char *result)
{
    if (!e)
        return;
    MP_INFO(e, "probe: GL import of one decoded frame: %s\n", result);
    mp_mutex_lock(&e->probe_lock);
    e->probe_tested = true;
    mp_mutex_unlock(&e->probe_lock);
    probe_release(e);
}

// ---- mpv draws the video (MPV_ESPLUS_VIDEO=gl) ----

// The TV's NV12 picture copied to mpv's memory (NULL if it cannot be read).
static struct mp_image *copy_frame(struct esplus *e, void *surf, int64_t *ns)
{
    int64_t t0 = mp_time_ns();
    tbm_info info = {0};
    if (!e->copy_logged)
        MP_INFO(e, "mpv video: mapping the first TV frame buffer (%p)\n", surf);
    int r = tbm.map(surf, TBM_OPTION_READ, &info);
    int64_t t_map = mp_time_ns() - t0;
    int w = info.width & ~1, h = info.height & ~1;
    const uint8_t *y = info.planes[0].ptr;
    uint32_t ys = info.planes[0].stride;
    const uint8_t *uv = info.num_planes > 1 ? info.planes[1].ptr : NULL;
    uint32_t uvs = info.num_planes > 1 ? info.planes[1].stride : 0;
    // Only a full picture inside what the TV says it mapped is read.
    bool ok = !r && info.format == TBM_FMT_NV12 && w > 0 && h > 0 && y && uv &&
              ys >= (uint32_t)w && uvs >= (uint32_t)w &&
              info.planes[0].size >= ys * (uint32_t)(h - 1) + w &&
              info.planes[1].size >= uvs * (uint32_t)(h / 2 - 1) + w;
    if (!e->copy_logged) {
        // Logged before anything is read, so a crash in the copy still shows it.
        e->copy_logged = true;
        MP_INFO(e, "mpv video: TV frame buffer: map -> %d in %.2f ms, %ux%u format %c%c%c%c, "
                "%u plane(s), Y stride %u size %u, UV stride %u size %u -> %s\n",
                r, t_map / 1e6, info.width, info.height,
                (char)(info.format & 0xff), (char)((info.format >> 8) & 0xff),
                (char)((info.format >> 16) & 0xff), (char)(info.format >> 24),
                info.num_planes, ys, info.planes[0].size, uvs, info.planes[1].size,
                ok ? "copying" : "NOT COPIED");
    }
    struct mp_image *img = ok ? mp_image_alloc(IMGFMT_NV12, w, h) : NULL;
    if (img) {
        memcpy_pic(img->planes[0], y, w, h, img->stride[0], ys);
        memcpy_pic(img->planes[1], uv, w, h / 2, img->stride[1], uvs);
    }
    if (!r)
        tbm.unmap(surf);
    *ns = mp_time_ns() - t0;
    return img;
}

static void on_frame_gl(const void *pkt, void *ud)
{
    struct esplus *e = ud;
    void *h = e->h;
    uint32_t w[6];   // the packet is 24 bytes (checked in libesplusplayer.so)
    memcpy(w, pkt, sizeof(w));
    int at;
    void *surf = probe_surface(w, &at);
    bool keep = false;
    struct mp_image *img = NULL;
    int64_t copy_ns = 0;
    if (surf && e->glcopy)
        img = copy_frame(e, surf, &copy_ns);
    mp_mutex_lock(&e->fq_lock);
    if (surf && e->glcopy) {
        if (img) {
            e->st_copy_ns += copy_ns;
            e->st_copy_n++;
        } else {
            e->st_copy_fail++;
        }
    }
    if (!e->st_in++) {
        MP_INFO(e, "mpv video: first frame from the TV (%s, pts %.3f s, started %d)\n",
                surf ? "with a surface" : "NO surface",
                (w[0] | ((uint64_t)w[1] << 32)) / 1e3, e->started);
    }
    if (surf) {
        uint64_t pts = w[0] | ((uint64_t)w[1] << 32);
        bool back = e->st_in > 1 && pts < e->st_prev_pts;
        bool reuse = false;
        for (int i = 0; i < e->held_n; i++)
            reuse |= e->held_surf[i] == surf;
        for (int i = 0; i < e->fq_n; i++)
            reuse |= e->fq[i].surf == surf;
        e->st_back += back;
        e->st_reuse += reuse;
        if ((back || reuse) && e->st_logged < 8) {
            e->st_logged++;
            MP_INFO(e, "mpv video: frame pts %.3f after %.3f%s%s (surface %p, %d held)\n",
                    pts / 1e3, e->st_prev_pts / 1e3,
                    back ? ": OLDER than the one before" : "",
                    reuse ? ": its buffer is still held by mpv or queued" : "",
                    surf, e->held_n);
        }
        e->st_prev_pts = pts;
        if (e->seek_t && !e->seek_frame_logged) {
            e->seek_frame_logged = true;
            MP_INFO(e, "mpv video: first frame after the seek: pts %.3f, %.0f ms after it%s\n",
                    pts / 1e3, (mp_time_ns() - e->seek_t) / 1e6,
                    e->seek_pending ? " (another seek is pending)" : "");
        }
    }
    if (!surf || (e->glcopy && !img)) {
        e->st_drop_full++;
    } else if (e->seek_pending) {
        e->st_drop_seek++;   // decoded before the seek: not wanted
    } else if (e->fq_n >= ESPLUS_FQ) {
        e->st_drop_full++;
    } else {
        e->fq[e->fq_n++] = (struct esplus_qframe){
            // A copied frame keeps no TV buffer: that goes back at once.
            .pkt = img ? NULL : (void *)pkt, .surf = img ? NULL : surf,
            .pts = w[0] | ((uint64_t)w[1] << 32),
            .dur = w[2] | ((uint64_t)w[3] << 32),
            .w = img ? img->w : tbm.width ? (int)tbm.width(surf) : 0,
            .h = img ? img->h : tbm.height ? (int)tbm.height(surf) : 0,
            .gen = atomic_load(&e->gen),
            .img = img,
        };
        e->st_last_pts = e->fq[e->fq_n - 1].pts;
        keep = true;
    }
    bool back_now = !keep || img;   // the TV buffer is not kept
    bool later = false;
    if (back_now && e->giveback_n < MP_ARRAY_SIZE(e->giveback)) {
        e->giveback[e->giveback_n++] = (void *)pkt;
        later = true;
    }
    mp_mutex_unlock(&e->fq_lock);
    if (!keep)
        talloc_free(img);
    if (back_now && !later && h && fn.decoded_buffer_destroy)
        fn.decoded_buffer_destroy(h, (void *)pkt);
    wake(e, ESPLUS_VIDEO);
}

bool esplus_gl_copy(struct esplus *e)
{
    mp_mutex_lock(&lock);
    bool r = e->h && e->gl && e->glcopy;
    mp_mutex_unlock(&lock);
    return r;
}

// Called with `lock` held, from mpv's threads (advance).
static void gl_give_back(struct esplus *e)
{
    void *q[MP_ARRAY_SIZE(e->giveback)];
    mp_mutex_lock(&e->fq_lock);
    int n = e->giveback_n;
    memcpy(q, e->giveback, n * sizeof(q[0]));
    e->giveback_n = 0;
    bool first = n && !e->st_giveback;
    e->st_giveback += n;
    mp_mutex_unlock(&e->fq_lock);
    if (!n || !e->h || !fn.decoded_buffer_destroy)
        return;
    for (int i = 0; i < n; i++)
        fn.decoded_buffer_destroy(e->h, q[i]);
    if (first)
        MP_INFO(e, "mpv video: %d frame(s) not shown given back to the TV from mpv's thread\n", n);
}

// Drop the queued frames (seek, teardown). Never with `fq_lock` held.
static void gl_drop_queue(struct esplus *e, bool give_back)
{
    struct esplus_qframe q[ESPLUS_FQ];
    int n;
    mp_mutex_lock(&e->fq_lock);
    n = e->fq_n;
    memcpy(q, e->fq, n * sizeof(q[0]));
    e->fq_n = 0;
    mp_mutex_unlock(&e->fq_lock);
    unsigned g = atomic_load(&e->gen);
    for (int i = 0; i < n; i++) {
        if (give_back && e->h && q[i].pkt && q[i].gen == g && fn.decoded_buffer_destroy)
            fn.decoded_buffer_destroy(e->h, q[i].pkt);
        talloc_free(q[i].img);
    }
}

void esplus_video_mode(int gl)
{
    mp_mutex_lock(&lock);
    want_gl = gl;
    mp_mutex_unlock(&lock);
}

void esplus_gl_size(int w, int h)
{
    mp_mutex_lock(&lock);
    gl_size_w = w > 0 ? w : 1920;
    gl_size_h = h > 0 ? h : 1080;
    if (session) {
        session->gl_w = gl_size_w;
        session->gl_h = gl_size_h;
    }
    mp_mutex_unlock(&lock);
}

bool esplus_gl(struct esplus *e)
{
    mp_mutex_lock(&lock);
    bool r = e->h && e->gl;
    mp_mutex_unlock(&lock);
    return r;
}

bool esplus_frame_pop(struct esplus *e, struct esplus_frame *f)
{
    bool got = false;
    unsigned g = atomic_load(&e->gen);
    mp_mutex_lock(&e->fq_lock);
    while (e->fq_n && !got) {
        struct esplus_qframe q = e->fq[0];
        memmove(&e->fq[0], &e->fq[1], (e->fq_n - 1) * sizeof(e->fq[0]));
        e->fq_n--;
        if (q.gen != g) {
            talloc_free(q.img);
            continue;   // from a player that is gone
        }
        *f = (struct esplus_frame){
            .e = e, .pkt = q.pkt, .surf = q.surf,
            .pts = q.pts / 1e3, .dur = q.dur / 1e3,
            .w = q.w, .h = q.h, .gen = q.gen,
            .img = q.img,
        };
        e->gl_held++;
        e->st_out++;
        if (q.surf && e->held_n < ESPLUS_FQ)
            e->held_surf[e->held_n++] = q.surf;
        got = true;
    }
    mp_mutex_unlock(&e->fq_lock);
    if (got) {
        mp_mutex_lock(&lock);
        e->refs++;   // the frame keeps the session alive
        mp_mutex_unlock(&lock);
    }
    return got;
}

bool esplus_frame_valid(const struct esplus_frame *f)
{
    return f && f->e && atomic_load(&f->e->gen) == f->gen;
}

void esplus_frame_release(struct esplus_frame *f)
{
    struct esplus *e = f->e;
    if (!e)
        return;
    mp_mutex_lock(&lock);
    if (f->pkt && e->h && atomic_load(&e->gen) == f->gen && fn.decoded_buffer_destroy)
        fn.decoded_buffer_destroy(e->h, f->pkt);
    mp_mutex_unlock(&lock);
    talloc_free(f->img);   // a copy vd_esplus did not take
    f->img = NULL;
    mp_mutex_lock(&e->fq_lock);
    e->gl_held--;
    e->st_ret++;
    for (int i = 0; f->surf && i < e->held_n; i++) {
        if (e->held_surf[i] == f->surf) {
            e->held_surf[i] = e->held_surf[--e->held_n];
            break;
        }
    }
    mp_mutex_unlock(&e->fq_lock);
    f->e = NULL;
    esplus_put(e);
}

bool esplus_video_eos(struct esplus *e)
{
    return atomic_load(&e->eos_seen);
}

// Called with `lock` held (probe_report).
static void gl_report(struct esplus *e, int64_t now)
{
    if (!e->st_t) {
        e->st_t = now;
        return;
    }
    if (now - e->st_t < MP_TIME_S_TO_NS(5))
        return;
    double secs = (now - e->st_t) / 1e9;
    uint64_t ms = 0;
    fn.get_playing_time(e->h, &ms);
    mp_mutex_lock(&e->fq_lock);
    int in = e->st_in - e->st_in_win, out = e->st_out - e->st_out_win;
    MP_INFO(e, "mpv video: %d frames in (%.1f fps), %d to mpv, %d back to the "
            "TV; dropped %d at seeks, %d no room; queued %d, held by mpv %d; "
            "newest frame %+lld ms vs playing time; %d older than the one "
            "before, %d into a buffer mpv still held; %d not shown given back "
            "from mpv's thread\n",
            in, in / secs, out, e->st_ret, e->st_drop_seek, e->st_drop_full,
            e->fq_n, e->gl_held, (long long)e->st_last_pts - (long long)ms,
            e->st_back, e->st_reuse, e->st_giveback);
    e->st_in_win = e->st_in;
    e->st_out_win = e->st_out;
    int64_t seek_t = e->seek_t;
    if (e->glcopy)
        MP_INFO(e, "mpv video: %d frames copied from the TV's buffers, %.2f ms each, "
                "%d could not be read\n", e->st_copy_n,
                e->st_copy_n ? e->st_copy_ns / 1e6 / e->st_copy_n : 0.0, e->st_copy_fail);
    e->st_copy_ns = 0;
    e->st_copy_n = e->st_copy_fail = 0;
    mp_mutex_unlock(&e->fq_lock);
    if (seek_t && atomic_load(&e->seeking)) {
        MP_INFO(e, "mpv video: the TV is still seeking, %.0f ms after the seek; fed since: "
                "%d audio, %d video packets; ready audio %d video %d\n",
                (now - seek_t) / 1e6, atomic_load(&e->seek_sub[0]),
                atomic_load(&e->seek_sub[1]), atomic_load(&e->ready[0]),
                atomic_load(&e->ready[1]));
    }
    e->st_t = now;
}

// Called with `lock` held; drops it while waiting. Returns with it held.
static void wait_idle(struct esplus *e, const char *why)
{
    int64_t t0 = mp_time_ns(), end = t0 + MP_TIME_MS_TO_NS(1000);
    if (!e->serial || !e->inflight)
        return;
    while (e->inflight && mp_time_ns() < end) {
        mp_mutex_unlock(&lock);
        mp_sleep_ns(MP_TIME_MS_TO_NS(1));
        mp_mutex_lock(&lock);
    }
    if (e->inflight)
        MP_WARN(e, "%s: %d submit(s) still in flight after 1000 ms\n", why, e->inflight);
    else
        MP_VERBOSE(e, "%s: waited %.1f ms for in-flight submits\n", why, (mp_time_ns() - t0) / 1e6);
}

static void wait_seek_done(struct esplus *e)
{
    int64_t t0 = mp_time_ns(), end = t0 + MP_TIME_MS_TO_NS(1500);
    if (!e->serial || !atomic_load(&e->seeking))
        return;
    while (atomic_load(&e->seeking) && mp_time_ns() < end) {
        mp_mutex_unlock(&lock);
        mp_sleep_ns(MP_TIME_MS_TO_NS(5));
        mp_mutex_lock(&lock);
    }
    if (atomic_load(&e->seeking))
        MP_WARN(e, "previous seek gave no seek_done in 1500 ms: seeking again anyway\n");
    else
        MP_VERBOSE(e, "previous seek done after %.1f ms wait\n", (mp_time_ns() - t0) / 1e6);
}

struct esplus *esplus_get(struct mp_log *log)
{
    mp_mutex_lock(&lock);
    struct esplus *e = NULL;
    if (load(log)) {
        if (!session) {
            session = talloc_zero(NULL, struct esplus);
            session->log = mp_log_new(session, log, "esplus");
            mp_mutex_init(&session->cb_lock);
            mp_mutex_init(&session->roi_lock);
            mp_mutex_init(&session->probe_lock);
            mp_mutex_init(&session->fq_lock);
            // FFmpeg reads https with mbedTLS on mpv's demux thread. Built with
            // its Armv8 AES path (ci/tizen/build.sh), it uses the CPU's AES and
            // PMULL instructions when the kernel reports them, else plain C.
            bool aes = getauxval(AT_HWCAP2) & 1;
            MP_INFO(session, "https: the CPU %s AES instructions: mbedTLS decrypts %s\n",
                    aes ? "has" : "has no", aes ? "in hardware" : "in software");
        }
        e = session;
        e->refs++;
    }
    mp_mutex_unlock(&lock);
    return e;
}

static void teardown(struct esplus *e)
{
    if (!e->h || e->closing)
        return;
    e->closing = true;
    wait_idle(e, "teardown");
    e->closing = false;
    if (!e->h)
        return;
    MP_VERBOSE(e, "teardown: stop/close/destroy (thread %lu)\n", (unsigned long)syscall(SYS_gettid));
    atomic_store(&e->seeking, false);
    probe_release(e);
    if (e->gl) {
        gl_drop_queue(e, true);
        gl_give_back(e);
        atomic_fetch_add(&e->gen, 1);   // frames mpv still holds are not given back
    }
    fn.stop(e->h);
    fn.close(e->h);
    fn.destroy(e->h);
    e->h = NULL;
    e->preparing = e->prepared = e->started = e->seek_pending = false;
    e->seek_after_prepare = false;
    e->audio_lost = false;
    e->color_sent = false;
    e->offset_logged = false;
    e->probe_win_t = 0;
    e->st_t = 0;
    mp_mutex_lock(&e->fq_lock);
    e->st_in = e->st_out = e->st_drop_seek = e->st_drop_full = 0;
    e->st_ret = e->st_in_win = e->st_out_win = 0;
    e->st_prev_pts = 0;
    e->st_back = e->st_reuse = e->st_logged = e->held_n = 0;
    e->giveback_n = e->st_giveback = 0;
    e->st_copy_ns = 0;
    e->st_copy_n = e->st_copy_fail = 0;
    e->copy_logged = false;
    e->seek_t = 0;
    e->seek_frame_logged = false;
    mp_mutex_unlock(&e->fq_lock);
    atomic_store(&e->eos_seen, false);
    mp_mutex_lock(&e->probe_lock);
    e->probe_tested = false;
    mp_mutex_unlock(&e->probe_lock);
    atomic_store(&e->probe_n, 0);
    e->configured[0] = e->configured[1] = false;
    atomic_store(&e->ready[0], false);
    atomic_store(&e->ready[1], false);
    atomic_store(&e->prepare_result, 0);
    atomic_store(&e->failed, false);
    memset(e->applied_roi, 0, sizeof(e->applied_roi));
}

void esplus_put(struct esplus *e)
{
    if (!e)
        return;
    mp_mutex_lock(&lock);
    if (--e->refs == 0) {
        // Another thread may be inside teardown (waiting, lock dropped): let it finish.
        while (e->closing) {
            mp_mutex_unlock(&lock);
            mp_sleep_ns(MP_TIME_MS_TO_NS(1));
            mp_mutex_lock(&lock);
        }
        teardown(e);
        mp_mutex_destroy(&e->cb_lock);
        mp_mutex_destroy(&e->roi_lock);
        mp_mutex_destroy(&e->probe_lock);
        mp_mutex_destroy(&e->fq_lock);
        talloc_free(e);
        session = NULL;
    }
    mp_mutex_unlock(&lock);
}

static void apply_roi(struct esplus *e)
{
    int roi[4];
    mp_mutex_lock(&e->roi_lock);
    memcpy(roi, e->roi, sizeof(roi));
    mp_mutex_unlock(&e->roi_lock);
    if (!e->h || roi[2] <= 0 || roi[3] <= 0 ||
        !memcmp(roi, e->applied_roi, sizeof(roi)))
        return;
    if (fn.set_display_roi(e->h, roi[0], roi[1], roi[2], roi[3]))
        MP_WARN(e, "set_display_roi %dx%d+%d+%d failed\n", roi[2], roi[3], roi[0], roi[1]);
    else
        MP_VERBOSE(e, "video at %dx%d+%d+%d\n", roi[2], roi[3], roi[0], roi[1]);
    memcpy(e->applied_roi, roi, sizeof(roi));
}

void esplus_set_window(struct esplus *e, void *window, int w, int h)
{
    mp_mutex_lock(&lock);
    e->window = window;
    e->win_w = w;
    e->win_h = h;
    mp_mutex_unlock(&lock);
}

void esplus_set_roi(struct esplus *e, int x, int y, int w, int h)
{
    mp_mutex_lock(&e->roi_lock);
    e->roi[0] = x;
    e->roi[1] = y;
    e->roi[2] = w;
    e->roi[3] = h;
    mp_mutex_unlock(&e->roi_lock);
}

void esplus_expect(enum esplus_stream type, bool on)
{
    mp_mutex_lock(&lock);
    expected[type] = on;
    mp_mutex_unlock(&lock);
}

/* The display bind can run on the embedding app's main (Ecore) thread: plyn's
 * probe found set_ecore_display must be called there. The app passes a runner
 * in the environment before mpv_create:
 *   MPV_ESPLUS_RUNNER=<hex address of int run(void (*fn)(void *), void *arg, int timeout_ms)>
 * run() executes fn(arg) on the main thread and returns 0 when it ran, or
 * nonzero on timeout. Only with MPV_ESPLUS_BIND=main; otherwise (the default,
 * KhooLy's original) the call stays on mpv's thread. */
struct bind_call {
    struct esplus *e;
    int rc;
    unsigned long tid;
};

static void bind_now(void *arg)
{
    struct bind_call *c = arg;
    c->tid = (unsigned long)syscall(SYS_gettid);
    c->rc = fn.set_ecore_display(c->e->h, DISPLAY_OVERLAY, c->e->window, 0, 0,
                                 c->e->win_w, c->e->win_h);
}

static void bind_display(struct esplus *e)
{
    struct bind_call c = {.e = e, .rc = -1};
    const char *mode = getenv("MPV_ESPLUS_BIND");
    const char *runner = getenv("MPV_ESPLUS_RUNNER");
    int (*run)(void (*)(void *), void *, int) = NULL;
    if (runner && *runner && mode && !strcmp(mode, "main"))
        run = (int (*)(void (*)(void *), void *, int))(uintptr_t)strtoull(runner, NULL, 16);
    unsigned long me = (unsigned long)syscall(SYS_gettid);
    if (run) {
        int r = run(bind_now, &c, 3000);
        if (r) {
            MP_ERR(e, "set_ecore_display: main-thread runner gave up (%d)\n", r);
            return;
        }
    } else {
        bind_now(&c);
    }
    MP_VERBOSE(e, "set_ecore_display(%p %dx%d) on %s thread %lu (mpv thread %lu) -> %d\n",
               e->window, e->win_w, e->win_h, run ? "main" : "mpv", c.tid, me, c.rc);
    if (c.rc)
        MP_ERR(e, "set_ecore_display failed (%d)\n", c.rc);
}

/* The switches are read for every new player (each video), not once per
 * session: the session lives as long as mpv's renderer (the whole app run on
 * Nuvio), so a Settings change made after the first video never reached it
 * (S95C 07/12/2026: the frame probe stayed off). The player is not open here,
 * so nothing that depends on them is running. */
static void read_switches(struct esplus *e)
{
    e->serial = env_on("MPV_ESPLUS_SERIAL");
    const char *pr = getenv("MPV_ESPLUS_DECODED");
    e->probe = pr ? atoi(pr) : 0;
    if (e->probe < 0 || e->probe > 2)
        e->probe = 0;
    // Only vd_esplus's choice (made per file: SDR, GL image support) turns
    // it on; a player opened for audio first stays on the plane.
    e->gl = want_gl > 0;
    const char *gb = getenv("MPV_ESPLUS_GLBUF");
    // REFERENCE (the TV's own buffers, no copy) by default: right for anime
    // (owner's tester, 07/12/2026); copy and scale are the fallbacks.
    e->glbuf = gb && !strcmp(gb, "copy") ? FRAME_BUFFER_COPY :
               gb && !strcmp(gb, "scale") ? FRAME_BUFFER_SCALE : FRAME_BUFFER_REFERENCE;
    // CPU copy of the TV's own buffers on arrival: off unless
    // MPV_ESPLUS_GLCOPY=1. On the S95C (Tizen 9, 08/12/2026) reading the
    // mapped buffer crashed the app on the first frame (SIGSEGV on the
    // player's render_thread right after "-> copying", Y stride 3840 for a
    // 1920 wide picture). The TV's own copy mode (MPV_ESPLUS_GLBUF=copy,
    // Settings "mpv draws (TV copies)") is the safe way to own the frames.
    const char *gc = getenv("MPV_ESPLUS_GLCOPY");
    e->glcopy = e->gl && e->glbuf == FRAME_BUFFER_REFERENCE &&
                gc && !strcmp(gc, "1") && tbm.map && tbm.unmap;
    if (e->gl && e->glbuf == FRAME_BUFFER_REFERENCE && !e->glcopy)
        MP_INFO(e, "mpv video: the TV's buffers are drawn in place (%s)\n",
                tbm.map && tbm.unmap ? "CPU copy off; MPV_ESPLUS_GLCOPY=1 turns it on"
                                     : "no tbm_surface_map");
    e->gl_w = gl_size_w;
    e->gl_h = gl_size_h;
    if (e->gl)
        e->probe = 0;   // the video mode takes the decoded frames
    const char *bind = getenv("MPV_ESPLUS_BIND");
    MP_INFO(e, "switches: serial %s, display bind %s, size check %s, frame probe %s, "
            "video %s\n",
            e->serial ? "on" : "off (original)",
            bind && !strcmp(bind, "main") ? "main thread" : "mpv thread (original)",
            env_on("MPV_ESPLUS_SIZECHECK") ? "on" : "off (original)",
            e->probe == 1 ? "frames + video plane" :
            e->probe == 2 ? "frames, no video plane" : "off",
            !e->gl ? "on the TV's video plane" :
            e->glbuf == FRAME_BUFFER_COPY ? "drawn by mpv (TV copies)" :
            e->glbuf == FRAME_BUFFER_REFERENCE && e->glcopy ?
                "drawn by mpv (TV's own buffers, copied on arrival)" :
            e->glbuf == FRAME_BUFFER_REFERENCE ? "drawn by mpv (TV's own buffers)" :
            "drawn by mpv (TV scales)");
}

static bool ensure_open(struct esplus *e)
{
    if (e->h)
        return true;
    if (!e->window) {
        MP_ERR(e, "no window to show video on\n");
        return false;
    }
    read_switches(e);
    e->h = fn.create();
    if (!e->h) {
        MP_ERR(e, "create failed\n");
        return false;
    }
    fn.set_error_cb(e->h, on_error, e);
    fn.set_buffer_status_cb(e->h, on_buffer, e);
    fn.set_eos_cb(e->h, on_eos, e);
    fn.set_resource_conflicted_cb(e->h, on_conflict, e);
    fn.set_ready_to_prepare_cb(e->h, on_ready, e);
    fn.set_prepare_async_done_cb(e->h, on_prepared, e);
    fn.set_ready_to_seek_cb(e->h, on_ready_to_seek, e);
    fn.set_seek_done_cb(e->h, on_seek_done, e);
    if (fn.open(e->h)) {
        MP_ERR(e, "open failed\n");
        fn.destroy(e->h);
        e->h = NULL;
        return false;
    }
    if (e->gl) {
        if (!fn.set_video_frame_buffer_type || !fn.set_media_packet_video_decoded_cb ||
            !fn.decoded_buffer_destroy) {
            MP_ERR(e, "mpv video: this esplusplayer cannot hand frames back\n");
            e->gl = 0;
        } else {
            // No display bound: the TV routed its decoder to a fakesink and the
            // decoded-frame callback never ran (0 frames, black screen; S95C,
            // Love is War, 2026-12-08). The only run that got frames back had a
            // display set; esplusplayer's API wants type NONE when the app
            // takes the frames.
            int r0 = fn.set_display ? fn.set_display(e->h, DISPLAY_NONE, NULL) : -1;
            MP_INFO(e, "mpv video: display type NONE -> %d%s\n", r0,
                    fn.set_display ? "" : " (no esplusplayer_set_display)");
            int r1 = fn.set_video_frame_buffer_type(e->h, e->glbuf);
            int r3 = 0;
            if (r1 && e->glbuf != FRAME_BUFFER_COPY) {
                MP_WARN(e, "mpv video: buffer type %d refused (%d), copying\n", e->glbuf, r1);
                e->glbuf = FRAME_BUFFER_COPY;
                r1 = fn.set_video_frame_buffer_type(e->h, e->glbuf);
            }
            if (e->glbuf == FRAME_BUFFER_SCALE && fn.set_video_frame_buffer_scale_resolution)
                r3 = fn.set_video_frame_buffer_scale_resolution(e->h, e->gl_w, e->gl_h);
            int r2 = fn.set_media_packet_video_decoded_cb(e->h, on_frame_gl, e);
            MP_INFO(e, "mpv video: frames come back (buffer type %d -> %d, scale %dx%d -> %d, "
                    "callback -> %d); the video plane is not used\n",
                    e->glbuf, r1, e->gl_w, e->gl_h, r3, r2);
            return true;
        }
    }
    if (e->probe) {
        if (!fn.set_video_frame_buffer_type || !fn.set_media_packet_video_decoded_cb ||
            !fn.decoded_buffer_destroy) {
            MP_WARN(e, "probe: this esplusplayer has no decoded-frame calls\n");
            e->probe = 0;
        } else {
            int r1 = fn.set_video_frame_buffer_type(e->h, FRAME_BUFFER_REFERENCE);
            int r2 = fn.set_media_packet_video_decoded_cb(e->h, on_decoded, e);
            MP_INFO(e, "probe: set_video_frame_buffer_type(REFERENCE) -> %d, "
                    "set_media_packet_video_decoded_cb -> %d; libtbm checks %s\n",
                    r1, r2, tbm.is_valid ? "found" : "missing");
        }
    }
    if (e->probe == 2) {
        MP_INFO(e, "probe: video plane not bound (picture stays black)\n");
        return true;
    }
    bind_display(e);
    if (fn.set_display_mode(e->h, MODE_DST_ROI))
        MP_WARN(e, "set_display_mode(DST_ROI) failed\n");
    fn.set_display_visible(e->h, true);
    apply_roi(e);
    return true;
}

static void maybe_prepare(struct esplus *e)
{
    if (!e->h || e->preparing || atomic_load(&e->failed))
        return;
    for (int n = 0; n < 2; n++) {
        if (expected[n] && !e->configured[n])
            return;
    }
    if (!e->configured[0] && !e->configured[1])
        return;
    MP_VERBOSE(e, "prepare with%s audio, with%s video\n",
               e->configured[0] ? "" : "out", e->configured[1] ? "" : "out");
    if (fn.prepare_async(e->h)) {
        MP_ERR(e, "prepare_async failed\n");
        atomic_store(&e->failed, true);
        return;
    }
    e->preparing = true;
}

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info)
{
    mp_mutex_lock(&lock);
    bool ok = false;
    if (e->prepared) {
        MP_ERR(e, "video stream changes during playback are not supported\n");
        goto done;
    }
    if (!ensure_open(e))
        goto done;
    es_video_info vi = {
        .codec_data = (const char *)info->codec_data,
        .codec_data_length = info->codec_data_len,
        .mime_type = info->mime,
        .width = info->w,
        .height = info->h,
        .max_width = MPMAX(info->w, 1920),
        .max_height = MPMAX(info->h, 1080),
        .framerate_num = info->fps_num > 0 ? info->fps_num : 30,
        .framerate_den = info->fps_den > 0 ? info->fps_den : 1,
    };
    if (fn.set_video_stream_info(e->h, &vi)) {
        MP_ERR(e, "set_video_stream_info failed (mime %d %dx%d)\n",
               info->mime, info->w, info->h);
        goto done;
    }
    e->configured[ESPLUS_VIDEO] = true;
    talloc_free(e->vi_codec);
    e->vi_codec = info->codec_data_len > 0 ?
        talloc_memdup(e, (void *)info->codec_data, info->codec_data_len) : NULL;
    e->vi = vi;
    e->vi.codec_data = e->vi_codec;
    ok = true;
done:
    mp_mutex_unlock(&lock);
    return ok;
}

void esplus_audio_limits(int *max_channels, int *bits)
{
    int lv = atomic_load(&audio_level);
    *max_channels = audio_ladder[lv].ch;
    *bits = audio_ladder[lv].bits;
}

bool esplus_audio_open(struct esplus *e, int rate, int channels, int bits)
{
    mp_mutex_lock(&lock);
    bool ok = false;
    if (!ensure_open(e))
        goto done;
    es_audio_info ai = {
        .mime_type = bits == 32 ? PCM_S32LE : PCM_S16LE,
        .bitrate = rate * channels * bits,
        .channels = channels,
        .sample_rate = rate,
    };
    if (fn.set_audio_stream_info(e->h, &ai)) {
        MP_ERR(e, "set_audio_stream_info failed (%d Hz, %d ch, %d-bit)\n", rate, channels, bits);
        if (e->preparing || e->prepared) {
            // An audio track change after the TV was set up (S95C: refused while
            // it prepares). Nuvio reads this line and reopens the file at the
            // same point with the new track.
            e->audio_lost = true;
            MP_ERR(e, "the TV did not take the new audio track while %s: reopen needed\n",
                   e->prepared ? "playing" : "getting ready");
        }
        goto done;
    }
    e->audio_ch = channels;
    e->audio_bits = bits;
    e->audio_rate = rate;
    e->ai = ai;
    if (channels > 2 || bits != 16 || rate != 48000)
        MP_INFO(e, "audio: offering the TV %d channels, %d-bit PCM, %d Hz\n", channels, bits, rate);
    if (e->prepared && fn.activate(e->h, ESPLUS_AUDIO))
        MP_ERR(e, "could not activate the audio stream\n");
    e->configured[ESPLUS_AUDIO] = true;
    ok = true;
    maybe_prepare(e);
done:
    mp_mutex_unlock(&lock);
    return ok;
}

void esplus_close(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    if (e->configured[type]) {
        e->configured[type] = false;
        if (e->configured[!type] && e->prepared) {
            wait_idle(e, "deactivate");
            if (e->h)
                fn.deactivate(e->h, type);
        } else if (!e->configured[!type]) {
            teardown(e);
        }
    }
    mp_mutex_unlock(&lock);
}

void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx)
{
    mp_mutex_lock(&e->cb_lock);
    e->wakeup[type] = cb;
    e->wakeup_ctx[type] = ctx;
    mp_mutex_unlock(&e->cb_lock);
}

static void advance(struct esplus *e)
{
    if (!e->h)
        return;
    if (e->gl)
        gl_give_back(e);
    apply_roi(e);
    if (e->preparing && !e->prepared && atomic_load(&e->prepare_result) > 0) {
        e->prepared = true;
        if (e->gl) {
            mp_mutex_lock(&e->fq_lock);
            int in = e->st_in;
            mp_mutex_unlock(&e->fq_lock);
            MP_INFO(e, "mpv video: TV player prepared, %d frame(s) handed back so far\n", in);
        } else {
            MP_VERBOSE(e, "prepared\n");
        }
        if (e->seek_after_prepare) {
            e->seek_after_prepare = false;
            e->seek_pending = true;
            MP_INFO(e, "mpv seeked while the TV was preparing: the TV seeks now\n");
        }
    }
    bool play = e->play || !e->configured[ESPLUS_AUDIO];
    // mpv draws the video: mpv starts its audio (and so asks the TV to play)
    // only once it has a first picture, and the TV may hand pictures back
    // only while it plays. Start the TV as soon as it is prepared.
    bool for_frame = e->gl && !play;
    if (e->prepared && (play || for_frame) && !e->started) {
        if (fn.start(e->h)) {
            MP_ERR(e, "start failed\n");
            atomic_store(&e->failed, true);
            return;
        }
        e->started = true;
        if (for_frame) {
            mp_mutex_lock(&e->fq_lock);
            int in = e->st_in;
            mp_mutex_unlock(&e->fq_lock);
            MP_INFO(e, "mpv video: TV player started before mpv's play, for the first "
                    "picture (%d frame(s) so far)\n", in);
        } else {
            MP_VERBOSE(e, "started\n");
        }
        if (e->paused)
            fn.pause(e->h);
    }
}

void esplus_poll(struct esplus *e)
{
    mp_mutex_lock(&lock);
    advance(e);
    probe_report(e);
    mp_mutex_unlock(&lock);
}

/* mpv draws the video: a seek sets a new TV player up at the new place
 * instead of asking the TV to seek. After esplusplayer_seek the TV took the
 * packets (~1200 video, 0.5 s of audio) but decoded no picture and never
 * sent seek_done (error 0xfe6c1008 ~20 s later, then Nuvio reopened the file;
 * S95C, Love is War, 2026-12-08), while a player set up at a point mid-file
 * plays at once. Called with `lock` held. */
static void gl_rebuild(struct esplus *e, double pos)
{
    bool cfg[2] = {e->configured[0], e->configured[1]};
    int64_t t0 = mp_time_ns();
    teardown(e);
    if (!ensure_open(e)) {
        MP_ERR(e, "mpv video: no new TV player for the seek\n");
        return;
    }
    if (cfg[ESPLUS_VIDEO] && fn.set_video_stream_info(e->h, &e->vi)) {
        MP_ERR(e, "mpv video: the new TV player refused the video stream\n");
        atomic_store(&e->failed, true);
        return;
    }
    if (cfg[ESPLUS_AUDIO] && fn.set_audio_stream_info(e->h, &e->ai)) {
        MP_ERR(e, "mpv video: the new TV player refused the audio stream\n");
        atomic_store(&e->failed, true);
        return;
    }
    e->configured[0] = cfg[0];
    e->configured[1] = cfg[1];
    maybe_prepare(e);
    mp_mutex_lock(&e->fq_lock);
    e->seek_t = mp_time_ns();
    e->seek_frame_logged = false;
    mp_mutex_unlock(&e->fq_lock);
    atomic_store(&e->seek_sub[0], 0);
    atomic_store(&e->seek_sub[1], 0);
    MP_INFO(e, "mpv video: seek to %.3f s: a new TV player set up there (%.0f ms)\n",
            pos, (mp_time_ns() - t0) / 1e6);
}

static enum esplus_submit submit_ex(struct esplus *e, enum esplus_stream type,
                                    const void *data, int len, double pts,
                                    double duration, const struct esplus_hdr_info *hi)
{
    enum esplus_submit res = ESPLUS_ERROR;
    mp_mutex_lock(&lock);
    if (atomic_load(&e->failed) || !e->h || e->closing || !e->configured[type])
        goto done;
    maybe_prepare(e);
    advance(e);
    if (e->seek_pending) {
        uint64_t ms = pts > 0 ? llrint(pts * 1e3) : 0;
        // A previous seek finishes only once it is fed, so wait for its
        // seek_done BEFORE stopping the feed; then stop feeding and wait for
        // the other stream's submit. Both waits drop `lock`: re-check after.
        wait_seek_done(e);
        atomic_store(&e->ready[0], false);
        atomic_store(&e->ready[1], false);
        wait_idle(e, "seek");
        res = ESPLUS_AGAIN;
        if (atomic_load(&e->failed) || !e->h || e->closing || !e->seek_pending)
            goto done;
        if (e->gl) {
            gl_rebuild(e, ms / 1e3);
            goto done;   // the packet goes in once the new player is ready
        }
        MP_VERBOSE(e, "seek to %.3f (%s thread %lu)\n", ms / 1e3, type ? "video" : "audio",
                   (unsigned long)syscall(SYS_gettid));
        atomic_store(&e->seeking, true);
        if (fn.seek(e->h, ms)) {
            MP_ERR(e, "seek failed\n");
            atomic_store(&e->seeking, false);
            atomic_store(&e->failed, true);
            goto done;
        }
        e->seek_pending = false;
        e->color_sent = false;
        if (e->gl) {
            mp_mutex_lock(&e->fq_lock);
            e->seek_t = mp_time_ns();
            e->seek_frame_logged = false;
            mp_mutex_unlock(&e->fq_lock);
            atomic_store(&e->seek_sub[0], 0);
            atomic_store(&e->seek_sub[1], 0);
            MP_INFO(e, "mpv video: the TV seeks to %.3f s\n", ms / 1e3);
        }
    }
    res = ESPLUS_AGAIN;
    if (!atomic_load(&e->ready[type]))
        goto done;
    void *h = e->h;
    atomic_fetch_add(&e->seek_sub[type], 1);
    int count = e->submitted[type]++;
    bool serial = e->serial;
    if (serial)
        e->inflight++;
    bool send_color = hi && type == ESPLUS_VIDEO && !e->color_sent;
    if (send_color)
        e->color_sent = true;
    mp_mutex_unlock(&lock);

    es_packet pkt = {
        .type = type,
        .buffer = data,
        .buffer_size = len,
        .pts = pts > 0 ? llrint(pts * 1e3) : 0,
        .duration = duration > 0 ? llrint(duration * 1e3) : 0,
    };
    es_matroska_color mc;
    if (send_color) {
        // HDR10 base (BT.2020, PQ, 10-bit 4:2:0, limited range) flagged HDR10+.
        mc = (es_matroska_color){
            .matrix_coefficients = 9, .bits_per_channel = 10,
            .chroma_subsampling_horz = 1, .chroma_subsampling_vert = 1,
            .range = 1, .transfer_characteristics = 16, .primaries = 9,
            .max_cll = hi->max_cll, .max_fall = hi->max_fall,
            .rx = 0.708, .ry = 0.292, .gx = 0.170, .gy = 0.797,
            .bx = 0.131, .by = 0.046, .wx = 0.3127, .wy = 0.3290,
            .luminance_max = hi->lum_max > 0 ? hi->lum_max : 1000,
            .luminance_min = hi->lum_max > 0 ? hi->lum_min : 0.005,
            .is_hdr10p = 1,
        };
        pkt.matroska_color = &mc;
        MP_INFO(e, "HDR10+: colour info to the TV with the HDR10+ flag (mastering %.0f / %.4f "
                "nits, MaxCLL %u, MaxFALL %u)\n", mc.luminance_max, mc.luminance_min,
                mc.max_cll, mc.max_fall);
    }
    if (hi && hi->t35 && hi->t35_len > 0) {
        pkt.hdr10p = (void *)hi->t35;
        pkt.hdr10p_size = hi->t35_len;
    }
    int64_t t0 = mp_time_ns();
    int r = fn.submit_packet(h, &pkt);
    int64_t took = mp_time_ns() - t0;
    if (serial) {
        mp_mutex_lock(&lock);
        e->inflight--;
        mp_mutex_unlock(&lock);
    }
    if (count < 3 || took > MP_TIME_MS_TO_NS(100))
        MP_VERBOSE(e, "submit %s %d bytes pts %.3f -> %d in %.1f ms\n",
                   type ? "video" : "audio", len, pts, r, took / 1e6);
    if (r == SUBMIT_SUCCESS)
        return ESPLUS_OK;
    if (r == SUBMIT_FULL || r == 0)
        return ESPLUS_AGAIN;
    MP_ERR(e, "submit_packet(%s) -> %d\n", type ? "video" : "audio", r);
    return ESPLUS_ERROR;
done:
    mp_mutex_unlock(&lock);
    return res;
}

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration)
{
    return submit_ex(e, type, data, len, pts, duration, NULL);
}

enum esplus_submit esplus_submit_hdr(struct esplus *e, const void *data, int len,
                                     double pts, double duration,
                                     const struct esplus_hdr_info *hi)
{
    return submit_ex(e, ESPLUS_VIDEO, data, len, pts, duration, hi);
}

void esplus_submit_eos(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    if (e->h && e->configured[type] && atomic_load(&e->ready[type]))
        fn.submit_eos_packet(e->h, type);
    mp_mutex_unlock(&lock);
}

void esplus_flush(struct esplus *e, enum esplus_stream type)
{
    mp_mutex_lock(&lock);
    if (e->h && e->prepared)
        e->seek_pending = true;
    else if (e->h && e->preparing)
        e->seek_after_prepare = true;
    atomic_store(&e->eos_seen, false);
    if (e->gl)
        gl_drop_queue(e, true);
    mp_mutex_unlock(&lock);
}

void esplus_play(struct esplus *e, bool play)
{
    mp_mutex_lock(&lock);
    e->play = play;
    advance(e);
    mp_mutex_unlock(&lock);
}

void esplus_pause(struct esplus *e, bool paused)
{
    mp_mutex_lock(&lock);
    if (e->paused != paused && e->started) {
        if (paused ? fn.pause(e->h) : fn.resume(e->h))
            MP_WARN(e, "%s failed\n", paused ? "pause" : "resume");
    }
    e->paused = paused;
    mp_mutex_unlock(&lock);
}

bool esplus_started(struct esplus *e)
{
    mp_mutex_lock(&lock);
    bool r = e->started;
    mp_mutex_unlock(&lock);
    return r;
}

double esplus_time(struct esplus *e)
{
    double t = MP_NOPTS_VALUE;
    mp_mutex_lock(&lock);
    uint64_t ms;
    if (e->h && e->started && !fn.get_playing_time(e->h, &ms))
        t = ms / 1e3;
    probe_report(e);
    mp_mutex_unlock(&lock);
    return t;
}
