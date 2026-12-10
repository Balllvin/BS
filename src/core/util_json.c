#include "bs.h"

/* ---------- Compact JSON AST & RFC 8259 Parser ---------- */

typedef struct { Arena *a; const char *start, *p, *end; char *err; size_t err_cap; int depth; } JsonParser;

static bool jp_err(JsonParser *jp, const char *msg) {
    if (jp->err && jp->err_cap > 0 && jp->err[0] == '\0') {
        snprintf(jp->err, jp->err_cap, "json error at %zu: %s", (size_t)(jp->p - jp->start), msg);
    }
    return false;
}

static void *jp_null(JsonParser *jp, const char *msg) { jp_err(jp, msg); return NULL; }
static void jp_skip_ws(JsonParser *jp) {
    while (jp->p < jp->end && (*jp->p == ' ' || *jp->p == '\t' || *jp->p == '\n' || *jp->p == '\r')) jp->p++;
}

static int hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool jp_hex4(JsonParser *jp, uint32_t *out) {
    if (jp->end - jp->p < 4) return jp_err(jp, "truncated unicode escape");
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex_val(jp->p[i]);
        if (d < 0) return jp_err(jp, "invalid hex in unicode escape");
        v = (v << 4) | (uint32_t)d;
    }
    jp->p += 4; *out = v;
    return true;
}

static void buf_push_utf8(Buf *b, uint32_t cp) {
    if (cp < 0x80) { buf_push_c(b, (char)cp); return; }
    uint8_t u[4];
    int n = cp < 0x800 ? 2 : cp < 0x10000 ? 3 : 4;
    u[0] = (uint8_t)((n == 2 ? 0xC0 : n == 3 ? 0xE0 : 0xF0) | (cp >> (6 * (n - 1))));
    for (int i = 1; i < n; i++) u[i] = (uint8_t)(0x80 | ((cp >> (6 * (n - 1 - i))) & 0x3F));
    buf_push(b, u, (size_t)n);
}

static bool jp_parse_raw_str(JsonParser *jp, char **out_s, size_t *out_len) {
    if (jp->p >= jp->end || *jp->p != '"') return jp_err(jp, "expected '\"'");
    const char *scan = ++jp->p;
    while (scan < jp->end && *scan != '"' && *scan != '\\' && (unsigned char)*scan >= 0x20) scan++;
    if (scan < jp->end && *scan == '"') {
        *out_len = (size_t)(scan - jp->p);
        *out_s = arena_strndup(jp->a, jp->p, *out_len);
        jp->p = scan + 1;
        return true;
    }
    Buf b; buf_init(&b);
    buf_push(&b, jp->p, (size_t)(scan - jp->p));
    jp->p = scan;
    while (jp->p < jp->end) {
        unsigned char uc = (unsigned char)*jp->p;
        if (uc == '"') {
            jp->p++; *out_s = arena_strndup(jp->a, b.data ? b.data : "", b.len); *out_len = b.len;
            buf_free(&b); return true;
        }
        if (uc < 0x20) { jp_err(jp, "unescaped control character in string"); break; }
        if (uc != '\\') { buf_push_c(&b, (char)uc); jp->p++; continue; }
        if (++jp->p >= jp->end) { jp_err(jp, "unterminated escape"); break; }
        char esc = *jp->p++;
        static const char ein[] = "\"\\/bfnrt", eout[] = "\"\\/\b\f\n\r\t";
        const char *hit = esc ? strchr(ein, esc) : NULL;
        if (hit) { buf_push_c(&b, eout[hit - ein]); continue; }
        if (esc != 'u') { jp_err(jp, "invalid escape sequence"); break; }
        uint32_t cp = 0, lo = 0;
        if (!jp_hex4(jp, &cp)) break;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (jp->end - jp->p < 2 || jp->p[0] != '\\' || jp->p[1] != 'u') { jp_err(jp, "missing low surrogate"); break; }
            jp->p += 2;
            if (!jp_hex4(jp, &lo)) break;
            if (lo < 0xDC00 || lo > 0xDFFF) { jp_err(jp, "invalid low surrogate"); break; }
            cp = 0x10000U + ((cp - 0xD800U) << 10) + (lo - 0xDC00U);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) { jp_err(jp, "unexpected low surrogate"); break; }
        buf_push_utf8(&b, cp);
    }
    if (jp->p >= jp->end) jp_err(jp, "unterminated string");
    buf_free(&b);
    return false;
}

