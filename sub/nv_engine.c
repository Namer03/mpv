/*
 * Nuvio subtitle engine for mpv (see nv_engine.h). Ported from NuvioLN
 * src/assrender.c: the snapshot of the lines on screen (ass_snap_build_locked),
 * the rigid sign cache (ass_rigid_*), the merge in libass's stacking order
 * (ass_frame_merge_rigid). Differences from the .tpk:
 *  - the sign cache is shared by every renderer (mpv's render-ahead workers),
 *    and its entries are reference counted, so a frame keeps what it shows;
 *  - a moving sign is cached per phase of its position (nv_layout.phases
 *    steps per pixel; 8 = libass's own step) and only moved by whole pixels:
 *    mpv's sub_bitmap has no sub-pixel offset (the .tpk draws one picture at
 *    the fraction with GL);
 *  - no Signs & Songs partner lookups (nv_sign stays as libass's rule), no
 *    kept lines, no event index: every event is checked per frame.
 */

#include "nv_engine.h"

#ifdef HAVE_NV_ENGINE

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define RIGID_CACHE_MAX 1024
#define RIGID_FRAME_MAX 128
#define RIGID_MISS_MAX 8
#define RIGID_SEEN_MAX 512
#define RIGID_ENTRY_IMGS_MAX 64
#define RIGID_ENTRY_BYTES_MAX (4u << 20)
#define SIG_CAP 16384

struct rigid_img {
    uint8_t *bitmap;            // packed: stride = w
    int x, y, w, h;             // dst in its own pass's frame
    bool soft;                  // the soft pass's (drawn k times larger)
    uint32_t color;
    uint64_t low_key;           // ass_nv_image_key's part bits
};

struct rigid_entry {
    int ref;                    // the table's + one per frame using it
    uint64_t sig, lay;
    long long ref_qx, ref_qy;   // where it was rendered, in phase steps
    unsigned tick;
    size_t bytes;
    int count;
    struct rigid_img *imgs;
};

struct nv_rigid_cache {
    pthread_mutex_t lock;
    struct rigid_entry *e[RIGID_CACHE_MAX];
    int n;
    size_t bytes, peak, max_bytes;
    unsigned tick;
    uint64_t seen[RIGID_SEEN_MAX], banned[RIGID_SEEN_MAX];
    long long retry[RIGID_SEEN_MAX];
    struct nv_stats st;
};

struct move { double x1, y1, x2, y2, t1, t2; };

struct sig_ent {
    const char *txt;
    long long start, dur;
    int ro, layer, style, ml, mr, mv, sign;
    bool ok;
    int mode;
    uint64_t sig;
    double px, py;
    struct move m;
};

struct hit {
    struct rigid_entry *en;     // holds a reference
    long long qx, qy;           // where it goes, in phase steps
    int layer, ro, mode;
};

struct miss {
    ASS_Event ev;
    uint64_t sig, key;          // the sign; the sign at this 1/8 px phase
    long long qx, qy;
    int layer, ro, mode;
};

struct item {
    uint64_t key;
    int seq;
    const ASS_Image *im;        // libass's, or NULL for a cached sign's
    const struct rigid_img *ri;
    bool soft;
    int dx, dy;
};

struct nv_engine {
    ASS_Library *lib;
    struct nv_rigid_cache *cache;
    ASS_Track *snap, *rigid;
    ASS_Event *ev;
    int ev_cap;
    ASS_Event rigid_ev;
    const ASS_Track *hdr_src;
    uint64_t hdr_key;
    int hdr_styles;
    struct sig_ent *sigs;
    int sig_n;
    int last_n_events;
    unsigned events_gen;
    struct hit hits[RIGID_FRAME_MAX + RIGID_MISS_MAX];
    int num_hits;
    struct miss misses[RIGID_MISS_MAX];
    int num_misses;
    struct item *items;
    int items_cap;
    uint64_t last_sum;
    struct nv_stats st;
};

static double now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1e3 + t.tv_nsec / 1e6;
}

static uint64_t fnv_bytes(uint64_t h, const char *p, size_t n)
{
    for (size_t i = 0; i < n; i++)
        h = (h ^ (unsigned char)p[i]) * UINT64_C(1099511628211);
    return h;
}

static uint64_t fnv_i64(uint64_t h, long long v)
{
    uint64_t u = (uint64_t)v;
    for (int i = 0; i < 8; i++) {
        h = (h ^ (u & 0xFFu)) * UINT64_C(1099511628211);
        u >>= 8;
    }
    return h;
}

/* ------------------------------------------------------------------------ */
/* The sign cache                                                           */

struct nv_rigid_cache *nv_rigid_cache_create(size_t max_bytes)
{
    struct nv_rigid_cache *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    pthread_mutex_init(&c->lock, NULL);
    c->max_bytes = max_bytes;
    return c;
}

