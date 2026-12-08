/*
 * Dolby Vision RPU -> HDR10+ SEI for the Tizen esplusplayer (probe).
 *
 * The RPU is parsed by FFmpeg's own parser (libavcodec/dovi_rpudec.c, linked
 * statically). Its context struct is internal: the layout below is FFmpeg
 * 9.1's libavcodec/dovi_rpu.h, built only from public types, and the context
 * is allocated with generous slack.
 */

#include <math.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavutil/dovi_meta.h>
#include <libavutil/hdr_dynamic_metadata.h>
#include <libavutil/mem.h>

#include "common/common.h"
#include "common/msg.h"
#include "osdep/timer.h"
#include "mpv_talloc.h"

#include "tizen_esplus.h"
#include "tizen_hdr10plus.h"

typedef struct {
    AVDOVIDmData dm_static[7];
    AVDOVIDmData dm_dynamic[25];
    int num_static;
    int num_dynamic;
} nv_DOVIExt;

typedef struct {
    void *logctx;
    int enable;
    AVDOVIDecoderConfigurationRecord cfg;
    AVDOVIRpuDataHeader header;
    const AVDOVIDataMapping *mapping;
    const AVDOVIColorMetadata *color;
    nv_DOVIExt *ext_blocks;
    AVDOVIColorMetadata *dm;
    AVDOVIDataMapping *vdr[16];
    uint8_t *rpu_buf;
    unsigned rpu_buf_sz;
} nv_DOVIContext;

int ff_dovi_rpu_parse(nv_DOVIContext *s, const uint8_t *rpu, size_t rpu_size,
                      int err_recognition);
int ff_dovi_get_metadata(nv_DOVIContext *s, AVDOVIMetadata **out_metadata);
void ff_dovi_ctx_unref(nv_DOVIContext *s);

#define CTX_SLACK 4096

struct esplus_hdr10p {
    struct mp_log *log;
    nv_DOVIContext *dovi;   // CTX_SLACK bytes, zeroed
    uint8_t *rbsp;          // unescaped RPU
    int rbsp_cap;
    uint8_t *out;           // the access unit with the SEI
    int out_cap;
    int dv_profile;
    // stats
    int n_au, n_rpu, n_sei, n_fail, n_norpu, n_native;
    int tot_au, tot_native;
    int64_t t_log;
    bool logged_first, logged_l6, logged_native, logged_ours;
    double last_min, last_avg, last_max;
    // The last picture's HDR10+ as ITU-T T.35 bytes (for the packet field) and
    // the static values (level 6) for the TV's colour info.
    uint8_t t35[256];
    int t35_len;
    double lum_max, lum_min;
    unsigned max_cll, max_fall;
};

static double pq_nits(int code)
{
    const double m1 = 0.1593017578125, m2 = 78.84375;
    const double c1 = 0.8359375, c2 = 18.8515625, c3 = 18.6875;
    double e = MPCLAMP(code, 0, 4095) / 4095.0;
    double p = pow(e, 1.0 / m2);
    double num = MPMAX(p - c1, 0.0), den = c2 - c3 * p;
    if (den <= 0)
        return 10000;
    return 10000 * pow(num / den, 1.0 / m1);
}

struct esplus_hdr10p *esplus_hdr10p_new(struct mp_log *log, int dv_profile)
{
    struct esplus_hdr10p *h = talloc_zero(NULL, struct esplus_hdr10p);
    h->log = mp_log_new(h, log, "hdr10+");
    h->dovi = av_mallocz(sizeof(nv_DOVIContext) + CTX_SLACK);
    if (!h->dovi) {
        talloc_free(h);
        return NULL;
    }
    h->dv_profile = dv_profile;
    h->t_log = mp_time_ns();
    mp_info(h->log, "Dolby Vision profile %d: HDR10+ metadata from its brightness data "
            "goes to the TV (probe; the TV's HDR10+ badge tells whether it is used)\n",
            dv_profile);
    return h;
}

void esplus_hdr10p_free(struct esplus_hdr10p *h)
{
    if (!h)
        return;
    mp_info(h->log, "done: %d pictures, %d with Dolby Vision data, %d HDR10+ added, "
            "%d unreadable, %d without RPU, %d with the file's own HDR10+ "
            "(whole file so far: %d of %d pictures had their own HDR10+)\n",
            h->n_au, h->n_rpu, h->n_sei, h->n_fail, h->n_norpu, h->n_native,
            h->tot_native, h->tot_au);
    ff_dovi_ctx_unref(h->dovi);
    av_free(h->dovi);
    av_free(h->rbsp);
    av_free(h->out);
    talloc_free(h);
}

