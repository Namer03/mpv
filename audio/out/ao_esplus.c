#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "audio/aframe.h"
#include "audio/format.h"
#include "common/common.h"
#include "common/msg.h"
#include "video/out/tizen_esplus.h"
#include "ao.h"
#include "internal.h"

#define BUFFER_SECS 0.5
#define MAX_QUEUED 4

struct priv {
    struct esplus *esplus;
    struct mp_aframe *queue[MAX_QUEUED];
    int num_queued;
    double start_pts;
    double end_pts;
    bool playing;
};

static void wakeup(void *ctx)
{
    ao_wakeup(ctx);
}

static double frame_secs(struct ao *ao, struct mp_aframe *f)
{
    return mp_aframe_get_size(f) / (double)ao->samplerate;
}

static void drain_queue(struct ao *ao)
{
    struct priv *p = ao->priv;

    while (p->num_queued) {
        struct mp_aframe *f = p->queue[0];
        double pts = mp_aframe_get_pts(f);
        double len = frame_secs(ao, f);
        uint8_t **data = mp_aframe_get_data_ro(f);
        int bytes = mp_aframe_get_size(f) * ao->sstride;
        enum esplus_submit r = esplus_submit(p->esplus, ESPLUS_AUDIO, data[0], bytes,
                                             pts, len);
        if (r == ESPLUS_AGAIN)
            return;
        if (r == ESPLUS_OK && pts != MP_NOPTS_VALUE) {
            if (p->start_pts == MP_NOPTS_VALUE)
                p->start_pts = pts;
            p->end_pts = pts + len;
        }
        talloc_free(f);
        memmove(&p->queue[0], &p->queue[1], --p->num_queued * sizeof(p->queue[0]));
    }
}

static void clear_queue(struct priv *p)
{
    for (int n = 0; n < p->num_queued; n++)
        talloc_free(p->queue[n]);
    p->num_queued = 0;
}

static int init(struct ao *ao)
{
    struct priv *p = ao->priv;

    // MPV_ESPLUS_AUDIO=surround (Nuvio's "Surround (lossless)"): mpv decodes
    // (TrueHD and DTS-HD MA losslessly) and the TV gets up to 7.1 PCM, 24-bit
    // in 32, at the track's own rate; anything else: stereo S16 at 48 kHz.
    const char *mode = getenv("MPV_ESPLUS_AUDIO");
    bool surround = mode && !strcmp(mode, "surround");
    int max_ch = 2, bits = 16;
    if (surround)
        esplus_audio_limits(&max_ch, &bits);
    // The track's own rate until the ladder's last step (stereo S16 at 48 kHz,
    // what always worked).
    int rate = ao->samplerate;
    bool last_step = max_ch == 2 && bits == 16;
    if (!surround || last_step || (rate != 44100 && rate != 48000 && rate != 96000))
        rate = 48000;

    struct mp_chmap_sel sel = {0};
    static const char *const maps[] = {"7.1", "5.1(side)", "5.1"};
    for (int n = 0; n < MP_ARRAY_SIZE(maps); n++) {
        struct mp_chmap m;
        if (mp_chmap_from_str(&m, bstr0(maps[n])) && m.num <= max_ch)
            mp_chmap_sel_add_map(&sel, &m);
    }
    mp_chmap_sel_add_map(&sel, &(struct mp_chmap)MP_CHMAP_INIT_STEREO);
    // Surround: the TV's output is HDMI/eARC, so multichannel is safe (mpv's
    // default audio-channels=auto-safe otherwise mixes everything to stereo).
    if (!ao_chmap_sel_adjust2(ao, &sel, &ao->channels, surround))
        return -1;
    ao->format = bits == 32 ? AF_FORMAT_S32 : AF_FORMAT_S16;
    ao->samplerate = rate;
    ao->device_buffer = BUFFER_SECS * ao->samplerate;
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;

    p->esplus = esplus_get(ao->log);
    if (!p->esplus)
        return -1;
    esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, wakeup, ao);
    bool ok = esplus_audio_open(p->esplus, ao->samplerate, ao->channels.num, bits);
    if (!ok && (ao->channels.num > 2 || bits != 16 || rate != 48000)) {
        // Refused at once (not at prepare): plain stereo as before.
        MP_WARN(ao, "the TV refused %d channels %d-bit %d Hz: stereo 16-bit 48 kHz\n",
                ao->channels.num, bits, rate);
        ao->channels = (struct mp_chmap)MP_CHMAP_INIT_STEREO;
        ao->format = AF_FORMAT_S16;
        ao->samplerate = 48000;
        ao->device_buffer = BUFFER_SECS * ao->samplerate;
        ok = esplus_audio_open(p->esplus, 48000, 2, 16);
    }
    if (!ok) {
        esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, NULL, NULL);
        esplus_put(p->esplus);
        p->esplus = NULL;
        return -1;
    }
    return 0;
}

static void uninit(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    if (!p->esplus)
        return;
    esplus_set_wakeup(p->esplus, ESPLUS_AUDIO, NULL, NULL);
    esplus_close(p->esplus, ESPLUS_AUDIO);
    esplus_put(p->esplus);
}

static void reset(struct ao *ao)
{
    struct priv *p = ao->priv;

    clear_queue(p);
    p->start_pts = p->end_pts = MP_NOPTS_VALUE;
    p->playing = false;
    esplus_flush(p->esplus, ESPLUS_AUDIO);
}

static void start(struct ao *ao)
{
    struct priv *p = ao->priv;

    p->playing = true;
    // mpv calls start() only when not paused. ao_reset() (every seek) clears
    // buffer.c's hw_paused without calling set_pause(false), so a seek made
    // while paused (Nuvio pauses while scrubbing) left esplusplayer paused:
    // the unpause after it came here, not to set_pause, and the picture
    // stayed frozen until pause/play was pressed again (S95C 07/12/2026).
    esplus_pause(p->esplus, false);
    esplus_play(p->esplus, true);
}

static bool set_pause(struct ao *ao, bool paused)
{
    struct priv *p = ao->priv;

    esplus_pause(p->esplus, paused);
    return true;
}

static bool audio_write(struct ao *ao, void **data, int samples)
{
    struct priv *p = ao->priv;

    struct mp_aframe *f = data[0];
    if (!f || p->num_queued == MAX_QUEUED)
        return false;
    p->queue[p->num_queued++] = mp_aframe_new_ref(f);
    drain_queue(ao);
    return true;
}

static void get_state(struct ao *ao, struct mp_pcm_state *state)
{
    struct priv *p = ao->priv;

    drain_queue(ao);
    esplus_poll(p->esplus);

    double queued = 0;
    for (int n = 0; n < p->num_queued; n++)
        queued += frame_secs(ao, p->queue[n]);
    if (p->end_pts != MP_NOPTS_VALUE) {
        double now = esplus_time(p->esplus);
        if (now == MP_NOPTS_VALUE)
            now = p->start_pts;
        queued += MPMAX(0, p->end_pts - now);
    }

    state->delay = queued;
    state->queued_samples = lrint(queued * ao->samplerate);
    state->free_samples = p->num_queued ? 0 :
        MPMAX(0, ao->device_buffer - state->queued_samples);
    state->playing = p->playing &&
        (queued > 0.005 || !esplus_started(p->esplus));
}

const struct ao_driver audio_out_esplus = {
    .description = "Tizen esplusplayer",
    .name = "esplus",
    .write_frames = true,
    .init = init,
    .uninit = uninit,
    .reset = reset,
    .start = start,
    .set_pause = set_pause,
    .write = audio_write,
    .get_state = get_state,
    .priv_size = sizeof(struct priv),
};
