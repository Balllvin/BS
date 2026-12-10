#ifndef BS_SCREEN_H
#define BS_SCREEN_H

#include "bs.h"
#include <stddef.h>

typedef struct ScreenMgr ScreenMgr;

ScreenMgr *screen_mgr_new(void);
void screen_mgr_free(ScreenMgr *mgr);
int screen_tool_exec(ScreenMgr *mgr, const char *args_json, const char *cwd,
                     Buf *out, char *out_screenshot_path, size_t ss_cap);
int user_tiles_tool_exec(const char *args_json, Buf *out);

#endif