static void entry_unref_locked(struct rigid_entry *en)
{
    if (--en->ref > 0)
        return;
    for (int i = 0; i < en->count; i++)
        free(en->imgs[i].bitmap);
    free(en->imgs);
    free(en);
}

static void evict_locked(struct nv_rigid_cache *c, int i)
{
    struct rigid_entry *en = c->e[i];
    c->bytes -= en->bytes;
    c->e[i] = c->e[--c->n];
    c->e[c->n] = NULL;
    entry_unref_locked(en);
}

static void clear_locked(struct nv_rigid_cache *c)
{
    while (c->n)
        evict_locked(c, c->n - 1);
}

void nv_rigid_cache_clear(struct nv_rigid_cache *c)
{
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    clear_locked(c);
    memset(c->seen, 0, sizeof(c->seen));
    memset(c->banned, 0, sizeof(c->banned));
    memset(c->retry, 0, sizeof(c->retry));
    pthread_mutex_unlock(&c->lock);
}

void nv_rigid_cache_destroy(struct nv_rigid_cache *c)
{
    if (!c)
        return;
    pthread_mutex_lock(&c->lock);
    clear_locked(c);
    pthread_mutex_unlock(&c->lock);
    pthread_mutex_destroy(&c->lock);
    free(c);
}

void nv_rigid_cache_take_stats(struct nv_rigid_cache *c, struct nv_stats *out)
{
    pthread_mutex_lock(&c->lock);
    *out = c->st;
    out->cache_bytes = c->bytes;
    out->cache_peak = c->peak;
    out->cache_entries = c->n;
    c->st = (struct nv_stats){0};
    c->peak = c->bytes;
    pthread_mutex_unlock(&c->lock);
}

// The entry for (sig, lay), with a reference for the caller, or NULL.
static struct rigid_entry *lookup_ref_locked(struct nv_rigid_cache *c,
                                             uint64_t sig, uint64_t lay)
{
    for (int i = 0; i < c->n; i++) {
        struct rigid_entry *en = c->e[i];
        if (en->sig == sig && en->lay == lay) {
            en->tick = ++c->tick;
            en->ref++;
            return en;
        }
    }
    return NULL;
}

static struct rigid_entry *lookup_ref(struct nv_rigid_cache *c, uint64_t sig,
                                      uint64_t lay)
{
    pthread_mutex_lock(&c->lock);
    struct rigid_entry *en = lookup_ref_locked(c, sig, lay);
    pthread_mutex_unlock(&c->lock);
    return en;
}

static unsigned seen_slot(uint64_t sig)
{
    return (unsigned)((sig ^ (sig >> 32)) & (RIGID_SEEN_MAX - 1));
}

// A sign is cached the second time it is seen (once is often all there is).
static bool should_cache(struct nv_rigid_cache *c, uint64_t sig, long long now)
{
    unsigned slot = seen_slot(sig);
    bool yes = false;
    pthread_mutex_lock(&c->lock);
    if (c->banned[slot] == sig) {
        // never
    } else if (c->seen[slot] == sig) {
        if (!(c->retry[slot] > now && c->retry[slot] - now < 2000)) {
            c->retry[slot] = 0;
            yes = true;
        }
    } else {
        c->seen[slot] = sig;
        c->retry[slot] = 0;
    }
    pthread_mutex_unlock(&c->lock);
    return yes;
}

static void defer_sig(struct nv_rigid_cache *c, uint64_t sig, long long retry_at)
{
    unsigned slot = seen_slot(sig);
    pthread_mutex_lock(&c->lock);
    if (c->banned[slot] != sig) {
        c->seen[slot] = sig;
        c->retry[slot] = retry_at;
    }
    pthread_mutex_unlock(&c->lock);
}

static void ban_sig(struct nv_rigid_cache *c, uint64_t sig)
{
    unsigned slot = seen_slot(sig);
    pthread_mutex_lock(&c->lock);
    c->banned[slot] = sig;
    c->retry[slot] = 0;
    pthread_mutex_unlock(&c->lock);
}

static int count_imgs(const ASS_Image *im)
{
    int n = 0;
    for (; im; im = im->next)
        n += im->w > 0 && im->h > 0 && im->bitmap;
    return n;
}