static bool jp_digits(JsonParser *jp) {
    const char *s = jp->p;
    while (jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') jp->p++;
    return jp->p > s;
}

static Json *jp_parse_value(JsonParser *jp);

static Json *jp_parse_number(JsonParser *jp) {
    const char *num_start = jp->p;
    if (jp->p < jp->end && *jp->p == '-') jp->p++;
    if (jp->p >= jp->end) return jp_null(jp, "invalid number");
    if (*jp->p == '0') { if (++jp->p < jp->end && *jp->p >= '0' && *jp->p <= '9') return jp_null(jp, "leading zero in number"); }
    else if (*jp->p >= '1' && *jp->p <= '9') jp_digits(jp);
    else return jp_null(jp, "invalid number");
    if (jp->p < jp->end && *jp->p == '.') { jp->p++; if (!jp_digits(jp)) return jp_null(jp, "invalid fraction in number"); }
    if (jp->p < jp->end && (*jp->p == 'e' || *jp->p == 'E')) {
        jp->p++;
        if (jp->p < jp->end && (*jp->p == '+' || *jp->p == '-')) jp->p++;
        if (!jp_digits(jp)) return jp_null(jp, "invalid exponent in number");
    }
    size_t nlen = (size_t)(jp->p - num_start);
    char sbuf[128], *nbuf = nlen < sizeof(sbuf) ? sbuf : (char *)malloc(nlen + 1);
    if (!nbuf) abort();
    memcpy(nbuf, num_start, nlen); nbuf[nlen] = '\0';
    errno = 0; char *endp = NULL;
    double val = strtod(nbuf, &endp);
    bool ok = (endp == nbuf + nlen) && isfinite(val);
    if (nbuf != sbuf) free(nbuf);
    return ok ? json_new_num(jp->a, val) : jp_null(jp, "number out of range");
}

static Json *jp_parse_array(JsonParser *jp) {
    jp->p++;
    if (++jp->depth > 256) return jp_null(jp, "max nesting depth exceeded");
    Json *arr = json_new_arr(jp->a);
    jp_skip_ws(jp);
    if (jp->p < jp->end && *jp->p == ']') { jp->p++; jp->depth--; return arr; }
    for (;;) {
        Json *elem = jp_parse_value(jp);
        if (!elem) return NULL;
        json_arr_push(jp->a, arr, elem);
        jp_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ',') { jp->p++; continue; }
        if (jp->p < jp->end && *jp->p == ']') { jp->p++; jp->depth--; return arr; }
        return jp_null(jp, "expected ',' or ']' in array");
    }
}

static Json *jp_parse_object(JsonParser *jp) {
    jp->p++;
    if (++jp->depth > 256) return jp_null(jp, "max nesting depth exceeded");
    Json *obj = json_new_obj(jp->a);
    jp_skip_ws(jp);
    if (jp->p < jp->end && *jp->p == '}') { jp->p++; jp->depth--; return obj; }
    for (;;) {
        jp_skip_ws(jp);
        char *key = NULL; size_t klen = 0;
        if (!jp_parse_raw_str(jp, &key, &klen)) return NULL;
        jp_skip_ws(jp);
        if (jp->p >= jp->end || *jp->p != ':') return jp_null(jp, "expected ':' after object key");
        jp->p++;
        Json *val = jp_parse_value(jp);
        if (!val) return NULL;
        json_obj_set(jp->a, obj, key, val);
        jp_skip_ws(jp);
        if (jp->p < jp->end && *jp->p == ',') { jp->p++; continue; }
        if (jp->p < jp->end && *jp->p == '}') { jp->p++; jp->depth--; return obj; }
        return jp_null(jp, "expected ',' or '}' in object");
    }
}

static Json *jnew(Arena *a, JsonKind kind) {
    Json *v = (Json *)arena_alloc(a, sizeof(Json));
    memset(v, 0, sizeof(*v)); v->kind = kind;
    return v;
}

