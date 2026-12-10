#ifndef BS_TOOLS_SANDBOX_INT_H
#define BS_TOOLS_SANDBOX_INT_H

#include "bs.h"

#define BS_SANDBOX_MAX_OUTPUT (32U * 1024U)

typedef struct {
    char **items;
    size_t len;
    size_t cap;
} SbStrArr;

void sb_sa_push(SbStrArr *a, const char *s);
void sb_sa_free(SbStrArr *a);
bool sb_is_dotenv_name(const char *name);
void sb_resolve_real_or_norm(const char *p, char *out, size_t cap);

#endif
