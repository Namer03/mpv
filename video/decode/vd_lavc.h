#pragma once

#include <stdbool.h>

struct mpv_global;

// Read the startup FEL preference without exposing the decoder option struct.
bool mp_vd_lavc_dovi_fel_enabled(struct mpv_global *global);