static Json *jp_parse_value(JsonParser *jp) {
    jp_skip_ws(jp);
    if (jp->p >= jp->end) return jp_null(jp, "unexpected end of input");
    char c = *jp->p;
    if (c == '{') return jp_parse_object(jp);
    if (c == '[') return jp_parse_array(jp);
    if (c == '"') {
        char *s = NULL; size_t slen = 0;
        if (!jp_parse_raw_str(jp, &s, &slen)) return NULL;
        Json *v = jnew(jp->a, J_STR); v->u.str.s = s; v->u.str.len = slen;
        return v;
    }
    if (c == 't' || c == 'f' || c == 'n') {
        const char *lit = (c == 't') ? "true" : (c == 'f') ? "false" : "null";
        size_t n = (c == 'f') ? 5 : 4;
        if ((size_t)(jp->end - jp->p) >= n && memcmp(jp->p, lit, n) == 0) {
            jp->p += n;
            return (c == 'n') ? json_new_null(jp->a) : json_new_bool(jp->a, c == 't');
        }
        return jp_null(jp, "invalid literal");
    }
    if (c == '-' || (c >= '0' && c <= '9')) return jp_parse_number(jp);
    return jp_null(jp, "unexpected character");
}

Json *json_parse(Arena *a, const char *s, size_t len, char *err, size_t err_cap) {
    if (err && err_cap > 0) err[0] = '\0';
    if (!a || !s) { if (err && err_cap > 0) snprintf(err, err_cap, "json error: null input"); return NULL; }
    JsonParser jp = { a, s, s, s + len, err, err_cap, 0 };
    Json *root = jp_parse_value(&jp);
    if (!root) return NULL;
    jp_skip_ws(&jp);
    if (jp.p != jp.end) return jp_null(&jp, "unexpected trailing characters");
    return root;
}

Json *json_new_obj(Arena *a)  { return jnew(a, J_OBJ); }
Json *json_new_arr(Arena *a)  { return jnew(a, J_ARR); }
Json *json_new_null(Arena *a) { return jnew(a, J_NULL); }
Json *json_new_str(Arena *a, const char *s) { return json_new_strn(a, s ? s : "", s ? strlen(s) : 0); }
Json *json_new_num(Arena *a, double n)  { Json *v = jnew(a, J_NUM); v->u.num = n; return v; }
Json *json_new_bool(Arena *a, bool b)   { Json *v = jnew(a, J_BOOL); v->u.b = b; return v; }
Json *json_new_strn(Arena *a, const char *s, size_t len) {
    Json *v = jnew(a, J_STR);
    v->u.str.s = arena_strndup(a, s ? s : "", s ? len : 0); v->u.str.len = s ? len : 0;
    return v;
}

Json *json_get(const Json *obj, const char *key) {
    if (!obj || obj->kind != J_OBJ || !key) return NULL;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.items[i].key, key) == 0) return obj->u.obj.items[i].val;
    }
    return NULL;
}

static const Json *jfield(const Json *o, const char *k, JsonKind kind) {
    const Json *v = k ? json_get(o, k) : o;
    return (v && v->kind == kind) ? v : NULL;
}

const char *json_str(const Json *o, const char *k, const char *d) { const Json *v = jfield(o, k, J_STR); return (v && v->u.str.s) ? v->u.str.s : d; }
double json_num(const Json *o, const char *k, double d) { const Json *v = jfield(o, k, J_NUM); return v ? v->u.num : d; }
bool json_bool(const Json *o, const char *k, bool d) { const Json *v = jfield(o, k, J_BOOL); return v ? v->u.b : d; }
int64_t json_i64(const Json *o, const char *k, int64_t d) {
    const Json *v = jfield(o, k, J_NUM);
    return (v && isfinite(v->u.num) && v->u.num >= (double)INT64_MIN && v->u.num < 9223372036854775808.0) ? (int64_t)v->u.num : d;
}

static void *arena_grow(Arena *a, void *items, size_t len, size_t *cap, size_t esz) {
    if (len < *cap) return items;
    size_t nc = *cap ? *cap * 2 : 8;
    void *ni = arena_alloc(a, nc * esz);
    if (len > 0) memcpy(ni, items, len * esz);
    *cap = nc;
    return ni;
}

void json_obj_set(Arena *a, Json *obj, const char *key, Json *val) {
    if (!a || !obj || obj->kind != J_OBJ || !key) return;
    if (!val) val = json_new_null(a);
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.items[i].key, key) == 0) { obj->u.obj.items[i].val = val; return; }
    }
    obj->u.obj.items = (JsonKV *)arena_grow(a, obj->u.obj.items, obj->u.obj.len, &obj->u.obj.cap, sizeof(JsonKV));
    obj->u.obj.items[obj->u.obj.len++] = (JsonKV){ arena_strdup(a, key), val };
}

