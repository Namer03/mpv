#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "video/hwdec.h"

enum esplus_stream {
    ESPLUS_AUDIO = 0,
    ESPLUS_VIDEO = 1,
};

enum esplus_submit {
    ESPLUS_OK,
    ESPLUS_AGAIN,
    ESPLUS_ERROR,
};

struct esplus_video_info {
    int mime;
    int w, h;
    int fps_num, fps_den;
    const uint8_t *codec_data;
    int codec_data_len;
};

struct esplus_sink {
    struct mp_hwdec_ctx hwctx;
    struct esplus *session;
};

struct mp_log;
struct mp_image;
struct esplus;

struct esplus *esplus_get(struct mp_log *log);
void esplus_put(struct esplus *e);

void esplus_set_window(struct esplus *e, void *window, int w, int h);
void esplus_set_roi(struct esplus *e, int x, int y, int w, int h);

void esplus_expect(enum esplus_stream type, bool expected);

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info);
// bits: 16 (PCM S16LE) or 32 (PCM S32LE: 24-bit lossless audio, unpacked).
bool esplus_audio_open(struct esplus *e, int rate, int channels, int bits);
// Multichannel PCM ladder (MPV_ESPLUS_AUDIO=surround): the most channels and
// bits the TV has not refused yet in this process. A prepare that fails with
// more than stereo S16 steps it down and logs "the TV refused this audio"
// (Nuvio reopens at the same point).
void esplus_audio_limits(int *max_channels, int *bits);
void esplus_close(struct esplus *e, enum esplus_stream type);

void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx);

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration);

// HDR10+ from Dolby Vision, through the player's own HDR10+ input: each
// packet's hdr10p field (the ITU-T T.35 bytes, as a Matroska BlockAdditional;
// the library attaches them to the frame as matroska_blockadditional_info)
// and, once per setup or seek, the colour info with isHDR10p set.
struct esplus_hdr_info {
    const uint8_t *t35;     // country code 0xB5 first; NULL: none for this picture
    int t35_len;
    double lum_max, lum_min;            // mastering display, nits (0: unknown)
    unsigned max_cll, max_fall;
};
enum esplus_submit esplus_submit_hdr(struct esplus *e, const void *data, int len,
                                     double pts, double duration,
                                     const struct esplus_hdr_info *hi);
void esplus_submit_eos(struct esplus *e, enum esplus_stream type);

void esplus_flush(struct esplus *e, enum esplus_stream type);
void esplus_play(struct esplus *e, bool play);
void esplus_pause(struct esplus *e, bool paused);
void esplus_poll(struct esplus *e);
bool esplus_started(struct esplus *e);
double esplus_time(struct esplus *e);

// Decoded-frame probe (MPV_ESPLUS_DECODED): a kept frame's tbm surface for
// one GL import test on the render thread, then its result.
void *esplus_probe_take(struct esplus *e);

// mpv draws the video (MPV_ESPLUS_VIDEO=gl). A frame holds one of the TV
// player's buffers and a session reference until esplus_frame_release().
struct esplus_frame {
    struct esplus *e;
    void *pkt, *surf;   // esplusplayer packet, its tbm surface
    double pts, dur;    // seconds
    int w, h;           // surface size
    unsigned gen;
    // Copied to mpv's memory on arrival (esplus_gl_copy): pkt and surf are
    // NULL, the TV's buffer already went back. Whoever takes it sets it NULL.
    struct mp_image *img;
};
bool esplus_gl_copy(struct esplus *e);   // frames come as NV12 copies
void esplus_video_mode(int gl);   // vd_esplus: -1 the environment, 0 plane, 1 mpv draws
bool esplus_gl(struct esplus *e);
bool esplus_frame_pop(struct esplus *e, struct esplus_frame *f);
bool esplus_frame_valid(const struct esplus_frame *f);
void esplus_frame_release(struct esplus_frame *f);
bool esplus_video_eos(struct esplus *e);
void esplus_gl_size(int w, int h);   // scale target for MPV_ESPLUS_GLBUF=scale
void esplus_probe_done(struct esplus *e, const char *result);
