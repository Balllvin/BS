#include "bs.h"

/* ---------- Growable byte buffer ---------- */

void buf_init(Buf *b) { if (b) *b = (Buf){0}; }
void buf_free(Buf *b) { if (b) { free(b->data); *b = (Buf){0}; } }
void buf_clear(Buf *b) { if (b) { b->len = 0; if (b->data) b->data[0] = '\0'; } }

void buf_reserve(Buf *b, size_t extra) {
    if (!b) return;
    if (extra > SIZE_MAX - b->len - 1) abort();
    size_t need = b->len + extra + 1;
    if (need <= b->cap) return;
    size_t cap = b->cap ? b->cap : 64;
    while (cap < need) cap = (cap > SIZE_MAX / 2) ? need : cap * 2;
    char *p = (char *)realloc(b->data, cap);
    if (!p) abort();
    b->data = p; b->cap = cap;
}

void buf_push(Buf *b, const void *p, size_t n) {
    if (!b || (n > 0 && !p)) return;
    buf_reserve(b, n);
    if (n > 0) memcpy(b->data + b->len, p, n);
    b->len += n; b->data[b->len] = '\0';
}

void buf_push_c(Buf *b, char c) { buf_push(b, &c, 1); }
void buf_puts(Buf *b, const char *s) { if (b && s) buf_push(b, s, strlen(s)); }

void buf_printf(Buf *b, const char *fmt, ...) {
    if (!b || !fmt) return;
    va_list ap, ap2; va_start(ap, fmt); va_copy(ap2, ap);
    int n = vsnprintf(NULL, 0, fmt, ap); va_end(ap);
    if (n >= 0) { buf_reserve(b, (size_t)n); vsnprintf(b->data + b->len, (size_t)n + 1, fmt, ap2); b->len += (size_t)n; }
    va_end(ap2);
}

char *buf_take(Buf *b, size_t *out_len) {
    if (!b) return NULL;
    if (out_len) *out_len = b->len;
    char *res = b->data ? b->data : (char *)malloc(1);
    if (!res) abort();
    res[b->len] = '\0';
    *b = (Buf){0};
    return res;
}

/* ---------- Bump arena ---------- */

void arena_init(Arena *a, size_t block_size) { if (a) *a = (Arena){ NULL, block_size ? block_size : 4096 }; }

void arena_free(Arena *a) {
    if (!a) return;
    for (ArenaBlock *blk = a->head, *next; blk; blk = next) { next = blk->next; free(blk); }
    a->head = NULL;
}

void *arena_alloc(Arena *a, size_t sz) {
    if (!a) return NULL;
    if (sz == 0) sz = 1;
    if (sz > SIZE_MAX - 7) abort();
    size_t aligned = (sz + 7) & ~(size_t)7;
    if (a->head && a->head->cap - a->head->used >= aligned) {
        void *ptr = a->head->mem + a->head->used;
        a->head->used += aligned;
        return ptr;
    }
    size_t def = a->default_block ? a->default_block : 4096, cap = aligned > def ? aligned : def;
    if (cap > SIZE_MAX - sizeof(ArenaBlock)) abort();
    ArenaBlock *blk = (ArenaBlock *)malloc(sizeof(ArenaBlock) + cap);
    if (!blk) abort();
    blk->used = aligned; blk->cap = cap;
    if (aligned > def && a->head) { blk->next = a->head->next; a->head->next = blk; }
    else { blk->next = a->head; a->head = blk; }
    return blk->mem;
}

char *arena_strdup(Arena *a, const char *s) { return (a && s) ? arena_strndup(a, s, strlen(s)) : NULL; }

