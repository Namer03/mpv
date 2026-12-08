#include <math.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavcodec/bsf.h>

#include "common/av_common.h"
#include "common/common.h"
#include "common/msg.h"
#include "demux/packet.h"
#include "demux/stheader.h"
#include "filters/f_decoder_wrapper.h"
#include "filters/filter_internal.h"
#include "video/hwdec.h"
#include "video/mp_image.h"
#include "video/out/tizen_esplus.h"
#include "video/out/tizen_hdr10plus.h"

#define REORDER_DEPTH 8

struct priv {
    struct mp_decoder public;
    struct mp_log *log;
    struct mp_codec_params *codec;
    struct esplus *esplus;
    struct mp_image_params params;
    AVBSFContext *bsf;
    AVPacket *in, *out;
    struct demux_packet *held;
    double pending[REORDER_DEPTH + 1];
    int num_pending;
    bool need_keyframe;
    bool eof;
    // mpv draws the video (MPV_ESPLUS_VIDEO=gl): the TV player's decoded
    // frames are output instead of placeholders for the video plane.
    bool gl;
    // The TV's frames come as NV12 copies in mpv's memory (esplus_gl_copy):
    // output as plain software frames, uploaded by mpv's renderer.
    bool glcopy;
    bool eos_sent;
    // mpv draws the video: one black stand-in picture at the first packet's
    // time after setup and after each seek. mpv starts its audio only once it
    // has a picture, and the TV finishes setting up only once it has audio
    // (S95C: "mpv draws" hung at prepare, 2026-12-08). Pictures the TV hands
    // back at or before that time are dropped (no time going backwards).
    bool ph_due, ph_ready, ph_out;
    double ph_pts;
    // Dolby Vision -> HDR10+ (MPV_ESPLUS_HDR10PLUS=1, plane only): the bytes
    // sent for `held`, made once when it is taken, and the same HDR10+ for the
    // packet's own HDR10+ field.
    struct esplus_hdr10p *hdr10p;
    struct esplus_hdr_info hi;
    const uint8_t *send;
    int send_len;
};

static const struct {
    const char *codec;
    int mime;
    const char *bsf;
} codecs[] = {
    {"h264", 2, "h264_mp4toannexb"},
    {"hevc", 3, "hevc_mp4toannexb"},
    {"mpeg2video", 5, NULL},
    {"mpeg4", 6, NULL},
    {"vp8", 7, NULL},
    {"vp9", 8, NULL},
    {"av1", 10, NULL},
};

static void wakeup(void *ctx)
{
    mp_filter_wakeup(ctx);
}

static bool init_bsf(struct priv *p, const char *name)
{
    const AVBitStreamFilter *filter = av_bsf_get_by_name(name);
    if (!filter || av_bsf_alloc(filter, &p->bsf) < 0)
        return false;
    AVCodecParameters *par = mp_codec_params_to_av(p->codec);
    if (!par)
        return false;
    avcodec_parameters_copy(p->bsf->par_in, par);
    avcodec_parameters_free(&par);
    p->bsf->time_base_in = mp_get_codec_timebase(p->codec);
    if (av_bsf_init(p->bsf) < 0)
        return false;
    p->in = av_packet_alloc();
    p->out = av_packet_alloc();
    return p->in && p->out;
}

static bool has_iso_config(const struct mp_codec_params *c)
{
    const uint8_t *d = c->extradata;
    int size = c->extradata_size;
    if (!size && c->lav_codecpar) {
        d = c->lav_codecpar->extradata;
        size = c->lav_codecpar->extradata_size;
    }
    return d && size >= 4 && d[0] == 1;
}

static bool convert(struct priv *p, struct demux_packet *pkt)
{
    av_packet_unref(p->out);
    if (!p->bsf)
        return true;
    mp_set_av_packet(p->in, pkt, &p->bsf->time_base_in);
    AVPacket *ref = av_packet_clone(p->in);
    mp_set_av_packet(p->in, NULL, NULL);
    bool ok = ref && av_bsf_send_packet(p->bsf, ref) >= 0 &&
              av_bsf_receive_packet(p->bsf, p->out) >= 0;
    av_packet_free(&ref);
    return ok;
}