// Store the sign rendered alone (a: sharp or only pass, b: soft pass). The
// entry comes back with a reference for the caller; NULL if it cannot be
// kept (empty, too big, no memory).
static struct rigid_entry *rigid_store(struct nv_rigid_cache *c, uint64_t sig,
                                       uint64_t lay, long long ref_qx, long long ref_qy,
                                       const ASS_Image *a, const ASS_Image *b)
{
    int count = count_imgs(a) + count_imgs(b);
    if (count <= 0 || count > RIGID_ENTRY_IMGS_MAX)
        return NULL;
    struct rigid_entry *en = calloc(1, sizeof(*en));
    if (!en)
        return NULL;
    en->imgs = calloc(count, sizeof(en->imgs[0]));
    if (!en->imgs) {
        free(en);
        return NULL;
    }
    for (int pass = 0; pass < 2; pass++) {
        for (const ASS_Image *im = pass ? b : a; im; im = im->next) {
            if (im->w <= 0 || im->h <= 0 || !im->bitmap)
                continue;
            size_t sz = (size_t)im->w * im->h;
            struct rigid_img *ri = &en->imgs[en->count];
            if (en->bytes + sz > RIGID_ENTRY_BYTES_MAX ||
                !(ri->bitmap = malloc(sz)))
            {
                en->ref = 1;
                entry_unref_locked(en); // not shared yet: no lock needed
                return NULL;
            }
            for (int y = 0; y < im->h; y++)
                memcpy(ri->bitmap + (size_t)y * im->w,
                       im->bitmap + (size_t)y * im->stride, im->w);
            ri->x = im->dst_x;
            ri->y = im->dst_y;
            ri->w = im->w;
            ri->h = im->h;
            ri->soft = pass;
            ri->color = im->color;
            ri->low_key = ass_nv_image_key(im) & 0xFFFFu;
            en->bytes += sz;
            en->count++;
        }
    }
    en->sig = sig;
    en->lay = lay;
    en->ref_qx = ref_qx;
    en->ref_qy = ref_qy;

    pthread_mutex_lock(&c->lock);
    struct rigid_entry *have = lookup_ref_locked(c, sig, lay);
    if (have) { // another renderer stored it meanwhile
        en->ref = 1;
        entry_unref_locked(en);
        pthread_mutex_unlock(&c->lock);
        return have;
    }
    while (c->n && (c->n == RIGID_CACHE_MAX || c->bytes + en->bytes > c->max_bytes)) {
        int oldest = 0;
        for (int i = 1; i < c->n; i++) {
            if (c->e[i]->tick < c->e[oldest]->tick)
                oldest = i;
        }
        evict_locked(c, oldest);
    }
    if (en->bytes > c->max_bytes) {
        en->ref = 1;
        entry_unref_locked(en);
        pthread_mutex_unlock(&c->lock);
        return NULL;
    }
    en->ref = 2;
    en->tick = ++c->tick;
    c->e[c->n++] = en;
    c->bytes += en->bytes;
    if (c->bytes > c->peak)
        c->peak = c->bytes;
    pthread_mutex_unlock(&c->lock);
    return en;
}

/* ------------------------------------------------------------------------ */
/* Which lines are cacheable signs (assrender.c ass_rigid_parse*)           */

// Changes by itself between Start and End, other than by \move.
static bool animated_not_move(const ASS_Event *e)
{
    if (e->Effect && (!strncasecmp(e->Effect, "Banner", 6) ||
                      !strncasecmp(e->Effect, "Scroll", 6)))
        return true;
    if (!e->Text)
        return false;
    for (const char *p = strchr(e->Text, '\\'); p; p = strchr(p + 1, '\\')) {
        if (!strncmp(p, "\\t(", 3) || !strncmp(p, "\\fad", 4) ||
            p[1] == 'k' || p[1] == 'K')
            return true;
    }
    return false;
}

/* mode 0: short (<= 150 ms) unclipped \pos(x,y) line;
 * mode 1: positioned line held still (> 150 ms, nothing animated, may be
 *         clipped): cached where it is;
 * mode 2: unclipped \move(x1,y1,x2,y2[,t1,t2]) without \pos, \org, \frx/\fry.
 * The signature leaves out the position, so the same sign at another place
 * matches (modes 0 and 2). */
static bool rigid_parse_raw(const ASS_Event *e, int prx, int pry, uint64_t *out_sig,
                            double *out_px, double *out_py, int *out_mode,
                            struct move *mv)
{
    const char *txt = e->Text, *pos_end = NULL, *org_end = NULL, *move_end = NULL;
    double px = 0, py = 0, ox = 0, oy = 0;
    bool has_pos = false, has_org = false, has_move = false, has_rot = false;
    bool has_3d = false, has_clip = false;
    uint64_t h = UINT64_C(1469598103934665603);
    if (!txt || !txt[0] || e->Duration <= 0 || prx <= 0 || pry <= 0)
        return false;
    if (animated_not_move(e))
        return false;

    h = fnv_i64(h, e->Style);
    h = fnv_i64(h, e->Layer);
    h = fnv_i64(h, e->MarginL);
    h = fnv_i64(h, e->MarginR);
    h = fnv_i64(h, e->MarginV);
    h = fnv_i64(h, e->nv_sign > 0);