char *arena_strndup(Arena *a, const char *s, size_t n) {
    if (!a || !s) return NULL;
    char *p = (char *)arena_alloc(a, n + 1);
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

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

void json_escape_append(Buf *b, const char *s, size_t len) {
    if (!b || (len > 0 && !s)) return;
    static const char hx[] = "0123456789abcdef", ctl[] = "\b\f\n\r\t", rep[] = "bfnrt";
    buf_reserve(b, len);
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '"' || c == '\\') { char e[2] = { '\\', (char)c }; buf_push(b, e, 2); }
        else if (c < 0x20) {
            const char *hit = c ? strchr(ctl, (char)c) : NULL;
            if (hit) { char e[2] = { '\\', rep[hit - ctl] }; buf_push(b, e, 2); }
            else { char u[6] = { '\\', 'u', '0', '0', hx[(c >> 4) & 0xf], hx[c & 0xf] }; buf_push(b, u, 6); }
        } else buf_push_c(b, (char)c);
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

/* ---------- FIPS 180-4 SHA-256 ---------- */

typedef struct { uint32_t state[8]; uint64_t bitlen; uint8_t buf[64]; size_t buf_len; } Sha256Ctx;
#define ROTR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha256_transform(Sha256Ctx *ctx, const uint8_t block[64]) {
    static const uint32_t K[64] = {
        0x428a2f98U, 0x71374491U, 0xb5c0fbcfU, 0xe9b5dba5U, 0x3956c25bU, 0x59f111f1U, 0x923f82a4U, 0xab1c5ed5U,
        0xd807aa98U, 0x12835b01U, 0x243185beU, 0x550c7dc3U, 0x72be5d74U, 0x80deb1feU, 0x9bdc06a7U, 0xc19bf174U,
        0xe49b69c1U, 0xefbe4786U, 0x0fc19dc6U, 0x240ca1ccU, 0x2de92c6fU, 0x4a7484aaU, 0x5cb0a9dcU, 0x76f988daU,
        0x983e5152U, 0xa831c66dU, 0xb00327c8U, 0xbf597fc7U, 0xc6e00bf3U, 0xd5a79147U, 0x06ca6351U, 0x14292967U,
        0x27b70a85U, 0x2e1b2138U, 0x4d2c6dfcU, 0x53380d13U, 0x650a7354U, 0x766a0abbU, 0x81c2c92eU, 0x92722c85U,
        0xa2bfe8a1U, 0xa81a664bU, 0xc24b8b70U, 0xc76c51a3U, 0xd192e819U, 0xd6990624U, 0xf40e3585U, 0x106aa070U,
        0x19a4c116U, 0x1e376c08U, 0x2748774cU, 0x34b0bcb5U, 0x391c0cb3U, 0x4ed8aa4aU, 0x5b9cca4fU, 0x682e6ff3U,
        0x748f82eeU, 0x78a5636fU, 0x84c87814U, 0x8cc70208U, 0x90befffaU, 0xa4506cebU, 0xbef9a3f7U, 0xc67178f2U
    };
    uint32_t w[64], s[8];
    for (int i = 0; i < 16; i++)
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | (uint32_t)block[i * 4 + 3];
    for (int i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROTR(w[i - 15], 7) ^ ROTR(w[i - 15], 18) ^ (w[i - 15] >> 3)) +
               w[i - 7] + (ROTR(w[i - 2], 17) ^ ROTR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    memcpy(s, ctx->state, sizeof(s));
    for (int i = 0; i < 64; i++) {
        uint32_t t1 = s[7] + (ROTR(s[4], 6) ^ ROTR(s[4], 11) ^ ROTR(s[4], 25)) + ((s[4] & s[5]) ^ ((~s[4]) & s[6])) + K[i] + w[i];
        uint32_t t2 = (ROTR(s[0], 2) ^ ROTR(s[0], 13) ^ ROTR(s[0], 22)) + ((s[0] & s[1]) ^ (s[0] & s[2]) ^ (s[1] & s[2]));
        s[7] = s[6]; s[6] = s[5]; s[5] = s[4]; s[4] = s[3] + t1;
        s[3] = s[2]; s[2] = s[1]; s[1] = s[0]; s[0] = t1 + t2;
    }
    for (int i = 0; i < 8; i++) ctx->state[i] += s[i];
}

static void sha256_init(Sha256Ctx *ctx) {
    static const uint32_t IV[8] = { 0x6a09e667U, 0xbb67ae85U, 0x3c6ef372U, 0xa54ff53aU,
                                    0x510e527fU, 0x9b05688cU, 0x1f83d9abU, 0x5be0cd19U };
    *ctx = (Sha256Ctx){0}; memcpy(ctx->state, IV, sizeof(IV));
}

static void sha256_update(Sha256Ctx *ctx, const void *data, size_t len) {
    const uint8_t *in = (const uint8_t *)data;
    ctx->bitlen += (uint64_t)len * 8ULL;
    while (len > 0) {
        size_t take = 64 - ctx->buf_len; if (take > len) take = len;
        memcpy(ctx->buf + ctx->buf_len, in, take);
        ctx->buf_len += take; in += take; len -= take;
        if (ctx->buf_len == 64) { sha256_transform(ctx, ctx->buf); ctx->buf_len = 0; }
    }
}

static void sha256_final(Sha256Ctx *ctx, uint8_t out[32]) {
    ctx->buf[ctx->buf_len++] = 0x80;
    if (ctx->buf_len > 56) { memset(ctx->buf + ctx->buf_len, 0, 64 - ctx->buf_len); sha256_transform(ctx, ctx->buf); ctx->buf_len = 0; }
    memset(ctx->buf + ctx->buf_len, 0, 56 - ctx->buf_len);
    for (int i = 0; i < 8; i++) ctx->buf[56 + i] = (uint8_t)(ctx->bitlen >> ((7 - i) * 8));
    sha256_transform(ctx, ctx->buf);
    for (int i = 0; i < 32; i++) out[i] = (uint8_t)(ctx->state[i / 4] >> ((3 - (i % 4)) * 8));
}

void sha256_bytes(const void *data, size_t len, uint8_t out[32]) {
    Sha256Ctx ctx; sha256_init(&ctx);
    if (data && len > 0) sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

void sha256_hex(const void *data, size_t len, char out[65]) {
    uint8_t dig[32]; sha256_bytes(data, len, dig); hex_encode(dig, 32, out);
}

int sha256_file_hex(const char *path, char out[65]) {
    if (!path || !out) { errno = EINVAL; return -1; }
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    Sha256Ctx ctx; sha256_init(&ctx);
    uint8_t buf[16384];
    for (;;) {
        ssize_t r = read(fd, buf, sizeof(buf));
        if (r > 0) sha256_update(&ctx, buf, (size_t)r);
        else if (r == 0) break;
        else if (errno != EINTR) { int e = errno; close(fd); errno = e; return -1; }
    }
    close(fd);
    uint8_t dig[32]; sha256_final(&ctx, dig); hex_encode(dig, 32, out);
    return 0;
}

/* ---------- Encoding, Random & Constant-Time ---------- */

void hex_encode(const uint8_t *in, size_t n, char *out) {
    if (!out) return;
    static const char hx[] = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) { out[i * 2] = hx[(in[i] >> 4) & 0xf]; out[i * 2 + 1] = hx[in[i] & 0xf]; }
    out[n * 2] = '\0';
}

bool hex_decode(const char *hex, uint8_t *out, size_t out_n) {
    if (!hex || (out_n > 0 && !out) || strlen(hex) != out_n * 2) return false;
    for (size_t i = 0; i < out_n; i++) {
        int hi = hex_val(hex[i * 2]), lo = hex_val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = (uint8_t)((hi << 4) | lo);
    }
    return true;
}

bool ct_eq(const char *a, const char *b) {
    if (!a || !b) return a == b;
    size_t la = strlen(a), lb = strlen(b), n = la < lb ? la : lb;
    volatile uint8_t diff = (la != lb) ? 1U : 0U;
    for (size_t i = 0; i < n; i++) diff |= (uint8_t)((uint8_t)a[i] ^ (uint8_t)b[i]);
    return diff == 0;
}

void b64_encode(const uint8_t *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return;
    static const char tbl[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    buf_reserve(out, ((n + 2) / 3) * 4);
    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = ((uint32_t)in[i] << 16) | ((i + 1 < n ? (uint32_t)in[i + 1] : 0) << 8) | (i + 2 < n ? (uint32_t)in[i + 2] : 0);
        char q[4] = { tbl[(v >> 18) & 0x3f], tbl[(v >> 12) & 0x3f],
                      (i + 1 < n) ? tbl[(v >> 6) & 0x3f] : '=', (i + 2 < n) ? tbl[v & 0x3f] : '=' };
        buf_push(out, q, 4);
    }
}

static int b64_char_val(unsigned char c) {
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    return (c == '+' || c == '-') ? 62 : (c == '/' || c == '_') ? 63 : -1;
}

static bool b64_emit(Buf *out, const int q[4]) {
    if (q[0] < 0 || q[1] < 0) return false;
    uint32_t v = ((uint32_t)q[0] << 18) | ((uint32_t)q[1] << 12) |
                 ((uint32_t)(q[2] >= 0 ? q[2] : 0) << 6) | (uint32_t)(q[3] >= 0 ? q[3] : 0);
    buf_push_c(out, (char)((v >> 16) & 0xff));
    if (q[2] >= 0) buf_push_c(out, (char)((v >> 8) & 0xff));
    if (q[3] >= 0) buf_push_c(out, (char)(v & 0xff));
    return true;
}

bool b64_decode(const char *in, size_t n, Buf *out) {
    if (!out || (n > 0 && !in)) return false;
    size_t orig_len = out->len;
    int q[4], qlen = 0, pad = 0;
    bool done = false;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)in[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
        if (done) goto fail;
        if (c == '=') { if (qlen < 2 || pad >= 2) goto fail; q[qlen++] = -1; pad++; }
        else { int v = (pad > 0) ? -1 : b64_char_val(c); if (v < 0) goto fail; q[qlen++] = v; }
        if (qlen == 4) { if (!b64_emit(out, q)) goto fail; qlen = 0; if (pad > 0) done = true; }
    }
    if (qlen == 1 || (pad > 0 && !done)) goto fail;
    if (qlen >= 2) { if (qlen == 2) q[2] = -1; q[3] = -1; if (!b64_emit(out, q)) goto fail; }
    return true;
fail:
    out->len = orig_len;
    if (out->data) out->data[orig_len] = '\0';
    return false;
}