// The bytes for a packet just taken (after convert): with HDR10+ on, the
// access unit with its HDR10+ SEI.
static void take(struct priv *p, struct demux_packet *pkt)
{
    p->send = p->bsf ? p->out->data : pkt->buffer;
    p->send_len = p->bsf ? p->out->size : pkt->len;
    p->hi = (struct esplus_hdr_info){0};
    if (p->hdr10p)
        p->send = esplus_hdr10p_apply(p->hdr10p, p->send, p->send_len, &p->send_len, &p->hi);
}

static enum esplus_submit submit(struct priv *p, struct demux_packet *pkt)
{
    const void *data = p->send;
    int len = p->send_len;
    double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
    if (p->hi.t35)
        return esplus_submit_hdr(p->esplus, data, len, pts, pkt->duration, &p->hi);
    return esplus_submit(p->esplus, ESPLUS_VIDEO, data, len, pts, pkt->duration);
}

static void release(void *arg)
{
}

static void emit(struct mp_filter *f)
{
    struct priv *p = f->priv;

    int best = 0;
    for (int n = 1; n < p->num_pending; n++) {
        if (p->pending[n] < p->pending[best])
            best = n;
    }
    double pts = p->pending[best];
    p->pending[best] = p->pending[--p->num_pending];

    struct mp_image t = {0};
    mp_image_set_params(&t, &p->params);
    t.planes[3] = (void *)p->esplus;
    struct mp_image *mpi = mp_image_new_custom_ref(&t, NULL, release);
    MP_HANDLE_OOM(mpi);
    mpi->pts = pts;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
}

static void release_gl(void *arg)
{
    struct esplus_frame *fr = arg;
    esplus_frame_release(fr);
    talloc_free(fr);
}

static void emit_gl(struct mp_filter *f, struct esplus_frame *fr)
{
    struct priv *p = f->priv;

    struct esplus_frame *keep = talloc_memdup(NULL, fr, sizeof(*fr));
    struct mp_image t = {0};
    mp_image_set_params(&t, &p->params);
    t.planes[3] = (void *)keep;
    struct mp_image *mpi = mp_image_new_custom_ref(&t, keep, release_gl);
    if (!mpi) {
        release_gl(keep);
        return;
    }
    mpi->pts = fr->pts;
    mpi->pkt_duration = fr->dur > 0 ? fr->dur : -1;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
}

// A copied frame: the TV's buffer already went back, only the copy is output.
static void emit_copy(struct mp_filter *f, struct esplus_frame *fr)
{
    struct priv *p = f->priv;

    struct mp_image *img = fr->img;
    fr->img = NULL;
    double pts = fr->pts, dur = fr->dur;
    esplus_frame_release(fr);
    struct mp_image_params par = p->params;
    par.w = MPMIN(img->w, p->params.w);
    par.h = MPMIN(img->h, p->params.h);
    mp_image_set_params(img, &par);
    img->pts = pts;
    img->pkt_duration = dur > 0 ? dur : -1;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, img));
}

// The black stand-in picture (no TV buffer: the GL mapper draws nothing new).
static void emit_placeholder(struct mp_filter *f, double pts)
{
    struct priv *p = f->priv;

    if (p->glcopy) {
        struct mp_image *img = mp_image_alloc(p->params.imgfmt, p->params.w, p->params.h);
        MP_HANDLE_OOM(img);
        mp_image_set_params(img, &p->params);
        mp_image_clear(img, 0, 0, img->w, img->h);
        img->pts = pts;
        mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, img));
        MP_VERBOSE(p, "stand-in picture at %.3f so mpv starts its audio\n", pts);
        return;
    }

    struct esplus_frame *keep = talloc_zero(NULL, struct esplus_frame);
    keep->pts = pts;
    struct mp_image t = {0};
    mp_image_set_params(&t, &p->params);
    t.planes[3] = (void *)keep;
    struct mp_image *mpi = mp_image_new_custom_ref(&t, keep, release_gl);
    if (!mpi) {
        talloc_free(keep);
        return;
    }
    mpi->pts = pts;
    mp_pin_in_write(f->ppins[1], MAKE_FRAME(MP_FRAME_VIDEO, mpi));
    MP_VERBOSE(p, "stand-in picture at %.3f so mpv starts its audio\n", pts);
}

