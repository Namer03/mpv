/*
 * Nuvio subtitle engine for mpv: the frame pipeline of NuvioLN's own libass
 * renderer (src/assrender.c, the .tpk), ported to mpv's sd_ass.
 *
 * Per frame:
 *  1. a snapshot track holds only the lines on screen now;
 *  2. a sign that only moves (\pos / \move, nothing else animated) is
 *     rendered once on its own and kept in a cache shared by every renderer;
 *     later frames take it from there, moved, and leave it out of the
 *     snapshot;
 *  3. libass renders the snapshot (the sharp pass, and the soft pass of the
 *     Optimized split when there is one);
 *  4. libass's images and the cached signs are merged in libass's stacking
 *     order (ass_nv_image_key).
 *
 * Needs the libass-nv API (ASS_NV_SPLIT). No mpv headers, so it can be
 * checked on its own against libass.
 */

#ifndef MP_NV_ENGINE_H
#define MP_NV_ENGINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <ass/ass.h>

#ifdef ASS_NV_SPLIT
#define HAVE_NV_ENGINE 1

struct nv_rigid_cache;
struct nv_engine;

// One picture on screen. bitmap/stride/w/h: the source pixels (8-bit alpha);
// x/y/dw/dh: where it goes, in pixels of the sharp pass's frame (soft-pass
// pictures are already scaled up by k).
struct nv_part {
    const uint8_t *bitmap;
    int stride, w, h;
    int x, y, dw, dh;
    uint32_t color;
};

// How the renderers are set up (configure_ass). w/h and the margins: the
// sharp renderer's frame; the soft renderer runs at 1/k of it. key: anything
// else that changes the picture (styles, font scale, storage size, pixel
// aspect): cached signs are only reused under the same key. phases: a moving
// sign is cached once per 1/phases px of position and moved by whole pixels
// (8 = libass's own step, exact; 4 = within 1/4 px; 0 = 4).
struct nv_layout {
    int w, h;
    int ml, mt, mr, mb;
    int k;
    int phases;
    uint64_t key;
    unsigned events_gen;    // bumped when the track's events were flushed
};

struct nv_frame {
    struct nv_part *parts;
    int num_parts, cap;
    bool changed;   // differs from this engine's last frame
    // private: the cache entries this frame's parts point into, and their cache
    void *cache;
    void **held;
    int num_held, held_cap;
};

struct nv_stats {
    long frames;         // frames rendered through the engine
    long lines;          // lines on screen, summed over the frames
    long snapshot;       // of them, rendered by libass
    long sign_hits;      // signs taken from the cache
    long sign_stored;    // signs rendered once and stored
    long sign_refused;   // signs that touched the frame edge (rendered normally)
    double libass_ms;    // libass time (snapshot + new signs)
    double total_ms;     // the whole engine
    size_t cache_bytes, cache_peak;
    int cache_entries;
};

// The sign cache, shared by every engine (the main renderer and the
// render-ahead workers). max_bytes: its pixels at most.
struct nv_rigid_cache *nv_rigid_cache_create(size_t max_bytes);
void nv_rigid_cache_destroy(struct nv_rigid_cache *c);
void nv_rigid_cache_clear(struct nv_rigid_cache *c);
// Counters since the last call (cache fields: now).
void nv_rigid_cache_take_stats(struct nv_rigid_cache *c, struct nv_stats *out);

// One per renderer pair. lib: the ASS_Library the tracks belong to (the
// engine keeps two tracks of its own there; destroy it before the library).
struct nv_engine *nv_engine_create(ASS_Library *lib, struct nv_rigid_cache *c);
void nv_engine_destroy(struct nv_engine *e);
// The track lost events (seek with clear, reset): forget per-event state.
void nv_engine_reset(struct nv_engine *e);

// Render `track` at `ts` ms. a: the sharp renderer (or the only one); b: the
// soft renderer of the split, NULL for none (lay->k is then ignored). The
// parts stay valid until the next call on this engine or nv_frame_release,
// and until a or b render again. The snapshot is the last thing a and b
// render here, so ass_frame_history_dependent() on them still describes this
// frame. false: nothing rendered (no memory); the caller renders the plain
// way.
bool nv_engine_render(struct nv_engine *e, ASS_Track *track, long long ts,
                      ASS_Renderer *a, ASS_Renderer *b,
                      const struct nv_layout *lay, struct nv_frame *out);
void nv_frame_release(struct nv_frame *f);
void nv_frame_free(struct nv_frame *f);

#endif
#endif