    if (e->Duration > 150 && !strstr(txt, "\\move(")) {
        if (!strstr(txt, "\\pos("))
            return false;
        h = fnv_i64(h, 0x55);
        h = fnv_bytes(h, txt, strlen(txt));
        *out_sig = h ? h : 1;
        *out_px = *out_py = 0;
        *out_mode = 1;
        return true;
    }

    for (const char *p = strchr(txt, '\\'); p; p = strchr(p + 1, '\\')) {
        if (!strncmp(p, "\\clip", 5) || !strncmp(p, "\\iclip", 6)) {
            has_clip = true;
            break;
        }
        if (!strncmp(p, "\\frx", 4) || !strncmp(p, "\\fry", 4))
            has_3d = true;
        if (!strncmp(p, "\\fr", 3) || !strncmp(p, "\\fa", 3))
            has_rot = true;
        if (!has_pos && !strncmp(p, "\\pos(", 5)) {
            char *e1 = NULL, *e2 = NULL;
            px = strtod(p + 5, &e1);
            if (e1 && *e1 == ',')
                py = strtod(e1 + 1, &e2);
            if (e2 && *e2 == ')') {
                has_pos = true;
                pos_end = e2 + 1;
            }
        } else if (!has_move && !strncmp(p, "\\move(", 6)) {
            char *e1 = NULL, *e2 = NULL, *e3 = NULL, *e4 = NULL, *e5 = NULL, *e6 = NULL;
            double x1 = strtod(p + 6, &e1), y1 = 0, x2 = 0, y2 = 0;
            if (e1 && *e1 == ',')
                y1 = strtod(e1 + 1, &e2);
            if (e2 && *e2 == ',')
                x2 = strtod(e2 + 1, &e3);
            if (e3 && *e3 == ',')
                y2 = strtod(e3 + 1, &e4);
            if (e4 && (*e4 == ')' || *e4 == ',')) {
                double t1 = 0, t2 = e->Duration;
                const char *end = NULL;
                if (*e4 == ')') {
                    end = e4;
                } else {
                    t1 = strtod(e4 + 1, &e5);
                    if (e5 && *e5 == ',')
                        t2 = strtod(e5 + 1, &e6);
                    if (e6 && *e6 == ')')
                        end = e6;
                }
                if (end) {
                    *mv = (struct move){x1, y1, x2, y2, t1, t2};
                    has_move = true;
                    move_end = end + 1;
                }
            }
        } else if (!has_org && !strncmp(p, "\\org(", 5)) {
            char *e1 = NULL, *e2 = NULL;
            ox = strtod(p + 5, &e1);
            if (e1 && *e1 == ',')
                oy = strtod(e1 + 1, &e2);
            if (e2 && *e2 == ')') {
                has_org = true;
                org_end = e2 + 1;
            }
        }
    }
    if (has_clip)
        return false;
    if (has_move) {
        if (has_pos || has_org || has_3d)
            return false;
        h = fnv_i64(h, 0x77);
    } else {
        if (!has_pos || e->Duration > 150)
            return false;
        if (has_rot && !has_org) {
            ox = px;
            oy = py;
        }
        if (has_org) {
            h = fnv_i64(h, llround(ox - px));
            h = fnv_i64(h, llround(oy - py));
        }
    }
    for (const char *p = txt; *p;) {
        if (has_pos && pos_end && !strncmp(p, "\\pos(", 5)) {
            h = fnv_bytes(h, "\\pos()", 6);
            p = pos_end;
        } else if (has_move && move_end && !strncmp(p, "\\move(", 6)) {
            h = fnv_bytes(h, "\\move()", 7);
            p = move_end;
        } else if (has_org && org_end && !strncmp(p, "\\org(", 5)) {
            h = fnv_bytes(h, "\\org()", 6);
            p = org_end;
        } else {
            h = (h ^ (unsigned char)*p++) * UINT64_C(1099511628211);
        }
    }
    *out_sig = h ? h : 1;
    *out_px = px;
    *out_py = py;
    *out_mode = has_move ? 2 : 0;
    return true;
}

static void sig_clear(struct nv_engine *e)
{
    if (e->sigs)
        memset(e->sigs, 0, SIG_CAP * sizeof(e->sigs[0]));
    e->sig_n = 0;
}

static unsigned sig_hash(const ASS_Event *ev, int sign)
{
    uint64_t k = (uint64_t)(uintptr_t)ev->Text * UINT64_C(0x9E3779B97F4A7C15) ^
                 (uint64_t)ev->Start * UINT64_C(0xC2B2AE3D27D4EB4F) ^
                 (uint64_t)(unsigned)ev->ReadOrder ^
                 ((uint64_t)(unsigned)ev->Layer << 32) ^ (uint64_t)sign << 63;
    return (unsigned)(k ^ (k >> 29)) & (SIG_CAP - 1);
}