// Feed packets whenever the TV takes them (its buffer says when it is full),
// and output each frame it hands back as mpv asks for one.
static void process_gl(struct mp_filter *f)
{
    struct priv *p = f->priv;

    esplus_poll(p->esplus);

    if (mp_pin_in_needs_data(f->ppins[1])) {
        struct esplus_frame fr;
        if (p->ph_ready) {
            p->ph_ready = false;
            p->ph_out = true;
            emit_placeholder(f, p->ph_pts);
            mp_filter_internal_mark_progress(f);
        } else if (esplus_frame_pop(p->esplus, &fr)) {
            if (p->ph_out && fr.pts <= p->ph_pts) {
                esplus_frame_release(&fr);   // at or before the stand-in's time
                mp_filter_internal_mark_progress(f);
            } else {
                p->ph_out = false;
                if (fr.img) {
                    emit_copy(f, &fr);
                } else if (p->glcopy) {
                    esplus_frame_release(&fr);   // not copied: never in place
                    mp_filter_internal_mark_progress(f);
                } else {
                    emit_gl(f, &fr);
                }
            }
        } else if (p->eos_sent && esplus_video_eos(p->esplus)) {
            p->eos_sent = false;
            mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
            return;
        }
    }

    if (p->eof) {
        p->eof = false;
        p->eos_sent = true;
        esplus_submit_eos(p->esplus, ESPLUS_VIDEO);
        return;
    }
    if (p->eos_sent)
        return;

    if (!p->held) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        if (frame.type == MP_FRAME_NONE)
            return;
        if (frame.type == MP_FRAME_EOF) {
            p->eof = true;
            mp_filter_internal_mark_progress(f);
            return;
        }
        if (frame.type != MP_FRAME_PACKET) {
            MP_ERR(p, "unexpected frame type\n");
            mp_frame_unref(&frame);
            return;
        }
        struct demux_packet *pkt = frame.data;
        if (p->need_keyframe && !pkt->keyframe) {
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->need_keyframe = false;
        if (!convert(p, pkt)) {
            MP_WARN(p, "bitstream conversion failed, dropping packet\n");
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->held = pkt;
        take(p, pkt);
        if (p->ph_due) {
            double pts = pkt->pts != MP_NOPTS_VALUE ? pkt->pts : pkt->dts;
            p->ph_due = false;
            if (pts != MP_NOPTS_VALUE) {
                p->ph_pts = pts;
                p->ph_ready = true;
                mp_filter_internal_mark_progress(f);
            }
        }
    }

    switch (submit(p, p->held)) {
    case ESPLUS_AGAIN:
        return;
    case ESPLUS_ERROR:
        mp_filter_internal_mark_failed(f);
        return;
    case ESPLUS_OK:
        break;
    }
    TA_FREEP(&p->held);
    mp_filter_internal_mark_progress(f);
}

static void process(struct mp_filter *f)
{
    struct priv *p = f->priv;

    if (p->gl) {
        process_gl(f);
        return;
    }

    esplus_poll(p->esplus);

    if (!mp_pin_in_needs_data(f->ppins[1]))
        return;

    if (p->num_pending > REORDER_DEPTH || (p->eof && p->num_pending)) {
        emit(f);
        return;
    }

    if (p->eof) {
        p->eof = false;
        esplus_submit_eos(p->esplus, ESPLUS_VIDEO);
        mp_pin_in_write(f->ppins[1], MP_EOF_FRAME);
        return;
    }

    if (!p->held) {
        struct mp_frame frame = mp_pin_out_read(f->ppins[0]);
        if (frame.type == MP_FRAME_NONE)
            return;
        if (frame.type == MP_FRAME_EOF) {
            p->eof = true;
            mp_filter_internal_mark_progress(f);
            return;
        }
        if (frame.type != MP_FRAME_PACKET) {
            MP_ERR(p, "unexpected frame type\n");
            mp_frame_unref(&frame);
            return;
        }
        struct demux_packet *pkt = frame.data;
        if (p->need_keyframe && !pkt->keyframe) {
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->need_keyframe = false;
        if (!convert(p, pkt)) {
            MP_WARN(p, "bitstream conversion failed, dropping packet\n");
            talloc_free(pkt);
            mp_filter_internal_mark_progress(f);
            return;
        }
        p->held = pkt;
        take(p, pkt);
    }

    switch (submit(p, p->held)) {
    case ESPLUS_AGAIN:
        return;
    case ESPLUS_ERROR:
        mp_filter_internal_mark_failed(f);
        return;
    case ESPLUS_OK:
        break;
    }
    double pts = p->held->pts != MP_NOPTS_VALUE ? p->held->pts : p->held->dts;
    if (pts != MP_NOPTS_VALUE)
        p->pending[p->num_pending++] = pts;
    TA_FREEP(&p->held);
    mp_filter_internal_mark_progress(f);
}

// While the stand-in is the only picture out, nothing else comes until mpv
// starts its audio (the TV hands back pictures only after it has audio). mpv
// normally waits for a second picture before it sets up its video output, so
// say the output is stalled: it then starts with the one picture it has, as it
// does for MediaCodec. Without this the VO was never set up and "mpv draws"
// stayed black with no audio (S95C, Love is War and The Outsiders, 2026-12-08).
static int control(struct mp_filter *f, enum dec_ctrl cmd, void *arg)
{
    struct priv *p = f->priv;

    if (cmd == VDCTRL_CHECK_OUTPUT_STALLED) {
        *(bool *)arg = p->gl && p->ph_out;
        return CONTROL_TRUE;
    }
    return CONTROL_UNKNOWN;
}

static void reset(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    p->num_pending = 0;
    p->eof = false;
    p->eos_sent = false;
    p->need_keyframe = true;
    p->ph_due = p->gl;
    p->ph_ready = p->ph_out = false;
    if (p->bsf)
        av_bsf_flush(p->bsf);
    esplus_flush(p->esplus, ESPLUS_VIDEO);
}

static void destroy(struct mp_filter *f)
{
    struct priv *p = f->priv;

    TA_FREEP(&p->held);
    esplus_hdr10p_free(p->hdr10p);
    p->hdr10p = NULL;
    av_bsf_free(&p->bsf);
    av_packet_free(&p->in);
    av_packet_free(&p->out);
    if (p->esplus) {
        esplus_set_wakeup(p->esplus, ESPLUS_VIDEO, NULL, NULL);
        esplus_close(p->esplus, ESPLUS_VIDEO);
        esplus_expect(ESPLUS_VIDEO, false);
        esplus_put(p->esplus);
    }
    esplus_video_mode(-1);
}

static const struct mp_filter_info vd_esplus_filter = {
    .name = "vd_esplus",
    .priv_size = sizeof(struct priv),
    .process = process,
    .reset = reset,
    .destroy = destroy,
};

// H.264 profile_idc from the codec header (avcC or an Annex B SPS), -1 if unknown.
static int h264_profile(const struct mp_codec_params *c)
{
    const uint8_t *d = c->extradata;
    int n = c->extradata_size;
    if (!n && c->lav_codecpar) {
        d = c->lav_codecpar->extradata;
        n = c->lav_codecpar->extradata_size;
    }
    if (d && n >= 4 && d[0] == 1)
        return d[1];   // avcC: AVCProfileIndication
    for (int i = 0; d && i + 4 < n; i++) {
        if (d[i] == 0 && d[i + 1] == 0 && d[i + 2] == 1 && (d[i + 3] & 0x1f) == 7)
            return d[i + 4];
    }
    if (c->lav_codecpar && c->lav_codecpar->profile > 0)
        return c->lav_codecpar->profile & 0xff;
    return -1;
}

static struct mp_decoder *create(struct mp_filter *parent,
                                 struct mp_codec_params *codec,
                                 const char *decoder)
{
    int index = -1;
    for (int n = 0; n < MP_ARRAY_SIZE(codecs); n++) {
        if (codec->codec && strcmp(codec->codec, codecs[n].codec) == 0)
            index = n;
    }
    // A Dolby Vision enhancement layer never reaches here: f_decoder_wrapper
    // offers esplus only to tracks that are not dependent_track (upstream's
    // EL marker; KhooLy's fork used codec->dovi_layer == 2).
    if (index < 0)
        return NULL;

    // mpv decodes the video itself (FFmpeg, software) and draws it:
    //  - MPV_ESPLUS_VIDEO=soft: Nuvio reopened the file after the TV refused it
    //    ("prepare failed: the TV refused this video");
    //  - H.264 High 10 / 4:2:2 / 4:4:4 (anime "Hi10P"): Samsung's decoder does
    //    not take them (S95C 07/12/2026: prepare failed, error 0xfe6c1008).
    const char *vmode = getenv("MPV_ESPLUS_VIDEO");
    if (vmode && !strcmp(vmode, "soft")) {
        mp_info(parent->log, "esplus: %s decoded by mpv (the TV refused this video)\n",
                codec->codec);
        return NULL;
    }
    if (!strcmp(codec->codec, "h264")) {
        int prof = h264_profile(codec);
        if (prof == 110 || prof == 122 || prof == 244 || prof == 44) {
            mp_info(parent->log, "esplus: H.264 %s (profile %d): the TV does not decode "
                    "it, mpv does (software)\n",
                    prof == 110 ? "High 10 (Hi10P)" : prof == 122 ? "High 4:2:2" : "High 4:4:4",
                    prof);
            return NULL;
        }
        mp_verbose(parent->log, "esplus: H.264 profile %d\n", prof);
    }

    struct mp_stream_info *info = mp_filter_find_stream_info(parent);
    if (!info || !info->hwdec_devs)
        return NULL;

    // mpv draws the video (MPV_ESPLUS_VIDEO=gl, Nuvio's "mpv video output"):
    // SDR only. The frames come back 8-bit NV12 (S95C probe, 4K HDR10 too)
    // and mpv's GL layer has no HDR path, so HDR files stay on the plane.
    const char *vm = getenv("MPV_ESPLUS_VIDEO");
    bool gl = vm && !strcmp(vm, "gl");
    if (gl && (codec->color.transfer == PL_COLOR_TRC_PQ ||
               codec->color.transfer == PL_COLOR_TRC_HLG)) {
        mp_info(parent->log, "esplus: HDR video stays on the TV's video plane\n");
        gl = false;
    }
    if (gl) {
        struct hwdec_imgfmt_request rq = {.imgfmt = IMGFMT_ESPLUS_GL};
        hwdec_devices_request_for_img_fmt(info->hwdec_devs, &rq);
        if (!hwdec_devices_get_by_imgfmt_and_type(info->hwdec_devs, IMGFMT_ESPLUS_GL,
                                                  AV_HWDEVICE_TYPE_NONE)) {
            mp_warn(parent->log, "esplus: mpv cannot draw the TV's frames here "
                    "(no GL/EGL image support), using the video plane\n");
            gl = false;
        }
    }
    struct hwdec_imgfmt_request req = {.imgfmt = IMGFMT_ESPLUS};
    hwdec_devices_request_for_img_fmt(info->hwdec_devs, &req);
    struct esplus_sink *sink = (struct esplus_sink *)hwdec_devices_get_by_imgfmt_and_type(
        info->hwdec_devs, IMGFMT_ESPLUS, AV_HWDEVICE_TYPE_NONE);
    if (!sink)
        return NULL;

    struct mp_filter *f = mp_filter_create(parent, &vd_esplus_filter);
    if (!f)
        return NULL;
    mp_filter_add_pin(f, MP_PIN_IN, "in");
    mp_filter_add_pin(f, MP_PIN_OUT, "out");
    f->log = mp_log_new(f, parent->log, NULL);

    struct priv *p = f->priv;
    p->log = f->log;
    p->codec = codec;
    p->public.f = f;
    p->public.control = control;
    p->need_keyframe = true;

    if (codecs[index].bsf && has_iso_config(codec) && !init_bsf(p, codecs[index].bsf)) {
        MP_ERR(p, "could not set up %s\n", codecs[index].bsf);
        talloc_free(f);
        return NULL;
    }

    int w = codec->lav_codecpar && codec->lav_codecpar->width ? codec->lav_codecpar->width : codec->disp_w;
    int h = codec->lav_codecpar && codec->lav_codecpar->height ? codec->lav_codecpar->height : codec->disp_h;
    if (w <= 0 || h <= 0) {
        talloc_free(f);
        return NULL;
    }

    p->gl = gl;
    if (gl) {
        // The scale target (MPV_ESPLUS_GLBUF=scale): the picture fitted into 1080p.
        int sw = w, sh = h;
        if (sw > 1920 || sh > 1080) {
            double k = MPMIN(1920.0 / sw, 1080.0 / sh);
            sw = (int)(sw * k) & ~1;
            sh = (int)(sh * k) & ~1;
        }
        esplus_gl_size(sw, sh);
    }
    esplus_video_mode(gl);
    p->esplus = esplus_get(f->log);
    if (!p->esplus) {
        esplus_video_mode(-1);
        talloc_free(f);
        return NULL;
    }
    esplus_expect(ESPLUS_VIDEO, true);
    esplus_set_wakeup(p->esplus, ESPLUS_VIDEO, wakeup, f);

    struct esplus_video_info vi = {
        .mime = codecs[index].mime,
        .w = w,
        .h = h,
        .fps_num = codec->fps > 0 ? lrint(codec->fps * 1000) : 0,
        .fps_den = codec->fps > 0 ? 1000 : 0,
    };
    if (!p->bsf && codec->extradata_size > 0) {
        vi.codec_data = codec->extradata;
        vi.codec_data_len = codec->extradata_size;
    }
    if (!esplus_video_open(p->esplus, &vi)) {
        talloc_free(f);
        return NULL;
    }
    if (gl && !esplus_gl(p->esplus)) {
        // The player was already open on the plane (audio came first).
        MP_WARN(p, "the TV player was already set up for its video plane: "
                "mpv does not draw this video\n");
        gl = p->gl = false;
    }
    p->ph_due = gl;
    p->glcopy = gl && esplus_gl_copy(p->esplus);

    p->params = (struct mp_image_params){
        .imgfmt = p->glcopy ? IMGFMT_NV12 : gl ? IMGFMT_ESPLUS_GL : IMGFMT_ESPLUS,
        // No sub-format: mpv's autoconvert passes a hardware frame straight
        // to the VO only when (imgfmt, hw_subfmt) matches the VO's list, whose
        // sub-formats are 0; esplus-gl[nv12] went to a converter that cannot
        // handle it and the video chain died ("Cannot convert decoder/filter
        // output", S95C 2026-12-08). The GL mapper does not read it.
        .hw_subfmt = 0,
        .w = codec->disp_w > 0 ? codec->disp_w : w,
        .h = codec->disp_h > 0 ? codec->disp_h : h,
        .p_w = codec->par_w > 0 ? codec->par_w : 1,
        .p_h = codec->par_h > 0 ? codec->par_h : 1,
        .color = codec->color,
        .repr = codec->repr,
        .chroma_location = codec->chroma_location,
        .rotate = codec->rotate,
    };
    const char *h10 = getenv("MPV_ESPLUS_HDR10PLUS");
    if (!gl && index == 1 && codec->dovi && h10 && !strcmp(h10, "1")) {
        if (codec->dv_profile == 7 || codec->dv_profile == 8) {
            p->hdr10p = esplus_hdr10p_new(p->log, codec->dv_profile);
        } else {
            MP_INFO(p, "Dolby Vision profile %d: no HDR10+ from it (only profiles 7 "
                    "and 8 have an HDR10 base)\n", codec->dv_profile);
        }
    }
    if (gl)
        MP_INFO(p, "%s %dx%d decoded by the TV, drawn by mpv%s\n", codec->codec, w, h,
                p->glcopy ? " from copies of its frames" : "");
    else
        MP_VERBOSE(p, "%s %dx%d on the hardware video plane\n", codec->codec, w, h);
    return &p->public;
}

const struct mp_decoder_fns vd_esplus = {
    .create = create,
};