static void read_urandom(uint8_t *dst, size_t n) {
    int fd = open("/dev/urandom", O_RDONLY);
    size_t got = 0;
    if (fd >= 0) {
        while (got < n) {
            ssize_t r = read(fd, dst + got, n - got);
            if (r > 0) got += (size_t)r; else if (r >= 0 || errno != EINTR) break;
        }
        close(fd);
    }
    uint64_t seed = now_ms() ^ ((uint64_t)getpid() << 16);
    while (got < n) { seed ^= seed << 13; seed ^= seed >> 7; seed ^= seed << 17; dst[got++] = (uint8_t)(seed & 0xff); }
}

void gen_uuid_v4(char out[37]) {
    uint8_t b[16]; read_urandom(b, sizeof(b));
    b[6] = (uint8_t)((b[6] & 0x0fU) | 0x40U); b[8] = (uint8_t)((b[8] & 0x3fU) | 0x80U);
    snprintf(out, 37, "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

void gen_random_hex(size_t bytes, char *out) {
    if (!out) return;
    uint8_t sbuf[128], *buf = bytes <= sizeof(sbuf) ? sbuf : (uint8_t *)malloc(bytes);
    if (!buf) abort();
    read_urandom(buf, bytes); hex_encode(buf, bytes, out);
    if (buf != sbuf) free(buf);
}

/* ---------- Time, Filesystem & Path Helpers ---------- */

uint64_t now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000L);
}