static bool grow(uint8_t **p, int *cap, int need)
{
    if (need <= *cap)
        return true;
    int nc = MPMAX(need, *cap * 2);
    uint8_t *n = av_realloc(*p, nc);
    if (!n)
        return false;
    *p = n;
    *cap = nc;
    return true;
}

// Next Annex B start code at or after i: its first byte, or len. *sc = its length.
static int find_sc(const uint8_t *b, int len, int i, int *sc)
{
    for (; i + 3 <= len; i++) {
        if (b[i] == 0 && b[i + 1] == 0) {
            if (b[i + 2] == 1) {
                *sc = 3;
                return i;
            }
            if (i + 4 <= len && b[i + 2] == 0 && b[i + 3] == 1) {
                *sc = 4;
                return i;
            }
        }
    }
    *sc = 0;
    return len;
}

// HDR10+ (ST 2094-40, one window) from DV level 1, in the shape of the
// HDR10+ the TV shows its badge for (the file's own SEI in imMortal's
// Interstellar, S95C 2026-12-08): targeted display 500 nits, a tone-mapping
// curve (knee 0/0, nine straight-line anchors) and the 99.98 % value in the
// second percentile slot (labelled 5 %). Also keeps the T.35 bytes (h->t35)
// for the packet's own HDR10+ field.
static int make_sei(struct esplus_hdr10p *h, const AVDOVIDmLevel1 *l1,
                    uint8_t *sei, int cap)
{
    size_t sz = 0;
    AVDynamicHDRPlus *d = av_dynamic_hdr_plus_alloc(&sz);
    if (!d)
        return -1;
    double mn = pq_nits(l1->min_pq), av = pq_nits(l1->avg_pq), mx = pq_nits(l1->max_pq);
    h->last_min = mn; h->last_avg = av; h->last_max = mx;
    d->itu_t_t35_country_code = 0xB5;
    d->application_version = 1;
    d->num_windows = 1;
    d->targeted_system_display_maximum_luminance = (AVRational){500, 1};
    AVHDRPlusColorTransformParams *w = &d->params[0];
    int vmax = MPCLAMP(lrint(mx * 10), 0, 100000);
    for (int i = 0; i < 3; i++)
        w->maxscl[i] = (AVRational){vmax, 100000};
    w->average_maxrgb = (AVRational){MPCLAMP(lrint(av * 10), 0, 100000), 100000};
    static const uint8_t pct[9] = {1, 5, 10, 25, 50, 75, 90, 95, 99};
    w->num_distribution_maxrgb_percentiles = 9;
    for (int i = 0; i < 9; i++) {
        // A shape in PQ through min (0 %), average (50 %) and max (100 %).
        double q, f = pct[i] / 100.0;
        if (f <= 0.5)
            q = l1->min_pq + (l1->avg_pq - l1->min_pq) * (f / 0.5);
        else
            q = l1->avg_pq + (l1->max_pq - l1->avg_pq) * pow((f - 0.5) / 0.5, 2);
        w->distribution_maxrgb[i].percentage = pct[i];
        w->distribution_maxrgb[i].percentile =
            (AVRational){MPCLAMP(lrint(pq_nits(lrint(q)) * 10), 0, 100000), 100000};
    }
    // The HDR10+ convention: slot 1 (labelled 5 %) carries the 99.98 % value.
    w->distribution_maxrgb[1].percentile = (AVRational){vmax, 100000};
    w->fraction_bright_pixels = (AVRational){0, 1};
    w->tone_mapping_flag = 1;
    w->knee_point_x = (AVRational){0, 4095};
    w->knee_point_y = (AVRational){0, 4095};
    w->num_bezier_curve_anchors = 9;
    static const int anchors[9] = {102, 205, 307, 410, 512, 614, 717, 819, 922};
    for (int i = 0; i < 9; i++)
        w->bezier_curve_anchors[i] = (AVRational){anchors[i], 1023};
    w->color_saturation_mapping_flag = 0;

    uint8_t *t35 = NULL;
    size_t n = 0;
    int r = av_dynamic_hdr_plus_to_t35(d, &t35, &n);
    av_free(d);
    if (r < 0 || !t35)
        return -1;

    // sei_message: payloadType 4 (user_data_registered_itu_t_t35), size,
    // T.35 header (USA, Samsung, HDR10+ application 4), then the payload.
    static const uint8_t hdr[6] = {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04};
    int psize = 6 + (int)n;
    uint8_t raw[1100];
    int k = 0;
    raw[k++] = 4;
    for (int s = psize; ; s -= 255) {
        if (s >= 255) {
            raw[k++] = 255;
        } else {
            raw[k++] = s;
            break;
        }
    }
    if (k + psize + 1 > (int)sizeof(raw)) {
        av_free(t35);
        return -1;
    }
    memcpy(raw + k, hdr, 6);
    memcpy(raw + k + 6, t35, n);
    if (psize <= (int)sizeof(h->t35)) {
        memcpy(h->t35, raw + k, psize);
        h->t35_len = psize;
    }
    k += psize;
    raw[k++] = 0x80;   // rbsp_trailing_bits
    av_free(t35);

    // NAL: prefix SEI (type 39), then the RBSP with emulation prevention.
    int o = 0, zeros = 0;
    if (cap < 2 + k * 3 / 2 + 2)
        return -1;
    sei[o++] = 39 << 1;
    sei[o++] = 1;
    for (int i = 0; i < k; i++) {
        if (zeros >= 2 && raw[i] <= 3) {
            sei[o++] = 3;
            zeros = 0;
        }
        sei[o++] = raw[i];
        zeros = raw[i] ? 0 : zeros + 1;
    }
    return o;
}

