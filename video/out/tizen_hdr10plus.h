#pragma once

#include <stdint.h>

// Dolby Vision -> HDR10+ for the TV's own decoder (Samsung TVs show HDR10+, not
// Dolby Vision). Each access unit's RPU brightness data (level 1, per scene)
// becomes an HDR10+ SEI (SMPTE ST 2094-40) put in front of the picture, so the
// TV tone-maps scene by scene. A probe: whether esplusplayer honours it is
// what the TV's own HDR10+ badge shows. Annex B HEVC in, Annex B out.
struct mp_log;
struct esplus_hdr10p;

struct esplus_hdr10p *esplus_hdr10p_new(struct mp_log *log, int dv_profile);
void esplus_hdr10p_free(struct esplus_hdr10p *h);
// Returns the bytes to send: `in` itself (nothing to add) or a buffer owned by
// `h`, valid until the next call.
// *hi (may be NULL) gets this picture's HDR10+ for the packet's own HDR10+
// field when ours was added (t35 NULL otherwise), valid until the next call.
struct esplus_hdr_info;
const uint8_t *esplus_hdr10p_apply(struct esplus_hdr10p *h, const uint8_t *in,
                                   int len, int *out_len, struct esplus_hdr_info *hi);