void format_iso_utc(uint64_t ms, char out[32]) {
    if (!out) return;
    time_t sec = (time_t)(ms / 1000ULL);
    struct tm t;
    if (!gmtime_r(&sec, &t)) { snprintf(out, 32, "1970-01-01T00:00:00.000Z"); return; }
    snprintf(out, 32, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
             (unsigned)(t.tm_year + 1900) % 10000U, (unsigned)(t.tm_mon + 1) % 100U,
             (unsigned)t.tm_mday % 100U, (unsigned)t.tm_hour % 100U,
             (unsigned)t.tm_min % 100U, (unsigned)t.tm_sec % 100U, (unsigned)(ms % 1000ULL));
}

static int mkdir_one(const char *dir, mode_t mode) {
    if (mkdir(dir, mode) == 0) return 0;
    if (errno != EEXIST) return -1;
    struct stat st;
    if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) { errno = ENOTDIR; return -1; }
    return 0;
}

int ensure_dir_p(const char *path, mode_t mode) {
    if (!path || !*path) { errno = EINVAL; return -1; }
    size_t len = strlen(path);
    char sbuf[PATH_MAX], *tmp = len < sizeof(sbuf) ? sbuf : (char *)malloc(len + 1);
    if (!tmp) return -1;
    memcpy(tmp, path, len + 1);
    while (len > 1 && tmp[len - 1] == '/') tmp[--len] = '\0';
    int rc = 0;
    for (size_t i = 1; i < len && rc == 0; i++) {
        if (tmp[i] == '/') { tmp[i] = '\0'; rc = mkdir_one(tmp, mode); tmp[i] = '/'; }
    }
    if (rc == 0) rc = mkdir_one(tmp, mode);
    int saved = errno; if (tmp != sbuf) free(tmp); errno = saved;
    return rc;
}

