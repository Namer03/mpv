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
struct esplus;

struct esplus *esplus_get(struct mp_log *log);
void esplus_put(struct esplus *e);

void esplus_set_window(struct esplus *e, void *window, int w, int h);
void esplus_set_roi(struct esplus *e, int x, int y, int w, int h);

void esplus_expect(enum esplus_stream type, bool expected);

bool esplus_video_open(struct esplus *e, const struct esplus_video_info *info);
bool esplus_audio_open(struct esplus *e, int rate, int channels);
void esplus_close(struct esplus *e, enum esplus_stream type);

void esplus_set_wakeup(struct esplus *e, enum esplus_stream type,
                       void (*cb)(void *ctx), void *ctx);

enum esplus_submit esplus_submit(struct esplus *e, enum esplus_stream type,
                                 const void *data, int len, double pts,
                                 double duration);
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
void esplus_probe_done(struct esplus *e, const char *result);