// rigid_parse_raw, cached per event; the place along a \move per frame.
static bool rigid_parse(struct nv_engine *e, const ASS_Event *ev, long long t,
                        int prx, int pry, uint64_t *sig, double *px, double *py,
                        int *mode)
{
    int sign = ev->nv_sign > 0;
    if (!ev->Text)
        return false;
    if (!e->sigs && !(e->sigs = calloc(SIG_CAP, sizeof(e->sigs[0]))))
        return false;
    unsigned h = sig_hash(ev, sign);
    struct sig_ent *s;
    for (;; h = (h + 1) & (SIG_CAP - 1)) {
        s = &e->sigs[h];
        if (!s->txt)
            break;
        if (s->txt == ev->Text && s->start == ev->Start && s->dur == ev->Duration &&
            s->ro == ev->ReadOrder && s->layer == ev->Layer && s->style == ev->Style &&
            s->ml == ev->MarginL && s->mr == ev->MarginR && s->mv == ev->MarginV &&
            s->sign == sign)
            goto found;
    }
    if (e->sig_n >= SIG_CAP * 3 / 4) {
        sig_clear(e);
        s = &e->sigs[sig_hash(ev, sign)];
    }
    *s = (struct sig_ent){
        .txt = ev->Text, .start = ev->Start, .dur = ev->Duration, .ro = ev->ReadOrder,
        .layer = ev->Layer, .style = ev->Style, .ml = ev->MarginL, .mr = ev->MarginR,
        .mv = ev->MarginV, .sign = sign,
    };
    s->ok = rigid_parse_raw(ev, prx, pry, &s->sig, &s->px, &s->py, &s->mode, &s->m);
    e->sig_n++;
found:
    if (!s->ok)
        return false;
    *sig = s->sig;
    *mode = s->mode;
    *px = s->px;
    *py = s->py;
    if (s->mode == 2) {
        const struct move *m = &s->m;
        double rel = (double)(t - ev->Start);
        if (rel <= m->t1 || m->t2 <= m->t1) {
            *px = m->x1;
            *py = m->y1;
        } else if (rel >= m->t2) {
            *px = m->x2;
            *py = m->y2;
        } else {
            double u = (rel - m->t1) / (m->t2 - m->t1);
            *px = m->x1 + (m->x2 - m->x1) * u;
            *py = m->y1 + (m->y2 - m->y1) * u;
        }
    }
    return true;
}

/* ------------------------------------------------------------------------ */
/* The engine                                                               */

struct nv_engine *nv_engine_create(ASS_Library *lib, struct nv_rigid_cache *c)
{
    struct nv_engine *e = calloc(1, sizeof(*e));
    if (!e)
        return NULL;
    e->lib = lib;
    e->cache = c;
    e->snap = ass_new_track(lib);
    e->rigid = ass_new_track(lib);
    if (!e->snap || !e->rigid) {
        nv_engine_destroy(e);
        return NULL;
    }
    return e;
}

static void free_track_shell(ASS_Track *t)
{
    if (!t)
        return;
    t->events = NULL; // not ours to free: the engine's copies
    t->n_events = t->max_events = 0;
    ass_free_track(t);
}

void nv_engine_destroy(struct nv_engine *e)
{
    if (!e)
        return;
    for (int i = 0; i < e->ev_cap; i++)
        free(e->ev[i].render_priv);
    free(e->ev);
    free(e->rigid_ev.render_priv);
    free_track_shell(e->snap);
    free_track_shell(e->rigid);
    free(e->sigs);
    free(e->items);
    free(e);
}

void nv_engine_reset(struct nv_engine *e)
{
    if (!e)
        return;
    sig_clear(e);
    e->last_sum = 0;
}

static bool copy_header(ASS_Track *dst, const ASS_Track *src)
{
    while (dst->n_styles > 0)
        ass_free_style(dst, --dst->n_styles);
    dst->PlayResX = src->PlayResX;
    dst->PlayResY = src->PlayResY;
    dst->LayoutResX = src->LayoutResX;
    dst->LayoutResY = src->LayoutResY;
    dst->Timer = src->Timer;
    dst->WrapStyle = src->WrapStyle;
    dst->ScaledBorderAndShadow = src->ScaledBorderAndShadow;
    dst->Kerning = src->Kerning;
    dst->YCbCrMatrix = src->YCbCrMatrix;
    dst->default_style = src->default_style;
    dst->track_type = src->track_type;
    free(dst->Language);
    dst->Language = src->Language ? strdup(src->Language) : NULL;
    for (int i = 0; i < src->n_styles; i++) {
        int sid = ass_alloc_style(dst);
        if (sid < 0)
            return false;
        ASS_Style *ds = &dst->styles[sid];
        *ds = src->styles[i];
        ds->Name = src->styles[i].Name ? strdup(src->styles[i].Name) : NULL;
        ds->FontName = src->styles[i].FontName ? strdup(src->styles[i].FontName) : NULL;
    }
    return true;
}