int write_atomic(const char *path, const void *data, size_t len, mode_t mode) {
    if (!path || !*path || (len > 0 && !data)) { errno = EINVAL; return -1; }
    const char *slash = strrchr(path, '/');
    char tmpl[PATH_MAX];
    if (slash) {
        size_t dlen = (size_t)(slash - path);
        if (dlen > 0) {
            if (dlen >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
            memcpy(tmpl, path, dlen); tmpl[dlen] = '\0';
            if (ensure_dir_p(tmpl, 0755) != 0) return -1;
        }
        int n = snprintf(tmpl, sizeof(tmpl), "%.*s/.bs.tmp.XXXXXX", (int)(dlen > 0 ? dlen : 1), dlen > 0 ? path : "");
        if (n < 0 || (size_t)n >= sizeof(tmpl)) { errno = ENAMETOOLONG; return -1; }
    } else snprintf(tmpl, sizeof(tmpl), ".bs.tmp.XXXXXX");

    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    const uint8_t *p = (const uint8_t *)data;
    for (size_t w = 0; w < len; ) {
        ssize_t r = write(fd, p + w, len - w);
        if (r > 0) w += (size_t)r; else if (r >= 0 || errno != EINTR) goto fail;
    }
    if (fchmod(fd, mode) != 0 || (fsync(fd) != 0 && errno != EINVAL)) goto fail;
    if (close(fd) != 0) { fd = -1; goto fail; }
    fd = -1;
    if (rename(tmpl, path) != 0) goto fail;
    return 0;
fail: { int e = errno; if (fd >= 0) close(fd); unlink(tmpl); errno = e; return -1; }
}

int read_file_buf(const char *path, size_t max_bytes, Buf *out) {
    if (!path || !out) { errno = EINVAL; return -1; }
    buf_clear(out);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return -1;
    struct stat st;
    if (fstat(fd, &st) != 0) goto fail;
    if (max_bytes > 0 && S_ISREG(st.st_mode) && st.st_size >= 0 && (uint64_t)st.st_size > max_bytes) { errno = EFBIG; goto fail; }
    if (S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size < (16ULL * 1024ULL * 1024ULL)) buf_reserve(out, (size_t)st.st_size);
    char chunk[16384];
    for (;;) {
        ssize_t r = read(fd, chunk, sizeof(chunk));
        if (r > 0) { if (max_bytes > 0 && (size_t)r > max_bytes - out->len) { errno = EFBIG; goto fail; } buf_push(out, chunk, (size_t)r); }
        else if (r == 0) break;
        else if (errno != EINTR) goto fail;
    }
    if (!out->data) buf_push(out, "", 0);
    close(fd);
    return 0;
fail: { int e = errno; close(fd); buf_clear(out); errno = e; return -1; }
}

void normalize_lexical_path(const char *in, char *out, size_t out_cap) {
    if (!out || out_cap == 0) return;
    if (!in || !*in) { out[0] = '\0'; return; }
    bool is_abs = (in[0] == '/');
    typedef struct { const char *p; size_t len; } Seg;
    size_t cap = 64, n = 0;
    Seg *segs = (Seg *)malloc(cap * sizeof(Seg));
    if (!segs) abort();
    for (const char *p = in, *end = in + strlen(in); p < end; ) {
        while (p < end && *p == '/') p++;
        if (p >= end) break;
        const char *q = p; while (q < end && *q != '/') q++;
        size_t slen = (size_t)(q - p);
        if (slen == 2 && p[0] == '.' && p[1] == '.') {
            if (n > 0 && !(segs[n - 1].len == 2 && memcmp(segs[n - 1].p, "..", 2) == 0)) n--;
            else if (!is_abs) goto push;
        } else if (!(slen == 1 && p[0] == '.')) {
        push:
            if (n == cap) { cap *= 2; segs = (Seg *)realloc(segs, cap * sizeof(Seg)); if (!segs) abort(); }
            segs[n++] = (Seg){ p, slen };
        }
        p = q;
    }
    size_t pos = 0;
    if (is_abs) { if (pos + 1 < out_cap) out[pos++] = '/'; }
    else if (n == 0) { if (pos + 1 < out_cap) out[pos++] = '.'; }
    for (size_t i = 0; i < n; i++) {
        if (i > 0 && pos + 1 < out_cap) out[pos++] = '/';
        size_t cn = segs[i].len;
        if (pos + cn >= out_cap) cn = (out_cap - 1 > pos) ? (out_cap - 1 - pos) : 0;
        if (cn > 0) { memcpy(out + pos, segs[i].p, cn); pos += cn; }
    }
    out[pos < out_cap ? pos : out_cap - 1] = '\0';
    free(segs);
}

bool find_in_path(const char *name, char *out, size_t out_cap) {
    if (!name || !*name || !out || out_cap == 0) return false;
    struct stat st;
    if (strchr(name, '/') != NULL) {
        int n = snprintf(out, out_cap, "%s", name);
        return n >= 0 && (size_t)n < out_cap && stat(name, &st) == 0 && !S_ISDIR(st.st_mode) && access(name, X_OK) == 0;
    }
    const char *p = getenv("PATH");
    if (!p || !*p) return false;
    for (;;) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        const char *dir = dlen > 0 ? p : "."; size_t dir_len = dlen > 0 ? dlen : 1;
        while (dir_len > 1 && dir[dir_len - 1] == '/') dir_len--;
        char cand[PATH_MAX];
        int n = snprintf(cand, sizeof(cand), "%.*s%s%s", (int)dir_len, dir, (dir_len == 1 && dir[0] == '/') ? "" : "/", name);
        if (n > 0 && (size_t)n < sizeof(cand) && (size_t)n < out_cap &&
            stat(cand, &st) == 0 && !S_ISDIR(st.st_mode) && access(cand, X_OK) == 0) {
            memcpy(out, cand, (size_t)n + 1); return true;
        }
        if (!colon) break;
        p = colon + 1;
    }
    return false;
}

