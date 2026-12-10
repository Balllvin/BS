#ifndef BS_TOOLS_INT_H
#define BS_TOOLS_INT_H

#include "bs.h"
#include "bgjobs.h"
#include "screen.h"

#define PTC_DEF_TIMEOUT_MS 30000
#define PTC_MAX_CALLS      256

void tools_jstr_n(Buf *b, const char *s, size_t n);
bool tools_path_join2(char *out, size_t cap, const char *a, const char *b);
int tools_resolve_and_check(const ToolContext *ctx, const char *raw, char *abs_out, size_t cap, Buf *out);
const char *tools_rel_or_abs(const ToolContext *ctx, const char *abs_p);
int tools_check_deny(const ToolContext *ctx, const char *tool, const char *arg, Buf *out);
int tools_authorize(ToolContext *ctx, const char *tool, const char *arg, const char *summary,
                    const char *detail, bool is_net, bool is_edit, bool is_esc,
                    bool force_approval, Buf *out, bool *out_declined);

int tools_read(ToolContext *ctx, const Json *args, Buf *out);
int tools_write(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_edit(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_apply_patch(ToolContext *ctx, const Json *args, Buf *out, bool *out_declined);
int tools_glob(ToolContext *ctx, const Json *args, Buf *out);
int tools_grep(ToolContext *ctx, const Json *args, Buf *out);
int tools_list_dir(ToolContext *ctx, const Json *args, Buf *out);
int tools_run_code(ToolContext *ctx, const Json *args, Buf *out);

#endif