static bool snap_push(struct nv_engine *e, int *n, const ASS_Event *ev)
{
    if (*n >= e->ev_cap) {
        int nc = e->ev_cap ? e->ev_cap * 2 : 256;
        ASS_Event *ne = realloc(e->ev, nc * sizeof(*ne));
        if (!ne)
            return false;
        memset(ne + e->ev_cap, 0, (nc - e->ev_cap) * sizeof(*ne));
        e->ev = ne;
        e->ev_cap = nc;
    }
    free(e->ev[*n].render_priv);
    e->ev[*n] = *ev;
    e->ev[*n].render_priv = NULL;
    (*n)++;
    return true;
}

static uint64_t stack_key(int layer, int read_order)
{
    long long l = (long long)layer + 32768;
    l = l < 0 ? 0 : l > 0xFFFF ? 0xFFFF : l;
    return ((uint64_t)l << 48) | ((uint64_t)((unsigned)read_order ^ 0x80000000u) << 16);
}

static int item_cmp(const void *pa, const void *pb)
{
    const struct item *a = pa, *b = pb;
    if (a->key != b->key)
        return a->key < b->key ? -1 : 1;
    return a->seq - b->seq;
}

static bool hold(struct nv_frame *f, struct rigid_entry *en)
{
    if (f->num_held >= f->held_cap) {
        int nc = f->held_cap ? f->held_cap * 2 : 64;
        void **nh = realloc(f->held, nc * sizeof(*nh));
        if (!nh)
            return false;
        f->held = nh;
        f->held_cap = nc;
    }
    f->held[f->num_held++] = en;
    return true;
}

void nv_frame_release(struct nv_frame *f)
{
    f->num_parts = 0;
    if (!f->num_held)
        return;
    struct nv_rigid_cache *c = f->cache;
    pthread_mutex_lock(&c->lock);
    for (int i = 0; i < f->num_held; i++)
        entry_unref_locked(f->held[i]);
    pthread_mutex_unlock(&c->lock);
    f->num_held = 0;
}

void nv_frame_free(struct nv_frame *f)
{
    nv_frame_release(f);
    free(f->parts);
    free(f->held);
    *f = (struct nv_frame){0};
}

static bool add_part(struct nv_frame *f, struct nv_part p)
{
    if (f->num_parts >= f->cap) {
        int nc = f->cap ? f->cap * 2 : 256;
        struct nv_part *np = realloc(f->parts, nc * sizeof(*np));
        if (!np)
            return false;
        f->parts = np;
        f->cap = nc;
    }
    f->parts[f->num_parts++] = p;
    return true;
}

static void drop_hits(struct nv_engine *e)
{
    if (!e->num_hits)
        return;
    pthread_mutex_lock(&e->cache->lock);
    for (int i = 0; i < e->num_hits; i++)
        entry_unref_locked(e->hits[i].en);
    pthread_mutex_unlock(&e->cache->lock);
    e->num_hits = 0;
}

// A sign rendered alone that reaches the frame's edge was cut there: moved
// elsewhere it would show the cut. mx/my: how close counts.
static bool touches_edge(const ASS_Image *im, int w, int h, bool *spans)
{
    int mx = w / 32, my = h / 24;
    bool touched = false;
    mx = mx < 2 ? 2 : mx;
    my = my < 2 ? 2 : my;
    for (; im; im = im->next) {
        if (im->w <= 0 || im->h <= 0)
            continue;
        if (im->dst_x <= mx || im->dst_x + im->w >= w - mx ||
            im->dst_y <= my || im->dst_y + im->h >= h - my)
            touched = true;
        if (im->w >= w - 4 || im->h >= h - 4)
            *spans = true;
    }
    return touched;
}