// A whole NAL as hex, for comparing the file's own HDR10+ SEI with ours.
static void log_hex(struct esplus_hdr10p *h, const char *what, const uint8_t *b, int n)
{
    char s[3 * 256 + 1];
    int m = MPMIN(n, 256), o = 0;
    for (int k = 0; k < m; k++)
        o += snprintf(s + o, sizeof(s) - o, "%02x%s", b[k], k + 1 < m ? " " : "");
    mp_info(h->log, "%s (%d bytes%s): %s\n", what, n, n > m ? ", first 256" : "", s);
}

// A prefix SEI NAL carrying HDR10+: user_data_registered_itu_t_t35 with
// USA / Samsung / provider code 1 / application 4.
static bool is_hdr10p_sei(const uint8_t *nal, int n)
{
    static const uint8_t id[6] = {0xB5, 0x00, 0x3C, 0x00, 0x01, 0x04};
    if (n < 10 || ((nal[0] >> 1) & 0x3f) != 39)
        return false;
    for (int k = 2; k + 6 <= n && k < 16; k++) {
        if (!memcmp(nal + k, id, 6))
            return true;
    }
    return false;
}

const uint8_t *esplus_hdr10p_apply(struct esplus_hdr10p *h, const uint8_t *in,
                                   int len, int *out_len, struct esplus_hdr_info *hi)
{
    *out_len = len;
    if (hi)
        *hi = (struct esplus_hdr_info){0};
    if (!h || !in || len < 8)
        return in;
    h->n_au++;
    h->tot_au++;
    int rpu_at = -1, rpu_end = 0, vcl_at = -1, sc;
    int nat_at = -1, nat_end = 0;
    int i = find_sc(in, len, 0, &sc);
    while (i < len) {
        int ps = i + sc;
        int next = find_sc(in, len, ps, &sc);
        if (ps < len) {
            int type = (in[ps] >> 1) & 0x3f;
            if (type == 62 && rpu_at < 0) {
                rpu_at = ps;
                rpu_end = next;
            }
            if (type == 39 && nat_at < 0 && vcl_at < 0 && is_hdr10p_sei(in + ps, next - ps)) {
                nat_at = ps;
                nat_end = next;
            }
            if (type < 32 && vcl_at < 0)
                vcl_at = i;
        }
        i = next;
    }
    if (nat_at >= 0) {
        h->n_native++;
        h->tot_native++;
        while (nat_end > nat_at && in[nat_end - 1] == 0)
            nat_end--;
        if (!h->logged_native) {
            h->logged_native = true;
            mp_info(h->log, "the file has its own HDR10+ (picture %d): kept as it is, "
                    "ours is not added where it is present\n", h->tot_au);
            log_hex(h, "the file's own HDR10+ SEI", in + nat_at, nat_end - nat_at);
        }
    }

    int64_t now = mp_time_ns();
    if (now - h->t_log >= MP_TIME_S_TO_NS(10)) {
        mp_info(h->log, "%d pictures in 10 s: %d with Dolby Vision data, %d HDR10+ added, "
                "%d unreadable, %d without RPU, %d with the file's own HDR10+; "
                "scene now min %.3f / avg %.0f / max %.0f nits\n",
                h->n_au, h->n_rpu, h->n_sei, h->n_fail, h->n_norpu, h->n_native,
                h->last_min, h->last_avg, h->last_max);
        h->n_au = h->n_rpu = h->n_sei = h->n_fail = h->n_norpu = h->n_native = 0;
        h->t_log = now;
    }

    if (rpu_at < 0 || vcl_at < 0) {
        h->n_norpu++;
        if (!h->logged_first && h->n_norpu == 50) {
            mp_warn(h->log, "no Dolby Vision RPU in the first 50 pictures (it may be in a "
                    "separate enhancement-layer track): nothing to convert\n");
        }
        return in;
    }
    h->n_rpu++;
    while (rpu_end > rpu_at && in[rpu_end - 1] == 0)
        rpu_end--;

    // Unescape the RPU payload (after its 2-byte NAL header).
    int n = rpu_end - (rpu_at + 2);
    if (n < 5 || !grow(&h->rbsp, &h->rbsp_cap, n + AV_INPUT_BUFFER_PADDING_SIZE)) {
        h->n_fail++;
        return in;
    }
    int o = 0, zeros = 0;
    for (int k = rpu_at + 2; k < rpu_end; k++) {
        if (zeros >= 2 && in[k] == 3) {
            zeros = 0;
            continue;
        }
        h->rbsp[o++] = in[k];
        zeros = in[k] ? 0 : zeros + 1;
    }
    memset(h->rbsp + o, 0, AV_INPUT_BUFFER_PADDING_SIZE);

    AVDOVIMetadata *md = NULL;
    if (ff_dovi_rpu_parse(h->dovi, h->rbsp, o, 0) < 0 ||
        ff_dovi_get_metadata(h->dovi, &md) <= 0 || !md) {
        h->n_fail++;
        if (h->n_fail == 1)
            mp_warn(h->log, "an RPU could not be read (%d bytes)\n", o);
        return in;
    }
    AVDOVIDmData *l1 = av_dovi_find_level(md, 1);
    AVDOVIDmData *l6 = av_dovi_find_level(md, 6);
    if (l6 && !h->logged_l6) {
        mp_info(h->log, "static (level 6): mastering %u / %.4f nits, MaxCLL %u, MaxFALL %u\n",
                l6->l6.max_luminance, l6->l6.min_luminance / 10000.0,
                l6->l6.max_cll, l6->l6.max_fall);
        h->logged_l6 = true;
        h->lum_max = l6->l6.max_luminance;
        h->lum_min = l6->l6.min_luminance / 10000.0;
        h->max_cll = l6->l6.max_cll;
        h->max_fall = l6->l6.max_fall;
    }
    if (!l1) {
        av_free(md);
        h->n_fail++;
        return in;
    }
    AVDOVIDmLevel1 v = l1->l1;
    av_free(md);

    uint8_t sei[1700];
    int sl = make_sei(h, &v, sei, sizeof(sei));
    if (sl <= 0) {
        h->n_fail++;
        return in;
    }
    if (!h->logged_ours) {
        h->logged_ours = true;
        log_hex(h, "our HDR10+ SEI (from the Dolby Vision data of the first picture that has it)", sei, sl);
    }
    if (nat_at >= 0)
        return in;   // the file's own HDR10+ goes to the TV untouched
    if (!grow(&h->out, &h->out_cap, len + sl + 4)) {
        h->n_fail++;
        return in;
    }
    memcpy(h->out, in, vcl_at);
    static const uint8_t sc4[4] = {0, 0, 0, 1};
    memcpy(h->out + vcl_at, sc4, 4);
    memcpy(h->out + vcl_at + 4, sei, sl);
    memcpy(h->out + vcl_at + 4 + sl, in + vcl_at, len - vcl_at);
    *out_len = len + 4 + sl;
    h->n_sei++;
    // The same HDR10+ through the packet's own HDR10+ field too.
    if (hi && h->t35_len > 0) {
        hi->t35 = h->t35;
        hi->t35_len = h->t35_len;
        hi->lum_max = h->lum_max;
        hi->lum_min = h->lum_min;
        hi->max_cll = h->max_cll;
        hi->max_fall = h->max_fall;
    }
    if (!h->logged_first) {
        h->logged_first = true;
        mp_info(h->log, "first HDR10+ added: scene min %.3f / avg %.0f / max %.0f nits "
                "(DV level 1 PQ %u / %u / %u), SEI %d bytes, also as the packet's HDR10+ "
                "(%d bytes T.35)\n",
                h->last_min, h->last_avg, h->last_max, v.min_pq, v.avg_pq, v.max_pq, sl,
                h->t35_len);
    }
    return h->out;
}