void json_obj_del(Json *obj, const char *key) {
    if (!obj || obj->kind != J_OBJ || !key) return;
    for (size_t i = 0; i < obj->u.obj.len; i++) {
        if (strcmp(obj->u.obj.items[i].key, key) == 0) {
            size_t rem = --obj->u.obj.len - i;
            if (rem > 0) memmove(&obj->u.obj.items[i], &obj->u.obj.items[i + 1], rem * sizeof(JsonKV));
            return;
        }
    }
}

void json_arr_push(Arena *a, Json *arr, Json *val) {
    if (!a || !arr || arr->kind != J_ARR) return;
    if (!val) val = json_new_null(a);
    arr->u.arr.items = (Json **)arena_grow(a, arr->u.arr.items, arr->u.arr.len, &arr->u.arr.cap, sizeof(Json *));
    arr->u.arr.items[arr->u.arr.len++] = val;
}

static size_t valid_utf8_seq(const unsigned char *p, size_t rem) {
    unsigned char b0 = p[0];
    if (b0 < 0x80) return 1;
    if (b0 >= 0xC2 && b0 <= 0xDF && rem >= 2 && (p[1] & 0xC0) == 0x80) return 2;
    if (b0 >= 0xE0 && b0 <= 0xEF && rem >= 3 && (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80) {
        if (b0 == 0xE0 && p[1] < 0xA0) return 0;
        if (b0 == 0xED && p[1] >= 0xA0) return 0;
        return 3;
    }
    if (b0 >= 0xF0 && b0 <= 0xF4 && rem >= 4 &&
        (p[1] & 0xC0) == 0x80 && (p[2] & 0xC0) == 0x80 && (p[3] & 0xC0) == 0x80) {
        if (b0 == 0xF0 && p[1] < 0x90) return 0;
        if (b0 == 0xF4 && p[1] > 0x8F) return 0;
        return 4;
    }
    return 0;
}

void json_escape_append(Buf *b, const char *s, size_t len) {
    if (!b || (len > 0 && !s)) return;
    static const char hx[] = "0123456789abcdef", ctl[] = "\b\f\n\r\t", rep[] = "bfnrt";
    buf_reserve(b, len);
    for (size_t i = 0; i < len; ) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; buf_push(b, e, 2); i++; }
        else if (c < 0x20) {
            const char *hit = c ? strchr(ctl, (char)c) : NULL;
            if (hit) { char e[2] = { '\\', rep[hit - ctl] }; buf_push(b, e, 2); }
            else { char u[6] = { '\\', 'u', '0', '0', hx[(c >> 4) & 0xf], hx[c & 0xf] }; buf_push(b, u, 6); }
            i++;
        } else if (c < 0x80) {
            buf_push_c(b, (char)c); i++;
        } else {
            size_t seq = valid_utf8_seq((const unsigned char *)(s + i), len - i);
            if (seq >= 2) { buf_push(b, s + i, seq); i += seq; }
            else { buf_puts(b, "\xef\xbf\xbd"); i++; }
        }
    }
}

void json_write(Buf *b, const Json *v) {
    if (!b) return;
    if (!v || v->kind == J_NULL) { buf_puts(b, "null"); return; }
    switch (v->kind) {
    case J_BOOL: buf_puts(b, v->u.b ? "true" : "false"); break;
    case J_NUM:
        if (!isfinite(v->u.num)) buf_puts(b, "null");
        else if (floor(v->u.num) == v->u.num && fabs(v->u.num) < 9e15) buf_printf(b, "%lld", (long long)v->u.num);
        else buf_printf(b, "%.17g", v->u.num);
        break;
    case J_STR: buf_push_c(b, '"'); json_escape_append(b, v->u.str.s, v->u.str.len); buf_push_c(b, '"'); break;
    case J_ARR:
        buf_push_c(b, '[');
        for (size_t i = 0; i < v->u.arr.len; i++) { if (i) buf_push_c(b, ','); json_write(b, v->u.arr.items[i]); }
        buf_push_c(b, ']'); break;
    case J_OBJ:
        buf_push_c(b, '{');
        for (size_t i = 0; i < v->u.obj.len; i++) {
            if (i) buf_push_c(b, ',');
            const char *k = v->u.obj.items[i].key ? v->u.obj.items[i].key : "";
            buf_push_c(b, '"'); json_escape_append(b, k, strlen(k)); buf_puts(b, "\":");
            json_write(b, v->u.obj.items[i].val);
        }
        buf_push_c(b, '}'); break;
    default: break;
    }
}