int set_file_mtime_ms(const char *path, uint64_t mtime_ms) {
    if (!path) { errno = EINVAL; return -1; }
    struct timespec times[2] = { { 0, UTIME_OMIT }, { (time_t)(mtime_ms / 1000ULL), (long)((mtime_ms % 1000ULL) * 1000000ULL) } };
    return utimensat(AT_FDCWD, path, times, 0);
}

/* ---------- Glob & String Helpers ---------- */

static bool glob_class_match(const char *pat, size_t *consumed, unsigned char ch) {
    size_t i = 1;
    bool neg = (pat[i] == '!' || pat[i] == '^'), matched = false, first = true;
    if (neg) i++;
    while (pat[i] != '\0') {
        if (pat[i] == ']' && !first) { *consumed = i + 1; return neg ? !matched : matched; }
        first = false; unsigned char lo = (unsigned char)pat[i];
        if (pat[i + 1] == '-' && pat[i + 2] != '\0' && pat[i + 2] != ']') {
            if (lo <= ch && ch <= (unsigned char)pat[i + 2]) matched = true;
            i += 3;
        } else { if (ch == lo) matched = true; i++; }
    }
    *consumed = 0; return false;
}

bool glob_match(const char *pat, const char *text) {
    if (!pat || !text) return pat == text;
    size_t tlen = strlen(text);
    uint8_t s_cur[512], s_nxt[512];
    uint8_t *cur = (tlen + 1 <= sizeof(s_cur)) ? s_cur : (uint8_t *)malloc(tlen + 1);
    uint8_t *nxt = (tlen + 1 <= sizeof(s_nxt)) ? s_nxt : (uint8_t *)malloc(tlen + 1);
    if (!cur || !nxt) abort();
    memset(cur, 0, tlen + 1); cur[0] = 1;

    for (size_t pi = 0; pat[pi] != '\0'; ) {
        memset(nxt, 0, tlen + 1);
        if (pat[pi] == '*' && pat[pi + 1] == '*') {
            while (pat[pi + 1] == '*') pi++;
            bool slash = (pat[pi + 1] == '/'), active = false;
            pi += slash ? 2 : 1;
            for (size_t j = 0; j <= tlen; j++) {
                if (cur[j]) { nxt[j] = 1; active = true; }
                else if (active && (!slash || (j > 0 && text[j - 1] == '/'))) nxt[j] = 1;
            }
        } else if (pat[pi] == '*') {
            pi++;
            for (size_t j = 0; j <= tlen; j++) nxt[j] = cur[j] || (j > 0 && nxt[j - 1] && text[j - 1] != '/');
        } else {
            size_t clen = 0;
            if (pat[pi] == '[') glob_class_match(pat + pi, &clen, 0);
            for (size_t j = 1; j <= tlen; j++) {
                if (!cur[j - 1]) continue;
                unsigned char tc = (unsigned char)text[j - 1]; size_t d = 0;
                if (pat[pi] == '?' ? (tc != '/')
                    : clen > 0     ? (tc != '/' && glob_class_match(pat + pi, &d, tc))
                    :                (tc == (unsigned char)pat[pi])) nxt[j] = 1;
            }
            pi += clen > 0 ? clen : 1;
        }
        uint8_t *tmp = cur; cur = nxt; nxt = tmp;
    }
    bool res = cur[tlen] != 0;
    if (cur != s_cur && cur != s_nxt) free(cur);
    if (nxt != s_cur && nxt != s_nxt) free(nxt);
    return res;
}

static bool is_ascii_ws(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f'; }

void trim_ascii(char *s) {
    if (!s) return;
    size_t start = 0; while (s[start] && is_ascii_ws(s[start])) start++;
    size_t len = strlen(s + start);
    while (len > 0 && is_ascii_ws(s[start + len - 1])) len--;
    if (start > 0 && len > 0) memmove(s, s + start, len);
    s[len] = '\0';
}

char *bs_strdup(const char *s) {
    if (!s) return NULL;
    size_t len = strlen(s); char *p = (char *)malloc(len + 1);
    return p ? (char *)memcpy(p, s, len + 1) : NULL;
}

void str_list_free(char **items, size_t n) {
    if (items) { for (size_t i = 0; i < n; i++) free(items[i]); free(items); }
}