bool nv_engine_render(struct nv_engine *e, ASS_Track *track, long long ts,
                      ASS_Renderer *a, ASS_Renderer *b,
                      const struct nv_layout *lay, struct nv_frame *out)
{
    double t0 = now_ms(), libass_ms = 0;
    struct nv_rigid_cache *c = e->cache;
    nv_frame_release(out);
    out->cache = c;
    out->changed = true;

    int k = b && lay->k > 1 ? lay->k : 1;
    if (k == 1)
        b = NULL;
    int wb = lrint(lay->w / (double)k), hb = lrint(lay->h / (double)k);
    uint64_t lay_key = UINT64_C(1469598103934665603);
    lay_key = fnv_i64(lay_key, (long long)lay->key);
    lay_key = fnv_i64(lay_key, lay->w);
    lay_key = fnv_i64(lay_key, lay->h);
    lay_key = fnv_i64(lay_key, lay->ml);
    lay_key = fnv_i64(lay_key, lay->mt);
    lay_key = fnv_i64(lay_key, lay->mr);
    lay_key = fnv_i64(lay_key, lay->mb);
    lay_key = fnv_i64(lay_key, k);

    if (track != e->hdr_src || track->n_events < e->last_n_events ||
        lay->events_gen != e->events_gen)
        nv_engine_reset(e);
    e->events_gen = lay->events_gen;
    e->last_n_events = track->n_events;
    if (track != e->hdr_src || lay->key != e->hdr_key || track->n_styles != e->hdr_styles) {
        if (!copy_header(e->snap, track) || !copy_header(e->rigid, track)) {
            e->hdr_src = NULL;
            return false;
        }
        e->hdr_src = track;
        e->hdr_key = lay->key;
        e->hdr_styles = track->n_styles;
    }

    // 1. The snapshot: the lines on screen, but for the cached signs.
    int n = 0, lines = 0;
    e->num_hits = e->num_misses = 0;
    int prx = track->PlayResX, pry = track->PlayResY;
    // Script to frame pixels (libass: frame minus margins over PlayRes).
    double sx = (lay->w - lay->ml - lay->mr) / (double)(prx > 0 ? prx : 1);
    double sy = (lay->h - lay->mt - lay->mb) / (double)(pry > 0 ? pry : 1);
    int ph = lay->phases > 0 ? lay->phases : 4;
    for (int i = 0; i < track->n_events; i++) {
        const ASS_Event *ev = &track->events[i];
        if (ev->Start > ts || ev->Start + ev->Duration <= ts)
            continue;
        lines++;
        uint64_t sig;
        double px, py;
        int mode;
        if (ev->nv_sign != -1 && e->num_hits < RIGID_FRAME_MAX &&
            rigid_parse(e, ev, ts, prx, pry, &sig, &px, &py, &mode))
        {
            // A moving sign: one entry per phase, moved by whole pixels.
            long long qx = 0, qy = 0;
            uint64_t key = sig;
            if (mode != 1) {
                qx = llround(px * sx * ph);
                qy = llround(py * sy * ph);
                key = fnv_i64(fnv_i64(fnv_i64(sig, ph), ((qx % ph) + ph) % ph),
                              ((qy % ph) + ph) % ph);
            }
            struct rigid_entry *en = lookup_ref(c, key, lay_key);
            if (en) {
                e->hits[e->num_hits++] = (struct hit){
                    en, qx, qy, ev->Layer, ev->ReadOrder, mode,
                };
                continue;
            }
            bool in_view = mode != 2 || (px >= 80 && px <= prx - 80 &&
                                         py >= 40 && py <= pry - 40);
            if (in_view && e->num_misses < RIGID_MISS_MAX && should_cache(c, sig, ts)) {
                struct miss *m = &e->misses[e->num_misses++];
                *m = (struct miss){*ev, sig, key, qx, qy, ev->Layer, ev->ReadOrder, mode};
                m->ev.render_priv = NULL;
                continue;
            }
        }
        if (!snap_push(e, &n, ev))
            goto fail;
    }

    // 2. Signs seen again: rendered alone, once, into the cache.
    long stored = 0, refused = 0;
    for (int i = 0; i < e->num_misses; i++) {
        struct miss *m = &e->misses[i];
        struct rigid_entry *en = lookup_ref(c, m->key, lay_key);
        if (!en) {
            int ch;
            double l0 = now_ms();
            e->rigid_ev = m->ev;
            e->rigid_ev.render_priv = NULL;
            e->rigid->events = &e->rigid_ev;
            e->rigid->n_events = e->rigid->max_events = 1;
            ASS_Image *im_a = ass_render_frame(a, e->rigid, ts, &ch);
            ASS_Image *im_b = b ? ass_render_frame(b, e->rigid, ts, &ch) : NULL;
            e->rigid->events = NULL;
            e->rigid->n_events = e->rigid->max_events = 0;
            free(e->rigid_ev.render_priv);
            e->rigid_ev.render_priv = NULL;
            libass_ms += now_ms() - l0;
            bool spans = false, touched = false;
            if (m->mode != 1) {
                touched = touches_edge(im_a, lay->w, lay->h, &spans);
                if (b && wb > 4 && hb > 4)
                    touched |= touches_edge(im_b, wb, hb, &spans);
            }
            if (m->mode != 1 && (touched || (!im_a && !im_b))) {
                if (spans)
                    ban_sig(c, m->sig);
                else
                    defer_sig(c, m->sig, ts + 160);
                refused++;
            } else {
                en = rigid_store(c, m->key, lay_key, m->qx, m->qy, im_a, im_b);
                stored += !!en;
            }
        }
        if (en) {
            e->hits[e->num_hits++] = (struct hit){
                en, m->qx, m->qy, m->layer, m->ro, m->mode,
            };
        } else if (!snap_push(e, &n, &m->ev)) {
            goto fail;
        }
    }

    // 3. libass renders the snapshot.
    double l0 = now_ms();
    int ch_a = 0, ch_b = 0;
    e->snap->events = e->ev;
    e->snap->n_events = n;
    e->snap->max_events = e->ev_cap;
    ASS_Image *im_a = ass_render_frame(a, e->snap, ts, &ch_a);
    ASS_Image *im_b = b ? ass_render_frame(b, e->snap, ts, &ch_b) : NULL;
    libass_ms += now_ms() - l0;
    for (int i = 0; i < n; i++) {
        free(e->ev[i].render_priv);
        e->ev[i].render_priv = NULL;
    }

    // 4. Merge in libass's stacking order.
    int count = count_imgs(im_a) + count_imgs(im_b);
    for (int i = 0; i < e->num_hits; i++)
        count += e->hits[i].en->count;
    if (count > e->items_cap) {
        struct item *ni = realloc(e->items, count * sizeof(*ni));
        if (!ni)
            goto fail;
        e->items = ni;
        e->items_cap = count;
    }
    int idx = 0;
    for (int pass = 0; pass < 2; pass++) {
        for (const ASS_Image *im = pass ? im_b : im_a; im; im = im->next) {
            if (im->w <= 0 || im->h <= 0 || !im->bitmap)
                continue;
            e->items[idx] = (struct item){
                .key = ass_nv_image_key(im), .seq = idx, .im = im, .soft = pass,
            };
            idx++;
        }
    }
    for (int i = 0; i < e->num_hits; i++) {
        struct hit *ht = &e->hits[i];
        struct rigid_entry *en = ht->en;
        uint64_t ev_key = stack_key(ht->layer, ht->ro);
        // Same phase: whole pixels (mode 1 stays where it was rendered).
        int dx = (int)((ht->qx - en->ref_qx) / ph);
        int dy = (int)((ht->qy - en->ref_qy) / ph);
        for (int j = 0; j < en->count; j++) {
            e->items[idx] = (struct item){
                .key = ev_key | en->imgs[j].low_key, .seq = idx, .ri = &en->imgs[j],
                .soft = en->imgs[j].soft, .dx = dx, .dy = dy,
            };
            idx++;
        }
    }
    qsort(e->items, idx, sizeof(e->items[0]), item_cmp);

    uint64_t sum = UINT64_C(1469598103934665603);
    for (int i = 0; i < idx; i++) {
        const struct item *it = &e->items[i];
        int s = it->soft ? k : 1;
        struct nv_part p;
        if (it->im) {
            const ASS_Image *im = it->im;
            p = (struct nv_part){
                .bitmap = im->bitmap, .stride = im->stride, .w = im->w, .h = im->h,
                .x = im->dst_x * s, .y = im->dst_y * s, .dw = im->w * s, .dh = im->h * s,
                .color = im->color,
            };
        } else {
            const struct rigid_img *ri = it->ri;
            p = (struct nv_part){
                .bitmap = ri->bitmap, .stride = ri->w, .w = ri->w, .h = ri->h,
                .x = ri->x * s + it->dx, .y = ri->y * s + it->dy,
                .dw = ri->w * s, .dh = ri->h * s, .color = ri->color,
            };
        }
        if (!add_part(out, p))
            goto fail;
        sum = fnv_i64(sum, (long long)(uintptr_t)p.bitmap);
        sum = fnv_i64(sum, ((long long)p.x << 32) ^ (unsigned)p.y);
        sum = fnv_i64(sum, ((long long)p.dw << 32) ^ (unsigned)p.dh);
        sum = fnv_i64(sum, ((long long)p.w << 32) ^ (unsigned)p.h);
        sum = fnv_i64(sum, p.color);
    }
    // The frame now owns the hits' references.
    for (int i = 0; i < e->num_hits; i++) {
        if (!hold(out, e->hits[i].en)) {
            for (int j = i; j < e->num_hits; j++)
                e->hits[j - i] = e->hits[j];
            e->num_hits -= i;
            goto fail;
        }
    }
    int hits = e->num_hits;
    e->num_hits = 0;
    out->changed = ch_a || ch_b || sum != e->last_sum;
    e->last_sum = sum;

    pthread_mutex_lock(&c->lock);
    c->st.frames++;
    c->st.lines += lines;
    c->st.snapshot += n;
    c->st.sign_hits += hits - stored;
    c->st.sign_stored += stored;
    c->st.sign_refused += refused;
    c->st.libass_ms += libass_ms;
    c->st.total_ms += now_ms() - t0;
    pthread_mutex_unlock(&c->lock);
    return true;

fail:
    drop_hits(e);
    nv_frame_release(out);
    e->last_sum = 0;
    return false;
}

#endif
