#ifndef BS_CONFIG_INT_H
#define BS_CONFIG_INT_H

#include "bs.h"
#include <stddef.h>

#define BS_OR_CACHE_MAX_BYTES (8U * 1024U * 1024U)
#define BS_CFG_MAX_BYTES      (4U * 1024U * 1024U)

extern const char *const bs_cfg_efforts[7];

static inline void bs_cfg_path_join(char *dst, size_t cap, const char *a, const char *b) {
    size_t al = strlen(a), bl = strlen(b);
    if (al + 1 + bl >= cap) dst[0] = '\0';
    else { memcpy(dst, a, al); dst[al] = '/'; memcpy(dst + al + 1, b, bl + 1); }
}

static inline bool bs_cfg_in3(const char *s, const char *a, const char *b, const char *c) {
    return !strcmp(s, a) || !strcmp(s, b) || (c && !strcmp(s, c));
}

static inline void bs_cfg_lower_trim(const char *in, char *out, size_t cap) {
    if (!out || !cap) return;
    snprintf(out, cap, "%s", in ? in : "");
    trim_ascii(out);
    for (size_t i = 0; out[i]; i++) out[i] = (char)tolower((unsigned char)out[i]);
}

int bs_cfg_write_json_file(const char *path, const Json *v, mode_t mode);

#endif
