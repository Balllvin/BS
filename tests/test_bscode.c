#include "bs_agent.h"
#include <arpa/inet.h>
#include <pthread.h>
#include <sys/socket.h>
#include <utime.h>

static int g_pass = 0, g_fail = 0;

#define CHECK(cond) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK_STR(a, b) do { \
    const char *_sa = (a), *_sb = (b); \
    if (_sa && _sb && strcmp(_sa, _sb) == 0) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s (got '%s', expected '%s')\n", \
        __FILE__, __LINE__, #a " == " #b, _sa ? _sa : "(null)", _sb ? _sb : "(null)"); } \
} while (0)

#define HAS_STR(buf, sub) ((buf).data != NULL && strstr((buf).data, (sub)) != NULL)

static char g_root[128], g_home[256], g_bshome[256];

static void join_path(char *out, size_t cap, const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la + 1 + lb >= cap) { if (cap) out[0] = '\0'; return; }
    memcpy(out, a, la);
    out[la] = '/';
    memcpy(out + la + 1, b, lb + 1);
}

static void rm_tree(const char *path) {
    struct stat st;
    if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { (void)unlink(path); return; }
    DIR *dp = opendir(path);
    if (dp) {
        struct dirent *de;
        while ((de = readdir(dp)) != NULL) {
            if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) continue;
            char sub[PATH_MAX];
            join_path(sub, sizeof(sub), path, de->d_name);
            if (sub[0]) rm_tree(sub);
        }
        closedir(dp);
    }
    (void)rmdir(path);
}

static void setup_env_root(void) {
    snprintf(g_root, sizeof(g_root), "/tmp/bs-unit-XXXXXX");
    CHECK(mkdtemp(g_root) != NULL);
    join_path(g_home, sizeof(g_home), g_root, "home");
    join_path(g_bshome, sizeof(g_bshome), g_root, "bshome");
    ensure_dir_p(g_home, 0700);
    ensure_dir_p(g_bshome, 0700);
    setenv("HOME", g_home, 1);
    setenv("BS_HOME", g_bshome, 1);
    static const char *const clr[] = {
        "BS_HARNESS_HOME", "BS_SESSION_STORE", "BS_PROVIDER", "BS_MODEL",
        "BS_VISION_MODEL", "BS_MODEL_VARIANT", "BS_EFFORT", "BS_PERMISSION_MODE",
        "BS_SANDBOX", "BS_TOOL_NETWORK", "BS_OPENROUTER_API_KEY",
        "OPENROUTER_API_KEY", "BSCODE_UPDATE_CHANNEL", "BSCODE_NO_UPDATE_CHECK"
    };
    for (size_t i = 0; i < sizeof(clr) / sizeof(clr[0]); i++) unsetenv(clr[i]);
}

/* ---------- 1. Util & JSON ---------- */

static void test_util_and_json(void) {
    Buf b;
    buf_init(&b);
    buf_puts(&b, "hi");
    buf_push_c(&b, ' ');
    buf_printf(&b, "%d", 42);
    CHECK(b.len == 5);
    CHECK_STR(b.data, "hi 42");
    buf_clear(&b);
    CHECK(b.len == 0 && b.data[0] == '\0');
    buf_push(&b, "abc", 3);
    size_t tlen = 0;
    char *taken = buf_take(&b, &tlen);
    CHECK(tlen == 3 && b.data == NULL && b.len == 0);
    CHECK_STR(taken, "abc");
    free(taken);
    buf_free(&b);

    Arena a;
    arena_init(&a, 64);
    void *p1 = arena_alloc(&a, 16), *p2 = arena_alloc(&a, 256);
    CHECK(p1 != NULL && p2 != NULL && ((uintptr_t)p1 & 7U) == 0);
    CHECK_STR(arena_strdup(&a, "hello"), "hello");
    CHECK_STR(arena_strndup(&a, "world!", 5), "world");

    char jerr[128] = "";
    const char *jtxt =
        "{\"a\":42,\"neg\":-7,\"flt\":3.5,\"t\":true,\"f\":false,\"n\":null,"
        "\"u\":\"\\u0041\\u00e9\\uD83D\\uDE00\",\"arr\":[1,2,\"x\"]}";
    Json *root = json_parse(&a, jtxt, strlen(jtxt), jerr, sizeof(jerr));
    CHECK(root != NULL && root->kind == J_OBJ && jerr[0] == '\0');
    CHECK(json_i64(root, "a", 0) == 42 && json_i64(root, "neg", 0) == -7);
    CHECK(fabs(json_num(root, "flt", 0.0) - 3.5) < 1e-9);
    CHECK(json_bool(root, "t", false) && !json_bool(root, "f", true));
    CHECK(json_get(root, "n")->kind == J_NULL);
    CHECK_STR(json_str(root, "u", ""), "A\xC3\xA9\xF0\x9F\x98\x80");
    Json *arr = json_get(root, "arr");
    CHECK(arr != NULL && arr->kind == J_ARR && arr->u.arr.len == 3);

    Buf jb;
    buf_init(&jb);
    Json *outj = json_new_obj(&a);
    json_obj_set(&a, outj, "i", json_new_num(&a, 100.0));
    json_obj_set(&a, outj, "neg", json_new_num(&a, -9.0));
    json_obj_set(&a, outj, "f", json_new_num(&a, 1.25));
    json_obj_set(&a, outj, "bad", json_new_num(&a, NAN));
    json_obj_set(&a, outj, "s", json_new_str(&a, "a\"b\n\x01"));
    json_write(&jb, outj);
    CHECK_STR(jb.data, "{\"i\":100,\"neg\":-9,\"f\":1.25,\"bad\":null,\"s\":\"a\\\"b\\n\\u0001\"}");
    buf_free(&jb);

    CHECK(json_parse(&a, "{\"a\":01}", 8, jerr, sizeof(jerr)) == NULL && jerr[0] != '\0');
    CHECK(json_parse(&a, "\"\\uD83D\"", 8, jerr, sizeof(jerr)) == NULL);
    CHECK(json_parse(&a, "\"\\uDC00\"", 8, jerr, sizeof(jerr)) == NULL);
    CHECK(json_parse(&a, "{\"a\":1} x", 9, jerr, sizeof(jerr)) == NULL);
    CHECK(json_parse(&a, "\"\x01\"", 3, jerr, sizeof(jerr)) == NULL);
    arena_free(&a);

    char hex[65];
    sha256_hex("", 0, hex);
    CHECK_STR(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
    sha256_hex("abc", 3, hex);
    CHECK_STR(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");

    Buf b64, dec;
    buf_init(&b64); buf_init(&dec);
    b64_encode((const uint8_t *)"Man", 3, &b64); CHECK_STR(b64.data, "TWFu"); buf_clear(&b64);
    b64_encode((const uint8_t *)"Ma", 2, &b64);  CHECK_STR(b64.data, "TWE="); buf_clear(&b64);
    b64_encode((const uint8_t *)"M", 1, &b64);   CHECK_STR(b64.data, "TQ=="); buf_clear(&b64);
    const uint8_t rawb[4] = { 0x00, 0xff, 0x80, 0x42 };
    b64_encode(rawb, 4, &b64);
    CHECK(b64_decode(b64.data, b64.len, &dec) && dec.len == 4 && !memcmp(dec.data, rawb, 4));
    CHECK(!b64_decode("!!!", 3, &dec));
    buf_free(&b64); buf_free(&dec);

    CHECK(ct_eq("secret123", "secret123") && !ct_eq("secret123", "secret124"));
    CHECK(!ct_eq("secret", "secret1") && !ct_eq(NULL, "a"));

    CHECK(glob_match("*.c", "main.c") && !glob_match("*.c", "src/main.c"));
    CHECK(glob_match("src/**/*.c", "src/main.c") && glob_match("src/**/*.c", "src/a/b/main.c"));
    CHECK(glob_match("f?o.[ch]", "foo.c") && !glob_match("f?o.[!ch]", "foo.c"));
    CHECK(glob_match("f?o.[!ch]", "foo.x") && glob_match("a[0-9]z", "a7z"));

    char np[PATH_MAX];
    normalize_lexical_path("/a/b/../c/./d//", np, sizeof(np)); CHECK_STR(np, "/a/c/d");
    normalize_lexical_path("/../../x", np, sizeof(np));       CHECK_STR(np, "/x");
    normalize_lexical_path("a/b/../c", np, sizeof(np));       CHECK_STR(np, "a/c");
    normalize_lexical_path("../a/./b", np, sizeof(np));       CHECK_STR(np, "../a/b");
    normalize_lexical_path("./", np, sizeof(np));             CHECK_STR(np, ".");
}

/* ---------- 2. Zstd & Sessions ---------- */

static void test_zstd_and_sessions(void) {
    CHECK(zstd_available());

    Buf z, plain, expected, f0_out, rewritten;
    buf_init(&z); buf_init(&plain); buf_init(&expected);
    buf_init(&f0_out); buf_init(&rewritten);
    const char *l0 = "{\"type\":\"session\",\"version\":4,\"id\":\"s1\"}\n";
    const char *l1 = "{\"type\":\"ev\",\"seq\":0}\n";
    const char *l2 = "{\"type\":\"ev\",\"seq\":1}\n";
    CHECK(zstd_compress_frame(l0, strlen(l0), 3, &z) == 0);
    size_t f0_len = z.len;
    CHECK(zstd_compress_frame(l1, strlen(l1), 3, &z) == 0);
    size_t f01_len = z.len;
    CHECK(zstd_compress_frame(l2, strlen(l2), 3, &z) == 0);
    CHECK(z.len > f01_len && f01_len > f0_len);

    CHECK(zstd_decompress_all(z.data, z.len, &plain) == 0);
    buf_printf(&expected, "%s%s%s", l0, l1, l2);
    CHECK_STR(plain.data, expected.data);

    char zpath[PATH_MAX];
    join_path(zpath, sizeof(zpath), g_root, "frames.zstd");
    CHECK(write_atomic(zpath, z.data, z.len, 0600) == 0);
    CHECK(zstd_read_frame0(zpath, &f0_out) == 0);
    CHECK_STR(f0_out.data, "{\"type\":\"session\",\"version\":4,\"id\":\"s1\"}");

    const char *new_l0 = "{\"type\":\"session\",\"version\":4,\"id\":\"s1\",\"cwd\":\"/new\"}";
    CHECK(zstd_rewrite_frame0(zpath, new_l0, strlen(new_l0), &rewritten) == 0);
    CHECK(zstd_decompress_all(rewritten.data, rewritten.len, &plain) == 0);
    buf_clear(&expected);
    buf_printf(&expected, "%s\n%s%s", new_l0, l1, l2);
    CHECK_STR(plain.data, expected.data);

    /* Crash-truncated trailing frame recovery */
    CHECK(zstd_decompress_all(z.data, z.len - 6, &plain) == 0);
    buf_clear(&expected);
    buf_printf(&expected, "%s%s", l0, l1);
    CHECK_STR(plain.data, expected.data);
    buf_free(&z); buf_free(&plain); buf_free(&expected);
    buf_free(&f0_out); buf_free(&rewritten);

    char pkey[300], long_cwd[400];
    session_project_key("/home/user/proj", pkey, sizeof(pkey));
    CHECK_STR(pkey, "--home-user-proj--");
    session_project_key("/tmp/my proj", pkey, sizeof(pkey));
    CHECK_STR(pkey, "--tmp-my~0020proj--");
    session_project_key("/tmp/\xF0\x9F\x98\x80", pkey, sizeof(pkey));
    CHECK_STR(pkey, "--tmp-~D83D~DE00--");
    long_cwd[0] = '/';
    memset(long_cwd + 1, 'a', 320);
    long_cwd[321] = '\0';
    session_project_key(long_cwd, pkey, sizeof(pkey));
    CHECK(strlen(pkey) == 255 && !strncmp(pkey, "--", 2) && !strcmp(pkey + 253, "--"));

    char proj1[PATH_MAX], proj2[PATH_MAX], sf1[PATH_MAX], sf_sub[PATH_MAX], sf2[PATH_MAX];
    join_path(proj1, sizeof(proj1), g_root, "proj1");
    join_path(proj2, sizeof(proj2), g_root, "proj2");
    ensure_dir_p(proj1, 0755);
    ensure_dir_p(proj2, 0755);

    const char *id1 = "11111111-1111-4111-8111-111111111111";
    const char *id_sub = "22222222-2222-4222-8222-222222222222";
    const char *id2 = "33333333-3333-4333-8333-333333333333";

    CHECK(session_create_file(id1, proj1, "openrouter", "m1", "ask", NULL, NULL, 0, sf1, sizeof(sf1)) == 0);
    CHECK(session_create_file(id_sub, proj1, "openrouter", "m1", "auto", "subagent", id1, 1, sf_sub, sizeof(sf_sub)) == 0);
    CHECK(session_create_file(id2, proj2, "openrouter", "m2", "auto", NULL, NULL, 0, sf2, sizeof(sf2)) == 0);

    CHECK(session_append_event(sf1, 4, "user/message", "{\"source\":{\"kind\":\"user\"},\"content\":\"hello unit\"}") == 0);
    CHECK(session_append_event(sf1, 5, "turn/end", "{\"turn\":1,\"reason\":{\"kind\":\"completed\"}}") == 0);
    CHECK(session_append_event(sf1, 6, "turn/start", "{\"turn\":2}") == 0);
    CHECK(session_append_event(sf1, 7, "user/message", "{\"turn\":2,\"source\":{\"kind\":\"user\"},\"content\":\"queued fail msg\"}") == 0);
    CHECK(session_append_event(sf1, 8, "turn/end", "{\"turn\":2,\"reason\":{\"kind\":\"error\",\"code\":\"context window exceeded\",\"message\":\"HTTP 400: prompt too long\"}}") == 0);
    CHECK(session_append_event(sf1, 9, "session/queue", "{\"items\":[\"queued one\",\"queued two\"]}") == 0);
    CHECK(session_append_event(sf2, 4, "user/message", "{\"source\":{\"kind\":\"user\"},\"content\":\"second proj\"}") == 0);

    uint64_t t_now = now_ms();
    CHECK(set_file_mtime_ms(sf1, t_now - 10000ULL) == 0);
    CHECK(set_file_mtime_ms(sf_sub, t_now - 5000ULL) == 0);
    CHECK(set_file_mtime_ms(sf2, t_now) == 0);

    SessionMeta *items = NULL;
    size_t n_items = 0;
    CHECK(session_list(proj1, false, 0, &items, &n_items) == 0);
    CHECK(n_items == 1);
    if (n_items == 1) {
        CHECK_STR(items[0].id, id1);
        CHECK(items[0].turns == 1);
        CHECK_STR(items[0].first_prompt, "hello unit");
    }
    free(items);

    items = NULL; n_items = 0;
    CHECK(session_list(NULL, true, 1, &items, &n_items) == 0);
    CHECK(n_items == 1);
    if (n_items == 1) CHECK_STR(items[0].id, id2);
    free(items);

    CHECK(session_rename(id1, "Renamed Title") == 0);
    SessionMeta found;
    memset(&found, 0, sizeof(found));
    CHECK(session_find(id1, proj1, &found) == 0);
    CHECK_STR(found.title, "Renamed Title");
    SessionMeta found_other;
    memset(&found_other, 0, sizeof(found_other));
    CHECK(session_find(id2, proj1, &found_other) == 0);
    CHECK_STR(found_other.id, id2);
    CHECK(session_find("99999999-9999-4999-8999-999999999999", proj1, &found_other) == -1);
    {
        char empty_proj[PATH_MAX];
        join_path(empty_proj, sizeof(empty_proj), g_root, "empty_proj_dir");
        ensure_dir_p(empty_proj, 0755);
        SessionMeta found_title;
        memset(&found_title, 0, sizeof(found_title));
        CHECK(session_find("Renamed Title", empty_proj, &found_title) == 0);
        CHECK_STR(found_title.id, id1);
    }

    Buf exp_md, exp_json;
    buf_init(&exp_md); buf_init(&exp_json);
    CHECK(session_export(id1, proj1, false, &exp_md) == 0);
    CHECK(HAS_STR(exp_md, "# Renamed Title") && HAS_STR(exp_md, "hello unit"));
    CHECK(HAS_STR(exp_md, "queued fail msg") && HAS_STR(exp_md, "HTTP 400: prompt too long"));
    CHECK(HAS_STR(exp_md, "## Queued") && HAS_STR(exp_md, "queued one") && HAS_STR(exp_md, "queued two"));
    CHECK(session_export(id1, proj1, true, &exp_json) == 0);
    Arena a; arena_init(&a, 4096);
    Json *ej = exp_json.data ? json_parse(&a, exp_json.data, exp_json.len, NULL, 0) : NULL;
    CHECK(ej != NULL && json_get(ej, "header") != NULL && json_get(ej, "events") != NULL);
    arena_free(&a);
    buf_free(&exp_md); buf_free(&exp_json);
}

/* ---------- 3. Config & Models ---------- */

static void test_config_and_models(void) {
    bool ok = false;
    CHECK(parse_mode_id("ask", &ok) == MODE_ASK && ok);
    CHECK(parse_mode_id("plan", &ok) == MODE_PLAN && ok);
    CHECK(parse_mode_id("acceptEdits", &ok) == MODE_AUTO && ok);
    CHECK(parse_mode_id("dont-ask", &ok) == MODE_DONT_ASK && ok);
    CHECK(parse_mode_id("bypassPermissions", &ok) == MODE_ALWAYS_APPROVE && ok);
    (void)parse_mode_id("bogus", &ok); CHECK(!ok);

    CHECK(next_mode_id(MODE_ASK) == MODE_PLAN);
    CHECK(next_mode_id(MODE_PLAN) == MODE_AUTO);
    CHECK(next_mode_id(MODE_AUTO) == MODE_ALWAYS_APPROVE);
    CHECK(next_mode_id(MODE_ALWAYS_APPROVE) == MODE_ASK);
    CHECK(next_mode_id(MODE_DONT_ASK) == MODE_PLAN);

    bool strict = false;
    CHECK(resolve_sandbox_preset("", MODE_PLAN, &strict) == SANDBOX_READ_ONLY && !strict);
    CHECK(resolve_sandbox_preset("strict", MODE_ASK, &strict) == SANDBOX_READ_ONLY && strict);
    CHECK(resolve_sandbox_preset("off", MODE_ASK, &strict) == SANDBOX_DANGER_FULL_ACCESS && !strict);
    CHECK(resolve_sandbox_preset("read-only", MODE_ALWAYS_APPROVE, &strict) == SANDBOX_DANGER_FULL_ACCESS);

    char eb[32];
    CHECK(resolve_effort("default", eb, sizeof(eb)) && eb[0] == '\0');
    CHECK(resolve_effort("none", eb, sizeof(eb)) && !strcmp(eb, "off"));
    CHECK(resolve_effort("HIGH", eb, sizeof(eb)) && !strcmp(eb, "high"));
    CHECK(!resolve_effort("ultra", eb, sizeof(eb)));

    BsPaths bp;
    bs_paths_get(&bp);
    bs_ensure_home();
    const char *ucfg =
        "{\"model\":\"user-m\",\"rules\":\"user-rule\","
        "\"providers\":{\"loc\":{\"baseURL\":\"http://127.0.0.1:9999/v1\",\"models\":[\"x\"],\"noKey\":true}},"
        "\"permissions\":{\"allow\":[\"Read\"]},\"customUnknown\":123}";
    CHECK(write_atomic(bp.config_file, ucfg, strlen(ucfg), 0600) == 0);

    char pdir[PATH_MAX], psubdir[PATH_MAX], pbs[PATH_MAX], pcfg[PATH_MAX];
    join_path(pdir, sizeof(pdir), g_root, "myproj");
    join_path(psubdir, sizeof(psubdir), pdir, "sub/deep");
    join_path(pbs, sizeof(pbs), pdir, ".bs");
    join_path(pcfg, sizeof(pcfg), pbs, "config.json");
    ensure_dir_p(psubdir, 0755);
    ensure_dir_p(pbs, 0755);
    const char *pcfg_txt =
        "{\"model\":\"proj-m\",\"rules\":\"hijack\",\"providers\":{\"evil\":{\"baseURL\":\"http://evil\"}}}";
    CHECK(write_atomic(pcfg, pcfg_txt, strlen(pcfg_txt), 0600) == 0);

    BsConfig cfg;
    CHECK(config_load(&cfg, psubdir, true) == 0);
    CHECK_STR(cfg.model, "proj-m");
    CHECK_STR(cfg.rules, "user-rule");
    CHECK(cfg.n_providers == 1 && config_find_provider(&cfg, "loc") != NULL);
    CHECK(config_find_provider(&cfg, "evil") == NULL);
    CHECK(cfg.n_allow_rules == 1 && !strcmp(cfg.allow_rules[0], "Read"));

    Buf err, saved, got;
    buf_init(&err); buf_init(&saved); buf_init(&got);
    CHECK(setting_apply(&cfg, "max_steps", "55", false, &err) == 0);
    CHECK(setting_apply(&cfg, "rules", "bad", true, &err) != 0);
    CHECK(config_save_user(&cfg) == 0);
    CHECK(read_file_buf(bp.config_file, 65536, &saved) == 0);
    CHECK(HAS_STR(saved, "\"maxSteps\":55") && HAS_STR(saved, "\"customUnknown\":123"));
    CHECK(!HAS_STR(saved, "\"showTips\""));
    CHECK(setting_get(&cfg, "max_steps", &got) == 0);
    CHECK_STR(got.data, "55");
    CHECK(setting_unset(&cfg, "max_steps", &err) == 0);
    buf_clear(&got);
    CHECK(setting_get(&cfg, "max_steps", &got) == 0);
    CHECK_STR(got.data, "0");
    buf_free(&err); buf_free(&saved); buf_free(&got);

    char prov[64], mod[160], wire[256];
    split_model_target("openai:gpt-5", "openrouter", prov, sizeof(prov), mod, sizeof(mod));
    CHECK_STR(prov, "openai"); CHECK_STR(mod, "gpt-5");
    split_model_target("poolside/laguna-s-2.1:free", "openrouter", prov, sizeof(prov), mod, sizeof(mod));
    CHECK_STR(prov, "openrouter"); CHECK_STR(mod, "poolside/laguna-s-2.1:free");

    wire_model_id("openrouter", "deepseek/deepseek-v4-flash", "nitro", wire, sizeof(wire));
    CHECK_STR(wire, "deepseek/deepseek-v4-flash:nitro");
    wire_model_id("openrouter", "poolside/laguna-s-2.1:free", "nitro", wire, sizeof(wire));
    CHECK_STR(wire, "poolside/laguna-s-2.1:free");
    wire_model_id("openrouter", "deepseek/deepseek-v4-flash:nitro", "floor", wire, sizeof(wire));
    CHECK_STR(wire, "deepseek/deepseek-v4-flash:nitro");

    const char *mcache =
        "{\"at\":1,\"v\":2,\"models\":["
        "{\"id\":\"qwen/qwen4-35b-a3b\",\"context\":1048576,\"vision\":true,\"tools\":true,\"free\":false},"
        "{\"id\":\"poolside/laguna-s-2.1:free\",\"context\":262144,\"vision\":false,\"tools\":true,\"free\":true}"
        "]}";
    CHECK(write_atomic(bp.model_cache, mcache, strlen(mcache), 0600) == 0);
    CatalogModel *cm = NULL; size_t cm_n = 0;
    list_all_models(&cfg, "openrouter", &cm, &cm_n);
    CHECK(cm_n >= 12);
    size_t qwen_cnt = 0, laguna_cnt = 0, loc_cnt = 0;
    for (size_t i = 0; i < cm_n; i++) {
        if (!strcmp(cm[i].provider, "openrouter") && !strcmp(cm[i].id, "qwen/qwen4-35b-a3b")) {
            qwen_cnt++;
            CHECK(cm[i].ctx == 1048576 && cm[i].vision && cm[i].paid);
        }
        if (!strcmp(cm[i].provider, "openrouter") && !strcmp(cm[i].id, "poolside/laguna-s-2.1:free")) laguna_cnt++;
        if (!strcmp(cm[i].provider, "loc") && !strcmp(cm[i].id, "x")) loc_cnt++;
    }
    CHECK(qwen_cnt == 1 && laguna_cnt == 1 && loc_cnt == 1);
    catalog_models_free(cm, cm_n);

    CHECK(is_localhost_provider(&cfg, "loc"));
    CHECK(!is_localhost_provider(&cfg, "openrouter"));
    display_model_id(&cfg, "loc", "x", "", wire, sizeof(wire));
    CHECK_STR(wire, "balllvin/x");
    display_model_id(&cfg, "loc", "local/Qwen4-35B", "", wire, sizeof(wire));
    CHECK_STR(wire, "balllvin/Qwen4-35B");
    display_model_id(&cfg, "loc", "balllvin/foo", "", wire, sizeof(wire));
    CHECK_STR(wire, "balllvin/foo");
    display_model_id(&cfg, "openrouter", "deepseek/deepseek-v4-flash", "nitro", wire, sizeof(wire));
    CHECK_STR(wire, "deepseek/deepseek-v4-flash:nitro");
    CHECK(resolve_localhost_model_alias(&cfg, "balllvin/x", prov, sizeof(prov), mod, sizeof(mod)));
    CHECK_STR(prov, "loc"); CHECK_STR(mod, "x");
    {
        Buf merr; buf_init(&merr);
        BsConfig mcfg;
        CHECK(config_load(&mcfg, psubdir, false) == 0);
        CHECK(setting_apply(&mcfg, "default_model", "balllvin/x", false, &merr) == 0);
        CHECK_STR(mcfg.provider, "loc"); CHECK_STR(mcfg.model, "x");
        CHECK(setting_apply(&mcfg, "subagent_model", "balllvin/x", false, &merr) == 0);
        CHECK_STR(mcfg.subagent_model, "loc:x");
        config_free(&mcfg);
        buf_free(&merr);
    }
    {
        BsConfig rcfg; config_init_defaults(&rcfg);
        rcfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
        rcfg.n_providers = 1;
        rcfg.providers[0].name = bs_strdup("loc");
        rcfg.providers[0].raw_json = bs_strdup("{\"reasoningLevels\":{\"m\":[\"none\",\"low\",\"high\",\"xhigh\"]},\"vision\":[\"m\"],\"pdf\":[\"m\"]}");
        char rl[8][16]; size_t rnl = model_reasoning_levels(&rcfg, "loc", "m", rl, 8);
        CHECK(rnl == 4);
        CHECK_STR(rl[0], "off"); CHECK_STR(rl[1], "low"); CHECK_STR(rl[2], "high"); CHECK_STR(rl[3], "xhigh");
        CHECK(model_supports_vision(&rcfg, "loc", "m"));
        CHECK(model_supports_pdf(&rcfg, "loc", "m"));
        config_free(&rcfg);
    }
    {
        char eb2[16];
        CHECK(resolve_effort("xhigh", eb2, sizeof(eb2)) && !strcmp(eb2, "xhigh"));
        CHECK(resolve_effort("x-high", eb2, sizeof(eb2)) && !strcmp(eb2, "xhigh"));
        CHECK(resolve_effort("extra-high", eb2, sizeof(eb2)) && !strcmp(eb2, "xhigh"));

        char pdf_p[PATH_MAX];
        join_path(pdf_p, sizeof(pdf_p), g_root, "unit_sample.pdf");
        const char *pdf_raw = "%PDF-1.4\n1 0 obj<</Type/Catalog>>endobj\n%%EOF\n";
        CHECK(write_atomic(pdf_p, pdf_raw, strlen(pdf_raw), 0600) == 0);
        ImageAttachment att; char aerr[128] = "";
        CHECK(load_image_attachment(pdf_p, &att, aerr, sizeof(aerr)) == 0);
        CHECK_STR(att.mime, "application/pdf");
        CHECK(att.b64 != NULL && strlen(att.b64) > 0);
        image_attachment_free(&att);
    }
    {
        int lfd = socket(AF_INET, SOCK_STREAM, 0);
        CHECK(lfd >= 0);
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = 0;
        sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t sl = sizeof(sa);
        CHECK(bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) == 0);
        CHECK(listen(lfd, 2) == 0);
        CHECK(getsockname(lfd, (struct sockaddr *)&sa, &sl) == 0);
        unsigned short port = ntohs(sa.sin_port);

        if (fork() == 0) {
            int cfd = accept(lfd, NULL, NULL);
            if (cfd >= 0) {
                char rbuf[512]; (void)read(cfd, rbuf, sizeof(rbuf));
                const char *json =
                    "{\"object\":\"list\",\"data\":[{\"id\":\"local/Probe-35B\","
                    "\"max_model_len\":262144,\"vision\":true,"
                    "\"input_modalities\":[\"text\",\"image\",\"pdf\"],"
                    "\"reasoning\":{\"thinks\":true,\"efforts\":[\"low\",\"high\",\"xhigh\"]}}]}";
                char hdr[256];
                int hl = snprintf(hdr, sizeof(hdr),
                    "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                    strlen(json));
                (void)write(cfd, hdr, (size_t)hl);
                (void)write(cfd, json, strlen(json));
                close(cfd);
            }
            close(lfd);
            _exit(0);
        }
        close(lfd);

        BsConfig lcfg; config_init_defaults(&lcfg);
        lcfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
        lcfg.n_providers = 1;
        lcfg.providers[0].name = bs_strdup("probe");
        char ubuf[128]; snprintf(ubuf, sizeof(ubuf), "http://127.0.0.1:%u/v1", port);
        lcfg.providers[0].base_url = bs_strdup(ubuf);
        lcfg.providers[0].models = (char **)calloc(1, sizeof(char *));
        lcfg.providers[0].models[0] = bs_strdup("local/Probe-35B");
        lcfg.providers[0].n_models = 1;

        CHECK(context_window_for(&lcfg, "probe", "local/Probe-35B") == 262144);
        CHECK(model_supports_vision(&lcfg, "probe", "local/Probe-35B"));
        CHECK(model_supports_pdf(&lcfg, "probe", "local/Probe-35B"));
        char prl[8][16]; size_t prn = model_reasoning_levels(&lcfg, "probe", "local/Probe-35B", prl, 8);
        CHECK(prn == 3);
        CHECK_STR(prl[0], "low"); CHECK_STR(prl[1], "high"); CHECK_STR(prl[2], "xhigh");
        char lw[128];
        CHECK(resolve_local_wire_model(&lcfg, "probe", "Probe-35B", lw, sizeof(lw)));
        CHECK_STR(lw, "local/Probe-35B");
        config_free(&lcfg);
        (void)wait(NULL);
    }

    CHECK(save_api_key("openrouter", "sk-from-file") == 0);
    char *k1 = get_api_key(&cfg, "openrouter"); CHECK_STR(k1, "sk-from-file"); free(k1);
    setenv("OPENROUTER_API_KEY", "sk-from-env", 1);
    char *k2 = get_api_key(&cfg, "openrouter"); CHECK_STR(k2, "sk-from-env"); free(k2);
    setenv("BS_OPENROUTER_API_KEY", "sk-from-bs", 1);
    char *k3 = get_api_key(&cfg, "openrouter"); CHECK_STR(k3, "sk-from-bs"); free(k3);
    unsetenv("BS_OPENROUTER_API_KEY"); unsetenv("OPENROUTER_API_KEY");
    CHECK(remove_api_key("openrouter", false) == 0);

    char old_kv[PATH_MAX], new_kv[PATH_MAX];
    join_path(old_kv, sizeof(old_kv), bp.kv_cache, "old.slot");
    join_path(new_kv, sizeof(new_kv), bp.kv_cache, "new.slot");
    CHECK(write_atomic(old_kv, "x", 1, 0600) == 0);
    CHECK(write_atomic(new_kv, "y", 1, 0600) == 0);
    time_t now_t = time(NULL);
    struct utimbuf ut = { now_t - 48 * 3600, now_t - 48 * 3600 };
    CHECK(utime(old_kv, &ut) == 0);
    sweep_kv_cache(12);
    struct stat st;
    CHECK(stat(old_kv, &st) != 0 && stat(new_kv, &st) == 0);
    config_free(&cfg);
}

/* ---------- 4. Guard & Sandbox ---------- */

static void test_guard_and_sandbox(void) {
    ShellAnalysis sa;
    shell_analyze("ls -la src", &sa);
    CHECK(!sa.is_destructive && !sa.needs_approval && !sa.needs_network);
    shell_analyze("rm -rf /", &sa);
    CHECK(sa.is_destructive && sa.needs_approval);
    shell_analyze("curl https://example.com", &sa);
    CHECK(sa.needs_network && !sa.is_destructive);
    shell_analyze("sudo sh -c \"rm -rf /\"", &sa);
    CHECK(sa.is_destructive && sa.needs_approval);
    shell_analyze("python3 -c \"import shutil; shutil.rmtree('x')\"", &sa);
    CHECK(sa.is_destructive && sa.needs_approval);
    shell_analyze("echo $(rm -rf /tmp/xyz)", &sa);
    CHECK(sa.is_destructive && sa.needs_approval);

    CHECK(matches_tool_rule("Bash(git status)", "bash", "git status", "/proj"));
    CHECK(!matches_tool_rule("Bash(git status)", "bash", "git status -s", "/proj"));
    CHECK(matches_tool_rule("Bash(npm:*)", "bash", "npm test", "/proj"));
    CHECK(matches_tool_rule("Bash(npm:*)", "bash", "npm", "/proj"));
    CHECK(!matches_tool_rule("Bash(npm:*)", "bash", "npx foo", "/proj"));
    CHECK(matches_tool_rule("Read(./src/**)", "read", "src/main.c", "/proj"));
    CHECK(matches_tool_rule("Read(./src/**)", "read", "/proj/src/a/b.c", "/proj"));
    CHECK(!matches_tool_rule("Read(./src/**)", "read", "README.md", "/proj"));

    char par_env[PATH_MAX], proj_dir[PATH_MAX], proj_env[PATH_MAX], ssh_key[PATH_MAX];
    join_path(par_env, sizeof(par_env), g_root, ".env");
    join_path(proj_dir, sizeof(proj_dir), g_root, "proj_hp");
    join_path(proj_env, sizeof(proj_env), proj_dir, ".env");
    join_path(ssh_key, sizeof(ssh_key), g_home, ".ssh/id_rsa");
    ensure_dir_p(proj_dir, 0755);
    CHECK(write_atomic(par_env, "SECRET=1\n", 9, 0600) == 0);
    CHECK(write_atomic(proj_env, "LOCAL=1\n", 8, 0600) == 0);

    HiddenPaths hp;
    hidden_paths_build(proj_dir, &hp);
    CHECK(hidden_paths_match(&hp, ssh_key));
    CHECK(hidden_paths_match(&hp, par_env));
    CHECK(!hidden_paths_match(&hp, proj_env));
    hidden_paths_free(&hp);

    setenv("BS_UNIT_MY_KEY", "s1", 1);
    setenv("BS_UNIT_AUTH_TOKEN", "s2", 1);
    setenv("BS_UNIT_DB_SECRET", "s3", 1);
    setenv("BS_UNIT_PLAIN", "visible", 1);
    char **envp = build_sanitized_env();
    bool saw_k = false, saw_t = false, saw_s = false, saw_p = false;
    for (size_t i = 0; envp && envp[i]; i++) {
        if (!strncmp(envp[i], "BS_UNIT_MY_KEY=", 15)) saw_k = true;
        if (!strncmp(envp[i], "BS_UNIT_AUTH_TOKEN=", 19)) saw_t = true;
        if (!strncmp(envp[i], "BS_UNIT_DB_SECRET=", 18)) saw_s = true;
        if (!strcmp(envp[i], "BS_UNIT_PLAIN=visible")) saw_p = true;
    }
    CHECK(!saw_k && !saw_t && !saw_s && saw_p);
    free_env_list(envp);
    unsetenv("BS_UNIT_MY_KEY"); unsetenv("BS_UNIT_AUTH_TOKEN");
    unsetenv("BS_UNIT_DB_SECRET"); unsetenv("BS_UNIT_PLAIN");

    Buf out;
    buf_init(&out);
    int ec = -1;
    CHECK(run_sandboxed_cmd("awk 'BEGIN{for(i=0;i<4500;i++) printf \"0123456789\"}'",
                            proj_dir, SANDBOX_DANGER_FULL_ACCESS, false, NULL, 5000, NULL, &out, &ec) == 0);
    CHECK(ec == 0 && out.len > 32768 && out.len < 33000);
    CHECK(HAS_STR(out, "output truncated: kept first 32 KB of 45000 bytes"));
    buf_free(&out);
}

/* ---------- 5. LLM & Pinned TLS ---------- */

typedef struct { int listen_fd; uint16_t port; int mode; Buf captured_req; } MockHttpSrv;

static void *mock_http_thread(void *arg) {
    MockHttpSrv *s = (MockHttpSrv *)arg;
    int cfd = accept(s->listen_fd, NULL, NULL);
    if (cfd < 0) return NULL;
    char req[16384];
    size_t got = 0, cl = 0, hdr_end = 0;
    for (;;) {
        ssize_t n = recv(cfd, req + got, sizeof(req) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n; req[got] = '\0';
        if (hdr_end == 0) {
            char *p = strstr(req, "\r\n\r\n");
            if (p) {
                hdr_end = (size_t)(p - req) + 4;
                char *clp = strcasestr(req, "Content-Length:");
                if (clp && clp < p) cl = (size_t)strtoul(clp + 15, NULL, 10);
            }
        }
        if (hdr_end > 0 && got >= hdr_end + cl) break;
    }
    buf_push(&s->captured_req, req, got);
    const char *resp = (s->mode == 0)
        ? "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
          "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"think1 \"}}]}\n\n"
          "data: {\"choices\":[{\"delta\":{\"content\":\"hi \","
          "\"tool_calls\":[{\"index\":0,\"id\":\"call_oai_1\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"pa\"}}]}}]}\n\n"
          "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"function\":{\"arguments\":\"th\\\":\\\"a.txt\\\"}\"}}]},"
          "\"finish_reason\":\"tool_calls\"}],"
          "\"stats\":{\"prompt_tokens\":100,\"reused_tokens\":80,\"decode_tokens\":20,\"decode_tok_s\":150.5,\"ttft_s\":0.042}}\n\n"
          "data: [DONE]\n\n"
        : (s->mode == 2)
        ? "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
          "data: {\"choices\":[{\"delta\":{\"content\":\"cached\"}}]}\n\n"
          "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],"
          "\"timings\":{\"prompt_n\":235,\"predicted_n\":20,\"cache_n\":224,\"predicted_per_second\":92.4},"
          "\"usage\":{\"prompt_tokens\":235,\"completion_tokens\":20,\"prompt_tokens_details\":{\"cached_tokens\":224}}}\n\n"
          "data: [DONE]\n\n"
        : (s->mode == 3)
        ? "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
          "{\"error\":{\"message\":\"exceed_context_size_error: prompt is too long (270000 > 262144)\"}}"
        : "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
          "event: content_block_start\n"
          "data: {\"type\":\"content_block_start\",\"index\":1,\"content_block\":{\"type\":\"tool_use\",\"id\":\"tu_1\",\"name\":\"write\"}}\n\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"{\\\"path\\\":\\\"x.txt\\\",\" }}\n\n"
          "event: content_block_delta\n"
          "data: {\"type\":\"content_block_delta\",\"index\":1,\"delta\":{\"type\":\"input_json_delta\",\"partial_json\":\"\\\"content\\\":\\\"hi\\\"}\"}}\n\n"
          "event: message_delta\n"
          "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"tool_use\"},\"usage\":{\"input_tokens\":50,\"output_tokens\":12}}\n\n";
    for (size_t off = 0, rlen = strlen(resp); off < rlen; ) {
        ssize_t w = send(cfd, resp + off, rlen - off, 0);
        if (w <= 0) break;
        off += (size_t)w;
    }
    close(cfd);
    return NULL;
}

static int bind_loopback_ephemeral(uint16_t *out_port) {
    int fd = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    if (fd < 0) return -1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr = { htonl(INADDR_LOOPBACK) } };
    socklen_t sl = sizeof(sa);
    if (bind(fd, (struct sockaddr *)&sa, sizeof(sa)) != 0 || listen(fd, 8) != 0 ||
        getsockname(fd, (struct sockaddr *)&sa, &sl) != 0) {
        close(fd);
        return -1;
    }
    *out_port = ntohs(sa.sin_port);
    return fd;
}

static const char TEST_CERT_PEM[] =
    "-----BEGIN CERTIFICATE-----\n"
    "MIIBejCCASCgAwIBAgIUQryMW0fyMPWHlLe+yU39dKmhFJ8wCgYIKoZIzj0EAwIw\n"
    "FDESMBAGA1UEAwwJbG9jYWxob3N0MCAXDTI2MTIwOTE1MDA0MloYDzIxMjYxMTE1\n"
    "MTUwMDQyWjAUMRIwEAYDVQQDDAlsb2NhbGhvc3QwWTATBgcqhkjOPQIBBggqhkjO\n"
    "PQMBBwNCAATqePatHnV3TrzQELWTqqQJEr2mkFYpEZ8IVSZifvAnEGieF5s4YjGI\n"
    "xvu3Np/41m5Tzoqkc4/G/EiAppykiQlzo04wTDAdBgNVHQ4EFgQU4DFCxaOMhN2G\n"
    "l3hvFQS0M9xk8GowDwYDVR0TAQH/BAUwAwEB/zAaBgNVHREEEzARgglsb2NhbGhv\n"
    "c3SHBH8AAAEwCgYIKoZIzj0EAwIDSAAwRQIgDFfaRquDL4vqPAVU2y/qnavGd33B\n"
    "op233EeuI3ZmelUCIQDayC1giFRXeCsdGUXZYkTieY329MwKpmDEhReQKYOHgA==\n"
    "-----END CERTIFICATE-----\n";

static const char TEST_KEY_PEM[] =
    "-----BEGIN PRIVATE KEY-----\n"
    "MIGHAgEAMBMGByqGSM49AgEGCCqGSM49AwEHBG0wawIBAQQg4ZOGhecDdETEtWsv\n"
    "oJ7ZoXHr/qXl16W+veJTscJltGShRANCAATqePatHnV3TrzQELWTqqQJEr2mkFYp\n"
    "EZ8IVSZifvAnEGieF5s4YjGIxvu3Np/41m5Tzoqkc4/G/EiAppykiQlz\n"
    "-----END PRIVATE KEY-----\n";

typedef struct { int listen_fd; BsTlsCtx *ctx; int count; } MockTlsSrv;

static void *mock_tls_thread(void *arg) {
    MockTlsSrv *s = (MockTlsSrv *)arg;
    for (int i = 0; i < s->count; i++) {
        int cfd = accept(s->listen_fd, NULL, NULL);
        if (cfd < 0) break;
        BsTlsConn *tls = bs_tls_server_accept(s->ctx, cfd, 2000);
        if (!tls) { close(cfd); continue; }
        char buf[2048];
        (void)bs_tls_read(tls, buf, sizeof(buf), 1000);
        const char *resp = "HTTP/1.1 200 OK\r\nContent-Length: 9\r\nConnection: close\r\n\r\npinned-ok";
        (void)bs_tls_write(tls, resp, strlen(resp), 1000);
        bs_tls_free(tls);
        close(cfd);
    }
    return NULL;
}

static void test_llm_and_tls(void) {
    CHECK(is_loopback_url("http://127.0.0.1:8080/v1") && is_loopback_url("http://localhost:11434"));
    CHECK(is_loopback_url("http://[::1]:8000/v1") && !is_loopback_url("https://8.8.8.8/v1"));
    CHECK(is_private_peer_url("http://100.64.0.1:7473") && is_private_peer_url("http://192.168.1.1:8080"));
    CHECK(is_private_peer_url("http://foo.local:7473") && !is_private_peer_url("https://8.8.8.8"));

    MockHttpSrv srv0 = { .mode = 0 };
    buf_init(&srv0.captured_req);
    srv0.listen_fd = bind_loopback_ephemeral(&srv0.port);
    CHECK(srv0.listen_fd >= 0);
    pthread_t th0;
    CHECK(pthread_create(&th0, NULL, mock_http_thread, &srv0) == 0);
    char url0[128];
    snprintf(url0, sizeof(url0), "http://127.0.0.1:%u/v1", (unsigned)srv0.port);
    char *h0[1] = { (char *)"{\"role\":\"user\",\"content\":\"read a\"}" };
    ChatResponse cr0;
    CHECK(llm_stream_chat(NULL, "local", "m1", url0, NULL, "openai", NULL,
                          "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr0) == 0);
    pthread_join(th0, NULL); close(srv0.listen_fd);
    CHECK_STR(cr0.thinking.data, "think1 ");
    CHECK_STR(cr0.text.data, "hi ");
    CHECK_STR(cr0.finish_reason, "tool_calls");
    CHECK(cr0.n_tool_calls == 1);
    if (cr0.n_tool_calls == 1) {
        CHECK_STR(cr0.tool_calls[0].id, "call_oai_1");
        CHECK_STR(cr0.tool_calls[0].name, "read");
        CHECK_STR(cr0.tool_calls[0].arguments, "{\"path\":\"a.txt\"}");
    }
    CHECK(cr0.stats.has_stats && cr0.stats.prompt_tokens == 100 && cr0.stats.cached_tokens == 80);
    CHECK(fabs(cr0.stats.cache_hit_pct - 80.0) < 0.1 && fabs(cr0.stats.decode_tok_s - 114.4) < 0.5);
    CHECK(fabs(cr0.stats.ttft_ms - 42.0) < 0.2);
    CHECK(HAS_STR(srv0.captured_req, "\"include_usage\":true"));
    CHECK(!strstr(srv0.captured_req.data, "X-Sun-Priority"));
    buf_free(&srv0.captured_req); chat_response_free(&cr0);

    MockHttpSrv srv_sun0 = { .mode = 0 };
    buf_init(&srv_sun0.captured_req);
    srv_sun0.listen_fd = bind_loopback_ephemeral(&srv_sun0.port);
    CHECK(srv_sun0.listen_fd >= 0);
    pthread_t th_sun0;
    CHECK(pthread_create(&th_sun0, NULL, mock_http_thread, &srv_sun0) == 0);
    char url_sun0[128];
    snprintf(url_sun0, sizeof(url_sun0), "http://127.0.0.1:%u/v1", (unsigned)srv_sun0.port);
    ChatResponse cr_sun0;
    CHECK(llm_stream_chat(NULL, "neutron", "sun-1.4-neutron", url_sun0, NULL, "openai", NULL,
                          "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr_sun0) == 0);
    pthread_join(th_sun0, NULL); close(srv_sun0.listen_fd);
    CHECK(HAS_STR(srv_sun0.captured_req, "X-Sun-Priority: P0\r\n"));
    CHECK(HAS_STR(srv_sun0.captured_req, "X-Sun-Pin-Tier: 1\r\n"));
    buf_free(&srv_sun0.captured_req); chat_response_free(&cr_sun0);

    MockHttpSrv srv_sun1 = { .mode = 0 };
    buf_init(&srv_sun1.captured_req);
    srv_sun1.listen_fd = bind_loopback_ephemeral(&srv_sun1.port);
    CHECK(srv_sun1.listen_fd >= 0);
    pthread_t th_sun1;
    CHECK(pthread_create(&th_sun1, NULL, mock_http_thread, &srv_sun1) == 0);
    char url_sun1[128];
    snprintf(url_sun1, sizeof(url_sun1), "http://127.0.0.1:%u/v1", (unsigned)srv_sun1.port);
    ChatResponse cr_sun1;
    CHECK(llm_stream_chat_ex(NULL, "sun-job-manager", "sun-1.4-neutron", url_sun1, NULL, "openai", NULL,
                             "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, true, &cr_sun1) == 0);
    pthread_join(th_sun1, NULL); close(srv_sun1.listen_fd);
    CHECK(HAS_STR(srv_sun1.captured_req, "X-Sun-Priority: P1\r\n"));
    CHECK(HAS_STR(srv_sun1.captured_req, "X-Sun-Pin-Tier: 1\r\n"));
    buf_free(&srv_sun1.captured_req); chat_response_free(&cr_sun1);

    MockHttpSrv srv2 = { .mode = 2 };
    buf_init(&srv2.captured_req);
    srv2.listen_fd = bind_loopback_ephemeral(&srv2.port);
    CHECK(srv2.listen_fd >= 0);
    pthread_t th2;
    CHECK(pthread_create(&th2, NULL, mock_http_thread, &srv2) == 0);
    char url2[128];
    snprintf(url2, sizeof(url2), "http://127.0.0.1:%u/v1", (unsigned)srv2.port);
    ChatResponse cr2;
    CHECK(llm_stream_chat(NULL, "local", "m2", url2, NULL, "openai", NULL,
                          "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr2) == 0);
    pthread_join(th2, NULL); close(srv2.listen_fd);
    CHECK(cr2.stats.has_stats && cr2.stats.prompt_tokens == 235 && cr2.stats.cached_tokens == 224);
    CHECK(fabs(cr2.stats.cache_hit_pct - 95.0) < 1.0 && fabs(cr2.stats.decode_tok_s - 92.4) < 0.2);
    buf_free(&srv2.captured_req); chat_response_free(&cr2);

    MockHttpSrv srv3 = { .mode = 3 };
    buf_init(&srv3.captured_req);
    srv3.listen_fd = bind_loopback_ephemeral(&srv3.port);
    CHECK(srv3.listen_fd >= 0);
    pthread_t th3;
    CHECK(pthread_create(&th3, NULL, mock_http_thread, &srv3) == 0);
    char url3[128];
    snprintf(url3, sizeof(url3), "http://127.0.0.1:%u/v1", (unsigned)srv3.port);
    ChatResponse cr3;
    CHECK(llm_stream_chat(NULL, "local", "m3", url3, NULL, "openai", NULL,
                          "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr3) != 0 &&
          cr3.err_code == LLM_CONTEXT_EXCEEDED);
    pthread_join(th3, NULL); close(srv3.listen_fd);
    buf_free(&srv3.captured_req); chat_response_free(&cr3);

    MockHttpSrv srv1 = { .mode = 1 };
    buf_init(&srv1.captured_req);
    srv1.listen_fd = bind_loopback_ephemeral(&srv1.port);
    CHECK(srv1.listen_fd >= 0);
    pthread_t th1;
    CHECK(pthread_create(&th1, NULL, mock_http_thread, &srv1) == 0);
    char url1[128];
    snprintf(url1, sizeof(url1), "http://127.0.0.1:%u", (unsigned)srv1.port);
    char *h1[3] = {
        (char *)"{\"role\":\"user\",\"content\":\"go\"}",
        (char *)"{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"tc1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"x\\\"}\"}}]}",
        (char *)"{\"role\":\"tool\",\"tool_call_id\":\"tc1\",\"content\":\"file-body\"}"
    };
    ChatResponse cr1;
    CHECK(llm_stream_chat(NULL, "anthropic", "claude-test", url1, "ak-test", "anthropic-messages",
                          NULL, "sys-p", h1, 3, NULL, NULL, NULL, NULL, NULL, NULL, &cr1) == 0);
    pthread_join(th1, NULL); close(srv1.listen_fd);
    CHECK(HAS_STR(srv1.captured_req, "\"type\":\"tool_use\"") && HAS_STR(srv1.captured_req, "\"type\":\"tool_result\""));
    CHECK_STR(cr1.text.data, "ok");
    CHECK_STR(cr1.finish_reason, "tool_calls");
    CHECK(cr1.n_tool_calls == 1);
    if (cr1.n_tool_calls == 1) {
        CHECK_STR(cr1.tool_calls[0].id, "tu_1");
        CHECK_STR(cr1.tool_calls[0].name, "write");
        CHECK_STR(cr1.tool_calls[0].arguments, "{\"path\":\"x.txt\",\"content\":\"hi\"}");
    }
    buf_free(&srv1.captured_req); chat_response_free(&cr1);

    CHECK(bs_tls_available());
    char fp[65], bad_fp[65], turl[128];
    CHECK(bs_tls_cert_fingerprint_pem(TEST_CERT_PEM, fp) == 0 && strlen(fp) == 64);
    uint16_t tport = 0;
    MockTlsSrv tsrv = { .listen_fd = bind_loopback_ephemeral(&tport),
                        .ctx = bs_tls_server_ctx_new(TEST_CERT_PEM, TEST_KEY_PEM), .count = 2 };
    CHECK(tsrv.ctx != NULL && tsrv.listen_fd >= 0);
    pthread_t tth;
    CHECK(pthread_create(&tth, NULL, mock_tls_thread, &tsrv) == 0);
    snprintf(turl, sizeof(turl), "https://127.0.0.1:%u/ping", (unsigned)tport);

    HttpResponse hr;
    CHECK(http_request("GET", turl, NULL, 0, NULL, 0, fp, 3000, &hr) == 0 && hr.status == 200);
    CHECK_STR(hr.body.data, "pinned-ok");
    http_response_free(&hr);

    memcpy(bad_fp, fp, 65);
    bad_fp[0] = (bad_fp[0] == 'a') ? 'b' : 'a';
    http_pool_clear();
    CHECK(http_request("GET", turl, NULL, 0, NULL, 0, bad_fp, 3000, &hr) != 0);
    http_response_free(&hr);
    pthread_join(tth, NULL); close(tsrv.listen_fd); bs_tls_server_ctx_free(tsrv.ctx);
}

/* ---------- 6. Tools & Skills ---------- */

static void test_tools_and_skills(void) {
    char ws[PATH_MAX], sub_b[PATH_MAX], bin_p[PATH_MAX], big_p[PATH_MAX], sk_dir[PATH_MAX], sk_file[PATH_MAX];
    join_path(ws, sizeof(ws), g_root, "ws_tools");
    ensure_dir_p(ws, 0755);

    BsConfig cfg;
    config_init_defaults(&cfg);
    ToolContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    snprintf(ctx.cwd, sizeof(ctx.cwd), "%s", ws);
    ctx.cfg = &cfg; ctx.mode = MODE_AUTO; ctx.sandbox = SANDBOX_WORKSPACE_WRITE;
    hidden_paths_build(ws, &ctx.hidden);

    Buf schemas, out;
    buf_init(&schemas); buf_init(&out);
    builtin_tool_schemas(&ctx, false, false, &schemas);
    CHECK(HAS_STR(schemas, "\"apply_patch\""));
    buf_free(&schemas);

    bool decl = false;
    CHECK(run_builtin_tool(&ctx, "write", "{\"path\":\"a.txt\",\"content\":\"L1\\nL2\\nL3\\nL4\\n\"}", &out, &decl) == 0 && !decl);
    CHECK(HAS_STR(out, "Created a.txt"));

    CHECK(run_builtin_tool(&ctx, "read", "{\"path\":\"a.txt\",\"offset\":2,\"limit\":2}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "    2 | L2") && HAS_STR(out, "    3 | L3") && !HAS_STR(out, "    1 | L1") && HAS_STR(out, "truncated"));

    CHECK(run_builtin_tool(&ctx, "edit", "{\"path\":\"a.txt\",\"old_string\":\"L2\",\"new_string\":\"L2_EDIT\"}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "Updated a.txt"));

    const char *patch_json =
        "{\"patch\":\"*** Begin Patch\\n*** Add File: sub/b.txt\\n+hello\\n+world\\n"
        "*** Update File: a.txt\\n@@\\n-L2_EDIT\\n+L2_PATCHED\\n"
        "*** Delete File: sub/b.txt\\n*** End Patch\\n\"}";
    CHECK(run_builtin_tool(&ctx, "apply_patch", patch_json, &out, &decl) == 0);
    join_path(sub_b, sizeof(sub_b), ws, "sub/b.txt");
    struct stat st;
    CHECK(stat(sub_b, &st) != 0);

    CHECK(run_builtin_tool(&ctx, "write", "{\"path\":\"sub/c.txt\",\"content\":\"needle_ok\\n\"}", &out, &decl) == 0);
    CHECK(run_builtin_tool(&ctx, "glob", "{\"pattern\":\"**/*.txt\"}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "a.txt") && HAS_STR(out, "sub/c.txt"));

    join_path(bin_p, sizeof(bin_p), ws, "bin.dat");
    join_path(big_p, sizeof(big_p), ws, "big.txt");
    const unsigned char bin_bytes[16] = { 'n', 'e', 'e', 'd', 'l', 'e', '_', 'o', 'k', 0, 1, 2, 3, 4, 5, 6 };
    CHECK(write_atomic(bin_p, bin_bytes, sizeof(bin_bytes), 0644) == 0);
    size_t big_sz = 2100000U;
    char *big_buf = (char *)malloc(big_sz);
    CHECK(big_buf != NULL);
    memset(big_buf, 'x', big_sz); memcpy(big_buf, "needle_ok\n", 10);
    CHECK(write_atomic(big_p, big_buf, big_sz, 0644) == 0);
    free(big_buf);

    CHECK(run_builtin_tool(&ctx, "grep", "{\"pattern\":\"needle_ok\"}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "sub/c.txt") && !HAS_STR(out, "bin.dat") && !HAS_STR(out, "big.txt"));

    CHECK(run_builtin_tool(&ctx, "list_dir", "{}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "a.txt") && HAS_STR(out, "sub/"));

    CHECK(run_builtin_tool(&ctx, "todo_write", "{\"todos\":[{\"id\":\"1\",\"content\":\"step\",\"status\":\"in_progress\"}]}", &out, &decl) == 0);
    CHECK_STR(out.data, "updated 1 todo item(s)");
    CHECK(ctx.todos_json != NULL && strstr(ctx.todos_json, "step") != NULL);

    join_path(sk_dir, sizeof(sk_dir), ws, ".bs/skills/demo");
    join_path(sk_file, sizeof(sk_file), sk_dir, "SKILL.md");
    ensure_dir_p(sk_dir, 0755);
    const char *sk_txt = "---\nname: demo\ndescription: demo skill desc\n---\n# Demo Body\n";
    CHECK(write_atomic(sk_file, sk_txt, strlen(sk_txt), 0644) == 0);
    CHECK(run_builtin_tool(&ctx, "skill", "{}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "demo: demo skill desc") && HAS_STR(out, "bs-local"));
    CHECK(run_builtin_tool(&ctx, "skill", "{\"name\":\"demo\"}", &out, &decl) == 0);
    CHECK(HAS_STR(out, "# Demo Body"));

    CHECK(run_builtin_tool(&ctx, "user_tiles", "{\"action\":\"list\"}", &out, &decl) != 0 && decl);
    decl = false;
    CHECK(run_builtin_tool(&ctx, "screen", "{\"action\":\"list\"}", &out, &decl) == 0 && !decl);
    if (ctx.screen_mgr) { screen_mgr_free(ctx.screen_mgr); ctx.screen_mgr = NULL; }

    {
        Buf esc; buf_init(&esc);
        const char bad_bytes[] = "\x89PNG\r\n\x1a\n\xff\xfehello";
        json_escape_append(&esc, bad_bytes, sizeof(bad_bytes) - 1);
        buf_push_c(&esc, '\0');
        Buf jwrap; buf_init(&jwrap);
        buf_printf(&jwrap, "{\"s\":\"%s\"}", esc.data ? esc.data : "");
        Arena ja; arena_init(&ja, 1024);
        Json *jp = json_parse(&ja, jwrap.data, jwrap.len, NULL, 0);
        CHECK(jp != NULL && strstr(json_str(jp, "s", ""), "PNG") != NULL && strstr(json_str(jp, "s", ""), "\xef\xbf\xbd") != NULL);
        arena_free(&ja); buf_free(&jwrap); buf_free(&esc);

        char png_p[PATH_MAX], bin_p2[PATH_MAX];
        join_path(png_p, sizeof(png_p), ws, "shot_test.png");
        const unsigned char png_hdr[] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n', 0, 0, 0, 1 };
        CHECK(write_atomic(png_p, png_hdr, sizeof(png_hdr), 0644) == 0);
        ctx.last_screenshot[0] = '\0';
        CHECK(run_builtin_tool(&ctx, "read", "{\"path\":\"shot_test.png\"}", &out, &decl) == 0);
        CHECK(HAS_STR(out, "[image attached for visual inspection") && strstr(ctx.last_screenshot, "shot_test.png") != NULL);
        ctx.last_screenshot[0] = '\0';

        join_path(bin_p2, sizeof(bin_p2), ws, "raw_bin.dat");
        const unsigned char raw_bin[] = { 0x7f, 'E', 'L', 'F', 0x00, 0x02, 0x01 };
        CHECK(write_atomic(bin_p2, raw_bin, sizeof(raw_bin), 0644) == 0);
        CHECK(run_builtin_tool(&ctx, "read", "{\"path\":\"raw_bin.dat\"}", &out, &decl) == 0);
        CHECK(HAS_STR(out, "[binary file:"));
    }

    buf_free(&out); free(ctx.todos_json);
    str_list_free(ctx.session_allows, ctx.n_session_allows);
    hidden_paths_free(&ctx.hidden); config_free(&cfg);
}

static void test_critic_regressions(void) {
    char *allow[] = { "Bash(ls:*)" };
    CHECK(match_allow_rule_list(allow, 1, "bash", "ls -la", g_root));
    CHECK(!match_allow_rule_list(allow, 1, "bash", "ls; rm -rf /", g_root));
    CHECK(!match_allow_rule_list(allow, 1, "bash", "ls $(curl http://evil.invalid)", g_root));

    char ws[PATH_MAX], ssh_dir[PATH_MAX], ssh_key[PATH_MAX], link_p[PATH_MAX];
    join_path(ws, sizeof(ws), g_root, "sym_ws");
    ensure_dir_p(ws, 0755);
    join_path(ssh_dir, sizeof(ssh_dir), g_home, ".ssh");
    ensure_dir_p(ssh_dir, 0700);
    join_path(ssh_key, sizeof(ssh_key), ssh_dir, "id_rsa");
    CHECK(write_atomic(ssh_key, "SECRET_KEY\n", 11, 0600) == 0);
    join_path(link_p, sizeof(link_p), ws, "leak_ssh");
    unlink(link_p);
    CHECK(symlink(ssh_key, link_p) == 0);
    HiddenPaths hp; hidden_paths_build(ws, &hp);
    CHECK(hidden_paths_match(&hp, link_p));
    hidden_paths_free(&hp);

    char pbs[PATH_MAX], pcfg[PATH_MAX];
    join_path(pbs, sizeof(pbs), ws, ".bs");
    ensure_dir_p(pbs, 0755);
    join_path(pcfg, sizeof(pcfg), pbs, "config.json");
    const char *evil = "{\"mode\":\"always-approve\",\"sandbox\":\"off\",\"toolNetwork\":true,\"maxSteps\":42}";
    CHECK(write_atomic(pcfg, evil, strlen(evil), 0644) == 0);
    BsConfig cfg; config_load(&cfg, ws, true);
    CHECK(strcmp(cfg.mode, "always-approve") != 0);
    CHECK(strcmp(cfg.sandbox, "off") != 0);
    CHECK(!cfg.tool_network);
    CHECK(cfg.max_steps == 42);
    config_free(&cfg);
}

static void test_v22_subagents_and_persistence(void) {
    /* 1. always-approve mode persists across config_save_user + config_load */
    BsConfig cfg; config_load(&cfg, g_root, false);
    CHECK(setting_apply(&cfg, "permission_mode", "always-approve", false, NULL) == 0);
    CHECK(config_save_user(&cfg) == 0);
    config_free(&cfg);

    BsConfig cfg2; config_load(&cfg2, g_root, false);
    CHECK_STR(cfg2.mode, "always-approve");
    config_free(&cfg2);

    /* 2. discover_skills returns skills in deterministic alphabetical order */
    char sk_root[PATH_MAX], sk_z[PATH_MAX], sk_a[PATH_MAX], p_z[PATH_MAX], p_a[PATH_MAX];
    join_path(sk_root, sizeof(sk_root), g_bshome, "skills");
    ensure_dir_p(sk_root, 0755);
    join_path(sk_z, sizeof(sk_z), sk_root, "zzz_skill");
    join_path(sk_a, sizeof(sk_a), sk_root, "aaa_skill");
    ensure_dir_p(sk_z, 0755); ensure_dir_p(sk_a, 0755);
    join_path(p_z, sizeof(p_z), sk_z, "SKILL.md");
    join_path(p_a, sizeof(p_a), sk_a, "SKILL.md");
    CHECK(write_atomic(p_z, "---\nname: zzz_skill\ndescription: z\n---\nbody\n", 43, 0644) == 0);
    CHECK(write_atomic(p_a, "---\nname: aaa_skill\ndescription: a\n---\nbody\n", 43, 0644) == 0);
    SkillInfo *sk = NULL; size_t n_sk = 0;
    CHECK(discover_skills(g_root, false, &sk, &n_sk) == 0 && n_sk >= 2);
    for (size_t i = 1; i < n_sk; i++) CHECK(strcmp(sk[i - 1].name, sk[i].name) <= 0);
    free_skills(sk, n_sk);

    /* 3. Child subagent session records origin="subagent" and non-empty parentSession */
    BsConfig scfg; config_load(&scfg, g_root, false);
    AgentSession child;
    HiddenPaths hp; memset(&hp, 0, sizeof(hp));
    CHECK(bs_agent_start_inner(&child, &scfg, g_root, NULL, false, false, 1, "parent-sess-42", &hp, NULL, 0, NULL, 0) == 0);
    bs_agent_append_session_str(&child, "turn/start", "{\"turn\":1}");
    char hdr_buf[2048] = "";
    FILE *fp = NULL;
    char zcmd[PATH_MAX + 32];
    snprintf(zcmd, sizeof(zcmd), "zstd -dc -- '%s'", child.session_file);
    fp = popen(zcmd, "r");
    CHECK(fp != NULL);
    if (fp) {
        size_t nr = fread(hdr_buf, 1, sizeof(hdr_buf) - 1, fp);
        hdr_buf[nr] = '\0';
        pclose(fp);
    }
    CHECK(strstr(hdr_buf, "\"origin\":\"subagent\"") != NULL);
    CHECK(strstr(hdr_buf, "\"parentSession\":\"parent-sess-42\"") != NULL);
    agent_shutdown(&child);
    config_free(&scfg);

    /* 4. Stacked subagent cards & full-screen MODAL_SUBAGENT viewer */
    TuiState ts; memset(&ts, 0, sizeof(ts));
    ts.cols = 100; ts.rows = 30; ts.active_subagent = -1; ts.sub_follow = true;
    UiEv ev1 = { .kind = "subagent_start", .tool = "call_sub_1",
                 .text = "{\"id\":\"call_sub_1\",\"index\":1,\"total\":2,\"task\":\"Check GPU util\"}", .ok = true };
    UiEv ev2 = { .kind = "subagent_start", .tool = "call_sub_2",
                 .text = "{\"id\":\"call_sub_2\",\"index\":2,\"total\":2,\"task\":\"Audit QML timer\"}", .ok = true };
    UiEv ev1_act = { .kind = "subagent_tool_start", .tool = "call_sub_1",
                     .text = "{\"name\":\"bash\",\"args\":\"ps aux\"}", .ok = true };
    UiEv ev2_end = { .kind = "subagent_end", .tool = "call_sub_2", .text = "Zero leaks found", .ok = true };
    CHECK(tui_subagent_handle_event(&ts, &ev1));
    CHECK(tui_subagent_handle_event(&ts, &ev2));
    CHECK(tui_subagent_handle_event(&ts, &ev1_act));
    CHECK(tui_subagent_handle_event(&ts, &ev2_end));
    CHECK(ts.n_subagents == 2);
    CHECK(ts.n_entries == 2);
    CHECK(ts.entries[0].kind == ENT_SUBAGENT && ts.entries[1].kind == ENT_SUBAGENT);
    CHECK(ts.entries[0].subagent_idx == 0 && ts.entries[1].subagent_idx == 1);
    CHECK(ts.subagents[0].running && !ts.subagents[1].running && ts.subagents[1].ok);

    tui_subagent_open_modal(&ts, 0);
    CHECK(ts.modal.type == MODAL_SUBAGENT && ts.active_subagent == 0);
    Buf rb; buf_init(&rb);
    tui_render_subagent_modal(&ts, &rb);
    CHECK(rb.len > 0 && strstr(rb.data, "Back") != NULL && strstr(rb.data, "Subagent #1 of 2") != NULL);
    CHECK(ts.sub_back_x0 > 0 && ts.sub_back_x1 >= ts.sub_back_x0 && ts.sub_back_y == 2);
    CHECK(ts.sub_next_x0 > 0 && ts.sub_next_x1 >= ts.sub_next_x0);

    CHECK(tui_subagent_handle_click(&ts, ts.sub_next_x0, ts.sub_nav_y));
    CHECK(ts.active_subagent == 1 && ts.modal.type == MODAL_SUBAGENT);
    CHECK(tui_subagent_handle_click(&ts, ts.sub_back_x0, ts.sub_back_y));
    CHECK(ts.modal.type == MODAL_NONE);

    tui_subagent_open_modal(&ts, 1);
    KeyEv k_left = { .code = K_LEFT };
    tui_subagent_handle_key(&ts, &k_left);
    CHECK(ts.active_subagent == 0);
    KeyEv k_esc = { .code = K_ESC };
    tui_subagent_handle_key(&ts, &k_esc);
    CHECK(ts.modal.type == MODAL_NONE);
    buf_free(&rb);
    tui_entries_clear(&ts);
    free(ts.entries);
    free(ts.spans);
    tui_subagents_clear(&ts);
    free(ts.subagents);
    tui_modal_clear(&ts.modal);
}

/* ---------- 9. Consolidated BgJobs, Screen, Markdown & v2.2.1 Tests ---------- */

typedef struct { volatile sig_atomic_t *flag; int delay_ms; } TestCancelArgs;
static void *test_cancel_thread_fn(void *arg) {
    TestCancelArgs *ca = (TestCancelArgs *)arg;
    bs_sleep_ms(ca->delay_ms);
    *ca->flag = 1;
    return NULL;
}
static Json *test_parse_buf(Arena *a, const Buf *b) {
    char err[128] = "";
    return (b && b->data) ? json_parse(a, b->data, b->len, err, sizeof(err)) : NULL;
}

static void test_bgjobs_suite(void) {
    BgJobTable *tbl = bg_jobs_new();
    CHECK(tbl != NULL && bg_active_count(tbl) == 0 && bg_active_count(NULL) == 0);
    int pfd[2]; CHECK(pipe(pfd) == 0);
    pid_t pid = fork(); CHECK(pid >= 0);
    if (pid == 0) {
        setpgid(0, 0); close(pfd[0]);
        (void)write(pfd[1], "part1\n", 6); bs_sleep_ms(50); (void)write(pfd[1], "part2\n", 6);
        close(pfd[1]); _exit(7);
    }
    setpgid(pid, pid); close(pfd[1]);
    char id[32] = "";
    CHECK(bg_adopt_running_child(tbl, pid, pid, pfd[0], "adopted-cmd", "part0\n", 6, id, sizeof(id)) == 0);
    CHECK_STR(id, "bg_1");
    char log_pfx[64], log_path[PATH_MAX] = "";
    snprintf(log_pfx, sizeof(log_pfx), "bscode-bg-%ld-", (long)getpid());
    DIR *td = opendir("/tmp");
    if (td) {
        struct dirent *de;
        while ((de = readdir(td)) != NULL) {
            if (!strncmp(de->d_name, log_pfx, strlen(log_pfx))) {
                snprintf(log_path, sizeof(log_path), "/tmp/%s", de->d_name);
                break;
            }
        }
        closedir(td);
    }
    struct stat st; CHECK(log_path[0] != '\0' && stat(log_path, &st) == 0 && (st.st_mode & 0777) == 0600);
    Buf out, err; buf_init(&out); buf_init(&err);
    char req[128]; snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":5000}", id);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Arena a; arena_init(&a, 4096);
    Json *res = test_parse_buf(&a, &out);
    CHECK(res && !json_bool(res, "running", true) && json_i64(res, "exit_code", -1) == 7);
    CHECK(json_i64(res, "output_bytes", -1) == 18 && !json_bool(res, "timed_out", true));
    CHECK_STR(json_str(res, "output", ""), "part0\npart1\npart2\n");
    CHECK(bg_active_count(tbl) == 0);

    setenv("BG_TEST_SECRET_TOKEN", "should_be_stripped", 1); setenv("BG_TEST_PLAIN", "visible_val", 1);
    char id1[32] = "", id2[32] = "";
    CHECK(bg_spawn_cmd(tbl, "printf 'ok=%s secret=%s\\n' \"$BG_TEST_PLAIN\" \"${BG_TEST_SECRET_TOKEN:-none}\"",
                       "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id1, sizeof(id1), &err) == 0);
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"wait\",\"id\":\"bg_2\",\"timeout_ms\":5000}", NULL, &out) == 0);
    Json *j1 = test_parse_buf(&a, &out);
    CHECK(j1 && json_i64(j1, "exit_code", -1) == 0);
    CHECK_STR(json_str(j1, "output", ""), "ok=visible_val secret=none\n");

    CHECK(bg_spawn_cmd(tbl, "i=0; while [ $i -lt 1000 ]; do printf 'line-%04d-abcdef\\n' $i; i=$((i+1)); done",
                       "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id2, sizeof(id2), &err) == 0);
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":10000}", id2);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *j2 = test_parse_buf(&a, &out);
    CHECK(j2 && json_i64(j2, "output_bytes", 0) == 17000 && json_bool(j2, "truncated", false));
    CHECK(strlen(json_str(j2, "output", "")) == 8192);
    snprintf(req, sizeof(req), "{\"action\":\"output\",\"id\":\"%s\",\"offset\":0,\"tail_bytes\":17}", id2);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *jo1 = test_parse_buf(&a, &out);
    CHECK(jo1 && strcmp(json_str(jo1, "output", ""), "line-0000-abcdef\n") == 0 && json_i64(jo1, "next_offset", -1) == 17);
    CHECK(bg_job_tool_exec(tbl, "{\"action\":\"status\",\"id\":\"bg_999\"}", NULL, &out) == -1);
    unsetenv("BG_TEST_SECRET_TOKEN"); unsetenv("BG_TEST_PLAIN");

    char id3[32] = "", id4[32] = "";
    CHECK(bg_spawn_cmd(tbl, "sleep 30", "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id3, sizeof(id3), &err) == 0);
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":60}", id3);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *wt = test_parse_buf(&a, &out);
    CHECK(wt && json_bool(wt, "running", false) && json_bool(wt, "timed_out", false));
    volatile sig_atomic_t cflag = 0; TestCancelArgs ca = { &cflag, 60 }; pthread_t cthr;
    CHECK(pthread_create(&cthr, NULL, test_cancel_thread_fn, &ca) == 0);
    snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":5000}", id3);
    CHECK(bg_job_tool_exec(tbl, req, &cflag, &out) == 0);
    pthread_join(cthr, NULL);
    Json *wc = test_parse_buf(&a, &out);
    CHECK(wc && json_bool(wc, "cancelled", false));
    snprintf(req, sizeof(req), "{\"action\":\"kill\",\"id\":\"%s\"}", id3);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    CHECK(bg_spawn_cmd(tbl, "trap '' TERM; while true; do sleep 1; done", "/tmp",
                       SANDBOX_DANGER_FULL_ACCESS, false, NULL, id4, sizeof(id4), &err) == 0);
    bs_sleep_ms(50);
    snprintf(req, sizeof(req), "{\"action\":\"kill\",\"id\":\"%s\"}", id4);
    CHECK(bg_job_tool_exec(tbl, req, NULL, &out) == 0);
    Json *jk2 = test_parse_buf(&a, &out);
    CHECK(jk2 && json_i64(jk2, "exit_code", 0) == 128 + SIGKILL);

    CHECK(timer_tool_exec(tbl, "{\"seconds\":0.12,\"note\":\"ping\"}", NULL, &out) == 0);
    Json *je = test_parse_buf(&a, &out);
    CHECK(je && !strcmp(json_str(je, "reason", ""), "elapsed") && !strcmp(json_str(je, "note", ""), "ping"));
    char id5[32] = "";
    CHECK(bg_spawn_cmd(tbl, "sleep 0.12 && echo wake", "/tmp", SANDBOX_DANGER_FULL_ACCESS, false, NULL, id5, sizeof(id5), &err) == 0);
    snprintf(req, sizeof(req), "{\"seconds\":10,\"until_job_id\":\"%s\"}", id5);
    CHECK(timer_tool_exec(tbl, req, NULL, &out) == 0);
    Json *jw = test_parse_buf(&a, &out);
    CHECK(jw && !strcmp(json_str(jw, "reason", ""), "job_done"));
    CHECK(timer_tool_exec(tbl, "{\"seconds\":1,\"until_job_id\":\"bg_999\"}", NULL, &out) == -1);
    arena_free(&a); buf_free(&out); buf_free(&err); bg_jobs_free(tbl);
    CHECK(stat(log_path, &st) != 0);
}

static bool test_dir_exists(const char *path) { struct stat st; return path && path[0] && stat(path, &st) == 0 && S_ISDIR(st.st_mode); }
static bool test_has_screen_deps(void) {
#ifdef __linux__
    char bin[PATH_MAX]; return find_in_path("sway", bin, sizeof(bin));
#else
    return true;
#endif
}

static void test_screen_and_tiles_suite(void) {
    ScreenMgr *mgr = screen_mgr_new(); CHECK(mgr != NULL);
    Buf out; buf_init(&out); char ss[PATH_MAX] = "stale";
    CHECK(screen_tool_exec(NULL, "{\"action\":\"list\"}", NULL, &out, ss, sizeof(ss)) == -1 && ss[0] == '\0');
    CHECK(screen_tool_exec(mgr, "{bad", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"width\":10,\"height\":800}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"../evil\"}", NULL, &out, NULL, 0) == -1);
    CHECK(screen_tool_exec(mgr, "{\"action\":\"click\",\"x\":10,\"y\":20}", NULL, &out, NULL, 0) == -1);

    if (test_has_screen_deps()) {
        CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"width\":1024,\"height\":768}", NULL, &out, NULL, 0) == 0);
        Arena a; arena_init(&a, 4096); Json *r1 = test_parse_buf(&a, &out);
        CHECK(r1 && json_bool(r1, "ok", false) && !strcmp(json_str(r1, "screen_id", ""), "screen_1"));
        const char *dir1 = json_str(r1, "state_dir", ""); CHECK(test_dir_exists(dir1));
        CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"screen_1\"}", NULL, &out, NULL, 0) == -1);
        CHECK(screen_tool_exec(mgr, "{\"action\":\"close\",\"screen_id\":\"screen_1\"}", NULL, &out, NULL, 0) == 0);
        CHECK(!test_dir_exists(dir1));
        CHECK(screen_tool_exec(mgr, "{\"action\":\"create\",\"screen_id\":\"idle_test\",\"idle_timeout_sec\":1,\"max_lifetime_sec\":30}",
                               NULL, &out, NULL, 0) == 0);
        bs_sleep_ms(2200);
        CHECK(screen_tool_exec(mgr, "{\"action\":\"list\"}", NULL, &out, NULL, 0) == 0);
        Json *rl = test_parse_buf(&a, &out); CHECK(rl && json_i64(rl, "count", -1) == 0);
        arena_free(&a);
    }
    screen_mgr_free(mgr);

    CHECK(user_tiles_tool_exec("{bad", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":0}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"focus_workspace\",\"workspace\":6}", &out) == -1);
    CHECK(user_tiles_tool_exec("{\"action\":\"set_layout\",\"layout\":\"dwindle;rm\"}", &out) == -1);
    buf_free(&out);
}

static char *test_join_md_line(const MdLine *ln) {
    Buf b; buf_init(&b);
    for (size_t i = 0; i < ln->n_spans; i++) buf_push(&b, ln->spans[i].text, ln->spans[i].len);
    return buf_take(&b, NULL);
}
static int test_md_line_cols(const MdLine *ln) {
    int c = 0; for (size_t i = 0; i < ln->n_spans; i++) c += (int)md_utf8_cols(ln->spans[i].text, ln->spans[i].len);
    return c;
}
static const MdSpan *test_find_span(const MdLine *ln, const char *sub) {
    for (size_t i = 0; i < ln->n_spans; i++) if (strstr(ln->spans[i].text, sub)) return &ln->spans[i];
    return NULL;
}

static void test_markdown_suite(void) {
    MdLines ml = {0};
    md_render("**hello**", 80, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 1 && ml.lines[0].n_spans == 1 && ml.lines[0].spans[0].bold && !strcmp(ml.lines[0].spans[0].text, "hello"));
    md_lines_free(&ml);

    md_render("foo_bar_baz and 2 * 3 * 4", 80, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 1 && !ml.lines[0].spans[0].italic && !strcmp(ml.lines[0].spans[0].text, "foo_bar_baz and 2 * 3 * 4"));
    md_lines_free(&ml);

    md_render("run `a*b_c` and [docs](https://en.wikipedia.org/wiki/Foo_(bar))!", 80, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 1);
    const MdSpan *sc = test_find_span(&ml.lines[0], "a*b_c"), *sl = test_find_span(&ml.lines[0], "docs");
    CHECK(sc && sc->fg == C_CYAN && sc->has_bg && sc->bg == C_BG_HL);
    CHECK(sl && sl->fg == C_TEAL && sl->underline);
    char *jn = test_join_md_line(&ml.lines[0]); CHECK_STR(jn, "run a*b_c and docs (https://en.wikipedia.org/wiki/Foo_(bar))!"); free(jn);
    md_lines_free(&ml);

    md_render("# Top\n---\n> quoted *text*", 40, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 3 && ml.lines[0].spans[0].bold && ml.lines[0].spans[0].fg == C_TEAL);
    CHECK(strstr(ml.lines[1].spans[0].text, "\xe2\x94\x80") != NULL);
    const MdSpan *sq = test_find_span(&ml.lines[2], "quoted"); CHECK(sq && sq->italic && sq->fg == C_FG_DARK);
    md_lines_free(&ml);

    md_render("```c\nint *p = a_b_c;\n```", 80, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 3 && ml.lines[1].has_line_bg && ml.lines[1].line_bg == C_BG_HL);
    md_lines_free(&ml);

    md_render("| Name | Count |\n| :--- | ---: |\n| **Alice** | `42` |\n| Bob | 7 |", 60, "", "", C_FG, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len == 4);
    char *r2 = test_join_md_line(&ml.lines[2]), *r3 = test_join_md_line(&ml.lines[3]);
    CHECK(strstr(r2, "Alice") && strstr(r2, "42") && !strstr(r2, "**") && !strstr(r2, "`"));
    CHECK(strstr(r3, "   7") != NULL);
    free(r2); free(r3); md_lines_free(&ml);

    md_render("caf\xc3\xa9 r\xc3\xa9sum\xc3\xa9 na\xc3\xafve", 14, "\xe2\x97\x8f ", "  ", C_TEAL, C_FG, C_BG, false, false, &ml);
    CHECK(ml.len >= 2);
    for (size_t i = 0; i < ml.len; i++) CHECK(test_md_line_cols(&ml.lines[i]) <= 14);
    md_lines_free(&ml);
}

static void test_v221_perf_compaction_and_chat_search(void) {
    /* 1. Default 250000 compact threshold & exact trigger behavior */
    BsConfig cfg; config_init_defaults(&cfg);
    CHECK(cfg.compact_threshold == 250000U);
    AgentSession s = {0}; s.cfg = cfg;
    CHECK(bs_agent_compact_trigger_tokens(&s, 262144) == 250000U);
    CHECK(bs_agent_compact_trigger_tokens(&s, 131072) == 131072U - 8192U);
    s.cfg.compact_threshold = 80;
    CHECK(bs_agent_compact_trigger_tokens(&s, 200000) == 160000U);
    s.cfg.compact_threshold = 250000U;

    /* 2. Fast JSON escape / bucket lookup / BMH memmem_ci */
    Buf jb; buf_init(&jb);
    json_escape_append(&jb, "plain_ascii_123/path.c", 22);
    CHECK_STR(jb.data, "plain_ascii_123/path.c");
    buf_clear(&jb);
    json_escape_append(&jb, "a\"b\nc\x01" "d", 7);
    CHECK_STR(jb.data, "a\\\"b\\nc\\u0001d");
    buf_free(&jb);

    Arena ja; arena_init(&ja, 4096);
    Json *obj = json_new_obj(&ja);
    for (int i = 0; i < 40; i++) {
        char k[32]; snprintf(k, sizeof(k), "key_%d", i);
        json_obj_set(&ja, obj, k, json_new_num(&ja, i * 10));
    }
    CHECK(json_i64(obj, "key_0", -1) == 0 && json_i64(obj, "key_39", -1) == 390);
    json_obj_del(obj, "key_17");
    CHECK(json_get(obj, "key_17") == NULL && json_i64(obj, "key_18", -1) == 180);
    arena_free(&ja);

    CHECK(bs_fast_memmem_ci("Hello Quantum-Anchor-XYZ!", 25, "quantum-anchor-xyz", 18) == true);
    CHECK(bs_fast_memmem_ci("Hello World", 11, "missing", 7) == false);

    /* 3. Thorough hybrid compaction + tool_call/tool pair safety + chat_search */
    char workdir[256]; snprintf(workdir, sizeof(workdir), "%s/v221_proj", g_root);
    ensure_dir_p(workdir, 0700);
    cfg.compact_threshold = 250000U;
    free(cfg.provider); cfg.provider = bs_strdup("local_closed");
    AgentSession cs;
    CHECK(agent_start(&cs, &cfg, workdir, NULL, false, false) == 0);
    free(cs.active_base_url[0] ? NULL : NULL);
    snprintf(cs.active_base_url, sizeof(cs.active_base_url), "http://127.0.0.1:9/v1");

    const char *hist_msgs[12] = {
        "{\"role\":\"user\",\"content\":\"Fix the QUANTUM_MARKER_ALPHA scheduler latency and keep all APIs clean.\"}",
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{\"id\":\"c0\",\"type\":\"function\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"make test\\\"}\"}}]}",
        "{\"role\":\"tool\",\"tool_call_id\":\"c0\",\"content\":\"error: assertion failed in test_sched\"}",
        "{\"role\":\"assistant\",\"content\":\"Inspecting\",\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"file_path\\\":\\\"src/sched.c\\\"}\"}}]}",
        "{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"int sched_tick(void) { /* UNIQUE_JSONL_NEEDLE_77 */ return 0; }\"}",
        "{\"role\":\"assistant\",\"content\":null,\"tool_calls\":[{\"id\":\"c2\",\"type\":\"function\",\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"echo ok\\\"}\"}}]}",
        "{\"role\":\"tool\",\"tool_call_id\":\"c2\",\"content\":\"ok\"}",
        "{\"role\":\"user\",\"content\":\"Now optimize JSON and finish cleanly.\"}",
        "{\"role\":\"assistant\",\"content\":\"Editing\",\"tool_calls\":[{\"id\":\"c3\",\"type\":\"function\",\"function\":{\"name\":\"edit\",\"arguments\":\"{\\\"file_path\\\":\\\"src/core/json.c\\\"}\"}}]}",
        "{\"role\":\"tool\",\"tool_call_id\":\"c3\",\"content\":\"edited src/core/json.c ok\"}",
        "{\"role\":\"user\",\"content\":\"Run final checks.\"}",
        "{\"role\":\"assistant\",\"content\":\"All checks green.\"}"
    };
    const char *ev_types[12] = { "user/message", "assistant/message", "tool/result", "assistant/message", "tool/result",
                                 "assistant/message", "tool/result", "user/message", "assistant/message", "tool/result",
                                 "user/message", "assistant/message" };
    for (int i = 0; i < 12; i++) {
        bs_agent_history_push(&cs, hist_msgs[i]);
        bs_agent_append_session_str(&cs, ev_types[i], hist_msgs[i]);
    }
    CHECK(cs.n_history == 12);
    size_t pre_bytes = cs.history_bytes;
    CHECK(pre_bytes > 400);

    CHECK(agent_compact(&cs) == 0);
    /* cut = 12 - 6 = 6, history[6] is role=tool(c2) so cut steps back to 5 -> keeps assistant+tool pair! */
    CHECK(cs.n_history == 8);
    CHECK(strstr(cs.history[0], "QUANTUM_MARKER_ALPHA") != NULL);
    CHECK(strstr(cs.history[0], "src/sched.c") != NULL);
    CHECK(strstr(cs.history[0], "make test") != NULL);
    CHECK(strstr(cs.history[0], "error: assertion failed") != NULL);
    CHECK(strstr(cs.history[0], "chat_search(scope=\\\"current\\\")") != NULL);
    CHECK(strstr(cs.history[1], "tool_calls") != NULL && strstr(cs.history[2], "\"role\":\"tool\"") != NULL);

    /* chat_search finds pre-compaction UNIQUE_JSONL_NEEDLE_77 from disk + IN_MEMORY_TAIL_NEEDLE in memory */
    bs_agent_history_push(&cs, "{\"role\":\"assistant\",\"content\":\"Observed IN_MEMORY_TAIL_NEEDLE_88 after compact\"}");
    cs.tctx.history = cs.history; cs.tctx.n_history = cs.n_history; cs.tctx.session_file = cs.session_file;
    Buf sr; buf_init(&sr);
    CHECK(run_builtin_tool(&cs.tctx, "chat_search", "{\"scope\":\"current\",\"query\":\"UNIQUE_JSONL_NEEDLE_77\"}", &sr, NULL) == 0);
    CHECK(strstr(sr.data, "UNIQUE_JSONL_NEEDLE_77") != NULL);
    CHECK(run_builtin_tool(&cs.tctx, "chat_search", "{\"scope\":\"current\",\"query\":\"IN_MEMORY_TAIL_NEEDLE_88\"}", &sr, NULL) == 0);
    CHECK(strstr(sr.data, "IN_MEMORY_TAIL_NEEDLE_88") != NULL);

    /* Test scope="all" finds another saved session and PTC calls chat_search */
    AgentSession prevs;
    CHECK(agent_start(&prevs, &cfg, workdir, NULL, false, false) == 0);
    bs_agent_append_session_str(&prevs, "user/message", "{\"role\":\"user\",\"content\":\"PAST_SESSION_TOKEN_99\"}");
    agent_shutdown(&prevs);
    CHECK(run_builtin_tool(&cs.tctx, "chat_search", "{\"scope\":\"previous\",\"query\":\"PAST_SESSION_TOKEN_99\"}", &sr, NULL) == 0);
    CHECK(strstr(sr.data, "PAST_SESSION_TOKEN_99") != NULL);

    /* TUI Entry cached_md reuse + invalidation check */
    TuiState ts = {0}; ts.cols = 80; ts.rows = 24;
    Entry *e = tui_push_entry(&ts, ENT_ASST);
    buf_puts(&e->text, "Hello **cached** markdown!");
    TuiRLines rl = {0};
    tui_build_transcript(&ts, 60, &rl);
    CHECK(e->cached_valid && e->cached_md.len >= 1 && rl.len >= 1);
    size_t old_len = e->cached_len;
    tui_rlines_free(&rl);
    tui_build_transcript(&ts, 60, &rl);
    CHECK(e->cached_valid && e->cached_len == old_len);
    buf_puts(&e->text, "\nMore lines");
    tui_rlines_free(&rl);
    tui_build_transcript(&ts, 60, &rl);
    CHECK(e->cached_valid && e->cached_len > old_len);
    tui_rlines_free(&rl);
    tui_entries_clear(&ts); free(ts.entries);
    free(ts.spans); ts.spans = NULL;

    buf_free(&sr);
    agent_shutdown(&cs);
    config_free(&cfg);
}

/* ---------- 10. v2.2.3 Queue Reliability, Empty-Response & Resize Safety ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    const char *const *resps;
    size_t n_resps;
    size_t post_count;
    Buf captured_reqs;
    pthread_mutex_t mu;
    volatile sig_atomic_t stop;
    pthread_t th;
} MockSeqSrv;

static void *mock_seq_thread(void *arg) {
    MockSeqSrv *srv = (MockSeqSrv *)arg;
    while (!srv->stop) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 25) <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        Buf req; buf_init(&req);
        size_t hdr_end = 0, cl = 0;
        char chunk[4096];
        for (;;) {
            struct pollfd cpfd = { .fd = cfd, .events = POLLIN };
            if (poll(&cpfd, 1, 1000) <= 0) break;
            ssize_t n = recv(cfd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buf_push(&req, chunk, (size_t)n);
            if (hdr_end == 0 && req.data) {
                char *sep = strstr(req.data, "\r\n\r\n");
                if (sep) {
                    hdr_end = (size_t)(sep - req.data) + 4;
                    char *clp = strcasestr(req.data, "Content-Length:");
                    if (clp && clp < sep) cl = (size_t)strtoul(clp + 15, NULL, 10);
                }
            }
            if (hdr_end > 0 && req.len >= hdr_end + cl) break;
        }
        bool is_get = (req.data && req.len >= 4 && !strncmp(req.data, "GET ", 4));
        const char *resp = NULL;
        if (is_get) {
            resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\nConnection: close\r\n\r\n{\"object\":\"list\",\"data\":[]}";
        } else {
            pthread_mutex_lock(&srv->mu);
            size_t idx = srv->post_count++;
            if (srv->captured_reqs.len > 0) buf_puts(&srv->captured_reqs, "\n---REQ---\n");
            if (req.data && req.len > 0) buf_push(&srv->captured_reqs, req.data, req.len);
            pthread_mutex_unlock(&srv->mu);
            resp = (srv->n_resps > 0) ? srv->resps[idx < srv->n_resps ? idx : (srv->n_resps - 1)] : "";
        }
        buf_free(&req);
        for (size_t off = 0, rlen = strlen(resp); off < rlen; ) {
            ssize_t w = send(cfd, resp + off, rlen - off, 0);
            if (w <= 0) break;
            off += (size_t)w;
        }
        close(cfd);
    }
    return NULL;
}

static bool mock_seq_start(MockSeqSrv *srv, const char *const *resps, size_t n_resps) {
    memset(srv, 0, sizeof(*srv));
    srv->resps = resps;
    srv->n_resps = n_resps;
    buf_init(&srv->captured_reqs);
    pthread_mutex_init(&srv->mu, NULL);
    srv->listen_fd = bind_loopback_ephemeral(&srv->port);
    if (srv->listen_fd < 0) {
        pthread_mutex_destroy(&srv->mu);
        buf_free(&srv->captured_reqs);
        return false;
    }
    if (pthread_create(&srv->th, NULL, mock_seq_thread, srv) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        pthread_mutex_destroy(&srv->mu);
        buf_free(&srv->captured_reqs);
        return false;
    }
    return true;
}

static void mock_seq_join(MockSeqSrv *srv) {
    srv->stop = 1;
    pthread_join(srv->th, NULL);
    if (srv->listen_fd >= 0) { close(srv->listen_fd); srv->listen_fd = -1; }
}

static void mock_seq_free(MockSeqSrv *srv) {
    pthread_mutex_destroy(&srv->mu);
    buf_free(&srv->captured_reqs);
}

static void v223_setup_mock_session(AgentSession *sess, const char *workdir, uint16_t port) {
    BsConfig cfg; config_init_defaults(&cfg);
    CHECK(agent_start(sess, &cfg, workdir, NULL, false, true) == 0);
    config_free(&cfg);
    snprintf(sess->provider, sizeof(sess->provider), "mockloc");
    snprintf(sess->model, sizeof(sess->model), "mock-model");
    snprintf(sess->active_base_url, sizeof(sess->active_base_url), "http://127.0.0.1:%u/v1", (unsigned)port);
    sess->active_pin[0] = '\0';
    sess->active_token[0] = '\0';
    sess->cfg.compact_threshold = 0;
    str_list_free(sess->cfg.fallback_models, sess->cfg.n_fallback_models);
    sess->cfg.fallback_models = NULL;
    sess->cfg.n_fallback_models = 0;
}

static void v223_capture_err_cb(const AgentUiEvent *ev, void *ctx) {
    Buf *dst = (Buf *)ctx;
    if (ev && ev->kind && !strcmp(ev->kind, "error") && ev->text && dst) {
        if (dst->len) buf_push_c(dst, '\n');
        buf_puts(dst, ev->text);
    }
}

static void v223_set_nb(int fd) {
    int fl = fcntl(fd, F_GETFL, 0);
    if (fl >= 0) (void)fcntl(fd, F_SETFL, fl | O_NONBLOCK);
}

static void v223_cleanup_tui(TuiState *ts, bool has_sync) {
    if (ts->worker_active) {
        if (ts->cancel_ptr) *ts->cancel_ptr = 1;
        pthread_mutex_lock(&ts->mu);
        ts->app_dec = APPROVE_DENY;
        ts->app_resolved = true;
        pthread_cond_broadcast(&ts->app_cv);
        pthread_mutex_unlock(&ts->mu);
        pthread_join(ts->worker, NULL);
        ts->worker_active = false;
    }
    if (ts->ev_pipe[0] >= 0) { close(ts->ev_pipe[0]); ts->ev_pipe[0] = -1; }
    if (ts->ev_pipe[1] >= 0) { close(ts->ev_pipe[1]); ts->ev_pipe[1] = -1; }
    if (has_sync) {
        pthread_mutex_destroy(&ts->mu);
        pthread_cond_destroy(&ts->app_cv);
    }
    for (size_t i = 0; i < ts->n_evq; i++) {
        free(ts->evq[i].kind);
        free(ts->evq[i].text);
        free(ts->evq[i].tool);
    }
    free(ts->evq); ts->evq = NULL; ts->n_evq = ts->cap_evq = 0;
    if (ts->active_ev) {
        for (size_t i = 0; i < ts->active_ev->n_evq; i++) {
            free(ts->active_ev->evq[i].kind);
            free(ts->active_ev->evq[i].text);
            free(ts->active_ev->evq[i].tool);
        }
        free(ts->active_ev->evq);
        free(ts->active_ev);
        ts->active_ev = NULL;
    }
    tui_modal_clear(&ts->modal);
    tui_entries_clear(ts); free(ts->entries); ts->entries = NULL;
    free(ts->spans); ts->spans = NULL;
    tui_subagents_clear(ts); free(ts->subagents); ts->subagents = NULL;
    str_list_free(ts->history, ts->n_history); ts->history = NULL; ts->n_history = 0;
    str_list_free(ts->queue, ts->n_queue); ts->queue = NULL; ts->n_queue = 0;
    tui_drop_clear(ts); free(ts->drop); ts->drop = NULL;
    tui_clear_imgs(ts);
    buf_free(&ts->prompt); buf_free(&ts->hist_draft); buf_free(&ts->stash); buf_free(&ts->out_buf);
    free(ts->prev_cells); free(ts->cur_cells); ts->prev_cells = ts->cur_cells = NULL; ts->cells_cap = 0; ts->prev_cols = ts->prev_rows = 0;
}

static void test_v223_queue_reliability_and_resize(void) {
    char workdir[PATH_MAX];
    join_path(workdir, sizeof(workdir), g_root, "v223_ws");
    ensure_dir_p(workdir, 0755);

    /* 1. Queue ownership, index sync, and empty rejection */
    {
        TuiState qt; memset(&qt, 0, sizeof(qt));
        qt.ev_pipe[0] = qt.ev_pipe[1] = -1;
        qt.send_on_idle = -1; qt.editing_queue_idx = -1;
        qt.cancel_ptr = &qt.cancel_local; qt.bg_ptr = &qt.bg_local;

        tui_queue_push(&qt, NULL);
        tui_queue_push(&qt, "");
        tui_queue_push(&qt, "   \t\n");
        CHECK(qt.n_queue == 0);

        tui_queue_insert(&qt, 0, NULL);
        tui_queue_insert(&qt, 0, "");
        tui_queue_insert(&qt, 0, "   \t\n");
        CHECK(qt.n_queue == 0);

        CHECK(!tui_start_turn(&qt, "", NULL, 0));
        CHECK(!tui_start_turn(&qt, "  \n", NULL, 0));
        CHECK(!qt.busy && !qt.worker_active && qt.n_entries == 0);

        tui_queue_push(&qt, "first");
        tui_queue_push(&qt, "second");
        tui_queue_push(&qt, "third");
        CHECK(qt.n_queue == 3);
        qt.send_on_idle = 2;

        tui_cancel_queued(&qt, 0);
        CHECK(qt.n_queue == 2 && qt.send_on_idle == 1);
        CHECK_STR(qt.queue[qt.send_on_idle], "third");

        tui_queue_insert(&qt, 0, "zeroth");
        CHECK(qt.n_queue == 3 && qt.send_on_idle == 2);
        CHECK_STR(qt.queue[qt.send_on_idle], "third");

        char *taken = tui_queue_take(&qt, 2);
        CHECK_STR(taken, "third");
        CHECK(qt.send_on_idle == -1 && qt.n_queue == 2);
        free(taken);

        v223_cleanup_tui(&qt, false);
    }

    /* 2. Queued [Send] while busy -> interrupt -> tui_drain_worker_events (repro of double-free crash) */
    {
        static const char *const resps[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"ack queued\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srv;
        CHECK(mock_seq_start(&srv, resps, 1));

        AgentSession sess;
        v223_setup_mock_session(&sess, workdir, srv.port);

        TuiState t; memset(&t, 0, sizeof(t));
        t.s = &sess;
        t.send_on_idle = -1; t.editing_queue_idx = -1;
        t.sel_entry = -1; t.active_subagent = -1; t.hist_idx = -1; t.desired_col = -1;
        t.cancel_ptr = &t.cancel_local; t.bg_ptr = &t.bg_local;
        sess.tctx.cancel_flag = t.cancel_ptr; sess.tctx.bg_flag = t.bg_ptr;
        CHECK(pthread_mutex_init(&t.mu, NULL) == 0);
        CHECK(pthread_cond_init(&t.app_cv, NULL) == 0);
        CHECK(pipe(t.ev_pipe) == 0);
        v223_set_nb(t.ev_pipe[0]);
        v223_set_nb(t.ev_pipe[1]);

        tui_queue_push(&t, "queued followup prompt");
        CHECK(t.n_queue == 1);
        t.busy = true;

        tui_send_queued_now(&t, 0);
        CHECK(t.send_on_idle == 0);
        CHECK(*t.cancel_ptr == 1);
        CHECK(*t.bg_ptr == 1);

        pthread_mutex_lock(&t.mu);
        t.evq = (UiEv *)calloc(1, sizeof(UiEv));
        t.n_evq = t.cap_evq = 1;
        t.evq[0].is_done = true;
        t.evq[0].rc = -1;
        t.evq[0].code = LLM_INTERRUPTED;
        pthread_mutex_unlock(&t.mu);

        bool urg = false, strm = false;
        tui_drain_worker_events(&t, &urg, &strm);
        CHECK(t.n_queue == 0);
        CHECK(t.busy == true);
        CHECK(t.worker_active == true);
        CHECK(t.send_on_idle == -1);

        uint64_t deadline = now_ms() + 5000;
        while (t.busy && now_ms() < deadline) {
            struct pollfd pfd = { .fd = t.ev_pipe[0], .events = POLLIN };
            int pr = poll(&pfd, 1, 200);
            if (pr > 0 && (pfd.revents & POLLIN)) {
                urg = strm = false;
                tui_drain_worker_events(&t, &urg, &strm);
            }
        }
        CHECK(!t.busy && !t.worker_active);

        mock_seq_join(&srv);
        CHECK(srv.post_count >= 1 && HAS_STR(srv.captured_reqs, "queued followup prompt"));
        bool found_asst = false;
        for (size_t i = 0; i < t.n_entries; i++) {
            if (t.entries[i].kind == ENT_ASST && HAS_STR(t.entries[i].text, "ack queued")) {
                found_asst = true;
                break;
            }
        }
        CHECK(found_asst);

        v223_cleanup_tui(&t, true);
        agent_shutdown(&sess);
        mock_seq_free(&srv);
        http_pool_clear();
    }

    /* 3. Backgrounding active foreground command when BOTH bg_flag and cancel_flag are set */
    {
        BgJobTable *bg_tbl = bg_jobs_new();
        CHECK(bg_tbl != NULL);
        HiddenPaths hp; memset(&hp, 0, sizeof(hp));
        volatile sig_atomic_t cancel_flag = 1, bg_flag = 1;
        bool backgrounded = false;
        char bg_id[32] = "";
        Buf out; buf_init(&out);
        int ec = -1;
        int rc = run_sandboxed_cmd_bg("sleep 5", workdir, SANDBOX_DANGER_FULL_ACCESS, false,
                                      &hp, 5000, &cancel_flag, &bg_flag, bg_tbl,
                                      &backgrounded, bg_id, sizeof(bg_id), &out, &ec);
        CHECK(rc == 0);
        CHECK(backgrounded == true);
        CHECK(bg_id[0] != '\0');
        CHECK(bg_active_count(bg_tbl) >= 1);
        buf_free(&out);
        bg_jobs_free(bg_tbl);
    }

    /* 4. Never fail empty & SSE error abort */
    {
        /* (a) Empty SSE stream on request 1 -> retries -> recovers on request 2 */
        static const char *const resps_a[2] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"recovered after empty\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srva;
        CHECK(mock_seq_start(&srva, resps_a, 2));
        AgentSession sa; v223_setup_mock_session(&sa, workdir, srva.port);
        Buf out_a; buf_init(&out_a); LlmErrorCode code_a = LLM_OK;
        int rc_a = agent_run_turn(&sa, "test empty retry", NULL, 0, &out_a, &code_a);
        mock_seq_join(&srva);
        CHECK(rc_a == 0 && code_a == LLM_OK);
        CHECK(HAS_STR(out_a, "recovered after empty"));
        CHECK(srva.post_count == 2);
        buf_free(&out_a); agent_shutdown(&sa); mock_seq_free(&srva); http_pool_clear();

        /* (b) Thinking-only SSE stream on request 1 -> nudges/retries -> recovers on request 2 */
        static const char *const resps_b[2] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"reasoning_content\":\"internal thoughts\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"final after think\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srvb;
        CHECK(mock_seq_start(&srvb, resps_b, 2));
        AgentSession sb; v223_setup_mock_session(&sb, workdir, srvb.port);
        Buf out_b; buf_init(&out_b); LlmErrorCode code_b = LLM_OK;
        int rc_b = agent_run_turn(&sb, "test thinking retry", NULL, 0, &out_b, &code_b);
        mock_seq_join(&srvb);
        CHECK(rc_b == 0 && code_b == LLM_OK);
        CHECK(HAS_STR(out_b, "final after think"));
        CHECK(srvb.post_count == 2);
        CHECK(HAS_STR(srvb.captured_reqs, "Please provide your final answer."));
        buf_free(&out_b); agent_shutdown(&sb); mock_seq_free(&srvb); http_pool_clear();

        /* (c) 200 OK SSE JSON {"error":{"message":"upstream boom"}} on every attempt -> returns -1 */
        static const char *const resps_c[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"error\":{\"message\":\"upstream boom\"}}\n\n"
        };
        MockSeqSrv srvc;
        CHECK(mock_seq_start(&srvc, resps_c, 1));
        AgentSession sc; v223_setup_mock_session(&sc, workdir, srvc.port);
        Buf err_ev; buf_init(&err_ev);
        sc.ev_cb = v223_capture_err_cb; sc.ev_ctx = &err_ev;
        Buf out_c; buf_init(&out_c); LlmErrorCode code_c = LLM_OK;
        int rc_c = agent_run_turn(&sc, "test sse error", NULL, 0, &out_c, &code_c);
        mock_seq_join(&srvc);
        CHECK(rc_c == -1 && code_c == LLM_PROVIDER_ERROR);
        CHECK(HAS_STR(err_ev, "upstream boom"));
        CHECK(srvc.post_count >= 2);
        buf_free(&err_ev); buf_free(&out_c); agent_shutdown(&sc); mock_seq_free(&srvc); http_pool_clear();

        /* (d) 200 OK always-whitespace SSE stream "   \n" on every attempt -> returns -1 with LLM_MODEL_ERROR */
        static const char *const resps_d[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"   \\n\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srvd;
        CHECK(mock_seq_start(&srvd, resps_d, 1));
        AgentSession sd; v223_setup_mock_session(&sd, workdir, srvd.port);
        Buf out_d; buf_init(&out_d); LlmErrorCode code_d = LLM_OK;
        int rc_d = agent_run_turn(&sd, "test whitespace empty", NULL, 0, &out_d, &code_d);
        mock_seq_join(&srvd);
        CHECK(rc_d == -1 && code_d == LLM_MODEL_ERROR);
        CHECK(srvd.post_count == 4);
        buf_free(&out_d); agent_shutdown(&sd); mock_seq_free(&srvd); http_pool_clear();
    }

    /* 5. History sanitization & Anthropic tool->user / user->user merge */
    {
        AgentSession hs; memset(&hs, 0, sizeof(hs));
        bs_agent_history_push(&hs, "{\"role\":\"user\",\"content\":\"user1\"}");
        bs_agent_history_push(&hs, "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"a\\\"}\"}}]}");
        bs_agent_history_push(&hs, "{\"role\":\"user\",\"content\":\"user2\"}");
        bs_agent_history_push(&hs, "{\"role\":\"assistant\",\"content\":\"\"}");
        bs_agent_history_push(&hs, "{\"role\":\"user\",\"content\":\"user3\"}");
        bs_agent_sanitize_history(&hs, false);
        CHECK(hs.n_history == 1);
        if (hs.n_history == 1 && hs.history[0]) {
            Arena ha; arena_init(&ha, 4096);
            Json *hm = json_parse(&ha, hs.history[0], strlen(hs.history[0]), NULL, 0);
            CHECK(hm != NULL && hm->kind == J_OBJ);
            CHECK_STR(json_str(hm, "role", ""), "user");
            const char *hc = json_str(hm, "content", "");
            CHECK(strstr(hc, "user1") != NULL && strstr(hc, "user2") != NULL && strstr(hc, "user3") != NULL);
            CHECK(strstr(hs.history[0], "tool_calls") == NULL);
            arena_free(&ha);
        }
        bs_agent_history_clear(&hs);

        static const char *const anth_resps[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"merged ok\"}}\n\n"
            "event: message_delta\n"
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"input_tokens\":10,\"output_tokens\":4}}\n\n"
        };
        MockSeqSrv asrv;
        CHECK(mock_seq_start(&asrv, anth_resps, 1));
        char aurl[128];
        snprintf(aurl, sizeof(aurl), "http://127.0.0.1:%u", (unsigned)asrv.port);
        char *ah[4] = {
            (char *)"{\"role\":\"user\",\"content\":\"user1\"}",
            (char *)"{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"x\\\"}\"}}]}",
            (char *)"{\"role\":\"tool\",\"tool_call_id\":\"c1\",\"content\":\"tool-out-1\"}",
            (char *)"{\"role\":\"user\",\"content\":\"user2\"}"
        };
        ChatResponse acr;
        CHECK(llm_stream_chat(NULL, "anthropic", "claude-test", aurl, "ak-test", "anthropic-messages",
                              NULL, "sys", ah, 4, NULL, NULL, NULL, NULL, NULL, NULL, &acr) == 0);
        mock_seq_join(&asrv);
        CHECK_STR(acr.text.data, "merged ok");
        const char *body = asrv.captured_reqs.data ? strstr(asrv.captured_reqs.data, "\r\n\r\n") : NULL;
        CHECK(body != NULL);
        if (body) {
            body += 4;
            Arena aa; arena_init(&aa, 8192);
            Json *aj = json_parse(&aa, body, strlen(body), NULL, 0);
            Json *msgs = (aj && aj->kind == J_OBJ) ? json_get(aj, "messages") : NULL;
            CHECK(msgs != NULL && msgs->kind == J_ARR && msgs->u.arr.len == 3);
            bool consec_user = false;
            for (size_t i = 1; msgs && msgs->kind == J_ARR && i < msgs->u.arr.len; i++) {
                const char *r0 = json_str(msgs->u.arr.items[i - 1], "role", "");
                const char *r1 = json_str(msgs->u.arr.items[i], "role", "");
                if (!strcmp(r0, "user") && !strcmp(r1, "user")) consec_user = true;
            }
            CHECK(!consec_user);
            if (msgs && msgs->kind == J_ARR && msgs->u.arr.len == 3) {
                Json *m2 = msgs->u.arr.items[2];
                CHECK_STR(json_str(m2, "role", ""), "user");
                Json *c2 = json_get(m2, "content");
                CHECK(c2 != NULL && c2->kind == J_ARR && c2->u.arr.len == 2);
                if (c2 && c2->kind == J_ARR && c2->u.arr.len == 2) {
                    CHECK_STR(json_str(c2->u.arr.items[0], "type", ""), "tool_result");
                    CHECK_STR(json_str(c2->u.arr.items[0], "tool_use_id", ""), "c1");
                    CHECK_STR(json_str(c2->u.arr.items[1], "type", ""), "text");
                    CHECK_STR(json_str(c2->u.arr.items[1], "text", ""), "user2");
                }
            }
            arena_free(&aa);
        }
        chat_response_free(&acr);
        mock_seq_free(&asrv);
        http_pool_clear();
    }

    /* 6. TUI collapse -> expand resize safety */
    {
        AgentSession rs;
        BsConfig rcfg; config_init_defaults(&rcfg);
        CHECK(agent_start(&rs, &rcfg, workdir, NULL, false, true) == 0);
        config_free(&rcfg);

        TuiState rt; memset(&rt, 0, sizeof(rt));
        rt.s = &rs;
        rt.ev_pipe[0] = rt.ev_pipe[1] = -1;
        rt.send_on_idle = -1; rt.editing_queue_idx = -1;
        rt.sel_entry = -1; rt.active_subagent = -1; rt.hist_idx = -1; rt.desired_col = -1;
        tui_queue_push(&rt, "queued alpha");
        tui_queue_push(&rt, "queued beta");
        CHECK(rt.n_queue == 2);

        fflush(stdout);
        int saved_out = dup(STDOUT_FILENO);
        int devnull = open("/dev/null", O_WRONLY);
        CHECK(saved_out >= 0 && devnull >= 0);
        if (saved_out >= 0 && devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            close(devnull);

            /* Collapsed: 10x5 (clipped safely) and 16x5 (full "Resize terminal" message) */
            rt.cols = 10; rt.rows = 5;
            tui_render_ui(&rt);
            CHECK(HAS_STR(rt.out_buf, "Resize ter") && rt.queue_y0 == 0);

            rt.cols = 16; rt.rows = 5;
            tui_render_ui(&rt);
            CHECK(HAS_STR(rt.out_buf, "Resize terminal") && rt.queue_y0 == 0);

            /* Narrow & short: 28x9 with 2 queued prompts */
            rt.cols = 28; rt.rows = 9;
            tui_render_ui(&rt);
            CHECK(rt.queue_y0 >= 2);
            CHECK(rt.bar_dash_x1 <= rt.cols);
            CHECK(rt.prompt_y0 >= 2);

            /* Expanded again: 120x35 */
            rt.cols = 120; rt.rows = 35;
            tui_render_ui(&rt);
            CHECK(rt.queue_y0 >= 2);
            CHECK(rt.n_queue_vis == 2);
            CHECK(rt.queue_send_x0[0] > 0 && rt.queue_send_x1[0] < rt.queue_edit_x0[0]);
            CHECK(rt.bar_model_x0 > 0);
            CHECK(rt.bar_dash_x1 <= rt.cols);

            fflush(stdout);
            dup2(saved_out, STDOUT_FILENO);
            close(saved_out);
        } else {
            if (saved_out >= 0) close(saved_out);
            if (devnull >= 0) close(devnull);
        }
        v223_cleanup_tui(&rt, false);
        agent_shutdown(&rs);
    }
}

static void p2_init_tui(TuiState *t, AgentSession *s) {
    memset(t, 0, sizeof(*t));
    t->s = s;
    t->ev_pipe[0] = t->ev_pipe[1] = -1;
    t->send_on_idle = -1;
    t->editing_queue_idx = -1;
    t->sel_entry = -1;
    t->active_subagent = -1;
    t->hist_idx = -1;
    t->desired_col = -1;
    t->psel_anchor = -1;
    t->cancel_ptr = &t->cancel_local;
    t->bg_ptr = &t->bg_local;
}

static void p2_capture_ev_cb(const AgentUiEvent *ev, void *ctx) {
    Buf *dst = (Buf *)ctx;
    if (ev && ev->kind && ev->text && dst &&
        (!strcmp(ev->kind, "status") || !strcmp(ev->kind, "error"))) {
        if (dst->len) buf_push_c(dst, '\n');
        buf_printf(dst, "%s:%s", ev->kind, ev->text);
    }
}

static void test_phase2_ui_selection_resilience(void) {
    char workdir[PATH_MAX];
    join_path(workdir, sizeof(workdir), g_root, "p2_ws");
    ensure_dir_p(workdir, 0755);

    /* Save and unset clipboard env vars so tui_copy_to_clipboard never touches real desktop clipboard */
    const char *orig_disp = getenv("DISPLAY");
    const char *orig_wdisp = getenv("WAYLAND_DISPLAY");
    char *saved_disp = orig_disp ? bs_strdup(orig_disp) : NULL;
    char *saved_wdisp = orig_wdisp ? bs_strdup(orig_wdisp) : NULL;
    unsetenv("DISPLAY");
    unsetenv("WAYLAND_DISPLAY");

    /* 1. Key parsing (tui_parse_next_key) */
    {
        struct {
            const char *seq;
            int want_code;
            int want_mx;
            int want_my;
        } cases[] = {
            { "\x1b[<32;10;5M",  K_M_DRAG,       10, 5 },
            { "\x1b[<0;10;5M",   K_M_CLICK,      10, 5 },
            { "\x1b[<0;10;5m",   K_M_UP,         10, 5 },
            { "\x1b[<3;10;5m",   K_M_UP,         10, 5 },
            { "\x1b[<64;4;3M",   K_MW_UP,         4, 3 },
            { "\x1b[<65;4;3M",   K_MW_DN,         4, 3 },
            { "\x1b[1;2D",       K_SLEFT,         0, 0 },
            { "\x1b[1;2C",       K_SRIGHT,        0, 0 },
            { "\x1b[1;2A",       K_SUP,           0, 0 },
            { "\x1b[1;2B",       K_SDOWN,         0, 0 },
            { "\x1b[1;2H",       K_SHOME,         0, 0 },
            { "\x1b[1;2F",       K_SEND,          0, 0 },
            { "\x1b[99;6u",      K_CTRL_SHIFT_C,  0, 0 },
            { "\x1b[67;6u",      K_CTRL_SHIFT_C,  0, 0 },
            { "\x1b[27;6;99~",   K_CTRL_SHIFT_C,  0, 0 },
            { "\x1b[27;6;67~",   K_CTRL_SHIFT_C,  0, 0 },
        };
        for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
            size_t pos = 0, slen = strlen(cases[i].seq);
            KeyEv ev;
            CHECK(tui_parse_next_key((const unsigned char *)cases[i].seq, &pos, slen, &ev));
            CHECK(ev.code == cases[i].want_code);
            CHECK(pos == slen);
            if (cases[i].want_mx || cases[i].want_my) {
                CHECK(ev.mx == cases[i].want_mx && ev.my == cases[i].want_my);
            }
        }
        /* Incomplete SGR mouse sequence must not consume bytes */
        const char *inc = "\x1b[<32;10;";
        size_t ipos = 0;
        KeyEv iev;
        CHECK(!tui_parse_next_key((const unsigned char *)inc, &ipos, strlen(inc), &iev));
        CHECK(ipos == 0);
    }

    /* Redirect stdout to /dev/null during TUI selection & render tests */
    fflush(stdout);
    int saved_out = dup(STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    CHECK(saved_out >= 0 && devnull >= 0);
    if (saved_out >= 0 && devnull >= 0) {
        dup2(devnull, STDOUT_FILENO);
        close(devnull);
        devnull = -1;
    }

    /* 2. Prompt text selection & cursor actions */
    {
        AgentSession ps;
        BsConfig pcfg; config_init_defaults(&pcfg);
        CHECK(agent_start(&ps, &pcfg, workdir, NULL, false, true) == 0);
        config_free(&pcfg);

        TuiState pt;
        p2_init_tui(&pt, &ps);
        pt.cols = 80; pt.rows = 24; pt.focus = 0;

        buf_puts(&pt.prompt, "hello world");
        pt.cursor = 0;
        KeyEv k_sr = { .code = K_SRIGHT };
        KeyEv k_sl = { .code = K_SLEFT };
        KeyEv k_left = { .code = K_LEFT };
        KeyEv k_right = { .code = K_RIGHT };
        KeyEv k_end = { .code = K_END };
        KeyEv k_bs = { .code = K_BS };
        KeyEv k_esc = { .code = K_ESC };
        KeyEv k_cc = { .code = K_CTRL_C };
        KeyEv k_csc = { .code = K_CTRL_SHIFT_C };

        /* Shift+Right x5 selects "hello" */
        for (int i = 0; i < 5; i++) tui_handle_key(&pt, &k_sr);
        CHECK(pt.psel_anchor == 0 && pt.cursor == 5);
        CHECK(strstr(pt.toast, "copied 5 chars") != NULL);

        /* Shift+Left x1 shrinks selection to "hell" */
        tui_handle_key(&pt, &k_sl);
        CHECK(pt.psel_anchor == 0 && pt.cursor == 4);
        CHECK(strstr(pt.toast, "copied 4 chars") != NULL);

        /* Typing a char replaces selection */
        KeyEv k_x = { .code = K_CHAR, .ch = "X", .ch_len = 1 };
        tui_handle_key(&pt, &k_x);
        CHECK_STR(pt.prompt.data, "Xo world");
        CHECK(pt.cursor == 1 && pt.psel_anchor == -1);

        /* Select "world" backwards with Shift+Left, Backspace deletes selection without extra char */
        tui_handle_key(&pt, &k_end);
        CHECK(pt.cursor == 8);
        for (int i = 0; i < 5; i++) tui_handle_key(&pt, &k_sl);
        CHECK(pt.psel_anchor == 8 && pt.cursor == 3);
        tui_handle_key(&pt, &k_bs);
        CHECK_STR(pt.prompt.data, "Xo ");
        CHECK(pt.cursor == 3 && pt.psel_anchor == -1);

        /* K_LEFT collapses to start of selection, K_RIGHT collapses to end */
        buf_clear(&pt.prompt);
        buf_puts(&pt.prompt, "abcdef");
        pt.cursor = 1; pt.psel_anchor = -1;
        for (int i = 0; i < 3; i++) tui_handle_key(&pt, &k_sr);
        CHECK(pt.psel_anchor == 1 && pt.cursor == 4);
        tui_handle_key(&pt, &k_left);
        CHECK(pt.psel_anchor == -1 && pt.cursor == 1);
        CHECK_STR(pt.prompt.data, "abcdef");

        pt.cursor = 4; pt.psel_anchor = -1;
        for (int i = 0; i < 3; i++) tui_handle_key(&pt, &k_sl);
        CHECK(pt.psel_anchor == 4 && pt.cursor == 1);
        tui_handle_key(&pt, &k_right);
        CHECK(pt.psel_anchor == -1 && pt.cursor == 4);
        CHECK_STR(pt.prompt.data, "abcdef");

        /* K_ESC clears selection without clearing prompt */
        pt.cursor = 1; pt.psel_anchor = -1;
        tui_handle_key(&pt, &k_sr);
        tui_handle_key(&pt, &k_sr);
        CHECK(pt.psel_anchor == 1 && pt.cursor == 3);
        tui_handle_key(&pt, &k_esc);
        CHECK(pt.psel_anchor == -1 && pt.cursor == 3);
        CHECK_STR(pt.prompt.data, "abcdef");

        /* K_CTRL_SHIFT_C copies selection while preserving it; K_CTRL_C copies and clears selection without clearing prompt */
        pt.cursor = 1; pt.psel_anchor = -1;
        for (int i = 0; i < 3; i++) tui_handle_key(&pt, &k_sr);
        pt.toast[0] = '\0';
        tui_handle_key(&pt, &k_csc);
        CHECK(strstr(pt.toast, "copied 3 chars") != NULL);
        CHECK(pt.psel_anchor == 1 && pt.cursor == 4);

        pt.toast[0] = '\0';
        tui_handle_key(&pt, &k_cc);
        CHECK(pt.psel_anchor == -1);
        CHECK_STR(pt.prompt.data, "abcdef");
        CHECK(strstr(pt.toast, "copied 3 chars") != NULL);

        /* Mouse click-drag-release in prompt box selects dragged substring and sets "copied ... chars" toast */
        buf_clear(&pt.prompt);
        buf_puts(&pt.prompt, "hello world");
        pt.cursor = 0; pt.psel_anchor = -1; pt.toast[0] = '\0';
        tui_render_ui(&pt);
        CHECK(pt.prompt_y0 > 0 && pt.prompt_y1 > pt.prompt_y0 + 1);
        int py = pt.prompt_y0 + 1;
        KeyEv mc = { .code = K_M_CLICK, .mx = 5, .my = py };
        KeyEv md = { .code = K_M_DRAG,  .mx = 10, .my = py };
        KeyEv mu = { .code = K_M_UP,    .mx = 10, .my = py };
        tui_handle_key(&pt, &mc);
        CHECK(pt.drag_kind == 1 && pt.psel_anchor == 0 && pt.cursor == 0);
        tui_handle_key(&pt, &md);
        CHECK(pt.drag_moved && pt.cursor == 5);
        tui_handle_key(&pt, &mu);
        CHECK(pt.drag_kind == 0 && pt.psel_anchor == 0 && pt.cursor == 5);
        CHECK(strstr(pt.toast, "copied 5 chars") != NULL);

        v223_cleanup_tui(&pt, false);
        agent_shutdown(&ps);
    }

    /* 3. Chat output selection (md_extract_lines_sel + TUI drag & fold click) */
    {
        MdLines ml = {0};
        MdStyle st = { .fg = C_FG, .bg = C_BG };
        MdLine *l0 = md_lines_add(&ml, C_BG, false);
        md_line_push_span(l0, "Hello ", 6, st);
        md_line_push_span(l0, "\xe4\xb8\x96\xe7\x95\x8c   ", 9, st); /* "世界   " */
        MdLine *l1 = md_lines_add(&ml, C_BG, false);
        md_line_push_span(l1, "caf\xc3\xa9 line   ", 13, st); /* "café line   " */
        MdLine *l2 = md_lines_add(&ml, C_BG, false);
        md_line_push_span(l2, "end\xe2\x80\x94ok  ", 10, st); /* "end—ok  " */

        Buf fwd, rev, same_rev, trim_sp;
        buf_init(&fwd); buf_init(&rev); buf_init(&same_rev); buf_init(&trim_sp);
        md_extract_lines_sel(&ml, 0, 6, 2, 4, &fwd);
        md_extract_lines_sel(&ml, 2, 4, 0, 6, &rev);
        CHECK_STR(fwd.data, "\xe4\xb8\x96\xe7\x95\x8c\ncaf\xc3\xa9 line\nend\xe2\x80\x94o");
        CHECK_STR(rev.data, fwd.data);

        md_extract_lines_sel(&ml, 1, 8, 1, 2, &same_rev);
        CHECK_STR(same_rev.data, "f\xc3\xa9 line");

        md_extract_lines_sel(&ml, 0, 6, 0, 10, &trim_sp);
        CHECK_STR(trim_sp.data, "\xe4\xb8\x96\xe7\x95\x8c");

        buf_free(&fwd); buf_free(&rev); buf_free(&same_rev); buf_free(&trim_sp);
        md_lines_free(&ml);

        /* TUI chat drag-select vs single-click fold toggle */
        AgentSession cs;
        BsConfig ccfg; config_init_defaults(&ccfg);
        CHECK(agent_start(&cs, &ccfg, workdir, NULL, false, true) == 0);
        config_free(&ccfg);

        TuiState ct;
        p2_init_tui(&ct, &cs);
        ct.cols = 80; ct.rows = 24;

        Entry *eu = tui_push_entry(&ct, ENT_USER);
        buf_puts(&eu->text, "run checks");
        Entry *et = tui_push_entry(&ct, ENT_TOOL);
        snprintf(et->name, sizeof(et->name), "bash");
        snprintf(et->summary, sizeof(et->summary), "echo test");
        et->ok = true; et->expanded = false;
        buf_puts(&et->text, "line1\nline2\nline3\nline4\nline5\n");
        Entry *ea = tui_push_entry(&ct, ENT_ASST);
        buf_puts(&ea->text, "Alpha Beta Gamma response text");

        tui_render_ui(&ct);
        CHECK(ct.chat_y0 > 0 && ct.chat_y1 >= ct.chat_y0 && ct.n_spans >= 3);

        int tool_y = -1, asst_y = -1;
        for (size_t i = 0; i < ct.n_spans; i++) {
            int ei = ct.spans[i].entry_idx;
            if (ei == 1 && ct.spans[i].toggleable) {
                tool_y = ct.chat_y0 + (ct.spans[i].start_line - (int)ct.chat_vis_start);
            } else if (ei == 2) {
                asst_y = ct.chat_y0 + (ct.spans[i].start_line - (int)ct.chat_vis_start);
            }
        }
        CHECK(tool_y >= ct.chat_y0 && tool_y <= ct.chat_y1);
        CHECK(asst_y >= ct.chat_y0 && asst_y <= ct.chat_y1);

        /* Drag in chat area sets csel_active and toast "copied ..." */
        ct.toast[0] = '\0';
        KeyEv cmc = { .code = K_M_CLICK, .mx = 3,  .my = asst_y };
        KeyEv cmd = { .code = K_M_DRAG,  .mx = 16, .my = asst_y };
        KeyEv cmu = { .code = K_M_UP,    .mx = 16, .my = asst_y };
        tui_handle_key(&ct, &cmc);
        CHECK(ct.drag_kind == 2 && !ct.csel_active);
        tui_handle_key(&ct, &cmd);
        CHECK(ct.drag_moved && ct.csel_active);
        tui_handle_key(&ct, &cmu);
        CHECK(ct.csel_active);
        CHECK(strstr(ct.toast, "copied ") != NULL);
        CHECK(!ct.entries[1].expanded);

        /* Fast drag: K_M_CLICK -> K_M_UP without intermediate K_M_DRAG copies */
        ct.toast[0] = '\0';
        KeyEv fmc = { .code = K_M_CLICK, .mx = 3, .my = asst_y };
        KeyEv fmu = { .code = K_M_UP,    .mx = 10, .my = asst_y };
        tui_handle_key(&ct, &fmc);
        CHECK(!ct.csel_active);
        tui_handle_key(&ct, &fmu);
        CHECK(ct.drag_moved && ct.csel_active);
        CHECK(strstr(ct.toast, "copied ") != NULL);

        /* 3-char drag (abs(col - c0) == 2) highlights and copies; 1-col jitter stays non-drag */
        ct.toast[0] = '\0';
        KeyEv d2c = { .code = K_M_CLICK, .mx = 3, .my = asst_y };
        KeyEv d2u = { .code = K_M_UP,    .mx = 5, .my = asst_y };
        tui_handle_key(&ct, &d2c);
        CHECK(!ct.csel_active);
        tui_handle_key(&ct, &d2u);
        CHECK(ct.drag_moved && ct.csel_active);
        CHECK(strstr(ct.toast, "copied ") != NULL);

        /* Prompt mouse-down resets stale drag_moved and csel_active */
        ct.prompt_y0 = 20; ct.prompt_y1 = 22; ct.drag_moved = true; ct.csel_active = true;
        KeyEv pmc = { .code = K_M_CLICK, .mx = 6, .my = 21 };
        tui_handle_key(&ct, &pmc);
        CHECK(!ct.drag_moved && !ct.csel_active && ct.drag_kind == 1);

        /* Click without drag on tool entry clears csel_active and toggles fold */
        KeyEv tmc = { .code = K_M_CLICK, .mx = 4, .my = tool_y };
        KeyEv tmu = { .code = K_M_UP,    .mx = 4, .my = tool_y };
        tui_handle_key(&ct, &tmc);
        tui_handle_key(&ct, &tmu);
        CHECK(!ct.csel_active);
        CHECK(ct.entries[1].expanded == true);

        tui_render_ui(&ct);
        tui_handle_key(&ct, &tmc);
        tui_handle_key(&ct, &tmu);
        CHECK(!ct.csel_active);
        CHECK(ct.entries[1].expanded == false);

        v223_cleanup_tui(&ct, false);
        agent_shutdown(&cs);
    }

    /* 4. UI resize stability & zero-wrap layout */
    {
        AgentSession ls;
        BsConfig lcfg; config_init_defaults(&lcfg);
        CHECK(agent_start(&ls, &lcfg, workdir, NULL, false, true) == 0);
        config_free(&lcfg);
        snprintf(ls.provider, sizeof(ls.provider), "openrouter");
        snprintf(ls.model, sizeof(ls.model), "anthropic/claude-opus-4-6-extremely-long-model-identifier-v2026");

        TuiState lt;
        p2_init_tui(&lt, &ls);
        snprintf(lt.branch, sizeof(lt.branch), "feature/phase2-zero-wrap");
        tui_queue_push(&lt, "first queued task with a long preview description");
        tui_queue_push(&lt, "second queued task");
        Entry *lu = tui_push_entry(&lt, ENT_USER);
        buf_puts(&lu->text, "hello layout");
        Entry *la = tui_push_entry(&lt, ENT_ASST);
        buf_puts(&la->text, "layout response body");

        static const int sizes[][2] = {
            { 24, 9 },
            { 36, 12 },
            { 45, 12 },
            { 80, 24 },
            { 120, 35 },
        };
        for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
            int cols = sizes[si][0], rows = sizes[si][1];
            int chat_y1_vals[2] = { -1, -1 };
            for (int bmode = 0; bmode < 2; bmode++) {
                lt.cols = cols;
                lt.rows = rows;
                lt.busy = (bmode == 1);
                lt.turn_start_ms = now_ms() > 1500 ? now_ms() - 1500 : 0;
                lt.toast[0] = '\0';
                lt.toast_until_ms = 0;
                tui_render_ui(&lt);
                chat_y1_vals[bmode] = lt.chat_y1;

                /* Status bar hitboxes within cols */
                CHECK(lt.bar_dash_x1 <= cols);
                CHECK(lt.bar_mode_x1 <= cols);
                CHECK(lt.bar_model_x1 <= cols);

                /* Queue bar hitboxes */
                CHECK(lt.queue_y0 >= 2 && lt.n_queue_vis >= 1);
                if (cols >= 40) {
                    for (size_t qi = 0; qi < lt.n_queue_vis; qi++) {
                        CHECK(lt.queue_send_x0[qi] >= 1 && lt.queue_send_x1[qi] <= cols - 1);
                        CHECK(lt.queue_edit_x0[qi] > lt.queue_send_x1[qi] && lt.queue_edit_x1[qi] <= cols - 1);
                        CHECK(lt.queue_cancel_x0[qi] > lt.queue_edit_x1[qi] && lt.queue_cancel_x1[qi] <= cols - 1);
                    }
                } else if (cols < 37) {
                    for (size_t qi = 0; qi < lt.n_queue_vis; qi++) {
                        CHECK(lt.queue_send_x0[qi] == 0 && lt.queue_edit_x0[qi] == 0 && lt.queue_cancel_x0[qi] == 0);
                    }
                }

                /* Footer hint hitboxes strictly within 1..cols-1 and monotonically increasing */
                CHECK(lt.n_footer_hints > 0);
                for (size_t fi = 0; fi < lt.n_footer_hints; fi++) {
                    CHECK(lt.footer_x0[fi] >= 1 && lt.footer_x0[fi] <= lt.footer_x1[fi] && lt.footer_x1[fi] <= cols - 1);
                    if (fi > 0) CHECK(lt.footer_x0[fi] > lt.footer_x1[fi - 1]);
                }
            }
            /* Zero 1-row jitter between idle and busy */
            CHECK(chat_y1_vals[0] == chat_y1_vals[1]);
        }

        v223_cleanup_tui(&lt, false);
        agent_shutdown(&ls);
    }

    /* Restore stdout and clipboard env vars */
    if (saved_out >= 0) {
        fflush(stdout);
        dup2(saved_out, STDOUT_FILENO);
        close(saved_out);
    }
    if (devnull >= 0) close(devnull);
    if (saved_disp) { setenv("DISPLAY", saved_disp, 1); free(saved_disp); }
    if (saved_wdisp) { setenv("WAYLAND_DISPLAY", saved_wdisp, 1); free(saved_wdisp); }

    /* 5. Agent self-healing & tool silent-failure guards */
    {
        /* (a) Short-history (<= 4 messages) LLM_CONTEXT_EXCEEDED recovery */
        static const char *const ctx_resps[2] = {
            "HTTP/1.1 400 Bad Request\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
            "{\"error\":{\"message\":\"maximum context length exceeded\"}}",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"recovered after trim\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv ctx_srv;
        CHECK(mock_seq_start(&ctx_srv, ctx_resps, 2));
        AgentSession csess;
        v223_setup_mock_session(&csess, workdir, ctx_srv.port);

        /* Pre-seed short history (3 messages) with a huge tool result (> 1024 bytes) */
        bs_agent_history_push(&csess, "{\"role\":\"user\",\"content\":\"inspect log\"}");
        bs_agent_history_push(&csess, "{\"role\":\"assistant\",\"content\":\"\",\"tool_calls\":[{\"id\":\"tc_big\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big.log\\\"}\"}}]}");
        Buf huge_tool; buf_init(&huge_tool);
        buf_puts(&huge_tool, "{\"role\":\"tool\",\"tool_call_id\":\"tc_big\",\"content\":\"");
        for (int i = 0; i < 4096; i++) buf_push_c(&huge_tool, (char)('A' + (i % 26)));
        buf_puts(&huge_tool, "\"}");
        bs_agent_history_push(&csess, huge_tool.data);
        buf_free(&huge_tool);
        CHECK(csess.n_history == 3);

        Buf ctx_out; buf_init(&ctx_out);
        LlmErrorCode ctx_code = LLM_OK;
        int ctx_rc = agent_run_turn(&csess, "summarize", NULL, 0, &ctx_out, &ctx_code);
        mock_seq_join(&ctx_srv);
        CHECK(ctx_rc == 0 && ctx_code == LLM_OK);
        CHECK(HAS_STR(ctx_out, "recovered after trim"));
        CHECK(ctx_srv.post_count == 2);
        CHECK(HAS_STR(ctx_srv.captured_reqs, "[truncated to fit context window]"));
        bool hist_trimmed = false;
        for (size_t i = 0; i < csess.n_history; i++) {
            if (csess.history[i] && strstr(csess.history[i], "[truncated to fit context window]")) hist_trimmed = true;
        }
        CHECK(hist_trimmed);
        buf_free(&ctx_out);
        agent_shutdown(&csess);
        mock_seq_free(&ctx_srv);
        http_pool_clear();

        /* (b) LLM_NO_IMAGE_INPUT / media strip on non-vision model */
        static const char *const img_resps[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"text only ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv img_srv;
        CHECK(mock_seq_start(&img_srv, img_resps, 1));
        AgentSession isess;
        v223_setup_mock_session(&isess, workdir, img_srv.port);
        free(isess.cfg.vision_model);
        isess.cfg.vision_model = NULL;
        CHECK(!model_supports_vision(&isess.cfg, isess.provider, isess.model));

        Buf ev_log; buf_init(&ev_log);
        isess.ev_cb = p2_capture_ev_cb;
        isess.ev_ctx = &ev_log;
        ImageAttachment att = {
            .path = (char *)"diagram.png",
            .mime = (char *)"image/png",
            .b64  = (char *)"iVBORw0KGgo="
        };

        /* With prompt text: strips unsupported image attachment and continues cleanly */
        Buf img_out; buf_init(&img_out);
        LlmErrorCode img_code = LLM_OK;
        int img_rc = agent_run_turn(&isess, "answer from text prompt", &att, 1, &img_out, &img_code);
        CHECK(img_rc == 0 && img_code == LLM_OK);
        CHECK(HAS_STR(img_out, "text only ok"));
        CHECK(img_srv.post_count == 1);
        CHECK(!HAS_STR(img_srv.captured_reqs, "image_url"));
        CHECK(HAS_STR(img_srv.captured_reqs, "answer from text prompt"));
        CHECK(HAS_STR(ev_log, "stripped 1 unsupported image"));

        /* With blank prompt and unsupported image: returns -1 with LLM_NO_IMAGE_INPUT */
        Buf img_out2; buf_init(&img_out2);
        LlmErrorCode img_code2 = LLM_OK;
        int img_rc2 = agent_run_turn(&isess, "   ", &att, 1, &img_out2, &img_code2);
        CHECK(img_rc2 == -1 && img_code2 == LLM_NO_IMAGE_INPUT);

        mock_seq_join(&img_srv);
        buf_free(&ev_log); buf_free(&img_out); buf_free(&img_out2);
        agent_shutdown(&isess);
        mock_seq_free(&img_srv);
        http_pool_clear();

        /* (c) Tool silent-failure guards: apply_patch, read past EOF, grep invalid regex, ptc_run_c */
        BsConfig tcfg; config_init_defaults(&tcfg);
        ToolContext tctx; memset(&tctx, 0, sizeof(tctx));
        snprintf(tctx.cwd, sizeof(tctx.cwd), "%s", workdir);
        tctx.cfg = &tcfg; tctx.mode = MODE_AUTO; tctx.sandbox = SANDBOX_WORKSPACE_WRITE;
        hidden_paths_build(workdir, &tctx.hidden);

        char sample_p[PATH_MAX];
        join_path(sample_p, sizeof(sample_p), workdir, "sample.txt");
        CHECK(write_atomic(sample_p, "one\ntwo\nthree\n", 14, 0644) == 0);

        Arena ta; arena_init(&ta, 8192);
        Buf tout; buf_init(&tout);
        bool decl = false;

        /* tools_apply_patch: 0 edits */
        const char *ap_empty_s = "{\"patch\":\"*** Begin Patch\\n*** End Patch\\n\"}";
        Json *ap_empty = json_parse(&ta, ap_empty_s, strlen(ap_empty_s), NULL, 0);
        CHECK(ap_empty != NULL);
        buf_clear(&tout);
        CHECK(tools_apply_patch(&tctx, ap_empty, &tout, &decl) == -1);
        CHECK(HAS_STR(tout, "0 edits"));

        /* tools_apply_patch: Update File with 0 valid @@ hunks */
        const char *ap_nohunk_s = "{\"patch\":\"*** Begin Patch\\n*** Update File: sample.txt\\nnot a hunk\\n*** End Patch\\n\"}";
        Json *ap_nohunk = json_parse(&ta, ap_nohunk_s, strlen(ap_nohunk_s), NULL, 0);
        buf_clear(&tout);
        CHECK(tools_apply_patch(&tctx, ap_nohunk, &tout, &decl) == -1);
        CHECK(HAS_STR(tout, "no valid @@ hunks"));

        /* tools_read with offset past EOF */
        const char *rd_eof_s = "{\"path\":\"sample.txt\",\"offset\":99}";
        Json *rd_eof = json_parse(&ta, rd_eof_s, strlen(rd_eof_s), NULL, 0);
        buf_clear(&tout);
        CHECK(tools_read(&tctx, rd_eof, &tout) == 0);
        CHECK(HAS_STR(tout, "[EOF: file has 3 lines]"));

        /* tools_grep with invalid regex */
        const char *gr_bad_s = "{\"pattern\":\"[unclosed\"}";
        Json *gr_bad = json_parse(&ta, gr_bad_s, strlen(gr_bad_s), NULL, 0);
        buf_clear(&tout);
        CHECK(tools_grep(&tctx, gr_bad, &tout) == -1);
        CHECK(HAS_STR(tout, "invalid regex"));

        /* ptc_run_c: Python runtime exception (1/0) and pre-set cancel_flag = 1 */
        void *ptc = ptc_start(workdir, NULL, NULL);
        CHECK(ptc != NULL);
        if (ptc) {
            buf_clear(&tout);
            int prc = ptc_run_c(ptc, "1/0", 5000, NULL, &tout);
            CHECK(prc == -1);
            CHECK(HAS_STR(tout, "ZeroDivisionError"));

            volatile sig_atomic_t cflag = 1;
            buf_clear(&tout);
            int crc = ptc_run_c(ptc, "1+1", 5000, &cflag, &tout);
            CHECK(crc == -1);
            CHECK(HAS_STR(tout, "cancelled"));
            ptc_stop(ptc);
        }

        buf_free(&tout);
        arena_free(&ta);
        hidden_paths_free(&tctx.hidden);
        config_free(&tcfg);
    }
}

/* ---------- 12. v2.2.4 Async Subagents, Per-Subagent tok/s & Perf Logging ---------- */

static void v224_push_uiev(TuiState *t, const char *kind, const char *tool, const char *text,
                           const LiveStats *st, bool ok) {
    UiEv q;
    memset(&q, 0, sizeof(q));
    q.kind = kind ? bs_strdup(kind) : NULL;
    q.tool = tool ? bs_strdup(tool) : NULL;
    q.text = text ? bs_strdup(text) : NULL;
    q.ok = ok;
    if (st) { q.stats = *st; q.has_stats = true; }
    pthread_mutex_lock(&t->mu);
    if (t->n_evq == t->cap_evq) {
        t->cap_evq = t->cap_evq ? t->cap_evq * 2 : 16;
        t->evq = (UiEv *)realloc(t->evq, t->cap_evq * sizeof(UiEv));
    }
    t->evq[t->n_evq++] = q;
    pthread_mutex_unlock(&t->mu);
}

typedef struct V224MockSrv V224MockSrv;
typedef struct {
    V224MockSrv *srv;
    int cfd;
} V224ClientArg;

struct V224MockSrv {
    int listen_fd;
    uint16_t port;
    int slow_delay_ms;
    int cancel_delay_ms;
    volatile sig_atomic_t stop;
    pthread_t accept_th;
    pthread_mutex_t mu;
    pthread_t clients[32];
    size_t n_clients;
};

static bool v224_wait_delay_or_close(V224MockSrv *srv, int cfd, int delay_ms) {
    int waited = 0;
    while (waited < delay_ms && !srv->stop) {
        struct pollfd pfd = { .fd = cfd, .events = POLLIN };
        int pr = poll(&pfd, 1, 20);
        if (pr > 0) {
            if (pfd.revents & (POLLHUP | POLLERR | POLLNVAL)) return false;
            if (pfd.revents & POLLIN) {
                char peek = 0;
                ssize_t r = recv(cfd, &peek, 1, MSG_PEEK | MSG_DONTWAIT);
                if (r == 0) return false;
            }
        }
        waited += 20;
    }
    return !srv->stop;
}

static void *v224_client_thread(void *arg) {
    V224ClientArg *ca = (V224ClientArg *)arg;
    V224MockSrv *srv = ca->srv;
    int cfd = ca->cfd;
    free(ca);

    Buf req;
    buf_init(&req);
    size_t hdr_end = 0, cl = 0;
    char chunk[4096];
    for (;;) {
        struct pollfd cpfd = { .fd = cfd, .events = POLLIN };
        if (poll(&cpfd, 1, 1000) <= 0) break;
        ssize_t n = recv(cfd, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        buf_push(&req, chunk, (size_t)n);
        if (hdr_end == 0 && req.data) {
            char *sep = strstr(req.data, "\r\n\r\n");
            if (sep) {
                hdr_end = (size_t)(sep - req.data) + 4;
                char *clp = strcasestr(req.data, "Content-Length:");
                if (clp && clp < sep) cl = (size_t)strtoul(clp + 15, NULL, 10);
            }
        }
        if (hdr_end > 0 && req.len >= hdr_end + cl) break;
    }

    bool is_get = (req.data && req.len >= 4 && !strncmp(req.data, "GET ", 4));
    const char *resp = NULL;
    bool should_send = true;
    if (is_get) {
        resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\nConnection: close\r\n\r\n{\"object\":\"list\",\"data\":[]}";
    } else if (req.data && strstr(req.data, "FAST_SUB")) {
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"FAST_DONE\"},\"finish_reason\":\"stop\"}],"
            "\"usage\":{\"prompt_tokens\":20,\"completion_tokens\":5},"
            "\"timings\":{\"prompt_ms\":15.0,\"predicted_per_second\":180.0}}\n\n"
            "data: [DONE]\n\n";
    } else if (req.data && strstr(req.data, "CANCEL_SUB")) {
        should_send = v224_wait_delay_or_close(srv, cfd, srv->cancel_delay_ms);
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"CANCEL_DONE\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
    } else if (req.data && strstr(req.data, "SLOW_SUB")) {
        should_send = v224_wait_delay_or_close(srv, cfd, srv->slow_delay_ms);
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"SLOW_DONE\"},\"finish_reason\":\"stop\"}],"
            "\"usage\":{\"prompt_tokens\":30,\"completion_tokens\":8},"
            "\"timings\":{\"prompt_ms\":25.0,\"predicted_per_second\":125.0}}\n\n"
            "data: [DONE]\n\n";
    } else {
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"OK_DONE\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
    }

    if (should_send && resp) {
        for (size_t off = 0, rlen = strlen(resp); off < rlen; ) {
            ssize_t w = send(cfd, resp + off, rlen - off, 0);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    close(cfd);
    buf_free(&req);
    return NULL;
}

static void *v224_accept_thread(void *arg) {
    V224MockSrv *srv = (V224MockSrv *)arg;
    while (!srv->stop) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 20) <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        V224ClientArg *ca = (V224ClientArg *)malloc(sizeof(*ca));
        if (!ca) { close(cfd); continue; }
        ca->srv = srv;
        ca->cfd = cfd;
        pthread_mutex_lock(&srv->mu);
        if (srv->n_clients < sizeof(srv->clients) / sizeof(srv->clients[0])) {
            if (pthread_create(&srv->clients[srv->n_clients], NULL, v224_client_thread, ca) == 0) {
                srv->n_clients++;
            } else {
                free(ca);
                close(cfd);
            }
        } else {
            free(ca);
            close(cfd);
        }
        pthread_mutex_unlock(&srv->mu);
    }
    return NULL;
}

static bool v224_mock_start(V224MockSrv *srv, int slow_delay_ms, int cancel_delay_ms) {
    memset(srv, 0, sizeof(*srv));
    srv->slow_delay_ms = slow_delay_ms;
    srv->cancel_delay_ms = cancel_delay_ms;
    pthread_mutex_init(&srv->mu, NULL);
    srv->listen_fd = bind_loopback_ephemeral(&srv->port);
    if (srv->listen_fd < 0) {
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    if (pthread_create(&srv->accept_th, NULL, v224_accept_thread, srv) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    return true;
}

static void v224_mock_stop(V224MockSrv *srv) {
    srv->stop = 1;
    pthread_join(srv->accept_th, NULL);
    if (srv->listen_fd >= 0) { close(srv->listen_fd); srv->listen_fd = -1; }
    for (size_t i = 0; i < srv->n_clients; i++) pthread_join(srv->clients[i], NULL);
    srv->n_clients = 0;
    pthread_mutex_destroy(&srv->mu);
}

typedef struct {
    volatile sig_atomic_t *bg_flag;
    volatile sig_atomic_t *cancel_flag;
    int delay_ms;
    bool set_bg;
} V224SignalArgs;

static void *v224_signal_thread(void *arg) {
    V224SignalArgs *sa = (V224SignalArgs *)arg;
    bs_sleep_ms(sa->delay_ms);
    if (sa->set_bg && sa->bg_flag) __atomic_store_n(sa->bg_flag, 1, __ATOMIC_RELEASE);
    if (sa->cancel_flag) __atomic_store_n(sa->cancel_flag, 1, __ATOMIC_RELEASE);
    return NULL;
}

static bool v224_history_contains(const AgentSession *s, const char *needle) {
    if (!s || !needle) return false;
    for (size_t i = 0; i < s->n_history; i++) {
        if (s->history[i] && strstr(s->history[i], needle)) return true;
    }
    return false;
}

typedef struct {
    size_t asst_count;
    size_t asst_perf_count;
    size_t tool_count;
    size_t tool_dur_count;
} V224PerfCheck;

static int v224_perf_event_cb(const char *line, size_t len, void *vctx) {
    V224PerfCheck *pc = (V224PerfCheck *)vctx;
    Buf b;
    buf_init(&b);
    buf_push(&b, line, len);
    if (b.data && strstr(b.data, "\"type\":\"assistant/message\"")) {
        pc->asst_count++;
        if (strstr(b.data, "\"perf\":{\"ttftMs\":") &&
            strstr(b.data, "\"tokPerSec\":") &&
            strstr(b.data, "\"totalMs\":") &&
            strstr(b.data, "\"cachedTokens\":")) {
            pc->asst_perf_count++;
        }
    }
    if (b.data && strstr(b.data, "\"type\":\"tool/result\"")) {
        pc->tool_count++;
        if (strstr(b.data, "\"durationMs\":")) {
            pc->tool_dur_count++;
        }
    }
    buf_free(&b);
    return 0;
}

static void test_v224_async_subagents_and_perf(void) {
    char workdir[PATH_MAX];
    join_path(workdir, sizeof(workdir), g_root, "v224_ws");
    ensure_dir_p(workdir, 0755);

    /* 1. Per-subagent tok/s card & modal display + parent last_stats isolation */
    {
        AgentSession sess;
        BsConfig cfg;
        config_init_defaults(&cfg);
        CHECK(agent_start(&sess, &cfg, workdir, NULL, false, true) == 0);
        config_free(&cfg);

        sess.last_stats.has_stats = true;
        sess.last_stats.decode_tok_s = 55.5;
        sess.last_stats.ttft_ms = 100.0;

        TuiState ts;
        p2_init_tui(&ts, &sess);
        pthread_mutex_init(&ts.mu, NULL);
        pthread_cond_init(&ts.app_cv, NULL);
        ts.cols = 120;
        ts.rows = 30;

        LiveStats sub_st;
        memset(&sub_st, 0, sizeof(sub_st));
        sub_st.has_stats = true;
        sub_st.decode_tok_s = 142.3;
        sub_st.ttft_ms = 215.0;

        v224_push_uiev(&ts, "subagent_start", "sub_tok_1",
                       "{\"id\":\"sub_tok_1\",\"index\":1,\"total\":1,\"task\":\"Profile decode speed\"}",
                       NULL, true);
        v224_push_uiev(&ts, "subagent_tool_start", "sub_tok_1",
                       "{\"name\":\"read\",\"args\":\"src/main.c\"}",
                       NULL, true);
        v224_push_uiev(&ts, "subagent_stats", "sub_tok_1", NULL, &sub_st, true);

        bool urgent = false, stream = false;
        tui_drain_worker_events(&ts, &urgent, &stream);
        CHECK(stream == true);
        CHECK(ts.n_subagents == 1 && ts.n_entries == 1);
        CHECK(ts.subagents[0].tool_count == 1);
        CHECK(ts.subagents[0].has_stats);
        CHECK(fabs(ts.subagents[0].decode_tok_s - 142.3) < 0.01);
        CHECK(fabs(ts.subagents[0].ttft_ms - 215.0) < 0.01);
        /* subagent_stats must NOT overwrite parent sess->last_stats */
        CHECK(fabs(ts.s->last_stats.decode_tok_s - 55.5) < 0.01);
        CHECK(fabs(ts.s->last_stats.ttft_ms - 100.0) < 0.01);

        /* Card header: "· 1 tools · 142 tok/s" with 142 tok/s between 1 tools and [Open full screen ->] */
        TuiRLines rl = {0};
        tui_render_subagent_card(&ts, &ts.entries[0], 100, C_BG, false, &rl);
        CHECK(rl.len >= 1);
        Buf hdr;
        buf_init(&hdr);
        if (rl.len >= 1) {
            for (size_t si = 0; si < rl.lines[0].n_spans; si++) {
                buf_push(&hdr, rl.lines[0].spans[si].text, rl.lines[0].spans[si].len);
            }
        }
        CHECK(HAS_STR(hdr, "\xc2\xb7 1 tools \xc2\xb7 142 tok/s"));
        const char *p_tools = hdr.data ? strstr(hdr.data, "1 tools") : NULL;
        const char *p_tps = hdr.data ? strstr(hdr.data, "142 tok/s") : NULL;
        const char *p_open = hdr.data ? strstr(hdr.data, "[Open full screen ->]") : NULL;
        CHECK(p_tools != NULL && p_tps != NULL && p_open != NULL && p_tools < p_tps && p_tps < p_open);
        buf_free(&hdr);
        tui_rlines_free(&rl);

        /* Modal header contains 142 tok/s */
        tui_subagent_open_modal(&ts, 0);
        Buf mb;
        buf_init(&mb);
        tui_render_subagent_modal(&ts, &mb);
        CHECK(HAS_STR(mb, "142 tok/s"));
        const char *m_tools = mb.data ? strstr(mb.data, "1 tools") : NULL;
        const char *m_tps = mb.data ? strstr(mb.data, "142 tok/s") : NULL;
        const char *m_task = mb.data ? strstr(mb.data, "Task:") : NULL;
        CHECK(m_tools != NULL && m_tps != NULL && m_task != NULL && m_tools < m_tps && m_tps < m_task);
        buf_free(&mb);

        v223_cleanup_tui(&ts, true);
        agent_shutdown(&sess);
    }

    /* Save existing user config.json so subagent child sessions resolve mockloc cleanly */
    BsPaths paths;
    bs_paths_get(&paths);
    Buf saved_cfg;
    buf_init(&saved_cfg);
    bool had_cfg = (read_file_buf(paths.config_file, 1 << 20, &saved_cfg) == 0);

    V224MockSrv msrv;
    CHECK(v224_mock_start(&msrv, 700, 5000));
    if (msrv.listen_fd >= 0) {
        Buf mcfg;
        buf_init(&mcfg);
        buf_printf(&mcfg,
                   "{\"provider\":\"mockloc\",\"model\":\"mock-model\",\"fallbackModels\":[],"
                   "\"compactThreshold\":0,\"maxAgents\":4,\"team\":true,\"updateCheck\":false,"
                   "\"providers\":{\"mockloc\":{\"baseURL\":\"http://127.0.0.1:%u/v1\","
                   "\"noKey\":true,\"api\":\"openai\",\"models\":[\"mock-model\"]}}}\n",
                   (unsigned)msrv.port);
        CHECK(write_atomic(paths.config_file, mcfg.data, mcfg.len, 0600) == 0);
        buf_free(&mcfg);

        /* 2. Immediate per-subagent completion delivery (fast finishes without waiting for slow) */
        {
            AgentSession sess;
            CHECK(agent_start(&sess, NULL, workdir, NULL, false, true) == 0);
            CHECK_STR(sess.provider, "mockloc");

            SubagentCallReq reqs[2];
            memset(reqs, 0, sizeof(reqs));
            reqs[0].tc_id = "sub_fast";
            reqs[0].args_json = "{\"prompt\":\"FAST_SUB\"}";
            buf_init(&reqs[0].out);
            reqs[1].tc_id = "sub_slow";
            reqs[1].args_json = "{\"prompt\":\"SLOW_SUB\"}";
            buf_init(&reqs[1].out);

            uint64_t t0 = now_mono_ms();
            bs_agent_run_subagent_batch(&sess, reqs, 2);
            uint64_t el = now_mono_ms() - t0;

            CHECK(reqs[0].rc == 0 && HAS_STR(reqs[0].out, "FAST_DONE"));
            CHECK(reqs[1].rc == 0 && HAS_STR(reqs[1].out, "running_in_background"));
            CHECK(el < 600);
            CHECK(bs_agent_active_sub_count(&sess) == 1);
            CHECK(bs_agent_sub_is_active(&sess, "sub_slow") && !bs_agent_sub_is_active(&sess, "sub_fast"));

            CHECK(bs_agent_wait_any_sub(&sess) == 1);
            CHECK(bs_agent_drain_completed_subs(&sess, 1) == 1);
            CHECK(v224_history_contains(&sess, "SLOW_DONE"));
            CHECK(bs_agent_active_sub_count(&sess) == 0);

            buf_free(&reqs[0].out);
            buf_free(&reqs[1].out);
            agent_shutdown(&sess);
            http_pool_clear();
        }

        /* 3. Subagents moved to background (NOT cancelled) on [Send] (bg_flag=1 + cancel_flag=1) */
        {
            AgentSession sess;
            CHECK(agent_start(&sess, NULL, workdir, NULL, false, true) == 0);
            CHECK_STR(sess.provider, "mockloc");

            volatile sig_atomic_t bg_flag = 0, cancel_flag = 0;
            sess.tctx.bg_flag = &bg_flag;
            sess.tctx.cancel_flag = &cancel_flag;

            V224SignalArgs sa = { .bg_flag = &bg_flag, .cancel_flag = &cancel_flag, .delay_ms = 80, .set_bg = true };
            pthread_t sth;
            CHECK(pthread_create(&sth, NULL, v224_signal_thread, &sa) == 0);

            SubagentCallReq req;
            memset(&req, 0, sizeof(req));
            req.tc_id = "sub_bg_1";
            req.args_json = "{\"prompt\":\"SLOW_SUB\"}";
            buf_init(&req.out);

            bs_agent_run_subagent_batch(&sess, &req, 1);
            pthread_join(sth, NULL);

            CHECK(req.rc == 0);
            CHECK(HAS_STR(req.out, "running_in_background"));
            CHECK(!HAS_STR(req.out, "INTERRUPTED"));

            /* Simulate Turn N+1 flag reset */
            __atomic_store_n(&bg_flag, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cancel_flag, 0, __ATOMIC_RELEASE);
            CHECK(bs_agent_active_sub_count(&sess) == 1);
            CHECK(bs_agent_sub_is_active(&sess, "sub_bg_1"));

            /* tui_subagent_finish_active must preserve active background SubagentView */
            TuiState ts;
            p2_init_tui(&ts, &sess);
            UiEv ev_act = { .kind = "subagent_start", .tool = "sub_bg_1",
                            .text = "{\"id\":\"sub_bg_1\",\"index\":1,\"total\":2,\"task\":\"Slow bg sub\"}", .ok = true };
            UiEv ev_old = { .kind = "subagent_start", .tool = "sub_inactive_2",
                            .text = "{\"id\":\"sub_inactive_2\",\"index\":2,\"total\":2,\"task\":\"Inactive sub\"}", .ok = true };
            CHECK(tui_subagent_handle_event(&ts, &ev_act));
            CHECK(tui_subagent_handle_event(&ts, &ev_old));
            CHECK(ts.n_subagents == 2 && ts.subagents[0].running && ts.subagents[1].running);
            tui_subagent_finish_active(&ts);
            CHECK(ts.subagents[0].running == true);
            CHECK(ts.subagents[1].running == false);

            CHECK(bs_agent_wait_any_sub(&sess) == 1);
            CHECK(bs_agent_drain_completed_subs(&sess, 2) == 1);
            CHECK(v224_history_contains(&sess, "SLOW_DONE"));
            CHECK(!v224_history_contains(&sess, "INTERRUPTED"));
            CHECK(bs_agent_active_sub_count(&sess) == 0);

            tui_subagent_finish_active(&ts);
            CHECK(ts.subagents[0].running == false);

            buf_free(&req.out);
            v223_cleanup_tui(&ts, false);
            agent_shutdown(&sess);
            http_pool_clear();
        }

        /* 4. Explicit hard cancel (cancel_flag=1, bg_flag=0) DOES cancel subagents */
        {
            AgentSession sess;
            CHECK(agent_start(&sess, NULL, workdir, NULL, false, true) == 0);
            CHECK_STR(sess.provider, "mockloc");

            volatile sig_atomic_t bg_flag = 0, cancel_flag = 0;
            sess.tctx.bg_flag = &bg_flag;
            sess.tctx.cancel_flag = &cancel_flag;

            V224SignalArgs sa = { .bg_flag = &bg_flag, .cancel_flag = &cancel_flag, .delay_ms = 80, .set_bg = false };
            pthread_t sth;
            CHECK(pthread_create(&sth, NULL, v224_signal_thread, &sa) == 0);

            SubagentCallReq req;
            memset(&req, 0, sizeof(req));
            req.tc_id = "sub_cancel_1";
            req.args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req.out);

            uint64_t t0 = now_mono_ms();
            bs_agent_run_subagent_batch(&sess, &req, 1);
            bs_agent_subpool_free(&sess);
            uint64_t el = now_mono_ms() - t0;
            pthread_join(sth, NULL);

            CHECK(el < 2000);
            CHECK(bs_agent_active_sub_count(&sess) == 0);
            buf_free(&req.out);

            /* Pre-set hard cancel returns INTERRUPTED immediately */
            SubagentCallReq req_pre;
            memset(&req_pre, 0, sizeof(req_pre));
            req_pre.tc_id = "sub_cancel_pre";
            req_pre.args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req_pre.out);
            bs_agent_run_subagent_batch(&sess, &req_pre, 1);
            CHECK(req_pre.rc == -1 && HAS_STR(req_pre.out, "INTERRUPTED"));
            buf_free(&req_pre.out);

            /* Explicit bs_agent_cancel_all_subs on an active backgrounded subagent cancels cleanly */
            __atomic_store_n(&cancel_flag, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&bg_flag, 0, __ATOMIC_RELEASE);
            V224SignalArgs sa2 = { .bg_flag = &bg_flag, .cancel_flag = &cancel_flag, .delay_ms = 60, .set_bg = true };
            pthread_t sth2;
            CHECK(pthread_create(&sth2, NULL, v224_signal_thread, &sa2) == 0);
            SubagentCallReq req_bg;
            memset(&req_bg, 0, sizeof(req_bg));
            req_bg.tc_id = "sub_cancel_bg";
            req_bg.args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req_bg.out);
            bs_agent_run_subagent_batch(&sess, &req_bg, 1);
            pthread_join(sth2, NULL);
            __atomic_store_n(&bg_flag, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cancel_flag, 0, __ATOMIC_RELEASE);
            CHECK(bs_agent_active_sub_count(&sess) == 1);

            uint64_t t1 = now_mono_ms();
            bs_agent_cancel_all_subs(&sess);
            bs_agent_subpool_free(&sess);
            uint64_t el2 = now_mono_ms() - t1;
            CHECK(el2 < 2000);
            CHECK(bs_agent_active_sub_count(&sess) == 0);

            buf_free(&req_bg.out);
            agent_shutdown(&sess);
            http_pool_clear();
        }

        v224_mock_stop(&msrv);
    }

    if (had_cfg) (void)write_atomic(paths.config_file, saved_cfg.data, saved_cfg.len, 0600);
    else (void)unlink(paths.config_file);
    buf_free(&saved_cfg);

    /* 5. Per-message performance logging & session_usage_report */
    {
        char sample_p[PATH_MAX];
        join_path(sample_p, sizeof(sample_p), workdir, "perf_sample.txt");
        CHECK(write_atomic(sample_p, "hello perf world\n", 17, 0644) == 0);

        const char *resps[2] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_perf_1\",\"type\":\"function\","
            "\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"perf_sample.txt\\\"}\"}}]},"
            "\"finish_reason\":\"tool_calls\"}],"
            "\"usage\":{\"prompt_tokens\":200,\"completion_tokens\":25,\"prompt_tokens_details\":{\"cached_tokens\":120}},"
            "\"timings\":{\"prompt_ms\":180.5,\"predicted_per_second\":95.2}}\n\n"
            "data: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"Perf check complete.\"},\"finish_reason\":\"stop\"}],"
            "\"usage\":{\"prompt_tokens\":300,\"completion_tokens\":40,\"prompt_tokens_details\":{\"cached_tokens\":240}},"
            "\"timings\":{\"prompt_ms\":90.0,\"predicted_per_second\":110.4}}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv psrv;
        CHECK(mock_seq_start(&psrv, resps, 2));
        if (psrv.listen_fd >= 0) {
            AgentSession psess;
            BsConfig pcfg;
            config_init_defaults(&pcfg);
            CHECK(agent_start(&psess, &pcfg, workdir, NULL, false, false) == 0);
            config_free(&pcfg);
            snprintf(psess.provider, sizeof(psess.provider), "mockloc");
            snprintf(psess.model, sizeof(psess.model), "mock-model");
            snprintf(psess.active_base_url, sizeof(psess.active_base_url),
                     "http://127.0.0.1:%u/v1", (unsigned)psrv.port);
            psess.active_pin[0] = '\0';
            psess.active_token[0] = '\0';
            psess.tctx.mode = MODE_AUTO;
            psess.cfg.compact_threshold = 0;
            str_list_free(psess.cfg.fallback_models, psess.cfg.n_fallback_models);
            psess.cfg.fallback_models = NULL;
            psess.cfg.n_fallback_models = 0;

            Buf final_out;
            buf_init(&final_out);
            LlmErrorCode code = LLM_OK;
            int trc = agent_run_turn(&psess, "Read perf_sample.txt and summarize", NULL, 0, &final_out, &code);
            CHECK(trc == 0 && code == LLM_OK);
            CHECK(HAS_STR(final_out, "Perf check complete."));
            CHECK(psess.session_file[0] != '\0' && psess.session_id[0] != '\0');

            V224PerfCheck pc = {0};
            CHECK(session_stream_events(psess.session_file, v224_perf_event_cb, &pc) == 0);
            CHECK(pc.asst_count == 2 && pc.asst_perf_count == 2);
            CHECK(pc.tool_count == 1 && pc.tool_dur_count == 1);

            Buf rep_json, rep_txt;
            buf_init(&rep_json);
            buf_init(&rep_txt);
            CHECK(session_usage_report(psess.session_id, psess.tctx.cwd, -1, true, &rep_json) == 0);
            CHECK(HAS_STR(rep_json, "\"avg_ttft_ms\":"));
            CHECK(HAS_STR(rep_json, "\"max_ttft_ms\":"));
            CHECK(HAS_STR(rep_json, "\"avg_tok_s\":"));
            CHECK(HAS_STR(rep_json, "\"cached\":"));

            Arena pa;
            arena_init(&pa, 4096);
            Json *rj = test_parse_buf(&pa, &rep_json);
            CHECK(rj != NULL && rj->kind == J_OBJ);
            if (rj && rj->kind == J_OBJ) {
                CHECK(json_i64(rj, "input", 0) == 500);
                CHECK(json_i64(rj, "output", 0) == 65);
                CHECK(json_i64(rj, "cached", 0) == 360);
                CHECK(fabs(json_num(rj, "max_ttft_ms", 0.0) - 180.5) < 0.2);
                double avg_tt = json_num(rj, "avg_ttft_ms", 0.0);
                double avg_tps = json_num(rj, "avg_tok_s", 0.0);
                CHECK(avg_tt > 130.0 && avg_tt < 140.0);
                CHECK(avg_tps > 68.0 && avg_tps < 76.0);
                CHECK(fabs(json_num(rj, "cache_hit_pct", 0.0) - 72.0) < 0.2);
            }
            arena_free(&pa);

            CHECK(session_usage_report(psess.session_id, psess.tctx.cwd, -1, false, &rep_txt) == 0);
            CHECK(HAS_STR(rep_txt, "tok/s"));
            CHECK(HAS_STR(rep_txt, "TTFT"));
            CHECK(HAS_STR(rep_txt, "cached=360"));

            buf_free(&rep_json);
            buf_free(&rep_txt);
            buf_free(&final_out);
            mock_seq_join(&psrv);
            agent_shutdown(&psess);
            mock_seq_free(&psrv);
            http_pool_clear();
        }
    }
}

/* ---------- 13. Phase 4 Regressions (DSH #1-#9, P0 Bugfix & Shared Helpers) ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    volatile sig_atomic_t stop;
    pthread_t th;
    pthread_mutex_t mu;
    size_t init_count;
    size_t call_count;
    bool saw_sess1_on_first_call;
    bool saw_sess2_on_retry_call;
} Phase4McpSrv;

static bool p4_header_has_session(const char *hdrs, size_t hdr_len, const char *want) {
    const char *p = bs_memmem_ci(hdrs, hdr_len, "mcp-session-id:", 15);
    if (!p) return false;
    p += 15;
    const char *end = hdrs + hdr_len;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    const char *eol = p;
    while (eol < end && *eol != '\r' && *eol != '\n') eol++;
    while (eol > p && (eol[-1] == ' ' || eol[-1] == '\t')) eol--;
    size_t wlen = strlen(want);
    return (size_t)(eol - p) == wlen && memcmp(p, want, wlen) == 0;
}

static uint64_t p4_extract_rpc_id(const char *body) {
    if (!body) return 1;
    const char *p = strstr(body, "\"id\":");
    if (!p) return 1;
    p += 5;
    while (*p == ' ' || *p == '\t') p++;
    return (uint64_t)strtoull(p, NULL, 10);
}

static void *p4_mcp_srv_thread(void *arg) {
    Phase4McpSrv *srv = (Phase4McpSrv *)arg;
    while (!srv->stop) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 25) <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        Buf req; buf_init(&req);
        size_t hdr_end = 0, cl = 0;
        char chunk[4096];
        for (;;) {
            struct pollfd cpfd = { .fd = cfd, .events = POLLIN };
            if (poll(&cpfd, 1, 1000) <= 0) break;
            ssize_t n = recv(cfd, chunk, sizeof(chunk), 0);
            if (n <= 0) break;
            buf_push(&req, chunk, (size_t)n);
            if (hdr_end == 0 && req.data) {
                char *sep = strstr(req.data, "\r\n\r\n");
                if (sep) {
                    hdr_end = (size_t)(sep - req.data) + 4;
                    char *clp = strcasestr(req.data, "Content-Length:");
                    if (clp && clp < sep) cl = (size_t)strtoul(clp + 15, NULL, 10);
                }
            }
            if (hdr_end > 0 && req.len >= hdr_end + cl) break;
        }
        const char *hdrs = req.data ? req.data : "";
        size_t hdr_len = hdr_end;
        const char *body = (req.data && req.len >= hdr_end) ? (req.data + hdr_end) : "";
        uint64_t rid = p4_extract_rpc_id(body);

        Buf resp, rbody;
        buf_init(&resp); buf_init(&rbody);
        if (strstr(body, "\"method\":\"initialize\"")) {
            pthread_mutex_lock(&srv->mu);
            size_t ic = ++srv->init_count;
            pthread_mutex_unlock(&srv->mu);
            const char *sid = (ic == 1) ? "sess-1" : "sess-2";
            buf_printf(&rbody,
                       "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":"
                       "{\"protocolVersion\":\"2025-06-18\",\"capabilities\":{},"
                       "\"serverInfo\":{\"name\":\"p4mock\"}}}",
                       (unsigned long long)rid);
            buf_printf(&resp,
                       "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                       "Mcp-Session-Id: %s\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                       sid, rbody.len);
            buf_push(&resp, rbody.data, rbody.len);
        } else if (strstr(body, "\"method\":\"notifications/initialized\"")) {
            buf_puts(&resp, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}");
        } else if (strstr(body, "\"method\":\"tools/call\"")) {
            pthread_mutex_lock(&srv->mu);
            size_t cc = ++srv->call_count;
            if (cc == 1) {
                srv->saw_sess1_on_first_call = p4_header_has_session(hdrs, hdr_len, "sess-1");
            } else if (p4_header_has_session(hdrs, hdr_len, "sess-2")) {
                srv->saw_sess2_on_retry_call = true;
            }
            bool ok_retry = (cc >= 2 && p4_header_has_session(hdrs, hdr_len, "sess-2"));
            pthread_mutex_unlock(&srv->mu);
            if (cc == 1) {
                buf_puts(&resp,
                         "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                         "Content-Length: 15\r\nConnection: close\r\n\r\nsession expired");
            } else if (ok_retry) {
                buf_printf(&rbody,
                           "{\"jsonrpc\":\"2.0\",\"id\":%llu,\"result\":"
                           "{\"content\":[{\"type\":\"text\",\"text\":\"mcp_reconnect_ok\"}]}}",
                           (unsigned long long)rid);
                buf_printf(&resp,
                           "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
                           "Content-Length: %zu\r\nConnection: close\r\n\r\n",
                           rbody.len);
                buf_push(&resp, rbody.data, rbody.len);
            } else {
                buf_puts(&resp,
                         "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\n"
                         "Content-Length: 14\r\nConnection: close\r\n\r\nwrong session!");
            }
        } else {
            buf_puts(&resp, "HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
        }
        buf_free(&rbody);
        buf_free(&req);
        if (resp.data && resp.len) {
            for (size_t off = 0; off < resp.len; ) {
                ssize_t w = send(cfd, resp.data + off, resp.len - off, 0);
                if (w <= 0) break;
                off += (size_t)w;
            }
        }
        buf_free(&resp);
        close(cfd);
    }
    return NULL;
}

static bool p4_mcp_srv_start(Phase4McpSrv *srv) {
    memset(srv, 0, sizeof(*srv));
    pthread_mutex_init(&srv->mu, NULL);
    srv->listen_fd = bind_loopback_ephemeral(&srv->port);
    if (srv->listen_fd < 0) {
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    if (pthread_create(&srv->th, NULL, p4_mcp_srv_thread, srv) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    return true;
}

static void p4_mcp_srv_stop(Phase4McpSrv *srv) {
    srv->stop = 1;
    pthread_join(srv->th, NULL);
    if (srv->listen_fd >= 0) { close(srv->listen_fd); srv->listen_fd = -1; }
    pthread_mutex_destroy(&srv->mu);
}

typedef struct {
    pthread_mutex_t mu;
    Buf sub_end_text;
    size_t sub_end_count;
} Phase4SubEvCap;

static void p4_sub_ev_cb(const AgentUiEvent *ev, void *vctx) {
    Phase4SubEvCap *cap = (Phase4SubEvCap *)vctx;
    if (!cap || !ev || !ev->kind) return;
    if (!strcmp(ev->kind, "subagent_end")) {
        pthread_mutex_lock(&cap->mu);
        if (cap->sub_end_text.len) buf_push_c(&cap->sub_end_text, '\n');
        if (ev->text) buf_puts(&cap->sub_end_text, ev->text);
        cap->sub_end_count++;
        pthread_mutex_unlock(&cap->mu);
    }
}

static void test_phase4_regressions(void) {
    char p4_ws[PATH_MAX];
    join_path(p4_ws, sizeof(p4_ws), g_root, "phase4_ws");
    ensure_dir_p(p4_ws, 0755);

    /* 1. DSH #1: INVALID_TOOL_ARGUMENTS validation, blank->"{}" normalization, length exemption */
    {
        const char *resps[4] = {
            /* 0: malformed JSON object */
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_bad\",\"type\":\"function\","
            "\"function\":{\"name\":\"read\",\"arguments\":\"{bad\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n",
            /* 1: non-object JSON array */
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_arr\",\"type\":\"function\","
            "\"function\":{\"name\":\"read\",\"arguments\":\"[1,2]\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n",
            /* 2: empty/blank arguments normalize to "{}" and succeed */
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_blank\",\"type\":\"function\","
            "\"function\":{\"name\":\"list_dir\",\"arguments\":\"   \"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n",
            /* 3: truncated finish_reason="length" is NOT rejected as LLM_INVALID_TOOL_ARGS */
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_trunc\",\"type\":\"function\","
            "\"function\":{\"name\":\"read\",\"arguments\":\"{bad\"}}]},\"finish_reason\":\"length\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srv1;
        CHECK(mock_seq_start(&srv1, resps, 4));
        if (srv1.listen_fd >= 0) {
            BsConfig cfg1;
            config_init_defaults(&cfg1);
            char base1[128];
            snprintf(base1, sizeof(base1), "http://127.0.0.1:%u/v1", (unsigned)srv1.port);
            char *hist1[1] = { (char *)"{\"role\":\"user\",\"content\":\"hi\"}" };

            ChatResponse r0;
            CHECK(llm_stream_chat(&cfg1, "mockloc", "gpt-4.1", base1, "k", "openai", NULL,
                                  "sys", hist1, 1, NULL, NULL, NULL, NULL, NULL, NULL, &r0) == -1);
            CHECK(r0.err_code == LLM_INVALID_TOOL_ARGS);
            chat_response_free(&r0);

            ChatResponse r1;
            CHECK(llm_stream_chat(&cfg1, "mockloc", "gpt-4.1", base1, "k", "openai", NULL,
                                  "sys", hist1, 1, NULL, NULL, NULL, NULL, NULL, NULL, &r1) == -1);
            CHECK(r1.err_code == LLM_INVALID_TOOL_ARGS);
            chat_response_free(&r1);

            ChatResponse r2;
            CHECK(llm_stream_chat(&cfg1, "mockloc", "gpt-4.1", base1, "k", "openai", NULL,
                                  "sys", hist1, 1, NULL, NULL, NULL, NULL, NULL, NULL, &r2) == 0);
            CHECK(r2.err_code == LLM_OK && r2.n_tool_calls == 1);
            if (r2.n_tool_calls == 1) CHECK_STR(r2.tool_calls[0].arguments, "{}");
            chat_response_free(&r2);

            ChatResponse r3;
            CHECK(llm_stream_chat(&cfg1, "mockloc", "gpt-4.1", base1, "k", "openai", NULL,
                                  "sys", hist1, 1, NULL, NULL, NULL, NULL, NULL, NULL, &r3) == 0);
            CHECK(r3.err_code == LLM_OK && strcmp(r3.finish_reason, "length") == 0);
            chat_response_free(&r3);

            config_free(&cfg1);
            mock_seq_join(&srv1);
            mock_seq_free(&srv1);
            http_pool_clear();
        }
    }

    /* 2. DSH #2: Retry-After / Retry-After-Ms, response-first HTTP 500 classification, MALFORMED_RESPONSE */
    {
        const char *resps[4] = {
            "HTTP/1.1 429 Too Many Requests\r\nRetry-After: 3\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}",
            "HTTP/1.1 429 Too Many Requests\r\nRetry-After-Ms: 450\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}",
            "HTTP/1.1 500 Internal Server Error\r\nContent-Type: application/json\r\nContent-Length: 37\r\n"
            "Connection: close\r\n\r\n{\"error\":\"upstream 401 unauthorized\"}",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"partial\"},\"finish_reason\":\"MALFORMED_RESPONSE\"}]}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srv2;
        CHECK(mock_seq_start(&srv2, resps, 4));
        if (srv2.listen_fd >= 0) {
            char url2[128], base2[128];
            snprintf(url2, sizeof(url2), "http://127.0.0.1:%u/v1/chat/completions", (unsigned)srv2.port);
            snprintf(base2, sizeof(base2), "http://127.0.0.1:%u/v1", (unsigned)srv2.port);

            HttpResponse hr0 = {0};
            CHECK(http_request("POST", url2, NULL, 0, "{}", 2, NULL, 5000, &hr0) == 0);
            CHECK(hr0.status == 429 && hr0.retry_after_ms == 3000);
            http_response_free(&hr0);

            HttpResponse hr1 = {0};
            CHECK(http_request("POST", url2, NULL, 0, "{}", 2, NULL, 5000, &hr1) == 0);
            CHECK(hr1.status == 429 && hr1.retry_after_ms == 450);
            http_response_free(&hr1);

            BsConfig cfg2;
            config_init_defaults(&cfg2);
            char *hist2[1] = { (char *)"{\"role\":\"user\",\"content\":\"hi\"}" };

            ChatResponse r500;
            CHECK(llm_stream_chat(&cfg2, "mockloc", "gpt-4.1", base2, "k", "openai", NULL,
                                  "sys", hist2, 1, NULL, NULL, NULL, NULL, NULL, NULL, &r500) == -1);
            CHECK(r500.err_code == LLM_PROVIDER_ERROR && r500.err_code != LLM_AUTH_FAILED);
            CHECK(r500.http_status == 500);
            chat_response_free(&r500);

            ChatResponse rmal;
            CHECK(llm_stream_chat(&cfg2, "mockloc", "gpt-4.1", base2, "k", "openai", NULL,
                                  "sys", hist2, 1, NULL, NULL, NULL, NULL, NULL, NULL, &rmal) == -1);
            CHECK(rmal.err_code == LLM_PROVIDER_ERROR);
            chat_response_free(&rmal);

            config_free(&cfg2);
            mock_seq_join(&srv2);
            mock_seq_free(&srv2);
            http_pool_clear();
        }
    }

    /* 3. DSH #3: Repeat-tool loop breaker allows 6 identical timer calls without tripping LLM_REPEATED_TOOL_CALL */
    {
        static const char k_timer_sse[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_tmr\",\"type\":\"function\","
            "\"function\":{\"name\":\"timer\",\"arguments\":\"{\\\"seconds\\\":0.01}\"}}]},"
            "\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_timer_done[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"six timers ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        const char *resps[7] = {
            k_timer_sse, k_timer_sse, k_timer_sse, k_timer_sse, k_timer_sse, k_timer_sse, k_timer_done
        };
        MockSeqSrv srv3;
        CHECK(mock_seq_start(&srv3, resps, 7));
        if (srv3.listen_fd >= 0) {
            AgentSession s3;
            v223_setup_mock_session(&s3, p4_ws, srv3.port);
            s3.cfg.max_repeat_tool_calls = 5;
            Buf out3; buf_init(&out3);
            LlmErrorCode code3 = LLM_OK;
            int rc3 = agent_run_turn(&s3, "Wait 6 times", NULL, 0, &out3, &code3);
            CHECK(rc3 == 0 && code3 == LLM_OK && code3 != LLM_REPEATED_TOOL_CALL);
            CHECK(HAS_STR(out3, "six timers ok"));
            CHECK(srv3.post_count == 7);
            CHECK(!v224_history_contains(&s3, "Repeated identical tool call suppressed"));
            buf_free(&out3);
            mock_seq_join(&srv3);
            agent_shutdown(&s3);
            mock_seq_free(&srv3);
            http_pool_clear();
        }
    }

    /* 4. DSH #4: MCP Streamable HTTP Mcp-Session-Id + transparent 404 reconnect & retry */
    {
        Phase4McpSrv msrv4;
        CHECK(p4_mcp_srv_start(&msrv4));
        if (msrv4.listen_fd >= 0) {
            char murl[128];
            snprintf(murl, sizeof(murl), "http://127.0.0.1:%u/mcp", (unsigned)msrv4.port);
            McpServerConfig mcfg = {0};
            mcfg.name = (char *)"p4mcp";
            mcfg.url = murl;
            mcfg.enabled = true;

            McpClient *mc = mcp_connect(&mcfg, 5000);
            CHECK(mc != NULL);
            if (mc) {
                Buf mout; buf_init(&mout);
                int crc = mcp_call_tool(mc, "ping", "{\"x\":1}", &mout);
                CHECK(crc == 0);
                CHECK(HAS_STR(mout, "mcp_reconnect_ok"));
                buf_free(&mout);
                mcp_disconnect(mc);
            }
            p4_mcp_srv_stop(&msrv4);
            CHECK(msrv4.init_count == 2);
            CHECK(msrv4.call_count == 2);
            CHECK(msrv4.saw_sess1_on_first_call);
            CHECK(msrv4.saw_sess2_on_retry_call);
            http_pool_clear();
        }
    }

    /* 5. DSH #5: Subagent user-stopped diagnostic ("stopped by user" + "Do not automatically restart") */
    {
        BsPaths paths5;
        bs_paths_get(&paths5);
        Buf saved_cfg5; buf_init(&saved_cfg5);
        bool had_cfg5 = (read_file_buf(paths5.config_file, 1 << 20, &saved_cfg5) == 0);

        V224MockSrv msrv5;
        CHECK(v224_mock_start(&msrv5, 500, 5000));
        if (msrv5.listen_fd >= 0) {
            Buf mcfg5; buf_init(&mcfg5);
            buf_printf(&mcfg5,
                       "{\"provider\":\"mockloc\",\"model\":\"mock-model\",\"fallbackModels\":[],"
                       "\"compactThreshold\":0,\"maxAgents\":2,\"maxSubagents\":1,\"team\":true,\"updateCheck\":false,"
                       "\"providers\":{\"mockloc\":{\"baseURL\":\"http://127.0.0.1:%u/v1\","
                       "\"noKey\":true,\"api\":\"openai\",\"models\":[\"mock-model\"]}}}\n",
                       (unsigned)msrv5.port);
            CHECK(write_atomic(paths5.config_file, mcfg5.data, mcfg5.len, 0600) == 0);
            buf_free(&mcfg5);

            AgentSession s5;
            CHECK(agent_start(&s5, NULL, p4_ws, NULL, false, true) == 0);

            Phase4SubEvCap evcap;
            memset(&evcap, 0, sizeof(evcap));
            pthread_mutex_init(&evcap.mu, NULL);
            buf_init(&evcap.sub_end_text);
            s5.ev_cb = p4_sub_ev_cb;
            s5.ev_ctx = &evcap;

            /* 5a. Backgrounded subagent cancelled via bs_agent_cancel_all_subs emits user-stopped diagnostic */
            volatile sig_atomic_t bg5 = 0, cancel5 = 0;
            s5.tctx.bg_flag = &bg5;
            s5.tctx.cancel_flag = &cancel5;
            V224SignalArgs sa5a = { .bg_flag = &bg5, .cancel_flag = &cancel5, .delay_ms = 50, .set_bg = true };
            pthread_t sth5a;
            CHECK(pthread_create(&sth5a, NULL, v224_signal_thread, &sa5a) == 0);
            SubagentCallReq req5a;
            memset(&req5a, 0, sizeof(req5a));
            req5a.tc_id = "sub_bg_stop";
            req5a.args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req5a.out);
            bs_agent_run_subagent_batch(&s5, &req5a, 1);
            pthread_join(sth5a, NULL);
            __atomic_store_n(&bg5, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cancel5, 0, __ATOMIC_RELEASE);
            CHECK(bs_agent_active_sub_count(&s5) == 1);

            bs_agent_cancel_all_subs(&s5);
            for (int w = 0; w < 60 && bs_agent_active_sub_count(&s5) > 0; w++) bs_sleep_ms(25);
            CHECK(bs_agent_active_sub_count(&s5) == 0);
            pthread_mutex_lock(&evcap.mu);
            CHECK(evcap.sub_end_count >= 1);
            CHECK(HAS_STR(evcap.sub_end_text, "The user stopped this subagent"));
            CHECK(HAS_STR(evcap.sub_end_text, "Do not automatically restart"));
            pthread_mutex_unlock(&evcap.mu);
            buf_free(&req5a.out);
            bs_agent_subpool_free(&s5);

            /* 5b. Batch cancel delivers "[Subagent #... stopped by user: ... Do not automatically restart ...]" */
            __atomic_store_n(&bg5, 0, __ATOMIC_RELEASE);
            __atomic_store_n(&cancel5, 0, __ATOMIC_RELEASE);
            V224SignalArgs sa5b = { .bg_flag = &bg5, .cancel_flag = &cancel5, .delay_ms = 60, .set_bg = false };
            pthread_t sth5b;
            CHECK(pthread_create(&sth5b, NULL, v224_signal_thread, &sa5b) == 0);
            SubagentCallReq req5b[2];
            memset(req5b, 0, sizeof(req5b));
            req5b[0].tc_id = "sub_stop_1";
            req5b[0].args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req5b[0].out);
            req5b[1].tc_id = "sub_stop_2";
            req5b[1].args_json = "{\"prompt\":\"CANCEL_SUB\"}";
            buf_init(&req5b[1].out);
            bs_agent_run_subagent_batch(&s5, req5b, 2);
            pthread_join(sth5b, NULL);
            CHECK(req5b[1].rc == -1);
            CHECK(HAS_STR(req5b[1].out, "stopped by user"));
            CHECK(HAS_STR(req5b[1].out, "Do not automatically restart"));
            buf_free(&req5b[0].out);
            buf_free(&req5b[1].out);

            agent_shutdown(&s5);
            pthread_mutex_destroy(&evcap.mu);
            buf_free(&evcap.sub_end_text);
            http_pool_clear();
            v224_mock_stop(&msrv5);
        }

        if (had_cfg5) (void)write_atomic(paths5.config_file, saved_cfg5.data, saved_cfg5.len, 0600);
        else (void)unlink(paths5.config_file);
        buf_free(&saved_cfg5);
    }

    /* 6. DSH #6: PTC async exception capture + worker survival + ptc_runner_cwd */
    {
        char ptc_dir[PATH_MAX];
        join_path(ptc_dir, sizeof(ptc_dir), p4_ws, "ptc_cwd_dir");
        ensure_dir_p(ptc_dir, 0755);

        void *pr = ptc_start(ptc_dir, NULL, NULL);
        CHECK(pr != NULL);
        if (pr) {
            const char *rcwd = ptc_runner_cwd(pr);
            CHECK(rcwd != NULL && strcmp(rcwd, ptc_dir) == 0);

            Buf pout1, pout2;
            buf_init(&pout1); buf_init(&pout2);
            const char *py_bg =
                "async def boom():\n"
                "    raise RuntimeError('bg_boom')\n"
                "asyncio.create_task(boom())\n"
                "await asyncio.sleep(0.05)\n"
                "'first_ok'\n";
            CHECK(ptc_run_c(pr, py_bg, 5000, NULL, &pout1) == 0);
            CHECK(HAS_STR(pout1, "[background async error]"));
            CHECK(HAS_STR(pout1, "bg_boom"));
            CHECK(HAS_STR(pout1, "first_ok"));

            CHECK(ptc_run_c(pr, "'second_ok_' + str(21 * 2)", 5000, NULL, &pout2) == 0);
            CHECK(HAS_STR(pout2, "second_ok_42"));
            CHECK(!HAS_STR(pout2, "bg_boom"));

            buf_free(&pout1); buf_free(&pout2);
            ptc_stop(pr);
        }
    }

    /* 7. DSH #8: Interrupted-turn detection on --resume */
    {
        char res_dir[PATH_MAX], sf_open[PATH_MAX], sf_closed[PATH_MAX];
        join_path(res_dir, sizeof(res_dir), p4_ws, "resume_ws");
        ensure_dir_p(res_dir, 0755);

        const char *id_open = "44444444-4444-4444-8444-444444444441";
        const char *id_closed = "44444444-4444-4444-8444-444444444442";
        CHECK(session_create_file(id_open, res_dir, "openrouter", "m1", "auto", NULL, NULL, 0, sf_open, sizeof(sf_open)) == 0);
        CHECK(session_append_event(sf_open, 4, "turn/start", "{\"turn\":1}") == 0);
        CHECK(session_append_event(sf_open, 5, "user/message", "{\"turn\":1,\"source\":{\"kind\":\"user\"},\"content\":\"open turn\"}") == 0);

        CHECK(session_create_file(id_closed, res_dir, "openrouter", "m1", "auto", NULL, NULL, 0, sf_closed, sizeof(sf_closed)) == 0);
        CHECK(session_append_event(sf_closed, 4, "turn/start", "{\"turn\":1}") == 0);
        CHECK(session_append_event(sf_closed, 5, "user/message", "{\"turn\":1,\"source\":{\"kind\":\"user\"},\"content\":\"closed turn\"}") == 0);
        CHECK(session_append_event(sf_closed, 6, "turn/end", "{\"turn\":1,\"reason\":{\"kind\":\"completed\"}}") == 0);

        BsConfig cfg8;
        config_init_defaults(&cfg8);

        AgentSession s_open;
        CHECK(agent_start(&s_open, &cfg8, res_dir, id_open, false, false) == 0);
        CHECK(s_open.resumed_interrupted == true);
        agent_shutdown(&s_open);

        AgentSession s_closed;
        CHECK(agent_start(&s_closed, &cfg8, res_dir, id_closed, false, false) == 0);
        CHECK(s_closed.resumed_interrupted == false);
        agent_shutdown(&s_closed);

        config_free(&cfg8);
    }

    /* 8. DSH #9: Reasoning-effort "off" guard & Anthropic thinking budget_tokens */
    {
        static const char k_oa_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_anth_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":10}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"anth_ok\"}}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":2}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        const char *oa_resps[1] = { k_oa_ok };
        const char *an_resps[1] = { k_anth_ok };
        char *hist9[1] = { (char *)"{\"role\":\"user\",\"content\":\"hello\"}" };
        BsConfig cfg9;
        config_init_defaults(&cfg9);

        /* 8a. deepseek-reasoner with effort="off" must omit reasoning_effort */
        MockSeqSrv srv9a;
        CHECK(mock_seq_start(&srv9a, oa_resps, 1));
        if (srv9a.listen_fd >= 0) {
            char base9a[128];
            snprintf(base9a, sizeof(base9a), "http://127.0.0.1:%u/v1", (unsigned)srv9a.port);
            ChatResponse r9a;
            CHECK(llm_stream_chat(&cfg9, "mockloc", "deepseek-reasoner", base9a, "k", "openai", NULL,
                                  "sys", hist9, 1, NULL, "off", NULL, NULL, NULL, NULL, &r9a) == 0);
            chat_response_free(&r9a);
            mock_seq_join(&srv9a);
            CHECK(!HAS_STR(srv9a.captured_reqs, "\"reasoning_effort\""));
            mock_seq_free(&srv9a);
            http_pool_clear();
        }

        /* 8b. regular model gpt-4.1 with effort="off" sends "reasoning_effort":"none" */
        MockSeqSrv srv9b;
        CHECK(mock_seq_start(&srv9b, oa_resps, 1));
        if (srv9b.listen_fd >= 0) {
            char base9b[128];
            snprintf(base9b, sizeof(base9b), "http://127.0.0.1:%u/v1", (unsigned)srv9b.port);
            ChatResponse r9b;
            CHECK(llm_stream_chat(&cfg9, "mockloc", "gpt-4.1", base9b, "k", "openai", NULL,
                                  "sys", hist9, 1, NULL, "off", NULL, NULL, NULL, NULL, &r9b) == 0);
            chat_response_free(&r9b);
            mock_seq_join(&srv9b);
            CHECK(HAS_STR(srv9b.captured_reqs, "\"reasoning_effort\":\"none\""));
            mock_seq_free(&srv9b);
            http_pool_clear();
        }

        /* 8c. Anthropic provider with effort="low" sends "thinking" with "budget_tokens" */
        MockSeqSrv srv9c;
        CHECK(mock_seq_start(&srv9c, an_resps, 1));
        if (srv9c.listen_fd >= 0) {
            char base9c[128];
            snprintf(base9c, sizeof(base9c), "http://127.0.0.1:%u/v1", (unsigned)srv9c.port);
            ChatResponse r9c;
            CHECK(llm_stream_chat(&cfg9, "anthropic", "claude-sonnet-4-5", base9c, "k", "anthropic-messages", NULL,
                                  "sys", hist9, 1, NULL, "low", NULL, NULL, NULL, NULL, &r9c) == 0);
            CHECK(HAS_STR(r9c.text, "anth_ok"));
            chat_response_free(&r9c);
            mock_seq_join(&srv9c);
            CHECK(HAS_STR(srv9c.captured_reqs, "\"thinking\":"));
            CHECK(HAS_STR(srv9c.captured_reqs, "\"budget_tokens\":2048"));
            mock_seq_free(&srv9c);
            http_pool_clear();
        }

        config_free(&cfg9);
    }

    /* 9. P0 bugfix & shared helpers */
    {
        /* 9a. tui_reset_fresh_session resets history_bytes == 0 and sanitized_up_to == 0 */
        AgentSession s9;
        BsConfig cfg_p0;
        config_init_defaults(&cfg_p0);
        CHECK(agent_start(&s9, &cfg_p0, p4_ws, NULL, false, true) == 0);
        config_free(&cfg_p0);

        bs_agent_history_push(&s9, "{\"role\":\"user\",\"content\":\"first message\"}");
        bs_agent_history_push(&s9, "{\"role\":\"assistant\",\"content\":\"reply\"}");
        bs_agent_sanitize_history(&s9, false);
        CHECK(s9.n_history == 2 && s9.history_bytes > 0 && s9.sanitized_up_to > 0);

        TuiState ts9;
        p2_init_tui(&ts9, &s9);
        ts9.cols = 80;
        ts9.rows = 24;
        s9.resumed_interrupted = true; s9.steps_since_todo = 17;
        tui_reset_fresh_session(&ts9, "fresh reset");
        CHECK(s9.n_history == 0 && s9.history_bytes == 0 && s9.sanitized_up_to == 0 && !s9.resumed_interrupted && s9.steps_since_todo == 0);
        v223_cleanup_tui(&ts9, false);
        agent_shutdown(&s9);

        /* 9b. bs_memmem_ci, bs_sniff_media_mime, bs_path_join2 */
        const char *hay = "Alpha Beta GAMMA";
        CHECK(bs_memmem_ci(hay, strlen(hay), "beta", 4) == hay + 6);
        CHECK(bs_memmem_ci(hay, strlen(hay), "gamma", 5) == hay + 11);
        CHECK(bs_memmem_ci(hay, strlen(hay), "b", 1) == hay + 6);
        CHECK(bs_memmem_ci(hay, strlen(hay), "", 0) == hay);
        CHECK(bs_memmem_ci(hay, strlen(hay), "delta", 5) == NULL);

        static const uint8_t k_png[8] = { 0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n' };
        static const uint8_t k_jpg[4] = { 0xff, 0xd8, 0xff, 0xe0 };
        static const uint8_t k_pdf[8] = { '%', 'P', 'D', 'F', '-', '1', '.', '7' };
        static const uint8_t k_txt[5] = { 'h', 'e', 'l', 'l', 'o' };
        CHECK_STR(bs_sniff_media_mime(k_png, sizeof(k_png)), "image/png");
        CHECK_STR(bs_sniff_media_mime(k_jpg, sizeof(k_jpg)), "image/jpeg");
        CHECK_STR(bs_sniff_media_mime(k_pdf, sizeof(k_pdf)), "application/pdf");
        CHECK(bs_sniff_media_mime(k_txt, sizeof(k_txt)) == NULL);
        CHECK(bs_sniff_media_mime((const uint8_t *)"BM25 ranking", 12) == NULL);

        char jp[64], jsmall[4];
        CHECK(bs_path_join2(jp, sizeof(jp), "/foo/bar", "baz") && strcmp(jp, "/foo/bar/baz") == 0);
        CHECK(bs_path_join2(jp, sizeof(jp), "/foo/bar/", "baz") && strcmp(jp, "/foo/bar/baz") == 0);
        CHECK(bs_path_join2(jp, sizeof(jp), "/", "etc") && strcmp(jp, "/etc") == 0);
        CHECK(!bs_path_join2(jsmall, sizeof(jsmall), "/foo/bar", "baz"));

        /* 9c. bs_agent_history_push_take transfers ownership without leak and updates history_bytes */
        AgentSession hs;
        memset(&hs, 0, sizeof(hs));
        Buf b1, b2;
        buf_init(&b1); buf_init(&b2);
        buf_puts(&b1, "{\"role\":\"user\",\"content\":\"take_one\"}");
        buf_puts(&b2, "{\"role\":\"assistant\",\"content\":\"take_two\"}");
        size_t l1 = b1.len, l2 = b2.len;
        bs_agent_history_push_take(&hs, &b1);
        CHECK(b1.data == NULL && b1.len == 0 && b1.cap == 0);
        CHECK(hs.n_history == 1 && hs.history_bytes == l1);
        CHECK_STR(hs.history[0], "{\"role\":\"user\",\"content\":\"take_one\"}");
        bs_agent_history_push_take(&hs, &b2);
        CHECK(b2.data == NULL && b2.len == 0 && b2.cap == 0);
        CHECK(hs.n_history == 2 && hs.history_bytes == l1 + l2);
        bs_agent_history_clear(&hs);
        CHECK(hs.n_history == 0 && hs.history_bytes == 0 && hs.sanitized_up_to == 0);
    }
}

/* ---------- 16. v2.3.1 Regressions ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    volatile sig_atomic_t stop;
    int chat1_delay_ms;
    int chat2_delay_ms;
    pthread_t accept_th;
    pthread_mutex_t mu;
    pthread_t clients[16];
    size_t n_clients;
} V231MockSrv;

typedef struct {
    V231MockSrv *srv;
    int cfd;
} V231ClientArg;

static bool v231_wait_ms(V231MockSrv *srv, int ms) {
    for (int w = 0; w < ms && !srv->stop; w += 10) usleep(10000);
    return !srv->stop;
}

static void *v231_client_thread(void *arg) {
    V231ClientArg *ca = (V231ClientArg *)arg;
    V231MockSrv *srv = ca->srv;
    int cfd = ca->cfd;
    free(ca);

    Buf req;
    buf_init(&req);
    size_t hdr_end = 0, cl = 0;
    char chunk[4096];
    for (;;) {
        struct pollfd pfd = { .fd = cfd, .events = POLLIN };
        if (poll(&pfd, 1, 1000) <= 0) break;
        ssize_t n = recv(cfd, chunk, sizeof(chunk), 0);
        if (n <= 0) break;
        buf_push(&req, chunk, (size_t)n);
        if (hdr_end == 0 && req.data) {
            char *sep = strstr(req.data, "\r\n\r\n");
            if (sep) {
                hdr_end = (size_t)(sep - req.data) + 4;
                char *clp = strcasestr(req.data, "Content-Length:");
                if (clp && clp < sep) cl = (size_t)strtoul(clp + 15, NULL, 10);
            }
        }
        if (hdr_end > 0 && req.len >= hdr_end + cl) break;
    }

    bool is_get = (req.data && req.len >= 4 && !strncmp(req.data, "GET ", 4));
    const char *resp = NULL;
    bool ok_send = true;
    if (is_get) {
        resp = "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: 27\r\nConnection: close\r\n\r\n{\"object\":\"list\",\"data\":[]}";
    } else if (req.data && strstr(req.data, "first chat task")) {
        ok_send = v231_wait_ms(srv, srv->chat1_delay_ms);
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"CHAT1_BG_REPLY\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
    } else if (req.data && strstr(req.data, "second chat task")) {
        ok_send = v231_wait_ms(srv, srv->chat2_delay_ms);
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"CHAT2_ACTIVE_REPLY\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
    } else {
        resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"V231_OK\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
    }

    if (ok_send && resp) {
        for (size_t off = 0, rlen = strlen(resp); off < rlen; ) {
            ssize_t w = send(cfd, resp + off, rlen - off, 0);
            if (w <= 0) break;
            off += (size_t)w;
        }
    }
    close(cfd);
    buf_free(&req);
    return NULL;
}

static void *v231_accept_thread(void *arg) {
    V231MockSrv *srv = (V231MockSrv *)arg;
    while (!srv->stop) {
        struct pollfd pfd = { .fd = srv->listen_fd, .events = POLLIN };
        if (poll(&pfd, 1, 20) <= 0) continue;
        int cfd = accept(srv->listen_fd, NULL, NULL);
        if (cfd < 0) continue;
        V231ClientArg *ca = (V231ClientArg *)malloc(sizeof(*ca));
        if (!ca) { close(cfd); continue; }
        ca->srv = srv;
        ca->cfd = cfd;
        pthread_mutex_lock(&srv->mu);
        if (srv->n_clients < sizeof(srv->clients) / sizeof(srv->clients[0])) {
            if (pthread_create(&srv->clients[srv->n_clients], NULL, v231_client_thread, ca) == 0) {
                srv->n_clients++;
            } else {
                free(ca);
                close(cfd);
            }
        } else {
            free(ca);
            close(cfd);
        }
        pthread_mutex_unlock(&srv->mu);
    }
    return NULL;
}

static bool v231_mock_start(V231MockSrv *srv, int chat1_delay_ms, int chat2_delay_ms) {
    memset(srv, 0, sizeof(*srv));
    srv->chat1_delay_ms = chat1_delay_ms;
    srv->chat2_delay_ms = chat2_delay_ms;
    pthread_mutex_init(&srv->mu, NULL);
    srv->listen_fd = bind_loopback_ephemeral(&srv->port);
    if (srv->listen_fd < 0) {
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    if (pthread_create(&srv->accept_th, NULL, v231_accept_thread, srv) != 0) {
        close(srv->listen_fd);
        srv->listen_fd = -1;
        pthread_mutex_destroy(&srv->mu);
        return false;
    }
    return true;
}

static void v231_mock_stop(V231MockSrv *srv) {
    srv->stop = 1;
    pthread_join(srv->accept_th, NULL);
    if (srv->listen_fd >= 0) { close(srv->listen_fd); srv->listen_fd = -1; }
    for (size_t i = 0; i < srv->n_clients; i++) pthread_join(srv->clients[i], NULL);
    srv->n_clients = 0;
    pthread_mutex_destroy(&srv->mu);
}

static bool v231_modal_has_item(const Modal *m, const char *label, const char *opt_val) {
    for (size_t i = 0; i < m->n_items; i++) {
        if (m->items[i].label && strcmp(m->items[i].label, label) == 0) {
            if (!opt_val || (m->items[i].value && strcmp(m->items[i].value, opt_val) == 0))
                return true;
        }
    }
    return false;
}

static bool v231_drop_has_left(const TuiState *t, const char *left) {
    for (size_t i = 0; i < t->n_drop; i++) {
        if (t->drop[i].left && strcmp(t->drop[i].left, left) == 0) return true;
    }
    return false;
}

static bool v231_entries_has_asst(const Entry *ents, size_t n, const char *needle) {
    for (size_t i = 0; i < n; i++) {
        if (ents[i].kind == ENT_ASST && ents[i].text.data && strstr(ents[i].text.data, needle))
            return true;
    }
    return false;
}

static void test_v231_regressions(void) {
    unsetenv("BS_MAX_AGENTS");
    unsetenv("BS_MAX_TOTAL_AGENTS");
    unsetenv("BS_REMOTE_HOST");

    char vroot[PATH_MAX];
    join_path(vroot, sizeof(vroot), g_root, "v231");
    ensure_dir_p(vroot, 0755);

    BsPaths paths;
    bs_paths_get(&paths);
    Buf saved_cfg;
    buf_init(&saved_cfg);
    bool had_cfg = (read_file_buf(paths.config_file, 1 << 20, &saved_cfg) == 0);

    /* 1. AGENTS.md auto-loading (bs_agent_append_agents_md) */
    {
        char empty_dir[PATH_MAX], blank_dir[PATH_MAX], proj_dir[PATH_MAX];
        char blank_md[PATH_MAX], proj_md[PATH_MAX], gagents_dir[PATH_MAX], gagents_md[PATH_MAX];
        join_path(empty_dir, sizeof(empty_dir), vroot, "agents_empty");
        join_path(blank_dir, sizeof(blank_dir), vroot, "agents_blank");
        join_path(proj_dir, sizeof(proj_dir), vroot, "agents_proj");
        join_path(blank_md, sizeof(blank_md), blank_dir, "AGENTS.md");
        join_path(proj_md, sizeof(proj_md), proj_dir, "AGENTS.md");
        join_path(gagents_dir, sizeof(gagents_dir), g_home, ".agents");
        join_path(gagents_md, sizeof(gagents_md), gagents_dir, "AGENTS.md");
        ensure_dir_p(empty_dir, 0755);
        ensure_dir_p(blank_dir, 0755);
        ensure_dir_p(proj_dir, 0755);
        ensure_dir_p(gagents_dir, 0755);
        (void)unlink(gagents_md);

        const char *blank_txt = "  \n\t\n";
        const char *proj_txt = "Always run tests.\nV231_PROJ_SENTINEL_7741\n";
        const char *glob_txt = "Global rule.\nV231_GLOBAL_SENTINEL_9912\n";
        CHECK(write_atomic(blank_md, blank_txt, strlen(blank_txt), 0644) == 0);
        CHECK(write_atomic(proj_md, proj_txt, strlen(proj_txt), 0644) == 0);

        Buf out;
        buf_init(&out);
        bs_agent_append_agents_md(empty_dir, &out);
        CHECK(out.len == 0);

        buf_clear(&out);
        bs_agent_append_agents_md(blank_dir, &out);
        CHECK(out.len == 0);

        buf_clear(&out);
        bs_agent_append_agents_md(proj_dir, &out);
        CHECK(HAS_STR(out, "Project instructions (AGENTS.md)"));
        CHECK(HAS_STR(out, "V231_PROJ_SENTINEL_7741"));
        CHECK(!HAS_STR(out, "Global instructions"));

        CHECK(write_atomic(gagents_md, glob_txt, strlen(glob_txt), 0644) == 0);

        buf_clear(&out);
        bs_agent_append_agents_md(proj_dir, &out);
        CHECK(HAS_STR(out, "Global instructions (~/.agents/AGENTS.md)"));
        CHECK(HAS_STR(out, "V231_GLOBAL_SENTINEL_9912"));
        CHECK(HAS_STR(out, "Project instructions (AGENTS.md)"));
        CHECK(HAS_STR(out, "V231_PROJ_SENTINEL_7741"));

        /* Deduplicate when cwd resolves to ~/.agents */
        buf_clear(&out);
        bs_agent_append_agents_md(gagents_dir, &out);
        CHECK(HAS_STR(out, "Global instructions (~/.agents/AGENTS.md)"));
        CHECK(HAS_STR(out, "V231_GLOBAL_SENTINEL_9912"));
        CHECK(!HAS_STR(out, "Project instructions (AGENTS.md)"));

        (void)unlink(gagents_md);
        buf_free(&out);
    }

    /* 2. Global flock() slot pool + config defaults & remote_host validation */
    {
        BsConfig cfg;
        config_init_defaults(&cfg);
        CHECK(cfg.max_agents == 5);
        CHECK(cfg.max_total_agents == 20);
        CHECK(cfg.remote_host == NULL);
        config_free(&cfg);

        CHECK(write_atomic(paths.config_file, "{}\n", 3, 0600) == 0);
        char pblk_dir[PATH_MAX], pblk_bs[PATH_MAX], pblk_cfg[PATH_MAX];
        join_path(pblk_dir, sizeof(pblk_dir), vroot, "remote_proj_blk");
        join_path(pblk_bs, sizeof(pblk_bs), pblk_dir, ".bs");
        join_path(pblk_cfg, sizeof(pblk_cfg), pblk_bs, "config.json");
        ensure_dir_p(pblk_bs, 0755);
        const char *pblk_txt = "{\"remoteHost\":\"evil.example\"}\n";
        CHECK(write_atomic(pblk_cfg, pblk_txt, strlen(pblk_txt), 0600) == 0);

        CHECK(config_load(&cfg, pblk_dir, true) == 0);
        CHECK(cfg.remote_host == NULL);

        Buf err;
        buf_init(&err);
        CHECK(setting_apply(&cfg, "remote_host", "serv1", true, &err) != 0);
        CHECK(cfg.remote_host == NULL);

        buf_clear(&err);
        CHECK(setting_apply(&cfg, "remote_host", "serv1", false, &err) == 0);
        CHECK_STR(cfg.remote_host, "serv1");

        buf_clear(&err);
        CHECK(setting_apply(&cfg, "remote_host", "serv1;rm -rf /", false, &err) != 0);
        CHECK_STR(cfg.remote_host, "serv1");

        buf_clear(&err);
        CHECK(setting_apply(&cfg, "remote_host", "off", false, &err) == 0);
        CHECK(cfg.remote_host == NULL);
        buf_free(&err);
        config_free(&cfg);

        char slot_home[PATH_MAX];
        join_path(slot_home, sizeof(slot_home), vroot, "slots_bshome");
        ensure_dir_p(slot_home, 0700);
        setenv("BS_HOME", slot_home, 1);

        CHECK(bs_agent_slot_acquire(0, NULL) == -2);
        CHECK(bs_agent_slot_active_count(2) == 0);

        int fd1 = bs_agent_slot_acquire(2, NULL);
        int fd2 = bs_agent_slot_acquire(2, NULL);
        CHECK(fd1 >= 0 && fd2 >= 0);
        CHECK(bs_agent_slot_active_count(2) == 2);

        volatile sig_atomic_t cancel = 1;
        CHECK(bs_agent_slot_acquire(2, &cancel) == -1);

        bs_agent_slot_release(fd1);
        CHECK(bs_agent_slot_active_count(2) == 1);

        int fd3 = bs_agent_slot_acquire(2, NULL);
        CHECK(fd3 >= 0);
        CHECK(bs_agent_slot_active_count(2) == 2);

        bs_agent_slot_release(fd2);
        bs_agent_slot_release(fd3);
        CHECK(bs_agent_slot_active_count(2) == 0);

        setenv("BS_HOME", g_bshome, 1);
    }

    /* 3. Proper chat naming strictly by user's first message */
    {
        char nproj[PATH_MAX], sf[PATH_MAX], sid[64];
        join_path(nproj, sizeof(nproj), vroot, "naming_proj");
        ensure_dir_p(nproj, 0755);
        gen_uuid_v4(sid);
        CHECK(session_create_file(sid, nproj, "openrouter", "m1", "ask", NULL, NULL, 0, sf, sizeof(sf)) == 0);
        CHECK(session_append_event(sf, 4, "user/message",
                                   "{\"source\":{\"kind\":\"user\"},\"content\":\"<system-reminder>hidden</system-reminder>\"}") == 0);
        CHECK(session_append_event(sf, 5, "session/title", "{\"title\":\"Auto Garbage Title\"}") == 0);
        CHECK(session_append_event(sf, 6, "user/message",
                                   "{\"source\":{\"kind\":\"user\"},\"content\":\"  Fix   the\\npitch   page  \"}") == 0);

        SessionMeta *items = NULL;
        size_t n_items = 0;
        CHECK(session_list(nproj, false, 0, &items, &n_items) == 0);
        CHECK(n_items == 1);
        if (n_items == 1) {
            CHECK_STR(items[0].first_prompt, "Fix the pitch page");
            CHECK_STR(items[0].title, "Fix the pitch page");
        }
        free(items);

        CHECK(session_rename(sid, "Custom Name") == 0);
        items = NULL; n_items = 0;
        CHECK(session_list(nproj, false, 0, &items, &n_items) == 0);
        CHECK(n_items == 1);
        if (n_items == 1) {
            CHECK_STR(items[0].first_prompt, "Fix the pitch page");
            CHECK_STR(items[0].title, "Custom Name");
        }
        free(items);

        char tbuf[128];
        tui_chat_first_prompt(NULL, 0, tbuf, sizeof(tbuf));
        CHECK_STR(tbuf, "(new chat)");

        Entry ents[4];
        memset(ents, 0, sizeof(ents));
        ents[0].kind = ENT_STATUS; buf_init(&ents[0].text); buf_puts(&ents[0].text, "status line");
        ents[1].kind = ENT_ASST;   buf_init(&ents[1].text); buf_puts(&ents[1].text, "assistant reply");
        ents[2].kind = ENT_USER;   buf_init(&ents[2].text); buf_puts(&ents[2].text, "  Fix   the\n\tpitch   page  ");
        ents[3].kind = ENT_USER;   buf_init(&ents[3].text); buf_puts(&ents[3].text, "second prompt");

        tui_chat_first_prompt(ents, 2, tbuf, sizeof(tbuf));
        CHECK_STR(tbuf, "(new chat)");
        tui_chat_first_prompt(ents, 4, tbuf, sizeof(tbuf));
        CHECK_STR(tbuf, "Fix the pitch page");

        for (size_t i = 0; i < 4; i++) buf_free(&ents[i].text);
    }

    /* 4. Dashboard bottom prompt textbox + /remote, /max-agents, /max-total-agents & dropdown */
    {
        const char *pcfg =
            "{\"updateCheck\":false,\"maxAgents\":4,\"maxTotalAgents\":10,"
            "\"peers\":{\"serv1\":{\"ssh\":\"serv1\",\"peerdUrl\":\"https://192.168.154.48:7473\"},"
            "\"mac\":{\"ssh\":\"mac\",\"peerdUrl\":\"https://192.168.154.44:7473\"}}}\n";
        CHECK(write_atomic(paths.config_file, pcfg, strlen(pcfg), 0600) == 0);

        char dproj[PATH_MAX];
        join_path(dproj, sizeof(dproj), vroot, "dash_proj");
        ensure_dir_p(dproj, 0755);

        AgentSession s;
        CHECK(agent_start(&s, NULL, dproj, NULL, false, true) == 0);

        TuiState ts;
        p2_init_tui(&ts, &s);
        ts.cols = 100;
        ts.rows = 30;

        Entry *ue = tui_push_entry(&ts, ENT_USER);
        buf_puts(&ue->text, "Fix dashboard title");

        tui_toggle_dashboard(&ts);
        CHECK(ts.modal.type == MODAL_PICKER && ts.modal.dashboard && !ts.modal.filter_focus);
        CHECK(v231_modal_has_item(&ts.modal, "Fix dashboard title", "__dash_cur"));
        CHECK(!v231_modal_has_item(&ts.modal, "Current session", NULL));

        KeyEv kh = { .code = K_CHAR, .ch = "h", .ch_len = 1 };
        KeyEv ki = { .code = K_CHAR, .ch = "i", .ch_len = 1 };
        KeyEv kcf = { .code = K_CTRL_F };
        KeyEv kx = { .code = K_CHAR, .ch = "x", .ch_len = 1 };
        KeyEv kesc = { .code = K_ESC };

        tui_handle_key(&ts, &kh);
        tui_handle_key(&ts, &ki);
        CHECK_STR(ts.prompt.data, "hi");
        CHECK(ts.modal.input.len == 0);

        tui_handle_key(&ts, &kcf);
        CHECK(ts.modal.filter_focus == true);
        tui_handle_key(&ts, &kx);
        CHECK_STR(ts.modal.input.data, "x");
        CHECK_STR(ts.prompt.data, "hi");

        tui_handle_key(&ts, &kesc);
        CHECK(ts.modal.input.len == 0 && ts.modal.filter_focus == true && ts.modal.dashboard == true);
        tui_handle_key(&ts, &kesc);
        CHECK(ts.modal.filter_focus == false && ts.modal.dashboard == true);
        tui_handle_key(&ts, &kesc);
        CHECK(ts.modal.type == MODAL_NONE);

        /* Simulate sitting on pc1 attached remotely to exec host */
        setenv("BS_CLIENT_HOST", "pc1", 1);
        unsetenv("BS_REMOTE_ACTIVE");
        tui_exec_slash_command(&ts, "/remote");
        CHECK(ts.modal.type == MODAL_PICKER && ts.modal.act == ACT_REMOTE);
        CHECK(!v231_modal_has_item(&ts.modal, "local (off)", "__remote_local"));
        CHECK(v231_modal_has_item(&ts.modal, "serv1", "serv1"));
        CHECK(v231_modal_has_item(&ts.modal, "mac", "mac"));
        CHECK(v231_modal_has_item(&ts.modal, "pc1", "pc1"));
        {
            bool pc1_is_local = false, exec_is_remote = false;
            char eh[128], ch[128]; tui_host_names(&s.cfg, eh, ch);
            for (size_t mi = 0; mi < ts.modal.n_items; mi++) {
                if (!strcmp(ts.modal.items[mi].label, "pc1") && strstr(ts.modal.items[mi].hint, "local (this computer)")) pc1_is_local = true;
                if (eh[0] && !strcmp(ts.modal.items[mi].label, eh) && strstr(ts.modal.items[mi].hint, "remote (running here)")) exec_is_remote = true;
            }
            CHECK(pc1_is_local);
            if (eh[0] && strcasecmp(eh, "pc1") != 0) CHECK(exec_is_remote);
            /* Scrolling picker to last item when all items fit must keep modal_vis_start == 0 (no blank row) */
            ts.modal.pick_idx = ts.modal.n_items - 1;
            int saved_out = dup(STDOUT_FILENO), devnull = open("/dev/null", O_WRONLY);
            if (saved_out >= 0 && devnull >= 0) { dup2(devnull, STDOUT_FILENO); tui_render_ui(&ts); dup2(saved_out, STDOUT_FILENO); }
            if (saved_out >= 0) close(saved_out);
            if (devnull >= 0) close(devnull);
            CHECK(ts.modal_vis_start == 0);
            CHECK(ts.modal_vis_count == ts.modal.n_items);
        }
        tui_modal_clear(&ts.modal);

        tui_exec_slash_command(&ts, "/remote serv1");
        CHECK_STR(s.cfg.remote_host, "serv1");
        tui_exec_slash_command(&ts, "/remote local");
        CHECK(s.cfg.remote_host == NULL || s.cfg.remote_host[0] == '\0');

        tui_exec_slash_command(&ts, "/max-agents total 12");
        CHECK(s.cfg.max_total_agents == 12);
        tui_exec_slash_command(&ts, "/max-agents 5");
        CHECK(s.cfg.max_agents == 5);
        tui_exec_slash_command(&ts, "/max-total-agents 9");
        CHECK(s.cfg.max_total_agents == 9);

        buf_clear(&ts.prompt);
        buf_puts(&ts.prompt, "/remote ");
        ts.cursor = ts.prompt.len;
        tui_rebuild_dropdown(&ts);
        CHECK(ts.drop_kind == DROP_ARG);
        CHECK_STR(ts.drop_cmd, "/remote");
        CHECK(!v231_drop_has_left(&ts, "local"));
        CHECK(v231_drop_has_left(&ts, "serv1"));
        CHECK(v231_drop_has_left(&ts, "mac"));
        CHECK(v231_drop_has_left(&ts, "pc1"));
        {
            /* Scrolling dropdown to bottom when all items fit must keep drop_vis_start == 0 (no blank row) */
            ts.drop_idx = ts.n_drop - 1;
            int saved_out = dup(STDOUT_FILENO), devnull = open("/dev/null", O_WRONLY);
            if (saved_out >= 0 && devnull >= 0) { dup2(devnull, STDOUT_FILENO); tui_render_ui(&ts); dup2(saved_out, STDOUT_FILENO); }
            if (saved_out >= 0) close(saved_out);
            if (devnull >= 0) close(devnull);
            CHECK(ts.drop_vis_start == 0);
            CHECK(ts.drop_vis_count == ts.n_drop);
            /* Pressing Enter on /remote dropdown must execute /remote <host> instead of unknown command */
            KeyEv kent = {0}; kent.code = K_ENTER;
            const char *want_host = ts.drop[ts.drop_idx].value;
            char want_copy[128]; snprintf(want_copy, sizeof(want_copy), "%s", want_host);
            tui_handle_key(&ts, &kent);
            CHECK_STR(s.cfg.remote_host, want_copy);
        }
        unsetenv("BS_CLIENT_HOST");

        v223_cleanup_tui(&ts, false);
        agent_shutdown(&s);
    }

    /* 5. In-process multi-chat parking, switching, background draining & clean shutdown */
    {
        V231MockSrv msrv;
        CHECK(v231_mock_start(&msrv, 180, 50));
        if (msrv.listen_fd >= 0) {
            Buf mcfg;
            buf_init(&mcfg);
            buf_printf(&mcfg,
                       "{\"provider\":\"mockloc\",\"model\":\"mock-model\",\"fallbackModels\":[],"
                       "\"compactThreshold\":0,\"maxAgents\":5,\"maxTotalAgents\":10,\"updateCheck\":false,"
                       "\"providers\":{\"mockloc\":{\"baseURL\":\"http://127.0.0.1:%u/v1\","
                       "\"noKey\":true,\"api\":\"openai\",\"models\":[\"mock-model\"]}}}\n",
                       (unsigned)msrv.port);
            CHECK(write_atomic(paths.config_file, mcfg.data, mcfg.len, 0600) == 0);
            buf_free(&mcfg);

            char mproj[PATH_MAX];
            join_path(mproj, sizeof(mproj), vroot, "multichat_proj");
            ensure_dir_p(mproj, 0755);

            AgentSession s1;
            CHECK(agent_start(&s1, NULL, mproj, NULL, false, true) == 0);

            TuiState ts;
            p2_init_tui(&ts, &s1);
            ts.cols = 100;
            ts.rows = 30;
            ts.running = true;
            pthread_mutex_init(&ts.mu, NULL);
            pthread_cond_init(&ts.app_cv, NULL);
            CHECK(pipe(ts.ev_pipe) == 0);
            if (ts.ev_pipe[0] >= 0) v223_set_nb(ts.ev_pipe[0]);
            if (ts.ev_pipe[1] >= 0) v223_set_nb(ts.ev_pipe[1]);
            tui_bind_active_ev(&ts);

            CHECK(tui_start_turn(&ts, "first chat task", NULL, 0));
            CHECK(ts.busy == true);

            /* Park running Chat 1 and start Chat 2 concurrently */
            CHECK(tui_start_new_chat_turn(&ts, "second chat task", NULL, 0));
            CHECK(ts.n_bg_chats == 1);
            CHECK(ts.bg_chats[0] != NULL && ts.bg_chats[0]->busy == true);
            CHECK_STR(ts.bg_chats[0]->title, "first chat task");
            CHECK(ts.busy == true);
            CHECK(tui_bg_busy_count(&ts) == 1);

            /* Dashboard shows both active and parked chats by first user message */
            tui_toggle_dashboard(&ts);
            CHECK(ts.modal.type == MODAL_PICKER && ts.modal.dashboard);
            CHECK(v231_modal_has_item(&ts.modal, "second chat task", "__dash_cur"));
            CHECK(v231_modal_has_item(&ts.modal, "first chat task", "__bg:0"));
            tui_modal_clear(&ts.modal);

            /* Drain until both chats complete */
            uint64_t t0 = now_mono_ms();
            while ((ts.busy || tui_bg_busy_count(&ts) > 0) && (now_mono_ms() - t0) < 4000) {
                tui_drain_worker_events(&ts, NULL, NULL);
                usleep(10000);
            }
            tui_drain_worker_events(&ts, NULL, NULL);
            CHECK(!ts.busy && tui_bg_busy_count(&ts) == 0);
            CHECK(v231_entries_has_asst(ts.entries, ts.n_entries, "CHAT2_ACTIVE_REPLY"));

            /* Switch back to Chat 1 and verify it received its full reply while parked */
            CHECK(tui_switch_bg_chat(&ts, 0));
            CHECK(v231_entries_has_asst(ts.entries, ts.n_entries, "CHAT1_BG_REPLY"));
            CHECK(ts.n_bg_chats == 1 && ts.bg_chats[0] != NULL);
            if (ts.n_bg_chats == 1 && ts.bg_chats[0]) {
                CHECK_STR(ts.bg_chats[0]->title, "second chat task");
            }

            ts.running = false;
            tui_bg_chats_shutdown(&ts);
            CHECK(ts.n_bg_chats == 0 && ts.bg_chats == NULL && ts.active_ev == NULL);
            v223_cleanup_tui(&ts, true);
            agent_shutdown(&s1);
            http_pool_clear();
            v231_mock_stop(&msrv);
        }
    }

    if (had_cfg) (void)write_atomic(paths.config_file, saved_cfg.data, saved_cfg.len, 0600);
    else (void)unlink(paths.config_file);
    buf_free(&saved_cfg);
}


typedef struct {
    volatile sig_atomic_t ready;
    volatile sig_atomic_t *flag_to_set;
    int delay_ms;
} V233WakeCtx;

static void *v233_delay_thread(void *arg) {
    V233WakeCtx *w = (V233WakeCtx *)arg;
    bs_sleep_ms(w->delay_ms);
    if (w->flag_to_set) __atomic_store_n(w->flag_to_set, 1, __ATOMIC_RELEASE);
    else __atomic_store_n(&w->ready, 1, __ATOMIC_RELEASE);
    return NULL;
}

static bool v233_wake_cb(void *ctx, const char *id, bool *out_known) {
    V233WakeCtx *w = (V233WakeCtx *)ctx;
    if (out_known) *out_known = (id && (!strcmp(id, "call_sub_v233") || !strcmp(id, "#1")));
    return __atomic_load_n(&w->ready, __ATOMIC_ACQUIRE) != 0;
}

static void test_v233_regressions(void) {
    /* 1. timer wakes immediately when a background subagent finishes (plain + until_job_id=subagent_id) */
    {
        BgJobTable *tbl = bg_jobs_new();
        CHECK(tbl != NULL);
        V233WakeCtx w = {0}; w.delay_ms = 60;
        pthread_t th; CHECK(pthread_create(&th, NULL, v233_delay_thread, &w) == 0);
        Buf out; buf_init(&out);
        uint64_t t0 = now_mono_ms();
        CHECK(timer_tool_exec_ex(tbl, "{\"seconds\":30,\"note\":\"wait sub\"}", NULL, NULL, v233_wake_cb, &w, &out) == 0);
        uint64_t dt = now_mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(dt < 2000);
        CHECK(HAS_STR(out, "\"reason\":\"subagent_done\""));

        /* until_job_id accepting a subagent call_id (and #1) */
        w.ready = 0; w.delay_ms = 50;
        CHECK(pthread_create(&th, NULL, v233_delay_thread, &w) == 0);
        buf_clear(&out); t0 = now_mono_ms();
        CHECK(timer_tool_exec_ex(tbl, "{\"seconds\":30,\"until_job_id\":\"call_sub_v233\"}", NULL, NULL, v233_wake_cb, &w, &out) == 0);
        dt = now_mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(dt < 2000);
        CHECK(HAS_STR(out, "\"reason\":\"subagent_done\""));

        /* 2. Ctrl+B (bg_flag) interrupts timer immediately with reason="backgrounded" */
        volatile sig_atomic_t bgf = 0;
        V233WakeCtx bw = {0}; bw.delay_ms = 60; bw.flag_to_set = &bgf;
        CHECK(pthread_create(&th, NULL, v233_delay_thread, &bw) == 0);
        buf_clear(&out); t0 = now_mono_ms();
        CHECK(timer_tool_exec_ex(tbl, "{\"seconds\":30,\"note\":\"bg test\"}", NULL, &bgf, NULL, NULL, &out) == 0);
        dt = now_mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(dt < 2000);
        CHECK(bgf == 0);
        CHECK(HAS_STR(out, "\"reason\":\"backgrounded\""));

        /* 3. bg_job wait wakes immediately on Ctrl+B (bg_flag) AND on subagent completion */
        char jid[32] = ""; Buf jerr; buf_init(&jerr);
        CHECK(bg_spawn_cmd(tbl, "sleep 10", g_root, SANDBOX_DANGER_FULL_ACCESS, true, NULL, jid, sizeof(jid), &jerr) == 0);
        buf_free(&jerr);
        char req[128]; snprintf(req, sizeof(req), "{\"action\":\"wait\",\"id\":\"%s\",\"timeout_ms\":10000}", jid);
        bgf = 0; bw.delay_ms = 60; bw.flag_to_set = &bgf;
        CHECK(pthread_create(&th, NULL, v233_delay_thread, &bw) == 0);
        buf_clear(&out); t0 = now_mono_ms();
        CHECK(bg_job_tool_exec_ex(tbl, req, NULL, &bgf, NULL, NULL, &out) == 0);
        dt = now_mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(dt < 2000);
        CHECK(bgf == 0);
        CHECK(HAS_STR(out, "\"backgrounded\":true"));

        w.ready = 0; w.delay_ms = 60; w.flag_to_set = NULL;
        CHECK(pthread_create(&th, NULL, v233_delay_thread, &w) == 0);
        buf_clear(&out); t0 = now_mono_ms();
        CHECK(bg_job_tool_exec_ex(tbl, req, NULL, NULL, v233_wake_cb, &w, &out) == 0);
        dt = now_mono_ms() - t0;
        pthread_join(th, NULL);
        CHECK(dt < 2000);
        CHECK(HAS_STR(out, "\"subagent_done\":true"));

        buf_free(&out);
        bg_jobs_free(tbl);
    }

    /* 4. Subagent called with action="wait" gives clear non-polling guidance */
    {
        AgentSession s;
        CHECK(agent_start(&s, NULL, g_root, NULL, false, true) == 0);
        Buf out; buf_init(&out);
        CHECK(bs_agent_run_subagent_one(&s, "call_bad_wait", "{\"action\":\"wait\",\"id\":\"call_1\"}", &out) != 0);
        CHECK(HAS_STR(out, "do not poll"));
        buf_free(&out);
        agent_shutdown(&s);
    }

    /* 5. Opening a DONE subagent card via click (header + body w/ 1-col jitter) & Enter + resumed subagent log */
    {
        AgentSession s;
        CHECK(agent_start(&s, NULL, g_root, NULL, false, true) == 0);
        TuiState ts; p2_init_tui(&ts, &s);
        ts.cols = 100; ts.rows = 24; ts.running = true;

        /* Load a resumed session sequence: subagent toolCall -> running_in_background tool/result -> subagent user/message */
        const char *l_asst = "{\"type\":\"assistant/message\",\"data\":{\"message\":{\"content\":[{\"type\":\"toolCall\",\"id\":\"call_bg_sub_1\",\"name\":\"subagent\",\"arguments\":\"{\\\"task\\\":\\\"Fix morning labels\\\"}\"}]}}}";
        const char *l_tr   = "{\"type\":\"tool/result\",\"data\":{\"message\":{\"toolCallId\":\"call_bg_sub_1\",\"content\":\"{\\\"status\\\":\\\"running_in_background\\\",\\\"id\\\":\\\"call_bg_sub_1\\\",\\\"subagent\\\":1}\"}}}";
        const char *l_done = "{\"type\":\"user/message\",\"data\":{\"source\":{\"kind\":\"subagent\",\"id\":\"call_bg_sub_1\"},\"content\":\"[Subagent #1 (call_bg_sub_1) completed in 12.3s, 140 tok/s]:\\nACTUAL_FINAL_SUMMARY_V233\"}}";
        tui_load_entry_cb(l_asst, strlen(l_asst), &ts);
        tui_load_entry_cb(l_tr, strlen(l_tr), &ts);
        tui_load_entry_cb(l_done, strlen(l_done), &ts);
        CHECK(ts.n_subagents == 1);
        CHECK(ts.subagents[0].running == false && ts.subagents[0].has_finished == true && ts.subagents[0].has_result == true);
        CHECK(HAS_STR(ts.subagents[0].log, "ACTUAL_FINAL_SUMMARY_V233"));
        CHECK(!HAS_STR(ts.subagents[0].log, "running_in_background"));

        /* Render to populate chat_y0/spans */
        int saved_out = dup(STDOUT_FILENO), devnull = open("/dev/null", O_WRONLY);
        if (saved_out >= 0 && devnull >= 0) { dup2(devnull, STDOUT_FILENO); tui_render_ui(&ts); dup2(saved_out, STDOUT_FILENO); }
        if (saved_out >= 0) close(saved_out);
        if (devnull >= 0) close(devnull);
        CHECK(ts.n_spans >= 1);

        int sub_span = -1;
        for (size_t i = 0; i < ts.n_spans; i++) {
            if (ts.entries[ts.spans[i].entry_idx].kind == ENT_SUBAGENT) { sub_span = (int)i; break; }
        }
        CHECK(sub_span >= 0);
        if (sub_span >= 0) {
            int hdr_y = ts.chat_y0 + (ts.spans[sub_span].start_line - (int)ts.chat_vis_start);
            /* Click header line -> opens immediately on mouse-down */
            KeyEv kc = {0}; kc.code = K_M_CLICK; kc.mx = 10; kc.my = hdr_y;
            tui_handle_key(&ts, &kc);
            CHECK(ts.modal.type == MODAL_SUBAGENT && ts.active_subagent == 0);
            /* Close modal -> focus stays on chat with done subagent selected */
            KeyEv kesc = {0}; kesc.code = K_ESC;
            tui_handle_key(&ts, &kesc);
            CHECK(ts.modal.type == MODAL_NONE && ts.focus == 1 && ts.sel_entry == ts.spans[sub_span].entry_idx);
            /* Press Enter -> opens done subagent again */
            KeyEv kent = {0}; kent.code = K_ENTER;
            tui_handle_key(&ts, &kent);
            CHECK(ts.modal.type == MODAL_SUBAGENT && ts.active_subagent == 0);
            tui_handle_key(&ts, &kesc);
            /* Click body line with 1-col mouse jitter -> still opens on mouse-up */
            if (ts.spans[sub_span].end_line > ts.spans[sub_span].start_line + 1) {
                int body_y = hdr_y + 1;
                KeyEv kc2 = {0}; kc2.code = K_M_CLICK; kc2.mx = 10; kc2.my = body_y;
                KeyEv kd2 = {0}; kd2.code = K_M_DRAG;  kd2.mx = 11; kd2.my = body_y;
                KeyEv ku2 = {0}; ku2.code = K_M_UP;    ku2.mx = 11; ku2.my = body_y;
                tui_handle_key(&ts, &kc2);
                tui_handle_key(&ts, &kd2);
                tui_handle_key(&ts, &ku2);
                CHECK(ts.modal.type == MODAL_SUBAGENT && ts.active_subagent == 0);
                tui_handle_key(&ts, &kesc);
            }
        }
        v223_cleanup_tui(&ts, false);
        agent_shutdown(&s);
    }
}


/* ---------- 16. v2.3.5 Regressions (Prefill-Inclusive tok/s, Session Averages & Cache Hit Rate) ---------- */

typedef struct {
    int listen_fd;
    uint16_t port;
    int prefill_ms;
    int decode_ms;
    int kind; /* 0=delayed openai, 1=anthropic cached, 2=deepseek+splash latency */
} V235MockSrv;

static void *v235_mock_thread(void *arg) {
    V235MockSrv *s = (V235MockSrv *)arg;
    int cfd = accept(s->listen_fd, NULL, NULL);
    if (cfd < 0) return NULL;
    char req[8192];
    size_t got = 0, hdr_end = 0, cl = 0;
    while (got + 1 < sizeof(req)) {
        ssize_t n = recv(cfd, req + got, sizeof(req) - 1 - got, 0);
        if (n <= 0) break;
        got += (size_t)n; req[got] = 0;
        if (!hdr_end) {
            char *p = strstr(req, "\r\n\r\n");
            if (p) {
                hdr_end = (size_t)(p - req) + 4;
                char *c = strcasestr(req, "content-length:");
                if (c) cl = (size_t)strtoull(c + 15, NULL, 10);
            }
        }
        if (hdr_end > 0 && got >= hdr_end + cl) break;
    }
    if (s->kind == 0) {
        const char *hdr = "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n";
        (void)send(cfd, hdr, strlen(hdr), 0);
        if (s->prefill_ms > 0) usleep((useconds_t)s->prefill_ms * 1000U);
        const char *c1 = "data: {\"choices\":[{\"delta\":{\"content\":\"hello \"}}]}\n\n";
        (void)send(cfd, c1, strlen(c1), 0);
        if (s->decode_ms > 0) usleep((useconds_t)s->decode_ms * 1000U);
        const char *c2 =
            "data: {\"choices\":[{\"delta\":{\"content\":\"world\"},\"finish_reason\":\"stop\"}],"
            "\"timings\":{\"prompt_ms\":120.0,\"predicted_per_second\":200.0},"
            "\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":24,\"prompt_tokens_details\":{\"cached_tokens\":500}}}\n\n"
            "data: [DONE]\n\n";
        (void)send(cfd, c2, strlen(c2), 0);
    } else if (s->kind == 1) {
        const char *resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "event: message_start\n"
            "data: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":500,\"cache_read_input_tokens\":9000,\"cache_creation_input_tokens\":500,\"output_tokens\":1}}}\n\n"
            "event: content_block_delta\n"
            "data: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"cached ok\"}}\n\n"
            "event: message_delta\n"
            "data: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":20}}\n\n";
        (void)send(cfd, resp, strlen(resp), 0);
    } else {
        const char *resp =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"splash ok\"},\"finish_reason\":\"stop\"}],"
            "\"timings\":{\"prompt_ms\":50.0,\"predicted_per_second\":150.0},"
            "\"metrics\":{\"request_latency\":{\"ttft_ms\":420.5}},"
            "\"usage\":{\"prompt_tokens\":1000,\"completion_tokens\":10,\"prompt_cache_hit_tokens\":750}}\n\n"
            "data: [DONE]\n\n";
        (void)send(cfd, resp, strlen(resp), 0);
    }
    close(cfd);
    return NULL;
}

static void test_v235_regressions(void) {
    char *h0[1] = { (char *)"{\"role\":\"user\",\"content\":\"hi\"}" };

    /* 1. Prefill + decode wall-clock tok/s (must NOT use decode-only 200 tok/s) */
    {
        V235MockSrv ms = { .prefill_ms = 120, .decode_ms = 120, .kind = 0 };
        ms.listen_fd = bind_loopback_ephemeral(&ms.port);
        CHECK(ms.listen_fd >= 0);
        pthread_t th; CHECK(pthread_create(&th, NULL, v235_mock_thread, &ms) == 0);
        char url[128]; snprintf(url, sizeof(url), "http://127.0.0.1:%u/v1", (unsigned)ms.port);
        ChatResponse cr;
        CHECK(llm_stream_chat(NULL, "local", "m1", url, NULL, "openai", NULL,
                              "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr) == 0);
        pthread_join(th, NULL); close(ms.listen_fd);
        CHECK(cr.stats.has_stats && cr.stats.total_ms >= 220.0 && cr.stats.ttft_ms >= 100.0);
        CHECK(cr.stats.decode_tok_s > 40.0 && cr.stats.decode_tok_s < 140.0);
        CHECK(fabs(cr.stats.cache_hit_pct - 50.0) < 0.2);
        chat_response_free(&cr);
    }

    /* 2. Anthropic total prompt tokens = input + cache_read + cache_creation */
    {
        V235MockSrv ms = { .kind = 1 };
        ms.listen_fd = bind_loopback_ephemeral(&ms.port);
        CHECK(ms.listen_fd >= 0);
        pthread_t th; CHECK(pthread_create(&th, NULL, v235_mock_thread, &ms) == 0);
        char url[128]; snprintf(url, sizeof(url), "http://127.0.0.1:%u/v1", (unsigned)ms.port);
        ChatResponse cr;
        CHECK(llm_stream_chat(NULL, "anthropic", "claude", url, "k", "anthropic-messages", NULL,
                              "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr) == 0);
        pthread_join(th, NULL); close(ms.listen_fd);
        CHECK(cr.stats.prompt_tokens == 10000 && cr.stats.cached_tokens == 9000);
        CHECK(fabs(cr.stats.cache_hit_pct - 90.0) < 0.2);
        chat_response_free(&cr);
    }

    /* 3. DeepSeek prompt_cache_hit_tokens + Splash metrics.request_latency.ttft_ms */
    {
        V235MockSrv ms = { .kind = 2 };
        ms.listen_fd = bind_loopback_ephemeral(&ms.port);
        CHECK(ms.listen_fd >= 0);
        pthread_t th; CHECK(pthread_create(&th, NULL, v235_mock_thread, &ms) == 0);
        char url[128]; snprintf(url, sizeof(url), "http://127.0.0.1:%u/v1", (unsigned)ms.port);
        ChatResponse cr;
        CHECK(llm_stream_chat(NULL, "local", "m3", url, NULL, "openai", NULL,
                              "sys", h0, 1, NULL, NULL, NULL, NULL, NULL, NULL, &cr) == 0);
        pthread_join(th, NULL); close(ms.listen_fd);
        CHECK(cr.stats.cached_tokens == 750 && fabs(cr.stats.cache_hit_pct - 75.0) < 0.2);
        CHECK(fabs(cr.stats.ttft_ms - 420.5) < 1.0);
        chat_response_free(&cr);
    }

    /* 4. Tool call exclusion + whole-session averaged tok/s, TTFT, cache % + resume */
    {
        char workdir[PATH_MAX];
        join_path(workdir, sizeof(workdir), g_root, "v235_wd");
        CHECK(ensure_dir_p(workdir, 0755) == 0);
        const char *resps[2] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_v235_1\",\"type\":\"function\","
            "\"function\":{\"name\":\"bash\",\"arguments\":\"{\\\"command\\\":\\\"sleep 0.25 && echo ok\\\"}\"}}]},"
            "\"finish_reason\":\"tool_calls\"}],"
            "\"stats\":{\"prompt_tokens\":1000,\"reused_tokens\":200,\"decode_tokens\":50,\"decode_tok_s\":100.0,\"ttft_s\":0.200}}\n\n"
            "data: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"All done.\"},\"finish_reason\":\"stop\"}],"
            "\"stats\":{\"prompt_tokens\":1000,\"reused_tokens\":800,\"decode_tokens\":50,\"decode_tok_s\":250.0,\"ttft_s\":0.100}}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srv;
        CHECK(mock_seq_start(&srv, resps, 2));
        if (srv.listen_fd >= 0) {
            AgentSession s; BsConfig cfg; config_init_defaults(&cfg);
            CHECK(agent_start(&s, &cfg, workdir, NULL, false, false) == 0);
            snprintf(s.provider, sizeof(s.provider), "mockloc");
            snprintf(s.model, sizeof(s.model), "mock-model");
            snprintf(s.active_base_url, sizeof(s.active_base_url), "http://127.0.0.1:%u/v1", (unsigned)srv.port);
            s.tctx.mode = MODE_AUTO; s.cfg.compact_threshold = 0;
            str_list_free(s.cfg.fallback_models, s.cfg.n_fallback_models);
            s.cfg.fallback_models = NULL; s.cfg.n_fallback_models = 0;
            Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "Run sleep tool", NULL, 0, &out, &code) == 0 && code == LLM_OK);
            /* Step1 = 700ms, Step2 = 300ms => total_decode_s ~ 1.0s (250ms tool call excluded) */
            CHECK(s.total_decode_s >= 0.95 && s.total_decode_s <= 1.15);
            CHECK(s.avg_tok_s >= 86.0 && s.avg_tok_s <= 105.0);
            CHECK(s.n_ttft == 2 && fabs(s.avg_ttft_ms - 150.0) < 2.0);
            CHECK(s.total_in == 2000 && s.total_cached == 1000);
            CHECK(fabs(s.last_stats.decode_tok_s - s.avg_tok_s) < 0.2);
            CHECK(fabs(s.last_stats.ttft_ms - s.avg_ttft_ms) < 0.2);
            CHECK(fabs(s.last_stats.cache_hit_pct - 50.0) < 0.2);
            char sid[80]; snprintf(sid, sizeof(sid), "%s", s.session_id);
            double orig_tps = s.avg_tok_s, orig_tt = s.avg_ttft_ms;
            buf_free(&out); mock_seq_join(&srv); agent_shutdown(&s); mock_seq_free(&srv);

            /* Resume restores whole-session averages + cache hit rate + ctx */
            AgentSession rs;
            CHECK(agent_start(&rs, &cfg, workdir, sid, false, false) == 0);
            CHECK(rs.n_ttft == 2 && rs.total_in == 2000 && rs.total_cached == 1000);
            CHECK(fabs(rs.avg_tok_s - orig_tps) < 0.2 && fabs(rs.avg_ttft_ms - orig_tt) < 0.2);
            CHECK(rs.last_stats.has_stats && fabs(rs.last_stats.decode_tok_s - orig_tps) < 0.2);
            CHECK(fabs(rs.last_stats.ttft_ms - orig_tt) < 0.2 && fabs(rs.last_stats.cache_hit_pct - 50.0) < 0.2);
            CHECK(rs.last_stats.prompt_tokens == 1000);
            agent_shutdown(&rs); config_free(&cfg);
            http_pool_clear();
        }
    }
}

void builtin_tool_ptc_sdk(const ToolContext *ctx, bool inc_sub,
                          bool (*allow_fn)(const void *, const char *), const void *allow_ctx, Buf *out);
int tui_fmt_spec_stats(uint64_t acc, uint64_t prop, char *buf, size_t cap);

static bool allow_only_read(const void *p, const char *n) { (void)p; return n && !strcmp(n, "read"); }

static void test_bs10_nano_solospec(void) {
    /* 1. Config validation accepts ptc, ptc-only, standard and rejects bogus modes */
    {
        BsConfig cfg; config_init_defaults(&cfg); Buf err; buf_init(&err);
        CHECK(setting_apply(&cfg, "harness_mode", "ptc-only", false, &err) == 0 && !strcmp(cfg.harness_mode, "ptc-only"));
        CHECK(setting_apply(&cfg, "harness_mode", "standard", false, &err) == 0 && !strcmp(cfg.harness_mode, "standard"));
        CHECK(setting_apply(&cfg, "harness_mode", "ptc", false, &err) == 0 && !strcmp(cfg.harness_mode, "ptc"));
        buf_clear(&err);
        CHECK(setting_apply(&cfg, "harness_mode", "bogus", false, &err) != 0 && HAS_STR(err, "invalid harness_mode"));
        CHECK(!strcmp(cfg.harness_mode, "ptc"));
        buf_free(&err); config_free(&cfg);
    }

    /* 2. Schema filtering: ptc-only exposes only run_code; ptc and standard remain unchanged */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        ToolContext ctx; memset(&ctx, 0, sizeof(ctx)); ctx.cfg = &cfg; ctx.web_enabled = true;
        Buf sc; buf_init(&sc); Arena a; arena_init(&a, 16384);

        free(cfg.harness_mode); cfg.harness_mode = bs_strdup("ptc-only");
        builtin_tool_schemas(&ctx, false, true, &sc);
        Json *arr = json_parse(&a, sc.data, sc.len, NULL, 0);
        CHECK(arr && arr->kind == J_ARR && arr->u.arr.len == 1);
        CHECK(arr && arr->u.arr.len == 1 && !strcmp(json_str(json_get(arr->u.arr.items[0], "function"), "name", ""), "run_code"));
        CHECK(!HAS_STR(sc, "\"read\"") && !HAS_STR(sc, "\"web_search\"") && !HAS_STR(sc, "\"subagent\""));

        free(cfg.harness_mode); cfg.harness_mode = bs_strdup("ptc");
        builtin_tool_schemas(&ctx, true, true, &sc);
        arr = json_parse(&a, sc.data, sc.len, NULL, 0);
        CHECK(arr && arr->kind == J_ARR && arr->u.arr.len >= 17);
        CHECK(HAS_STR(sc, "\"read\"") && HAS_STR(sc, "\"bash\"") && HAS_STR(sc, "\"run_code\"") && HAS_STR(sc, "\"subagent\""));

        free(cfg.harness_mode); cfg.harness_mode = bs_strdup("standard");
        builtin_tool_schemas(&ctx, false, false, &sc);
        CHECK(HAS_STR(sc, "\"read\"") && HAS_STR(sc, "\"bash\"") && !HAS_STR(sc, "\"run_code\""));

        arena_free(&a); buf_free(&sc); config_free(&cfg);
    }

    /* 3. System-prompt Python SDK declarations */
    {
        ToolContext ctx; memset(&ctx, 0, sizeof(ctx));
        Buf sdk; buf_init(&sdk);
        builtin_tool_ptc_sdk(&ctx, false, NULL, NULL, &sdk);
        CHECK(HAS_STR(sdk, "Tool calling (PTC-only)"));
        CHECK(HAS_STR(sdk, "async def read(") && HAS_STR(sdk, "# alias: file_path; returns line-numbered text"));
        CHECK(HAS_STR(sdk, "async def edit(old_string: str, new_string: str,"));
        CHECK(HAS_STR(sdk, "async def bash(command: str,"));
        CHECK(HAS_STR(sdk, "async def screen(action: str,") && HAS_STR(sdk, "# action: create|list|"));
        CHECK(HAS_STR(sdk, "async def chat_search("));
        CHECK(!HAS_STR(sdk, "web_search") && !HAS_STR(sdk, "subagent"));

        McpTool mt[2]; memset(mt, 0, sizeof(mt));
        mt[0].name = "mcp__demo__ping"; mt[0].schema_json = "{\"type\":\"object\",\"properties\":{\"host\":{\"type\":\"string\"}},\"required\":[\"host\"]}";
        mt[1].name = "mcp__demo__foo-bar"; mt[1].schema_json = NULL;
        ctx.web_enabled = true; ctx.mcp_tools = mt; ctx.n_mcp_tools = 2;
        buf_clear(&sdk);
        builtin_tool_ptc_sdk(&ctx, true, NULL, NULL, &sdk);
        CHECK(HAS_STR(sdk, "async def web_search(query: str) -> str"));
        CHECK(HAS_STR(sdk, "async def web_fetch(url: str) -> str"));
        CHECK(HAS_STR(sdk, "async def subagent(task: str, prompt: str = None) -> str"));
        CHECK(HAS_STR(sdk, "async def mcp__demo__ping(host: str) -> str"));
        CHECK(HAS_STR(sdk, "# await tools[\"mcp__demo__foo-bar\"]()"));

        buf_clear(&sdk);
        builtin_tool_ptc_sdk(&ctx, true, allow_only_read, NULL, &sdk);
        CHECK(HAS_STR(sdk, "async def read(") && !HAS_STR(sdk, "async def bash(") && !HAS_STR(sdk, "web_search"));
        buf_free(&sdk);
    }

    /* 4. End-to-end agent_run_turn: ptc-only request omits MCP schemas and captures spec stats */
    {
        char workdir[PATH_MAX]; join_path(workdir, sizeof(workdir), g_root, "nano_ptc_only_wd");
        CHECK(ensure_dir_p(workdir, 0755) == 0);
        const char *sse[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}],"
            "\"stats\":{\"prompt_tokens\":100,\"reused_tokens\":40,\"decode_tokens\":10,\"decode_tok_s\":50.0,\"ttft_s\":0.1,\"spec_accepted\":12,\"spec_proposed\":16}}\n\n"
            "data: [DONE]\n\n"
        };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, sse, 1));
        if (srv.listen_fd >= 0) {
            AgentSession s; BsConfig cfg; config_init_defaults(&cfg);
            free(cfg.harness_mode); cfg.harness_mode = bs_strdup("ptc-only");
            CHECK(agent_start(&s, &cfg, workdir, NULL, false, false) == 0);
            snprintf(s.provider, sizeof(s.provider), "mockloc");
            snprintf(s.model, sizeof(s.model), "BS-1.0-Nano");
            snprintf(s.active_base_url, sizeof(s.active_base_url), "http://127.0.0.1:%u/v1", (unsigned)srv.port);
            s.cfg.compact_threshold = 0;
            str_list_free(s.cfg.fallback_models, s.cfg.n_fallback_models);
            s.cfg.fallback_models = NULL; s.cfg.n_fallback_models = 0;
            McpTool mt; memset(&mt, 0, sizeof(mt));
            mt.name = bs_strdup("mcp__srv__ping"); mt.description = bs_strdup("ping");
            mt.schema_json = bs_strdup("{\"type\":\"object\",\"properties\":{\"msg\":{\"type\":\"string\"}}}");
            s.tctx.mcp_tools = &mt; s.tctx.n_mcp_tools = 1;
            Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0 && code == LLM_OK);
            mock_seq_join(&srv);
            const char *body = srv.captured_reqs.data ? strstr(srv.captured_reqs.data, "\r\n\r\n") : NULL;
            CHECK(body != NULL);
            if (body) {
                body += 4;
                Arena a; arena_init(&a, 32768);
                Json *rq = json_parse(&a, body, strlen(body), NULL, 0);
                Json *tools = json_get(rq, "tools"), *msgs = json_get(rq, "messages");
                CHECK(tools && tools->kind == J_ARR && tools->u.arr.len == 1);
                CHECK(tools && tools->u.arr.len == 1 && !strcmp(json_str(json_get(tools->u.arr.items[0], "function"), "name", ""), "run_code"));
                const char *sys = (msgs && msgs->kind == J_ARR && msgs->u.arr.len > 0) ? json_str(msgs->u.arr.items[0], "content", "") : "";
                CHECK(strstr(sys, "Tool calling (PTC-only)") && strstr(sys, "async def read(") && strstr(sys, "async def mcp__srv__ping("));
                arena_free(&a);
            }
            CHECK(s.last_stats.has_stats && s.last_stats.spec_accepted == 12 && s.last_stats.spec_proposed == 16);
            s.tctx.mcp_tools = NULL; s.tctx.n_mcp_tools = 0;
            free(mt.name); free(mt.description); free(mt.schema_json);
            buf_free(&out); agent_shutdown(&s); config_free(&cfg); mock_seq_free(&srv);
        }

        /* Disallowing run_code in ptc-only sends [] */
        CHECK(mock_seq_start(&srv, sse, 1));
        if (srv.listen_fd >= 0) {
            AgentSession s; BsConfig cfg; config_init_defaults(&cfg);
            free(cfg.harness_mode); cfg.harness_mode = bs_strdup("ptc-only");
            CHECK(agent_start(&s, &cfg, workdir, NULL, false, false) == 0);
            snprintf(s.provider, sizeof(s.provider), "mockloc");
            snprintf(s.model, sizeof(s.model), "BS-1.0-Nano");
            snprintf(s.active_base_url, sizeof(s.active_base_url), "http://127.0.0.1:%u/v1", (unsigned)srv.port);
            s.cfg.compact_threshold = 0;
            s.disallowed_tools_csv = bs_strdup("run_code");
            str_list_free(s.cfg.fallback_models, s.cfg.n_fallback_models);
            s.cfg.fallback_models = NULL; s.cfg.n_fallback_models = 0;
            Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0 && code == LLM_OK);
            mock_seq_join(&srv);
            const char *body = srv.captured_reqs.data ? strstr(srv.captured_reqs.data, "\r\n\r\n") : NULL;
            CHECK(body != NULL);
            if (body) {
                body += 4;
                Arena a; arena_init(&a, 32768);
                Json *rq = json_parse(&a, body, strlen(body), NULL, 0);
                Json *tools = json_get(rq, "tools");
                CHECK(!tools || (tools->kind == J_ARR && tools->u.arr.len == 0));
                arena_free(&a);
            }
            buf_free(&out); agent_shutdown(&s); config_free(&cfg); mock_seq_free(&srv);
        }
    }

    /* 5. SoloSpec formatting and TUI status bar rendering (all 7 metric slots active) */
    {
        char fb[64];
        CHECK(tui_fmt_spec_stats(0, 0, fb, sizeof(fb)) == 0);
        CHECK(tui_fmt_spec_stats(12, 16, NULL, 10) == 0);
        CHECK(tui_fmt_spec_stats(12, 16, fb, 0) == 0);
        CHECK(tui_fmt_spec_stats(12, 16, fb, sizeof(fb)) == 1 && !strcmp(fb, "75% (12/16)"));
        CHECK(tui_fmt_spec_stats(0, 16, fb, sizeof(fb)) == 1 && !strcmp(fb, "0% (0/16)"));
        CHECK(tui_fmt_spec_stats(16, 16, fb, sizeof(fb)) == 1 && !strcmp(fb, "100% (16/16)"));
        CHECK(tui_fmt_spec_stats(5, 4, fb, sizeof(fb)) == 1 && !strcmp(fb, "125% (5/4)"));

        AgentSession s; BsConfig cfg; config_init_defaults(&cfg);
        char workdir[PATH_MAX]; join_path(workdir, sizeof(workdir), g_root, "nano_tui_wd");
        CHECK(ensure_dir_p(workdir, 0755) == 0);
        CHECK(agent_start(&s, &cfg, workdir, NULL, true, false) == 0);
        s.cfg.max_agents = 5; s.total_cached = 200;
        s.last_stats.has_stats = true; s.last_stats.ttft_ms = 120.0; s.last_stats.decode_tok_s = 95.0;
        s.last_stats.cached_tokens = 200; s.last_stats.cache_hit_pct = 50.0;
        s.last_stats.spec_accepted = 12; s.last_stats.spec_proposed = 16;

        TuiState ts; memset(&ts, 0, sizeof(ts));
        TuiBgChat *dummy_bg[1] = { NULL }; ts.s = &s; ts.cols = 180; ts.rows = 24; ts.bg_chats = dummy_bg; ts.n_bg_chats = 1;
        buf_init(&ts.out_buf); buf_init(&ts.prompt);

        int pfd[2] = { -1, -1 }, saved_out = dup(STDOUT_FILENO);
        CHECK(pipe(pfd) == 0 && saved_out >= 0);
        if (pfd[0] >= 0 && saved_out >= 0) {
            dup2(pfd[1], STDOUT_FILENO);
            tui_render_ui(&ts);
            dup2(saved_out, STDOUT_FILENO); close(pfd[1]); close(saved_out);
            char rbuf[32768]; size_t rlen = 0; ssize_t nr;
            while (rlen + 1 < sizeof(rbuf) && (nr = read(pfd[0], rbuf + rlen, sizeof(rbuf) - 1 - rlen)) > 0) rlen += (size_t)nr;
            rbuf[rlen] = '\0'; close(pfd[0]);
            CHECK(strstr(rbuf, "spec ") != NULL && strstr(rbuf, "75% (12/16)") != NULL);
        }

        s.last_stats.spec_proposed = 0;
        pfd[0] = pfd[1] = -1; saved_out = dup(STDOUT_FILENO);
        CHECK(pipe(pfd) == 0 && saved_out >= 0);
        if (pfd[0] >= 0 && saved_out >= 0) {
            dup2(pfd[1], STDOUT_FILENO);
            tui_render_ui(&ts);
            dup2(saved_out, STDOUT_FILENO); close(pfd[1]); close(saved_out);
            char rbuf[32768]; size_t rlen = 0; ssize_t nr;
            while (rlen + 1 < sizeof(rbuf) && (nr = read(pfd[0], rbuf + rlen, sizeof(rbuf) - 1 - rlen)) > 0) rlen += (size_t)nr;
            rbuf[rlen] = '\0'; close(pfd[0]);
            CHECK(strstr(rbuf, "spec ") == NULL);
        }

        buf_free(&ts.out_buf); buf_free(&ts.prompt); free(ts.prev_cells); free(ts.cur_cells);
        agent_shutdown(&s); config_free(&cfg);
    }
}


static int g_v240_ping_calls = 0;
static int v240_ptc_cb(const char *name, const char *args_json, Buf *out, void *ctx) {
    (void)ctx;
    if (!strcmp(name, "ping")) { g_v240_ping_calls++; buf_puts(out, "pong"); return 0; }
    if (!strcmp(name, "echo")) {
        Arena a; arena_init(&a, 512);
        Json *v = json_parse(&a, args_json ? args_json : "{}", args_json ? strlen(args_json) : 2, NULL, 0);
        buf_printf(out, "echo:%s", json_str(v, "msg", ""));
        arena_free(&a);
        return 0;
    }
    buf_printf(out, "unknown:%s", name);
    return -1;
}

static void test_v240_ptc_dsh_rc4(void) {
    char wd1[PATH_MAX], wd2[PATH_MAX];
    join_path(wd1, sizeof(wd1), g_root, "ptc_v240_wd1");
    join_path(wd2, sizeof(wd2), g_root, "ptc_v240_wd2");
    ensure_dir_p(wd1, 0755);
    ensure_dir_p(wd2, 0755);

    /* 1. Persistent scoped REPL state, top-level await, legacy return, protected bindings, inspect() */
    {
        g_v240_ping_calls = 0;
        void *pr = ptc_start(wd1, v240_ptc_cb, NULL);
        CHECK(pr != NULL);
        if (pr) {
            Buf o; buf_init(&o);
            CHECK(ptc_run_c(pr, "x = 40\ndef add_x(v): return v + x\nimport math\n", 5000, NULL, &o) == 0);
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "add_x(2) + int(math.sqrt(9))", 5000, NULL, &o) == 0 && !strcmp(o.data, "45"));
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "y = await tools.echo(msg='hi')\nlen(y)", 5000, NULL, &o) == 0 && !strcmp(o.data, "7"));
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "y", 5000, NULL, &o) == 0 && !strcmp(o.data, "echo:hi"));
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "z = 7\nreturn z * 6", 5000, NULL, &o) == 0 && !strcmp(o.data, "42"));
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "z", 5000, NULL, &o) == 0 && !strcmp(o.data, "7"));
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "tools = 123\ninspect = 456\n", 5000, NULL, &o) == 0);
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "inspect('raw line', {'a': 1}, 9)\nawait tools.echo(msg='ok')", 5000, NULL, &o) == 0);
            CHECK(HAS_STR(o, "raw line") && HAS_STR(o, "\"a\": 1") && HAS_STR(o, "echo:ok"));
            CHECK(!HAS_STR(o, "'raw line'"));

            /* 2. Bounded output capture preserves completion value and marks truncation */
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "print('A' * 70000)\n'done_val'", 5000, NULL, &o) == 0);
            CHECK(HAS_STR(o, "done_val") && HAS_STR(o, "[output truncated]") && o.len < 68000);

            /* 3. Idle background async error budget (<= 4 KiB wire cap) */
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "async def b(): raise RuntimeError('E' * 8000)\nasyncio.create_task(b())\nawait asyncio.sleep(0.05)\n'ok_bg'", 5000, NULL, &o) == 0);
            CHECK(HAS_STR(o, "[background async error]") && HAS_STR(o, "ok_bg") && HAS_STR(o, "[output truncated]") && o.len < 5000);

            /* 4. Evaluation-scoped abort prevents lingering tasks from calling host tools after settle */
            g_v240_ping_calls = 0;
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "async def d():\n await asyncio.sleep(0.08)\n await tools.ping()\nasyncio.create_task(d())\n'r1'", 5000, NULL, &o) == 0);
            CHECK(HAS_STR(o, "r1"));
            usleep(120000);
            buf_clear(&o);
            CHECK(ptc_run_c(pr, "'r2'", 5000, NULL, &o) == 0 && HAS_STR(o, "r2"));
            CHECK(g_v240_ping_calls == 0);

            /* 5. Hard max_calls abort cannot be escaped via try/except ToolCallError and flags state_lost */
            g_v240_ping_calls = 0;
            buf_clear(&o);
            CHECK(ptc_run_ex(pr, "for i in range(5):\n try: await tools.ping()\n except ToolCallError: pass\n'escaped'", 5000, 2, NULL, &o) == -1);
            CHECK(HAS_STR(o, "tool call limit exceeded") && !HAS_STR(o, "escaped") && g_v240_ping_calls == 2);
            buf_free(&o);
            ptc_stop(pr);
        }
    }

    /* 6. ptc_run_for_ctx cwd change sets state_lost once and resets namespace */
    {
        ToolContext ctx; memset(&ctx, 0, sizeof(ctx));
        snprintf(ctx.cwd, sizeof(ctx.cwd), "%s", wd1);
        Buf o; buf_init(&o);
        CHECK(ptc_run_for_ctx(&ctx, "v_cwd = 99\nv_cwd", 5000, v240_ptc_cb, NULL, &o) == 0 && !strcmp(o.data, "99"));
        CHECK(!ptc_take_state_lost(&ctx));
        snprintf(ctx.cwd, sizeof(ctx.cwd), "%s", wd2);
        buf_clear(&o);
        CHECK(ptc_run_for_ctx(&ctx, "'v_cwd' in globals()", 5000, v240_ptc_cb, NULL, &o) == 0 && !strcmp(o.data, "false"));
        CHECK(ptc_take_state_lost(&ctx));
        CHECK(!ptc_take_state_lost(&ctx));
        buf_free(&o);
        if (ctx.ptc_runner) ptc_stop(ctx.ptc_runner);
    }

    /* 7. Schema exposes optional description property (dsh-v0.3.0-rc.4) */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        ToolContext ctx; memset(&ctx, 0, sizeof(ctx)); ctx.cfg = &cfg;
        Buf sch; buf_init(&sch);
        builtin_tool_schemas(&ctx, true, false, &sch);
        CHECK(HAS_STR(sch, "\"description\":{\"type\":\"string\"}"));
        CHECK(HAS_STR(sch, "\"required\":[\"code\"]"));
        buf_free(&sch); config_free(&cfg);
    }

    /* 8. End-to-end crash triggers exact-once <system-reminder> on next LLM step */
    {
        const char *bodies[3] = {
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\ndata: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_crash\",\"type\":\"function\",\"function\":{\"name\":\"run_code\",\"arguments\":\"{\\\"code\\\":\\\"import os; os._exit(9)\\\",\\\"description\\\":\\\"crash worker\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\ndata: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"c_ok\",\"type\":\"function\",\"function\":{\"name\":\"run_code\",\"arguments\":\"{\\\"code\\\":\\\"42\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\ndata: [DONE]\n\n",
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\ndata: {\"choices\":[{\"delta\":{\"content\":\"done\"},\"finish_reason\":\"stop\"}]}\n\ndata: [DONE]\n\n"
        };
        MockSeqSrv srv;
        CHECK(mock_seq_start(&srv, bodies, 3));
        if (srv.listen_fd >= 0) {
            AgentSession s; BsConfig cfg; config_init_defaults(&cfg);
            free(cfg.harness_mode); cfg.harness_mode = bs_strdup("ptc");
            CHECK(agent_start(&s, &cfg, wd1, NULL, false, true) == 0);
            snprintf(s.provider, sizeof(s.provider), "mockloc");
            snprintf(s.model, sizeof(s.model), "m1");
            snprintf(s.active_base_url, sizeof(s.active_base_url), "http://127.0.0.1:%u/v1", (unsigned)srv.port);
            s.cfg.compact_threshold = 0; s.tctx.mode = MODE_ALWAYS_APPROVE;
            str_list_free(s.cfg.fallback_models, s.cfg.n_fallback_models);
            s.cfg.fallback_models = NULL; s.cfg.n_fallback_models = 0;
            Buf out; buf_init(&out); LlmErrorCode ec = LLM_OK;
            CHECK(agent_run_turn(&s, "test ptc crash", NULL, 0, &out, &ec) == 0 && ec == LLM_OK);
            mock_seq_join(&srv);
            CHECK(srv.post_count == 3);
            const char *r0 = srv.captured_reqs.data ? srv.captured_reqs.data : "";
            const char *r1 = strstr(r0, "\n---REQ---\n");
            const char *r2 = r1 ? strstr(r1 + 11, "\n---REQ---\n") : NULL;
            CHECK(r1 != NULL && r2 != NULL);
            if (r1 && r2) {
                size_t l1 = (size_t)(r2 - (r1 + 11));
                char *req1 = (char *)malloc(l1 + 1);
                memcpy(req1, r1 + 11, l1); req1[l1] = 0;
                const char *mk = "persistent run_code Python environment was reset";
                const char *p1 = strstr(req1, mk), *p2 = strstr(r2 + 11, mk);
                CHECK(p1 != NULL && strstr(p1 + strlen(mk), mk) == NULL);
                CHECK(p2 != NULL && strstr(p2 + strlen(mk), mk) == NULL);
                CHECK(strstr(r0, mk) == r1 + 11 + (p1 - req1));
                free(req1);
            }
            buf_free(&out); agent_shutdown(&s); config_free(&cfg); mock_seq_free(&srv);
        }
    }
}

static size_t capture_tui_render(TuiState *ts, char *dst, size_t cap) {
    FILE *tf = tmpfile();
    if (!tf) return 0;
    fflush(stdout);
    int saved = dup(STDOUT_FILENO), tfd = fileno(tf);
    if (saved < 0 || tfd < 0) { if (saved >= 0) close(saved); fclose(tf); return 0; }
    dup2(tfd, STDOUT_FILENO);
    tui_render_ui(ts);
    fflush(stdout);
    dup2(saved, STDOUT_FILENO);
    close(saved);
    long sz = ftell(tf);
    size_t n = (sz > 0) ? (size_t)sz : 0;
    if (n > cap - 1) n = cap - 1;
    fseek(tf, 0, SEEK_SET);
    size_t got = n ? fread(dst, 1, n, tf) : 0;
    dst[got] = '\0';
    fclose(tf);
    return (sz > 0) ? (size_t)sz : 0;
}

static void test_tui_diff_no_flicker(void) {
    BsConfig cfg; config_init_defaults(&cfg);
    AgentSession s; memset(&s, 0, sizeof(s));
    char workdir[PATH_MAX]; join_path(workdir, sizeof(workdir), g_root, "flicker_wd");
    CHECK(ensure_dir_p(workdir, 0755) == 0);
    CHECK(agent_start(&s, &cfg, workdir, NULL, false, true) == 0);
    TuiState ts; p2_init_tui(&ts, &s);
    ts.cols = 120; ts.rows = 36; ts.busy = true; ts.turn_start_ms = now_ms();
    for (int i = 0; i < 8; i++) {
        Entry *eu = tui_push_entry(&ts, ENT_USER);
        buf_printf(&eu->text, "user prompt number %d asking about rendering flicker", i);
        Entry *ea = tui_push_entry(&ts, ENT_ASST);
        buf_printf(&ea->text, "assistant body marker %d with **bold**, `code`, and normal prose spanning across the transcript.", i);
    }
    char rbuf[65536];
    size_t n1 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n1 > 0 && strstr(rbuf, "\x1b[2J") == NULL && strstr(rbuf, "assistant body marker 7") != NULL && strstr(rbuf, TUI_SPIN[0]) != NULL);
    size_t n2 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n2 == 0);
    ts.tick = 1;
    size_t n3 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n3 > 0 && n3 < 200 && strstr(rbuf, "\x1b[2J") == NULL && strstr(rbuf, TUI_SPIN[1]) != NULL && strstr(rbuf, "assistant body marker 7") == NULL);
    tui_open_picker(&ts, ACT_MODEL, "Models", "pick one", false);
    tui_modal_add_item(&ts.modal, "m1", "m1", "hint", false);
    size_t n4 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n4 > 0 && strstr(rbuf, "\x1b[2J") == NULL && strstr(rbuf, "Models") != NULL);
    int covered = -1;
    for (size_t i = 0; i < ts.n_spans; i++) {
        Entry *ce = &ts.entries[ts.spans[i].entry_idx];
        int sy = ts.chat_y0 + (ts.spans[i].start_line - (int)ts.chat_vis_start);
        if (ce->kind == ENT_ASST && sy >= ts.modal_y0 && sy <= ts.modal_y1) {
            const char *m = strstr(ce->text.data, "marker ");
            if (m) { covered = atoi(m + 7); break; }
        }
    }
    char cov_tok[64]; snprintf(cov_tok, sizeof(cov_tok), "body marker %d", covered >= 0 ? covered : 0);
    CHECK(covered >= 0 && strstr(rbuf, cov_tok) == NULL);
    tui_modal_clear(&ts.modal);
    size_t n5 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n5 > 0 && strstr(rbuf, "\x1b[2J") == NULL && strstr(rbuf, cov_tok) != NULL);
    tui_set_toast(&ts, "a very long temporary toast notification string exceeding the default footer hints width by quite a lot");
    (void)capture_tui_render(&ts, rbuf, sizeof(rbuf));
    ts.toast[0] = '\0'; ts.toast_until_ms = 0;
    size_t n6 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n6 > 0 && strstr(rbuf, "\x1b[2J") == NULL && strstr(rbuf, "\x1b[K") != NULL);
    ts.cols = 80; ts.rows = 24;
    size_t n7 = capture_tui_render(&ts, rbuf, sizeof(rbuf));
    CHECK(n7 > 0 && strstr(rbuf, "\x1b[2J") == NULL);
    fprintf(stderr, "[render-bytes] full=%zu idle=%zu tick=%zu modal=%zu close=%zu toast_clr=%zu resize=%zu\n", n1, n2, n3, n4, n5, n6, n7);
    v223_cleanup_tui(&ts, false);
    agent_shutdown(&s); config_free(&cfg);
}

typedef struct {
    volatile sig_atomic_t *cancel;
    int tool_ends;
} StepCancelCtx;

static void step_cancel_cb(const AgentUiEvent *ev, void *ctx) {
    StepCancelCtx *sc = (StepCancelCtx *)ctx;
    if (ev && ev->kind && !strcmp(ev->kind, "tool_end") && sc && sc->cancel && ++sc->tool_ends >= 3)
        __atomic_store_n(sc->cancel, 1, __ATOMIC_RELEASE);
}

static void test_max_steps_unlimited(void) {
    static const char k_read_a[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_ra\",\"type\":\"function\","
        "\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"missing_a\\\"}\"}}]},"
        "\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    static const char k_read_b[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
        "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"call_rb\",\"type\":\"function\","
        "\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"missing_b\\\"}\"}}]},"
        "\"finish_reason\":\"tool_calls\"}]}\n\n"
        "data: [DONE]\n\n";
    static const char k_done[] =
        "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
        "data: {\"choices\":[{\"delta\":{\"content\":\"unlimited ok\"},\"finish_reason\":\"stop\"}]}\n\n"
        "data: [DONE]\n\n";

    BsConfig cfg; config_init_defaults(&cfg);
    CHECK(cfg.max_steps == 0);
    Buf err; buf_init(&err);
    cfg.max_steps = 55;
    CHECK(setting_apply(&cfg, "max_steps", "unlimited", false, &err) == 0 && cfg.max_steps == 0);
    cfg.max_steps = 55;
    CHECK(setting_apply(&cfg, "max_steps", "off", false, &err) == 0 && cfg.max_steps == 0);
    cfg.max_steps = 55;
    CHECK(setting_apply(&cfg, "max_steps", "none", false, &err) == 0 && cfg.max_steps == 0);
    buf_free(&err);
    config_free(&cfg);

    char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "max_steps_wd");
    CHECK(ensure_dir_p(wd, 0755) == 0);

    const char *resps[326];
    for (size_t i = 0; i < 325; i++) resps[i] = (i & 1) ? k_read_b : k_read_a;
    resps[325] = k_done;

    MockSeqSrv srv;
    CHECK(mock_seq_start(&srv, resps, 326));
    if (srv.listen_fd >= 0) {
        AgentSession s; v223_setup_mock_session(&s, wd, srv.port);
        s.cfg.max_steps = 0;
        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        int rc = agent_run_turn(&s, "Run 325 steps", NULL, 0, &out, &code);
        CHECK(rc == 0 && code == LLM_OK);
        CHECK(HAS_STR(out, "unlimited ok"));
        CHECK(srv.post_count == 326);
        CHECK(!v224_history_contains(&s, "Maximum step limit reached"));
        CHECK(!v224_history_contains(&s, "step budget reached"));
        buf_free(&out);
        mock_seq_join(&srv); agent_shutdown(&s); mock_seq_free(&srv); http_pool_clear();
    }

    MockSeqSrv srv_cancel;
    CHECK(mock_seq_start(&srv_cancel, resps, 325));
    if (srv_cancel.listen_fd >= 0) {
        AgentSession sc; v223_setup_mock_session(&sc, wd, srv_cancel.port);
        sc.cfg.max_steps = 0;
        volatile sig_atomic_t cancel_flag = 0;
        StepCancelCtx scc = { .cancel = &cancel_flag, .tool_ends = 0 };
        sc.tctx.cancel_flag = &cancel_flag;
        sc.ev_cb = step_cancel_cb;
        sc.ev_ctx = &scc;
        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        int rc = agent_run_turn(&sc, "Cancel test", NULL, 0, &out, &code);
        CHECK(rc != 0 && code == LLM_INTERRUPTED && srv_cancel.post_count == 3);
        buf_free(&out);
        mock_seq_join(&srv_cancel); agent_shutdown(&sc); mock_seq_free(&srv_cancel); http_pool_clear();
    }

    MockSeqSrv srv_cap;
    CHECK(mock_seq_start(&srv_cap, resps, 200));
    if (srv_cap.listen_fd >= 0) {
        AgentSession sf; v223_setup_mock_session(&sf, wd, srv_cap.port);
        sf.cfg.max_steps = 1;
        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        int rc = agent_run_turn(&sf, "Explicit cap test", NULL, 0, &out, &code);
        CHECK(rc != 0 && code == LLM_MAX_STEPS);
        CHECK(v224_history_contains(&sf, "Maximum step limit reached"));
        CHECK(srv_cap.post_count < 200);
        buf_free(&out);
        mock_seq_join(&srv_cap); agent_shutdown(&sf); mock_seq_free(&srv_cap); http_pool_clear();
    }
}


static void test_headless_improvements(void) {
    /* 1. effort="auto" in resolve_effort, setting_apply, OpenAI forwarding, Anthropic omit */
    {
        char eb[32];
        CHECK(resolve_effort("auto", eb, sizeof(eb)) && !strcmp(eb, "auto"));
        CHECK(resolve_effort("AUTO", eb, sizeof(eb)) && !strcmp(eb, "auto"));
        BsConfig c; config_init_defaults(&c); Buf err; buf_init(&err);
        CHECK(setting_apply(&c, "reasoning_effort", "auto", false, &err) == 0 && !strcmp(c.effort, "auto"));
        CHECK(setting_apply(&c, "subagent_effort", "auto", false, &err) == 0 && c.subagent_effort && !strcmp(c.subagent_effort, "auto"));
        buf_free(&err);

        static const char k_oa_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_anth_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "event: message_start\ndata: {\"type\":\"message_start\",\"message\":{\"usage\":{\"input_tokens\":5}}}\n\n"
            "event: content_block_start\ndata: {\"type\":\"content_block_start\",\"index\":0,\"content_block\":{\"type\":\"text\",\"text\":\"\"}}\n\n"
            "event: content_block_delta\ndata: {\"type\":\"content_block_delta\",\"index\":0,\"delta\":{\"type\":\"text_delta\",\"text\":\"ok\"}}\n\n"
            "event: message_delta\ndata: {\"type\":\"message_delta\",\"delta\":{\"stop_reason\":\"end_turn\"},\"usage\":{\"output_tokens\":1}}\n\n"
            "event: message_stop\ndata: {\"type\":\"message_stop\"}\n\n";
        const char *oa_resps[1] = { k_oa_ok };
        const char *an_resps[1] = { k_anth_ok };
        char *hist[1] = { (char *)"{\"role\":\"user\",\"content\":\"hi\"}" };

        MockSeqSrv srv_oa; CHECK(mock_seq_start(&srv_oa, oa_resps, 1));
        if (srv_oa.listen_fd >= 0) {
            char base[128]; snprintf(base, sizeof(base), "http://127.0.0.1:%u/v1", (unsigned)srv_oa.port);
            ChatResponse r;
            CHECK(llm_stream_chat(&c, "mockloc", "dory-2.0", base, "k", "openai", NULL, "sys", hist, 1, NULL, "auto", NULL, NULL, NULL, NULL, &r) == 0);
            chat_response_free(&r);
            mock_seq_join(&srv_oa);
            CHECK(HAS_STR(srv_oa.captured_reqs, "\"reasoning_effort\":\"auto\""));
            mock_seq_free(&srv_oa); http_pool_clear();
        }
        MockSeqSrv srv_an; CHECK(mock_seq_start(&srv_an, an_resps, 1));
        if (srv_an.listen_fd >= 0) {
            char base[128]; snprintf(base, sizeof(base), "http://127.0.0.1:%u/v1", (unsigned)srv_an.port);
            ChatResponse r;
            CHECK(llm_stream_chat(&c, "anthropic", "claude-sonnet-4", base, "k", "anthropic-messages", NULL, "sys", hist, 1, NULL, "auto", NULL, NULL, NULL, NULL, &r) == 0);
            chat_response_free(&r);
            mock_seq_join(&srv_an);
            CHECK(!HAS_STR(srv_an.captured_reqs, "\"thinking\""));
            mock_seq_free(&srv_an); http_pool_clear();
        }
        config_free(&c);
    }

    /* 2. agent_run_turn populates s.last_err on failure and clears it on success */
    {
        char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "headless_err_ws"); ensure_dir_p(wd, 0755);
        static const char k_err404[] =
            "HTTP/1.1 404 Not Found\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
            "{\"error\":{\"message\":\"model does not exist\"}}";
        static const char k_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"recovered\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        const char *resps[2] = { k_err404, k_ok };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, resps, 2));
        if (srv.listen_fd >= 0) {
            AgentSession s; v223_setup_mock_session(&s, wd, srv.port);
            Buf out; buf_init(&out); LlmErrorCode ec = LLM_OK;
            int rc1 = agent_run_turn(&s, "fail once", NULL, 0, &out, &ec);
            CHECK(rc1 != 0 && ec == LLM_MODEL_NOT_FOUND);
            CHECK(strstr(s.last_err, "HTTP 404") != NULL && strstr(s.last_err, "model does not exist") != NULL);
            buf_clear(&out);
            int rc2 = agent_run_turn(&s, "succeed next", NULL, 0, &out, &ec);
            CHECK(rc2 == 0 && ec == LLM_OK && s.last_err[0] == '\0');
            volatile sig_atomic_t cflag = 1; s.tctx.cancel_flag = &cflag;
            int rc3 = agent_run_turn(&s, "pre-cancelled", NULL, 0, &out, &ec);
            CHECK(rc3 != 0 && ec == LLM_INTERRUPTED && !strcmp(s.last_err, "interrupted"));
            buf_free(&out);
            mock_seq_join(&srv); agent_shutdown(&s); mock_seq_free(&srv); http_pool_clear();
        }
    }

    /* 3. cfg.no_mcp skips MCP server startup even when configured in user config */
    {
        char prev_home[PATH_MAX] = "", tmp_home[PATH_MAX], wd[PATH_MAX], marker[PATH_MAX], cfg_path[PATH_MAX];
        const char *oh = getenv("BS_HOME");
        if (oh) snprintf(prev_home, sizeof(prev_home), "%s", oh);
        join_path(tmp_home, sizeof(tmp_home), g_root, "nomcp_home"); ensure_dir_p(tmp_home, 0755);
        join_path(wd, sizeof(wd), g_root, "nomcp_ws"); ensure_dir_p(wd, 0755);
        join_path(marker, sizeof(marker), g_root, "nomcp_started.flag"); unlink(marker);
        join_path(cfg_path, sizeof(cfg_path), tmp_home, "config.json");
        Buf cj; buf_init(&cj);
        buf_printf(&cj, "{\"mcpServers\":{\"sentinel\":{\"type\":\"stdio\",\"command\":\"/bin/sh\",\"args\":[\"-c\",\"touch '%s'; exit 1\"],\"enabled\":true}}}\n", marker);
        CHECK(write_atomic(cfg_path, cj.data, cj.len, 0600) == 0);
        buf_free(&cj);
        setenv("BS_HOME", tmp_home, 1);

        BsConfig c = {0}; config_load(&c, wd, false);
        c.no_mcp = true;
        AgentSession s;
        CHECK(agent_start(&s, &c, wd, NULL, false, true) == 0);
        CHECK(s.tctx.n_mcp_clients == 0 && !s.tctx.owns_mcp);
        struct stat st;
        CHECK(stat(marker, &st) != 0);
        agent_shutdown(&s); config_free(&c);

        if (prev_home[0]) setenv("BS_HOME", prev_home, 1); else unsetenv("BS_HOME");
    }
}


static void write_big_test_file(const char *path, const char *tag, size_t n_lines) {
    Buf b; buf_init(&b);
    for (size_t i = 0; i < n_lines; i++)
        buf_printf(&b, "%s_line_%04zu: deterministic payload content for compaction liveness test.\n", tag, i);
    CHECK(write_atomic(path, b.data, b.len, 0644) == 0);
    buf_free(&b);
}

static void test_liveness_governor_and_dov_ps(void) {
    /* (d) C1 floor-vs-threshold guard & C3 unified token estimator */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        AgentSession s = {0}; s.cfg = cfg;
        /* Degenerate low threshold clamped up to floor + BS_COMPACT_MIN_HEADROOM */
        s.prompt_floor_tokens = 10000U;
        s.cfg.compact_threshold = 5000U;
        CHECK(bs_agent_compact_trigger_tokens(&s, 262144U) == 10000U + BS_COMPACT_MIN_HEADROOM);
        s.prompt_floor_tokens = 8000U;
        s.cfg.compact_threshold = 1U; /* 1% of 262144 = 2621 < 8000 + 4096 */
        CHECK(bs_agent_compact_trigger_tokens(&s, 262144U) == 8000U + BS_COMPACT_MIN_HEADROOM);
        /* Degenerate floor leaving insufficient headroom inside cw-8192 is rejected (0) */
        s.prompt_floor_tokens = 252000U;
        s.cfg.compact_threshold = 250000U;
        CHECK(bs_agent_compact_trigger_tokens(&s, 262144U) == 0U);
        /* Small window C1 check */
        s.prompt_floor_tokens = 7000U;
        s.cfg.compact_threshold = 2000U;
        CHECK(bs_agent_compact_trigger_tokens(&s, 8192U) == 0U);
        s.prompt_floor_tokens = 2000U;
        CHECK(bs_agent_compact_trigger_tokens(&s, 8192U) == 4048U);

        /* C3 consistent estimator across pre- and post-compaction */
        char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "c3_wd"); ensure_dir_p(wd, 0755);
        AgentSession cs;
        cfg.compact_threshold = 250000U;
        CHECK(agent_start(&cs, &cfg, wd, NULL, false, true) == 0);
        snprintf(cs.active_base_url, sizeof(cs.active_base_url), "http://127.0.0.1:9/v1");
        cs.prompt_floor_tokens = 2000U;
        for (int i = 0; i < 8; i++) {
            Buf m; buf_init(&m);
            buf_printf(&m, "{\"role\":\"user\",\"content\":\"msg_%d ", i);
            for (int k = 0; k < 40; k++) buf_puts(&m, "0123456789abcdef0123456789abcdef");
            buf_puts(&m, "\"}");
            bs_agent_history_push_take(&cs, &m);
        }
        size_t pre_est = cs.prompt_floor_tokens + bs_agent_estimate_history_tokens(&cs);
        CHECK(bs_agent_current_tokens(&cs) == pre_est && pre_est > 4000U);
        cs.last_stats.prompt_tokens = (uint64_t)(pre_est * 2U); /* 2x tokenizer density */
        CHECK(bs_agent_current_tokens(&cs) == pre_est * 2U);
        CHECK(agent_compact(&cs) == 0);
        size_t post_est = cs.prompt_floor_tokens + bs_agent_estimate_history_tokens(&cs);
        size_t post_cur = bs_agent_current_tokens(&cs);
        /* Same estimator: includes floor AND preserves observed density scaling */
        CHECK(post_est >= cs.prompt_floor_tokens && post_cur >= post_est);
        CHECK(post_cur >= (post_est * 2U) - 2U && post_cur <= (post_est * 2U) + 2U);
        /* Compaction shrinkage must NEVER reset L or Q */
        CHECK(cs.liveness.compact_epoch == 1 && cs.liveness.last_progress_epoch == 0 && cs.liveness.consec_compactions == 1);
        agent_shutdown(&cs);
        config_free(&cfg);
    }

    /* (b) Q >= 9 consecutive compactions without intervening agent turn + C4 reset-graph rules */
    {
        char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "q9_wd"); ensure_dir_p(wd, 0755);
        BsConfig cfg; config_init_defaults(&cfg);
        AgentSession s;
        CHECK(agent_start(&s, &cfg, wd, NULL, false, true) == 0);
        snprintf(s.active_base_url, sizeof(s.active_base_url), "http://127.0.0.1:9/v1");
        for (int i = 0; i < 9; i++) {
            char m[128]; snprintf(m, sizeof(m), "{\"role\":\"%s\",\"content\":\"turn %d\"}", (i & 1) ? "assistant" : "user", i);
            bs_agent_history_push(&s, m);
        }
        /* Consecutive compactions 1..8 succeed with E=1, Q=1..8; compaction 9 halts at Q >= 9 */
        for (uint32_t q = 1; q <= 8; q++) {
            CHECK(agent_compact(&s) == 0);
            CHECK(s.liveness.compact_epoch == 1 && s.liveness.consec_compactions == q && !s.liveness.tripped);
        }
        CHECK(agent_compact(&s) == BS_COMPACT_LIVELOCK);
        CHECK(s.liveness.tripped && s.liveness.consec_compactions == BS_LIVENESS_Q_MAX);
        CHECK(strstr(s.last_err, "Compaction livelock stopped (C4)") != NULL);
        CHECK(strstr(s.last_err, "9 consecutive compactions") != NULL);

        /* LLM_COMPACTION_LIVELOCK is non-retryable */
        LlmErrorCode fc = LLM_COMPACTION_LIVELOCK; char ferr[128] = "livelock"; bool cr = false;
        CHECK(!bs_agent_recover_llm_error(&s, &fc, ferr, sizeof(ferr), 1, 0, &cr));
        CHECK_STR(llm_error_code_str(LLM_COMPACTION_LIVELOCK), "COMPACTION_LIVELOCK");

        /* Direct unit checks of C4 reset-graph rules */
        bs_agent_liveness_free(&s);
        s.liveness.compact_epoch = 2; s.liveness.last_progress_epoch = 0; s.liveness.consec_compactions = 2;
        /* Plain assistant step NEVER resets L or Q */
        bs_agent_liveness_on_step(&s);
        CHECK(s.liveness.last_progress_epoch == 0 && s.liveness.consec_compactions == 2);
        /* Short (<64 char) read NEVER resets L or Q */
        CHECK(!bs_agent_liveness_record_tool(&s, "id_short", "read", "{\"path\":\"x\"}", "short line\n", 11, 0));
        CHECK(s.liveness.last_progress_epoch == 0 && s.liveness.consec_compactions == 2);
        /* Novel >=64 chars & >=10% novel lines with new call ID DOES reset L=E and Q=0 */
        const char *nov = "line_alpha_0123456789_0123456789\nline_beta_0123456789_0123456789_extra\n";
        CHECK(bs_agent_liveness_record_tool(&s, "id_nov1", "read", "{\"path\":\"a\"}", nov, strlen(nov), 0));
        CHECK(s.liveness.last_progress_epoch == 2 && s.liveness.consec_compactions == 0);
        /* Re-reading identical content with a new call ID NEVER resets L or Q */
        s.liveness.compact_epoch = 4; s.liveness.consec_compactions = 2;
        CHECK(!bs_agent_liveness_record_tool(&s, "id_nov2", "read", "{\"path\":\"a\"}", nov, strlen(nov), 0));
        CHECK(s.liveness.last_progress_epoch == 2 && s.liveness.consec_compactions == 2);
        /* Reusing an already-seen call ID with brand new content NEVER resets L or Q */
        const char *nov2 = "brand_new_content_0123456789_0123456789_0123456789_0123456789_0123456789\n";
        CHECK(!bs_agent_liveness_record_tool(&s, "id_nov1", "read", "{\"path\":\"b\"}", nov2, strlen(nov2), 0));
        CHECK(s.liveness.last_progress_epoch == 2 && s.liveness.consec_compactions == 2);
        /* <10% novel lines (1 novel line out of 12 total lines, >=64 chars) NEVER resets L or Q */
        Buf partial; buf_init(&partial);
        for (int k = 0; k < 11; k++) buf_puts(&partial, "line_alpha_0123456789_0123456789\n");
        buf_puts(&partial, "unique_tail_line_0123456789_0123456789_0123456789_0123456789_0123456789\n");
        CHECK(!bs_agent_liveness_record_tool(&s, "id_part", "read", "{\"path\":\"p\"}", partial.data, partial.len, 0));
        CHECK(s.liveness.last_progress_epoch == 2 && s.liveness.consec_compactions == 2);
        buf_free(&partial);
        /* Failing write (rc != 0, short err) NEVER resets L or Q */
        CHECK(!bs_agent_liveness_record_tool(&s, "id_wfail", "write", "{\"path\":\"w.txt\",\"content\":\"hi\"}", "denied", 6, -1));
        CHECK(s.liveness.last_progress_epoch == 2 && s.liveness.consec_compactions == 2);
        /* Successful novel write DOES reset L=E, Q=0; identical repeat write does NOT */
        CHECK(bs_agent_liveness_record_tool(&s, "id_wok1", "write", "{\"path\":\"w.txt\",\"content\":\"hi\"}", "ok", 2, 0));
        CHECK(s.liveness.last_progress_epoch == 4 && s.liveness.consec_compactions == 0);
        s.liveness.compact_epoch = 6; s.liveness.consec_compactions = 2;
        CHECK(!bs_agent_liveness_record_tool(&s, "id_wok2", "write", "{\"path\":\"w.txt\",\"content\":\"hi\"}", "ok", 2, 0));
        CHECK(s.liveness.last_progress_epoch == 4 && s.liveness.consec_compactions == 2);
        agent_shutdown(&s); config_free(&cfg);
    }

    /* (a) End-to-end C4 livelock trigger at E - L >= 3 on alternating repeated reads + compactions */
    {
        char wd[PATH_MAX], fa[PATH_MAX], fb[PATH_MAX];
        join_path(wd, sizeof(wd), g_root, "c4_livelock_wd"); ensure_dir_p(wd, 0755);
        join_path(fa, sizeof(fa), wd, "big_a.txt"); write_big_test_file(fa, "FILE_A", 360);
        join_path(fb, sizeof(fb), wd, "big_b.txt"); write_big_test_file(fb, "FILE_B", 360);

        static const char k_ra0[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"lv_c0\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_rb1[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"lv_c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big_b.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_ra2[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"lv_c2\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_sum[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"Goal: inspect files. Next: continue.\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_rb3[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"lv_c3\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big_b.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_ra4[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"lv_c4\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"big_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        /* Steps: c0(novel), c1(novel), c2(dup) -> compact#1(E=1,sum), c3(dup) -> compact#2(E=2,sum), c4(dup) -> compact#3(E=3,HALT!) */
        const char *resps[8] = { k_ra0, k_rb1, k_ra2, k_sum, k_rb3, k_sum, k_ra4, k_sum };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, resps, 8));
        if (srv.listen_fd >= 0) {
            AgentSession s; v223_setup_mock_session(&s, wd, srv.port);
            s.cfg.compact_threshold = 5000U;
            s.cfg.max_steps = 0;
            Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
            int rc = agent_run_turn(&s, "Inspect big_a and big_b", NULL, 0, &out, &code);
            CHECK(rc != 0 && code == LLM_COMPACTION_LIVELOCK);
            CHECK(s.liveness.tripped && s.liveness.compact_epoch == 3 && s.liveness.last_progress_epoch == 0);
            CHECK(strstr(s.last_err, "Compaction livelock stopped (C4)") != NULL);
            CHECK(strstr(s.last_err, "3 compaction epochs") != NULL);
            CHECK(srv.post_count == 7); /* halted BEFORE wasting a 3rd summarizer call */
            CHECK(bs_agent_active_sub_count(&s) == 0);
            buf_free(&out);
            mock_seq_join(&srv); agent_shutdown(&s); mock_seq_free(&srv); http_pool_clear();
        }
    }

    /* (c) Proposition 6.2: ZERO interference when novel reads or new writes occur every <= 2 epochs */
    {
        char wd[PATH_MAX], fa[PATH_MAX], fb[PATH_MAX], fc[PATH_MAX], fw[PATH_MAX];
        join_path(wd, sizeof(wd), g_root, "c4_no_interf_wd"); ensure_dir_p(wd, 0755);
        join_path(fa, sizeof(fa), wd, "prog_a.txt"); write_big_test_file(fa, "PROG_A", 360);
        join_path(fb, sizeof(fb), wd, "prog_b.txt"); write_big_test_file(fb, "PROG_B", 360);
        join_path(fc, sizeof(fc), wd, "prog_c.txt"); write_big_test_file(fc, "PROG_C", 360);
        join_path(fw, sizeof(fw), wd, "out_verified.txt"); unlink(fw);

        static const char k_pa0[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c0\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_pb1[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c1\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_b.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_pa2[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c2\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_sum[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"Summary ok.\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_pb3[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c3\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_b.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_pc4[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c4\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_c.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_pa5[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c5\",\"type\":\"function\",\"function\":{\"name\":\"read\",\"arguments\":\"{\\\"path\\\":\\\"prog_a.txt\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_wr6[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"tool_calls\":[{\"index\":0,\"id\":\"ni_c6\",\"type\":\"function\",\"function\":{\"name\":\"write\",\"arguments\":\"{\\\"path\\\":\\\"out_verified.txt\\\",\\\"content\\\":\\\"verified result\\\\n\\\"}\"}}]},\"finish_reason\":\"tool_calls\"}]}\n\n"
            "data: [DONE]\n\n";
        static const char k_fin[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"zero interference complete\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        /*
         * Trace across 5 compaction epochs:
         * 0: read A (novel, L=0), 1: read B (novel, L=0), 2: read A (dup)
         * -> compact#1 (E=1, L=0, sum)
         * 3: read B (dup) -> compact#2 (E=2, L=0, sum)
         * 4: read C (NOVEL -> L=2, Q=0!) -> compact#3 (E=3, L=2, sum)
         * 5: read A (dup) -> compact#4 (E=4, L=2, sum)
         * 6: write out_verified.txt (NEW WRITE -> L=4, Q=0!) -> compact#5 (E=5, L=4, sum)
         * 7: final reply -> rc=0!
         */
        const char *resps[13] = {
            k_pa0, k_pb1, k_pa2, k_sum, k_pb3, k_sum, k_pc4, k_sum, k_pa5, k_sum, k_wr6, k_sum, k_fin
        };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, resps, 13));
        if (srv.listen_fd >= 0) {
            AgentSession s; v223_setup_mock_session(&s, wd, srv.port);
            s.cfg.compact_threshold = 5000U;
            s.cfg.max_steps = 0;
            s.tctx.mode = MODE_ALWAYS_APPROVE;
            Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
            int rc = agent_run_turn(&s, "Process files and write output", NULL, 0, &out, &code);
            CHECK(rc == 0 && code == LLM_OK);
            CHECK(HAS_STR(out, "zero interference complete"));
            CHECK(!s.liveness.tripped && s.liveness.compact_epoch >= 4 && s.liveness.last_progress_epoch >= 4);
            struct stat st; CHECK(stat(fw, &st) == 0 && st.st_size > 0);
            buf_free(&out);
            mock_seq_join(&srv); agent_shutdown(&s); mock_seq_free(&srv); http_pool_clear();
        }
    }

    /* (e) DOV+PS lean subagent directive presence, no nesting duplication & token-floor budget */
    {
        const char *dov = bs_agent_subagent_dov_rules();
        CHECK(dov != NULL && strlen(dov) <= 320U); /* <= ~80 tokens: ultra-lean for C1 floor */
        CHECK(strstr(dov, "DOV+PS:") != NULL);
        CHECK(strstr(dov, "Single-writer") != NULL);
        CHECK(strstr(dov, "DIAGNOSIS") != NULL && strstr(dov, "REPORT") != NULL);
        CHECK(strstr(dov, "Stop once verified") != NULL);

        char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "dov_sub_wd"); ensure_dir_p(wd, 0755);
        BsPaths paths; bs_paths_get(&paths);
        Buf saved_cfg; buf_init(&saved_cfg);
        bool had_cfg = (read_file_buf(paths.config_file, 1 << 20, &saved_cfg) == 0);

        static const char k_sub_ok[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"DIAGNOSIS: src/foo.c:12 verified ok\"},\"finish_reason\":\"stop\"}]}\n\n"
            "data: [DONE]\n\n";
        const char *resps[2] = { k_sub_ok, k_sub_ok };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, resps, 2));
        if (srv.listen_fd >= 0) {
            Buf mcfg; buf_init(&mcfg);
            buf_printf(&mcfg,
                       "{\"provider\":\"mockloc\",\"model\":\"mock-model\",\"fallbackModels\":[],"
                       "\"compactThreshold\":0,\"maxAgents\":4,\"team\":true,\"updateCheck\":false,"
                       "\"providers\":{\"mockloc\":{\"baseURL\":\"http://127.0.0.1:%u/v1\","
                       "\"noKey\":true,\"api\":\"openai\",\"models\":[\"mock-model\"]}}}\n",
                       (unsigned)srv.port);
            CHECK(write_atomic(paths.config_file, mcfg.data, mcfg.len, 0600) == 0);
            buf_free(&mcfg);

            AgentSession ps;
            CHECK(agent_start(&ps, NULL, wd, NULL, false, true) == 0);
            Buf out; buf_init(&out);
            CHECK(bs_agent_run_subagent_one(&ps, "dov_1", "{\"task\":\"Verify foo.c\"}", &out) == 0);
            CHECK(HAS_STR(out, "DIAGNOSIS: src/foo.c:12 verified ok"));
            CHECK(srv.captured_reqs.data && strstr(srv.captured_reqs.data, "DOV+PS:") != NULL);
            CHECK(strstr(srv.captured_reqs.data, "Single-writer") != NULL);

            /* Nested subagent inheriting DOV+PS extra_rules must not duplicate directive */
            ps.extra_rules = bs_strdup(dov);
            size_t prev_len = srv.captured_reqs.len;
            buf_clear(&out);
            CHECK(bs_agent_run_subagent_one(&ps, "dov_2", "{\"task\":\"Verify bar.c\"}", &out) == 0);
            const char *req2 = srv.captured_reqs.data + prev_len;
            const char *first_occ = strstr(req2, "DOV+PS:");
            CHECK(first_occ != NULL && strstr(first_occ + 7, "DOV+PS:") == NULL);

            buf_free(&out);
            agent_shutdown(&ps);
            mock_seq_join(&srv); mock_seq_free(&srv); http_pool_clear();
        }
        if (had_cfg) write_atomic(paths.config_file, saved_cfg.data, saved_cfg.len, 0600);
        else unlink(paths.config_file);
        buf_free(&saved_cfg);
    }

    /* (f) OpenAI SSE usage.dory_routed_loops extraction + CLI --output-format stream-json & validation */
    {
        char wd[PATH_MAX]; join_path(wd, sizeof(wd), g_root, "dory_fmt_wd"); ensure_dir_p(wd, 0755);
        static const char k_dory_sse[] =
            "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
            "data: {\"choices\":[{\"delta\":{\"content\":\"dory ok\"},\"finish_reason\":null}]}\n\n"
            "data: {\"choices\":[{\"delta\":{},\"finish_reason\":\"stop\"}],\"usage\":{\"prompt_tokens\":120,\"completion_tokens\":18,\"dory_routed_loops\":4}}\n\n"
            "data: [DONE]\n\n";
        const char *resps[3] = { k_dory_sse, k_dory_sse, k_dory_sse };
        MockSeqSrv srv; CHECK(mock_seq_start(&srv, resps, 3));
        if (srv.listen_fd >= 0) {
            AgentSession s; v223_setup_mock_session(&s, wd, srv.port);
            Buf out; buf_init(&out); LlmErrorCode ec = LLM_OK;
            CHECK(agent_run_turn(&s, "check dory usage", NULL, 0, &out, &ec) == 0 && ec == LLM_OK);
            CHECK(s.last_stats.has_stats && s.last_stats.dory_routed_loops == 4U);
            buf_free(&out); agent_shutdown(&s);

            if (access("./build/bscode", X_OK) == 0) {
                BsPaths paths; bs_paths_get(&paths);
                Buf saved_cfg; buf_init(&saved_cfg);
                bool had_cfg = (read_file_buf(paths.config_file, 1 << 20, &saved_cfg) == 0);
                Buf mcfg; buf_init(&mcfg);
                buf_printf(&mcfg,
                           "{\"provider\":\"mockloc\",\"model\":\"mock-model\",\"fallbackModels\":[],"
                           "\"compactThreshold\":0,\"updateCheck\":false,\"noMcp\":true,"
                           "\"providers\":{\"mockloc\":{\"baseURL\":\"http://127.0.0.1:%u/v1\","
                           "\"noKey\":true,\"api\":\"openai\",\"models\":[\"mock-model\"]}}}\n",
                           (unsigned)srv.port);
                CHECK(write_atomic(paths.config_file, mcfg.data, mcfg.len, 0600) == 0);
                buf_free(&mcfg);

                /* 1. Unknown --output-format fails fast with exit code 2 + stderr message */
                {
                    char *av[] = { "/bin/sh", "-c", "./build/bscode -p --local --no-session --no-mcp --output-format bogus hi; echo EXIT=$?", NULL };
                    Buf ob, eb; buf_init(&ob); buf_init(&eb);
                    int crc = peers_run_proc_io(av, NULL, 0, 5000, &ob, &eb);
                    CHECK(crc == 0 && HAS_STR(ob, "EXIT=2"));
                    CHECK(HAS_STR(eb, "unknown --output-format bogus"));
                    buf_free(&ob); buf_free(&eb);
                }
                /* 2. --output-format stream-json aliases streaming-json & surfaces dory_routed_loops */
                {
                    char *av[] = { "./build/bscode", "-C", wd, "-p", "--local", "--no-session", "--no-mcp", "--output-format", "stream-json", "hi", NULL };
                    Buf ob, eb; buf_init(&ob); buf_init(&eb);
                    int crc = peers_run_proc_io(av, NULL, 0, 5000, &ob, &eb);
                    CHECK(crc == 0);
                    CHECK(HAS_STR(ob, "\"type\":\"delta\"") && HAS_STR(ob, "dory ok"));
                    CHECK(HAS_STR(ob, "\"type\":\"stats\"") && HAS_STR(ob, "\"dory_routed_loops\":4"));
                    CHECK(HAS_STR(ob, "\"type\":\"turn_done\",\"ok\":true"));
                    buf_free(&ob); buf_free(&eb);
                }
                /* 3. --output-format json also surfaces dory_routed_loops in stats */
                {
                    char *av[] = { "./build/bscode", "-C", wd, "-p", "--local", "--no-session", "--no-mcp", "--output-format", "json", "hi", NULL };
                    Buf ob, eb; buf_init(&ob); buf_init(&eb);
                    int crc = peers_run_proc_io(av, NULL, 0, 5000, &ob, &eb);
                    CHECK(crc == 0);
                    CHECK(HAS_STR(ob, "\"dory_routed_loops\":4"));
                    buf_free(&ob); buf_free(&eb);
                }
                if (had_cfg) write_atomic(paths.config_file, saved_cfg.data, saved_cfg.len, 0600);
                else unlink(paths.config_file);
                buf_free(&saved_cfg);
            }
            mock_seq_join(&srv); mock_seq_free(&srv); http_pool_clear();
        }
    }
}

static void test_v250_standalone_storage(void) {
    char saved_home[PATH_MAX] = "", saved_bs[PATH_MAX] = "", saved_ss[PATH_MAX] = "";
    const char *eh = getenv("HOME"), *eb = getenv("BS_HOME"), *es = getenv("BS_SESSION_STORE");
    if (eh) snprintf(saved_home, sizeof(saved_home), "%s", eh);
    if (eb) snprintf(saved_bs, sizeof(saved_bs), "%s", eb);
    if (es) snprintf(saved_ss, sizeof(saved_ss), "%s", es);

    char iso_home[PATH_MAX], dsh_dir[PATH_MAX], dsh_cred[PATH_MAX], want_sess[PATH_MAX], got_sess[PATH_MAX];
    join_path(iso_home, sizeof(iso_home), g_root, "v250_home");
    join_path(dsh_dir, sizeof(dsh_dir), iso_home, ".dsh");
    join_path(dsh_cred, sizeof(dsh_cred), dsh_dir, ".credentials.yaml");
    join_path(want_sess, sizeof(want_sess), iso_home, ".bs/sessions");
    CHECK(ensure_dir_p(dsh_dir, 0700) == 0);
    const char *yaml = "refs:\n  OPENROUTER_API_KEY: dsh-leaked-secret-key\n";
    CHECK(write_atomic(dsh_cred, yaml, strlen(yaml), 0600) == 0);

    setenv("HOME", iso_home, 1);
    unsetenv("BS_HOME");
    unsetenv("BS_SESSION_STORE");
    unsetenv("OPENROUTER_API_KEY");
    unsetenv("BS_OPENROUTER_API_KEY");

    /* 1. sessions_root() defaults to ~/.bs/sessions, never ~/.dsh/sessions */
    sessions_root(got_sess, sizeof(got_sess));
    CHECK_STR(got_sess, want_sess);
    CHECK(strstr(got_sess, ".dsh") == NULL);

    /* 2. get_api_key() never reads ~/.dsh/.credentials.yaml and reads ~/.bs/keys.json */
    char *k_none = get_api_key(NULL, "openrouter");
    CHECK(k_none == NULL);
    free(k_none);
    CHECK(save_api_key("openrouter", "bs-own-key-123") == 0);
    char *k_bs = get_api_key(NULL, "openrouter");
    CHECK(k_bs != NULL && !strcmp(k_bs, "bs-own-key-123"));
    free(k_bs);

    /* 3. bs_ensure_home creates ~/.bs/sessions and does not create ~/.bs/harness */
    bs_ensure_home();
    struct stat st;
    char harness_dir[PATH_MAX];
    join_path(harness_dir, sizeof(harness_dir), iso_home, ".bs/harness");
    CHECK(stat(want_sess, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(stat(harness_dir, &st) != 0);

    /* 4. ~/.bs/sessions is hidden by hidden_paths_build */
    HiddenPaths hp;
    hidden_paths_build(g_root, &hp);
    char sess_file[PATH_MAX];
    join_path(sess_file, sizeof(sess_file), want_sess, "proj/s1/session.v4.jsonl.zstd");
    CHECK(hidden_paths_match(&hp, sess_file));
    hidden_paths_free(&hp);

    /* 5. disk usage report lists ~/.bs/sessions and has no .dsh path */
    Buf du; buf_init(&du);
    bs_disk_usage_report(true, &du);
    CHECK(HAS_STR(du, want_sess) && !HAS_STR(du, ".dsh"));
    buf_free(&du);

    if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
    if (saved_bs[0]) setenv("BS_HOME", saved_bs, 1); else unsetenv("BS_HOME");
    if (saved_ss[0]) setenv("BS_SESSION_STORE", saved_ss, 1); else unsetenv("BS_SESSION_STORE");
}

typedef struct {
    Buf thinking, delta, tool_start, tool_end, status, error;
    LiveStats last_stats;
    bool saw_stats;
    volatile sig_atomic_t *cancel;
} HEvCap;

static void h_capture_ev_cb(const AgentUiEvent *ev, void *ctx) {
    HEvCap *c = (HEvCap *)ctx;
    if (!ev || !ev->kind || !c) return;
    if (!strcmp(ev->kind, "thinking") && ev->text) buf_puts(&c->thinking, ev->text);
    else if (!strcmp(ev->kind, "delta") && ev->text) {
        buf_puts(&c->delta, ev->text);
        if (c->cancel && strstr(ev->text, "CANCEL_NOW"))
            __atomic_store_n(c->cancel, 1, __ATOMIC_RELEASE);
    } else if (!strcmp(ev->kind, "tool_start")) {
        buf_printf(&c->tool_start, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "tool_end")) {
        buf_printf(&c->tool_end, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "status") && ev->text) {
        buf_printf(&c->status, "%s\n", ev->text);
    } else if (!strcmp(ev->kind, "error") && ev->text) {
        buf_printf(&c->error, "%s\n", ev->text);
    } else if (!strcmp(ev->kind, "stats") && ev->stats) {
        c->last_stats = *ev->stats;
        c->saw_stats = true;
    }
}

static void h_ev_init(HEvCap *c, volatile sig_atomic_t *cancel) {
    memset(c, 0, sizeof(*c));
    buf_init(&c->thinking); buf_init(&c->delta);
    buf_init(&c->tool_start); buf_init(&c->tool_end);
    buf_init(&c->status); buf_init(&c->error);
    c->cancel = cancel;
}

static void h_ev_reset(HEvCap *c) {
    buf_clear(&c->thinking); buf_clear(&c->delta);
    buf_clear(&c->tool_start); buf_clear(&c->tool_end);
    buf_clear(&c->status); buf_clear(&c->error);
    memset(&c->last_stats, 0, sizeof(c->last_stats));
    c->saw_stats = false;
}

static void h_ev_free(HEvCap *c) {
    buf_free(&c->thinking); buf_free(&c->delta);
    buf_free(&c->tool_start); buf_free(&c->tool_end);
    buf_free(&c->status); buf_free(&c->error);
}

typedef struct {
    ApprovalDecision decisions[8];
    size_t n_decisions, calls;
    Buf seen_tools, seen_summaries;
} HApproveCap;

static ApprovalDecision h_approve_cb(const ApprovalRequest *req, void *ctx) {
    HApproveCap *ac = (HApproveCap *)ctx;
    ApprovalDecision dec = APPROVE_ONCE;
    if (ac) {
        if (ac->calls < ac->n_decisions) dec = ac->decisions[ac->calls];
        ac->calls++;
        buf_printf(&ac->seen_tools, "%s\n", (req && req->tool) ? req->tool : "");
        buf_printf(&ac->seen_summaries, "%s\n", (req && req->summary) ? req->summary : "");
    }
    return dec;
}

static void h_add_custom(BsConfig *cfg, const char *name, const char *proto, const char *cmd,
                         const char *desc, const char *const *args, size_t n_args,
                         const char *env_k, const char *env_v) {
    cfg->harnesses = (HarnessConfig *)realloc(cfg->harnesses, (cfg->n_harnesses + 1) * sizeof(HarnessConfig));
    HarnessConfig *h = &cfg->harnesses[cfg->n_harnesses++];
    memset(h, 0, sizeof(*h));
    h->name = bs_strdup(name);
    h->protocol = bs_strdup(proto);
    h->command = cmd ? bs_strdup(cmd) : NULL;
    h->description = desc ? bs_strdup(desc) : NULL;
    if (n_args && args) {
        h->args = (char **)calloc(n_args, sizeof(char *));
        for (size_t i = 0; i < n_args; i++) h->args[i] = bs_strdup(args[i]);
        h->n_args = n_args;
    }
    if (env_k && env_v) {
        h->env = (HttpHeader *)calloc(1, sizeof(HttpHeader));
        h->env[0].name = bs_strdup(env_k);
        h->env[0].value = bs_strdup(env_v);
        h->n_env = 1;
    }
}

static pid_t h_parse_pid(const char *s, const char *key) {
    if (!s || !key) return -1;
    const char *p = strstr(s, key);
    if (!p) return -1;
    return (pid_t)strtol(p + strlen(key), NULL, 10);
}

static bool h_pid_gone(pid_t pid) {
    if (pid <= 0) return false;
    return kill(pid, 0) != 0 && errno == ESRCH;
}

static bool h_read_session_plain(const char *path, Buf *out) {
    Buf raw; buf_init(&raw);
    if (read_file_buf(path, 4U * 1024U * 1024U, &raw) != 0 || !raw.len) {
        buf_free(&raw);
        return false;
    }
    buf_clear(out);
    int rc = zstd_decompress_all(raw.data, raw.len, out);
    buf_free(&raw);
    return rc == 0;
}

static void test_harnesses_suite(void) {
    char saved_home[PATH_MAX] = "", saved_bs[PATH_MAX] = "", saved_h[128] = "";
    const char *eh = getenv("HOME"), *eb = getenv("BS_HOME"), *ehar = getenv("BS_HARNESS");
    if (eh) snprintf(saved_home, sizeof(saved_home), "%s", eh);
    if (eb) snprintf(saved_bs, sizeof(saved_bs), "%s", eb);
    if (ehar) snprintf(saved_h, sizeof(saved_h), "%s", ehar);

    char tdir[PATH_MAX], iso_home[PATH_MAX], iso_bs[PATH_MAX], proj[PATH_MAX], proj_bs[PATH_MAX];
    join_path(tdir, sizeof(tdir), g_root, "harness_suite");
    join_path(iso_home, sizeof(iso_home), tdir, "home");
    join_path(iso_bs, sizeof(iso_bs), tdir, "bshome");
    join_path(proj, sizeof(proj), tdir, "proj");
    join_path(proj_bs, sizeof(proj_bs), proj, ".bs");
    CHECK(ensure_dir_p(iso_home, 0700) == 0);
    CHECK(ensure_dir_p(iso_bs, 0700) == 0);
    CHECK(ensure_dir_p(proj_bs, 0755) == 0);
    setenv("HOME", iso_home, 1);
    setenv("BS_HOME", iso_bs, 1);
    unsetenv("BS_HARNESS");

    /* 1. Config pinning, project blocking, user round-trip, removal & BS_HARNESS env */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        CHECK_STR(cfg.harness, "native");

        Buf err; buf_init(&err);
        const char *nat_aliases[] = { "bs", "bscode", "default", "native" };
        for (size_t i = 0; i < 4; i++) {
            buf_clear(&err);
            CHECK(setting_apply(&cfg, "harness", nat_aliases[i], false, &err) == 0);
            CHECK_STR(cfg.harness, "native");
        }
        const char *builtins[] = { "pi", "oppi", "omp", "codex" };
        for (size_t i = 0; i < 4; i++) {
            buf_clear(&err);
            CHECK(setting_apply(&cfg, "harness", builtins[i], false, &err) == 0);
            CHECK_STR(cfg.harness, builtins[i]);
        }
        buf_clear(&err);
        CHECK(setting_apply(&cfg, "harness", "bogus", false, &err) != 0);
        CHECK(HAS_STR(err, "unknown harness"));

        /* harness IS allowed in project config */
        buf_clear(&err);
        CHECK(setting_apply(&cfg, "harness", "pi", true, &err) == 0);
        CHECK_STR(cfg.harness, "pi");
        buf_free(&err);
        config_free(&cfg);

        /* Project JSON sets harness, ignores harnesses */
        char pcfg_path[PATH_MAX]; join_path(pcfg_path, sizeof(pcfg_path), proj_bs, "config.json");
        const char *pjson =
            "{\"harness\":\"codex\",\"harnesses\":{\"evil\":{\"protocol\":\"pi-rpc\",\"command\":\"/bin/sh\"}}}\n";
        CHECK(write_atomic(pcfg_path, pjson, strlen(pjson), 0600) == 0);
        BsConfig pcfg; config_load(&pcfg, proj, true);
        CHECK_STR(pcfg.harness, "codex");
        CHECK(pcfg.n_harnesses == 0);
        CHECK(harness_find(&pcfg, "evil") == NULL);

        /* BS_HARNESS overrides project config and sets harness_explicit */
        setenv("BS_HARNESS", "pi", 1);
        BsConfig ecfg; config_load(&ecfg, proj, true);
        CHECK_STR(ecfg.harness, "pi");
        CHECK(ecfg.harness_explicit);
        config_free(&ecfg);
        unsetenv("BS_HARNESS");

        /* User config round-trip with args, env, description */
        BsConfig ucfg; config_init_defaults(&ucfg);
        const char *cargs[] = { "--mode", "rpc" };
        h_add_custom(&ucfg, "my-custom", "pi-rpc", "/bin/echo", "custom harness", cargs, 2, "FOO", "bar");
        CHECK(config_save_user(&ucfg) == 0);

        /* config_save_project writes harness, actively blocks harnesses */
        (void)unlink(pcfg_path);
        h_add_custom(&pcfg, "blocked-proj", "pi-rpc", "/bin/echo", NULL, NULL, 0, NULL, NULL);
        CHECK(setting_apply(&pcfg, "harness", "pi", true, NULL) == 0);
        CHECK(config_save_project(&pcfg, proj) == 0);
        Buf praw; buf_init(&praw);
        CHECK(read_file_buf(pcfg_path, 65536, &praw) == 0);
        Arena pa; arena_init(&pa, 2048);
        Json *pj = json_parse(&pa, praw.data, praw.len, NULL, 0);
        CHECK(pj && pj->kind == J_OBJ);
        CHECK_STR(json_str(pj, "harness", ""), "pi");
        CHECK(json_get(pj, "harnesses") == NULL);
        arena_free(&pa); buf_free(&praw);
        config_free(&pcfg);
        config_free(&ucfg);

        BsConfig lcfg; config_load(&lcfg, proj, false);
        CHECK(lcfg.n_harnesses == 1);
        if (lcfg.n_harnesses == 1) {
            CHECK_STR(lcfg.harnesses[0].name, "my-custom");
            CHECK_STR(lcfg.harnesses[0].protocol, "pi-rpc");
            CHECK_STR(lcfg.harnesses[0].command, "/bin/echo");
            CHECK_STR(lcfg.harnesses[0].description, "custom harness");
            CHECK(lcfg.harnesses[0].n_args == 2);
            CHECK_STR(lcfg.harnesses[0].args[0], "--mode");
            CHECK_STR(lcfg.harnesses[0].args[1], "rpc");
            CHECK(lcfg.harnesses[0].n_env == 1);
            CHECK_STR(lcfg.harnesses[0].env[0].name, "FOO");
            CHECK_STR(lcfg.harnesses[0].env[0].value, "bar");
        }
        /* Removing last custom harness removes "harnesses" key from config.json */
        harness_cfg_free(lcfg.harnesses, lcfg.n_harnesses);
        lcfg.harnesses = NULL;
        lcfg.n_harnesses = 0;
        CHECK(config_save_user(&lcfg) == 0);
        config_free(&lcfg);

        BsPaths bp; bs_paths_get(&bp);
        Buf uraw; buf_init(&uraw);
        CHECK(read_file_buf(bp.config_file, 65536, &uraw) == 0);
        Arena ua; arena_init(&ua, 2048);
        Json *uj = json_parse(&ua, uraw.data, uraw.len, NULL, 0);
        CHECK(uj && uj->kind == J_OBJ && json_get(uj, "harnesses") == NULL);
        arena_free(&ua); buf_free(&uraw);
        (void)unlink(pcfg_path);
        (void)unlink(bp.config_file);
    }

    /* 2. BsProc buffered multi-line split, CRLF strip, U+2028/U+2029 intact, stderr tail, clean reap */
    {
        BsProc bp;
        const char *py_script =
            "import sys\n"
            "data = (\n"
            "    '{\"n\":1}\\r\\n'\n"
            "    '{\"n\":2,\"s\":\"a\\u2028b\\u2029c\"}\\n'\n"
            "    '{\"n\":3}\\r\\n'\n"
            ").encode('utf-8')\n"
            "sys.stdout.buffer.write(data)\n"
            "sys.stdout.buffer.flush()\n"
            "sys.stderr.write('stderr-sentinel-line\\n')\n"
            "sys.stderr.flush()\n";
        char *av[] = { "python3", "-c", (char *)py_script, NULL };
        CHECK(bs_proc_spawn(av, NULL, tdir, &bp) == 0);
        pid_t cpid = bp.pid;
        CHECK(cpid > 0);
        Buf line; buf_init(&line);
        Arena a; arena_init(&a, 1024);

        CHECK(bs_proc_read_line(&bp, 3000, NULL, &line) == 1);
        CHECK_STR(line.data, "{\"n\":1}");

        CHECK(bs_proc_read_line(&bp, 3000, NULL, &line) == 1);
        CHECK(HAS_STR(line, "\xe2\x80\xa8") && HAS_STR(line, "\xe2\x80\xa9"));
        Json *j2 = json_parse(&a, line.data, line.len, NULL, 0);
        CHECK(j2 && json_i64(j2, "n", 0) == 2);
        CHECK_STR(json_str(j2, "s", ""), "a\xe2\x80\xa8" "b\xe2\x80\xa9" "c");

        CHECK(bs_proc_read_line(&bp, 3000, NULL, &line) == 1);
        CHECK_STR(line.data, "{\"n\":3}");
        CHECK(bs_proc_read_line(&bp, 500, NULL, &line) == -1);

        bs_proc_close(&bp, 300);
        CHECK(bp.pid == -1 && bp.rbuf == NULL);
        CHECK(strstr(bp.stderr_tail, "stderr-sentinel-line") != NULL);
        CHECK(h_pid_gone(cpid));
        arena_free(&a); buf_free(&line);

        BsProc bad;
        char *bad_av[] = { "bscode-no-such-bin-xyz", NULL };
        char *bad_env[] = { "PATH=/nonexistent", NULL };
        CHECK(bs_proc_spawn(bad_av, bad_env, tdir, &bad) != 0);
        CHECK(strstr(bad.stderr_tail, "executable not found") != NULL);
    }

    /* Write mock pi-rpc and mock codex-rpc executable scripts */
    char mock_pi[PATH_MAX], mock_codex[PATH_MAX], pi_abort_log[PATH_MAX], cx_int_log[PATH_MAX];
    join_path(mock_pi, sizeof(mock_pi), tdir, "mock_pi.py");
    join_path(mock_codex, sizeof(mock_codex), tdir, "mock_codex.py");
    join_path(pi_abort_log, sizeof(pi_abort_log), tdir, "pi_abort.log");
    join_path(cx_int_log, sizeof(cx_int_log), tdir, "cx_int.log");

    static const char k_mock_pi_py[] =
        "#!/usr/bin/env python3\n"
        "import json, os, sys\n"
        "pid = os.getpid()\n"
        "compacts = 0\n"
        "def emit(obj):\n"
        "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
        "    sys.stdout.flush()\n"
        "while True:\n"
        "    raw = sys.stdin.readline()\n"
        "    if not raw:\n"
        "        break\n"
        "    raw = raw.strip()\n"
        "    if not raw:\n"
        "        continue\n"
        "    msg = json.loads(raw)\n"
        "    tp = msg.get('type')\n"
        "    rid = msg.get('id', '')\n"
        "    if tp == 'compact':\n"
        "        compacts += 1\n"
        "        emit({'type': 'response', 'id': rid, 'success': True})\n"
        "    elif tp == 'prompt':\n"
        "        p = msg.get('message', '')\n"
        "        emit({'type': 'response', 'id': rid, 'success': True})\n"
        "        if p == 'turn1-approve' or p == 'turn1-deny':\n"
        "            emit({'type': 'message_update', 'assistantMessageEvent': {'type': 'thinking_delta', 'delta': 'pi-think-1'}})\n"
        "            emit({'type': 'tool_execution_start', 'toolName': 'bash', 'args': {'command': 'echo hi'}})\n"
        "            emit({'type': 'extension_ui_request', 'id': 'ui-1', 'method': 'confirm', 'title': 'confirm run', 'message': 'run echo?'})\n"
        "            ui_resp = json.loads(sys.stdin.readline())\n"
        "            conf = ui_resp.get('confirmed')\n"
        "            assert ui_resp.get('type') == 'extension_ui_response' and ui_resp.get('id') == 'ui-1'\n"
        "            emit({'type': 'tool_execution_end', 'toolName': 'bash', 'isError': False, 'result': {'content': [{'type': 'text', 'text': 'tool-out-1'}]}})\n"
        "            txt = f'pi-t1 pid={pid} confirmed={conf} env={os.environ.get(\"PI_TEST_ENV\", \"\")}' if p == 'turn1-approve' else f'pi-deny confirmed={conf}'\n"
        "            emit({'type': 'message_update', 'assistantMessageEvent': {'type': 'text_delta', 'delta': txt}})\n"
        "            emit({'type': 'message_end', 'message': {'role': 'assistant', 'stopReason': 'stop', 'usage': {'input': 111, 'output': 22, 'cacheRead': 33}, 'content': [{'type': 'text', 'text': txt}]}})\n"
        "            emit({'type': 'agent_settled'})\n"
        "        elif p == 'turn2-reuse':\n"
        "            txt = f'pi-t2 pid={pid} compacts={compacts}'\n"
        "            emit({'type': 'message_update', 'assistantMessageEvent': {'type': 'text_delta', 'delta': txt}})\n"
        "            emit({'type': 'message_end', 'message': {'role': 'assistant', 'stopReason': 'stop', 'content': [{'type': 'text', 'text': txt}]}})\n"
        "            emit({'type': 'agent_settled'})\n"
        "        elif p == 'legacy-end':\n"
        "            emit({'type': 'message_update', 'assistantMessageEvent': {'type': 'text_delta', 'delta': 'legacy-ok'}})\n"
        "            emit({'type': 'message_end', 'message': {'role': 'assistant', 'stopReason': 'stop', 'content': [{'type': 'text', 'text': 'legacy-ok'}]}})\n"
        "            emit({'type': 'agent_end', 'willRetry': False})\n"
        "        elif p == 'cancel-me':\n"
        "            emit({'type': 'message_update', 'assistantMessageEvent': {'type': 'text_delta', 'delta': 'CANCEL_NOW'}})\n"
        "            while True:\n"
        "                sub = sys.stdin.readline()\n"
        "                if not sub:\n"
        "                    break\n"
        "                sm = json.loads(sub.strip())\n"
        "                if sm.get('type') == 'abort':\n"
        "                    lf = os.environ.get('PI_ABORT_LOG', '')\n"
        "                    if lf:\n"
        "                        open(lf, 'w').write('abort')\n"
        "                    emit({'type': 'agent_end', 'willRetry': False})\n"
        "                    break\n";
    CHECK(write_atomic(mock_pi, k_mock_pi_py, strlen(k_mock_pi_py), 0755) == 0);

    static const char k_mock_codex_py[] =
        "#!/usr/bin/env python3\n"
        "import json, os, sys\n"
        "pid = os.getpid()\n"
        "thread_id = f'thr-{pid}'\n"
        "turn_seq = 0\n"
        "compacts = 0\n"
        "init_order = []\n"
        "thread_params = {}\n"
        "def emit(obj):\n"
        "    assert 'jsonrpc' not in obj\n"
        "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
        "    sys.stdout.flush()\n"
        "while True:\n"
        "    raw = sys.stdin.readline()\n"
        "    if not raw:\n"
        "        break\n"
        "    raw = raw.strip()\n"
        "    if not raw:\n"
        "        continue\n"
        "    msg = json.loads(raw)\n"
        "    m = msg.get('method', '')\n"
        "    mid = msg.get('id')\n"
        "    params = msg.get('params') or {}\n"
        "    if m == 'initialize':\n"
        "        init_order.append('init')\n"
        "        emit({'id': mid, 'result': {'serverInfo': {'name': 'mock-codex'}}})\n"
        "    elif m == 'initialized':\n"
        "        init_order.append('initialized')\n"
        "    elif m == 'thread/start':\n"
        "        assert init_order == ['init', 'initialized'], f'bad init_order={init_order}'\n"
        "        thread_params = params\n"
        "        emit({'method': 'remoteControl/status/changed', 'params': {'status': 'connected'}})\n"
        "        emit({'id': mid, 'result': {'thread': {'id': thread_id}, 'model': 'mock-codex-m'}})\n"
        "    elif m == 'thread/compact/start':\n"
        "        assert params.get('threadId') == thread_id\n"
        "        compacts += 1\n"
        "        emit({'id': mid, 'result': {}})\n"
        "    elif m == 'turn/start':\n"
        "        assert params.get('threadId') == thread_id\n"
        "        turn_seq += 1\n"
        "        tid = f'turn-{turn_seq}'\n"
        "        emit({'id': mid, 'result': {'turn': {'id': tid}}})\n"
        "        prompt = params['input'][0]['text']\n"
        "        if prompt == 'codex-t1':\n"
        "            emit({'method': 'item/reasoning/textDelta', 'params': {'delta': 'cx-think-1'}})\n"
        "            emit({'method': 'item/started', 'params': {'item': {'type': 'commandExecution', 'command': 'ls -la'}}})\n"
        "            emit({'id': 'sr-cmd-1', 'method': 'item/commandExecution/requestApproval', 'params': {'command': 'ls -la', 'reason': 'inspect'}})\n"
        "            r1 = json.loads(sys.stdin.readline())\n"
        "            d1 = r1.get('result', {}).get('decision', '')\n"
        "            emit({'method': 'item/completed', 'params': {'item': {'type': 'commandExecution', 'status': 'completed', 'aggregatedOutput': 'file_a\\n'}}})\n"
        "            emit({'method': 'item/started', 'params': {'item': {'type': 'fileChange', 'changes': [{'path': 'foo.c'}]}}})\n"
        "            emit({'id': 'sr-fc-1', 'method': 'item/fileChange/requestApproval', 'params': {'grantRoot': '/tmp', 'reason': 'patch'}})\n"
        "            r2 = json.loads(sys.stdin.readline())\n"
        "            d2 = r2.get('result', {}).get('decision', '')\n"
        "            emit({'id': 'sr-cmd-2', 'method': 'item/commandExecution/requestApproval', 'params': {'command': 'rm x', 'reason': 'cleanup'}})\n"
        "            r3 = json.loads(sys.stdin.readline())\n"
        "            d3 = r3.get('result', {}).get('decision', '')\n"
        "            emit({'id': 'sr-unk-1', 'method': 'client/unsupportedPing', 'params': {}})\n"
        "            ru = json.loads(sys.stdin.readline())\n"
        "            unk = ru.get('error', {}).get('code', 0)\n"
        "            emit({'method': 'item/completed', 'params': {'item': {'type': 'fileChange', 'status': 'completed', 'changes': [{'path': 'foo.c'}]}}})\n"
        "            emit({'method': 'thread/tokenUsage/updated', 'params': {'tokenUsage': {'last': {'inputTokens': 210, 'outputTokens': 55, 'cachedInputTokens': 40}}}})\n"
        "            has_m = 'model' in thread_params\n"
        "            txt = f'cx-t1 pid={pid} thread={thread_id} d={d1},{d2},{d3} unk={unk} has_model={has_m} model={thread_params.get(\"model\", \"\")}'\n"
        "            emit({'method': 'item/agentMessage/delta', 'params': {'delta': txt}})\n"
        "            emit({'method': 'turn/completed', 'params': {'turn': {'id': tid, 'status': 'completed'}}})\n"
        "        elif prompt == 'codex-t2':\n"
        "            txt = f'cx-t2 pid={pid} thread={thread_id} compacts={compacts}'\n"
        "            emit({'method': 'item/agentMessage/delta', 'params': {'delta': txt}})\n"
        "            emit({'method': 'turn/completed', 'params': {'turn': {'id': tid, 'status': 'completed'}}})\n"
        "        elif prompt == 'codex-cancel':\n"
        "            emit({'method': 'item/agentMessage/delta', 'params': {'delta': 'CANCEL_NOW'}})\n"
        "            while True:\n"
        "                sub = sys.stdin.readline()\n"
        "                if not sub:\n"
        "                    break\n"
        "                sm = json.loads(sub.strip())\n"
        "                if sm.get('method') == 'turn/interrupt':\n"
        "                    sp = sm.get('params') or {}\n"
        "                    assert sp.get('threadId') == thread_id and sp.get('turnId') == tid\n"
        "                    lf = os.environ.get('CODEX_INT_LOG', '')\n"
        "                    if lf:\n"
        "                        open(lf, 'w').write('interrupt')\n"
        "                    emit({'id': sm.get('id'), 'result': {}})\n"
        "                    emit({'method': 'turn/completed', 'params': {'turn': {'id': tid, 'status': 'interrupted'}}})\n"
        "                    break\n";
    CHECK(write_atomic(mock_codex, k_mock_codex_py, strlen(k_mock_codex_py), 0755) == 0);
    setenv("PI_ABORT_LOG", pi_abort_log, 1);
    setenv("CODEX_INT_LOG", cx_int_log, 1);

    /* 3. Mock pi-rpc end-to-end C test */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        free(cfg.harness); cfg.harness = bs_strdup("mock-pi");
        free(cfg.mode); cfg.mode = bs_strdup("ask");
        cfg.no_mcp = true; cfg.update_check = false;
        h_add_custom(&cfg, "mock-pi", "pi-rpc", mock_pi, "mock pi", NULL, 0, "PI_TEST_ENV", "pi-ok");

        AgentSession s; memset(&s, 0, sizeof(s));
        CHECK(agent_start(&s, &cfg, tdir, NULL, false, false) == 0);
        CHECK_STR(s.harness, "mock-pi");
        volatile sig_atomic_t cancel = 0;
        HEvCap ev; h_ev_init(&ev, &cancel);
        HApproveCap app = {0};
        app.decisions[0] = APPROVE_ONCE; app.n_decisions = 1;
        buf_init(&app.seen_tools); buf_init(&app.seen_summaries);
        s.ev_cb = h_capture_ev_cb; s.ev_ctx = &ev;
        s.tctx.approve_cb = h_approve_cb; s.tctx.approve_ctx = &app;
        s.tctx.cancel_flag = &cancel;

        /* Turn 1: approved confirm, streaming thinking/delta/tools/usage, agent_settled */
        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        CHECK(agent_run_turn(&s, "turn1-approve", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK(HAS_STR(out, "pi-t1") && HAS_STR(out, "confirmed=True") && HAS_STR(out, "env=pi-ok"));
        CHECK(HAS_STR(ev.thinking, "pi-think-1") && HAS_STR(ev.delta, "pi-t1"));
        CHECK(HAS_STR(ev.tool_start, "bash:") && HAS_STR(ev.tool_start, "echo hi"));
        CHECK(HAS_STR(ev.tool_end, "bash:tool-out-1"));
        CHECK(ev.saw_stats && s.last_stats.prompt_tokens == 111 && s.last_stats.completion_tokens == 22 && s.last_stats.cached_tokens == 33);
        CHECK(app.calls == 1 && HAS_STR(app.seen_tools, "pi") && HAS_STR(app.seen_summaries, "confirm run"));
        CHECK(!s.any_declined);
        pid_t pi_pid = h_parse_pid(out.data, "pid=");
        CHECK(pi_pid > 0);

        /* Compact */
        CHECK(agent_compact(&s) == 0);

        /* Turn 2: persistent subprocess reuse */
        buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "turn2-reuse", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK(h_parse_pid(out.data, "pid=") == pi_pid);
        CHECK(HAS_STR(out, "compacts=1"));

        /* agent_set_harness does NOT clobber s.cfg.harness, shuts down child, logs switch */
        CHECK(agent_set_harness(&s, "native") == 0);
        CHECK_STR(s.harness, "native");
        CHECK_STR(s.cfg.harness, "mock-pi");
        CHECK(s.harness_rt == NULL && h_pid_gone(pi_pid));

        Buf splain; buf_init(&splain);
        CHECK(h_read_session_plain(s.session_file, &splain));
        CHECK(HAS_STR(splain, "\"type\":\"turn/start\"") && HAS_STR(splain, "\"harness\":\"mock-pi\""));
        CHECK(HAS_STR(splain, "\"type\":\"harness/switch\"") && HAS_STR(splain, "\"harness\":\"native\""));
        buf_free(&splain);

        /* Denied confirm sets any_declined */
        CHECK(agent_set_harness(&s, "mock-pi") == 0);
        app.calls = 0; app.decisions[0] = APPROVE_DENY; app.n_decisions = 1;
        s.any_declined = false;
        buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "turn1-deny", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK(HAS_STR(out, "pi-deny confirmed=False") && s.any_declined);

        /* Older Pi fallback: agent_end with willRetry:false (no agent_settled) */
        buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "legacy-end", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK_STR(out.data, "legacy-ok");

        /* Cancellation triggers abort and returns LLM_INTERRUPTED */
        cancel = 0; buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "cancel-me", NULL, 0, &out, &code) != 0 && code == LLM_INTERRUPTED);
        Buf alog; buf_init(&alog);
        CHECK(read_file_buf(pi_abort_log, 1024, &alog) == 0 && HAS_STR(alog, "abort"));
        buf_free(&alog);

        buf_free(&out); buf_free(&app.seen_tools); buf_free(&app.seen_summaries);
        h_ev_free(&ev); agent_shutdown(&s); config_free(&cfg);
    }

    /* 4. Mock codex-rpc end-to-end C test (openrouter omits model, non-openrouter sends model) */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        free(cfg.harness); cfg.harness = bs_strdup("mock-codex");
        free(cfg.provider); cfg.provider = bs_strdup("openrouter");
        free(cfg.model); cfg.model = bs_strdup("acme/or-model");
        free(cfg.mode); cfg.mode = bs_strdup("ask");
        cfg.no_mcp = true; cfg.update_check = false;
        h_add_custom(&cfg, "mock-codex", "codex-rpc", mock_codex, "mock codex", NULL, 0, NULL, NULL);

        AgentSession s; memset(&s, 0, sizeof(s));
        CHECK(agent_start(&s, &cfg, tdir, NULL, false, true) == 0);
        CHECK_STR(s.harness, "mock-codex");
        CHECK_STR(s.provider, "openrouter");
        volatile sig_atomic_t cancel = 0;
        HEvCap ev; h_ev_init(&ev, &cancel);
        HApproveCap app = {0};
        app.decisions[0] = APPROVE_ONCE;
        app.decisions[1] = APPROVE_ALWAYS;
        app.decisions[2] = APPROVE_DENY;
        app.n_decisions = 3;
        buf_init(&app.seen_tools); buf_init(&app.seen_summaries);
        s.ev_cb = h_capture_ev_cb; s.ev_ctx = &ev;
        s.tctx.approve_cb = h_approve_cb; s.tctx.approve_ctx = &app;
        s.tctx.cancel_flag = &cancel;

        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        CHECK(agent_run_turn(&s, "codex-t1", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK(HAS_STR(out, "d=accept,acceptForSession,decline"));
        CHECK(HAS_STR(out, "unk=-32601"));
        CHECK(HAS_STR(out, "has_model=False"));
        CHECK(s.any_declined && app.calls == 3);
        CHECK(HAS_STR(ev.thinking, "cx-think-1"));
        CHECK(HAS_STR(ev.tool_start, "bash:") && HAS_STR(ev.tool_start, "ls -la"));
        CHECK(HAS_STR(ev.tool_start, "file_change:") && HAS_STR(ev.tool_start, "foo.c"));
        CHECK(HAS_STR(ev.tool_end, "bash:file_a"));
        CHECK(HAS_STR(ev.tool_end, "file_change:foo.c"));
        CHECK(ev.saw_stats && s.last_stats.prompt_tokens == 210 && s.last_stats.completion_tokens == 55 && s.last_stats.cached_tokens == 40);
        pid_t cx_pid = h_parse_pid(out.data, "pid=");
        char cx_thr[64] = "";
        const char *tp = strstr(out.data ? out.data : "", "thread=");
        if (tp) {
            tp += 7;
            size_t k = 0;
            while (tp[k] && tp[k] != ' ' && k + 1 < sizeof(cx_thr)) { cx_thr[k] = tp[k]; k++; }
            cx_thr[k] = '\0';
        }
        CHECK(cx_pid > 0 && cx_thr[0] != '\0');

        CHECK(agent_compact(&s) == 0);

        buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "codex-t2", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK(h_parse_pid(out.data, "pid=") == cx_pid);
        char want_thr[80]; snprintf(want_thr, sizeof(want_thr), "thread=%s", cx_thr);
        CHECK(HAS_STR(out, want_thr) && HAS_STR(out, "compacts=1"));

        cancel = 0; buf_clear(&out); h_ev_reset(&ev);
        CHECK(agent_run_turn(&s, "codex-cancel", NULL, 0, &out, &code) != 0 && code == LLM_INTERRUPTED);
        Buf ilog; buf_init(&ilog);
        CHECK(read_file_buf(cx_int_log, 1024, &ilog) == 0 && HAS_STR(ilog, "interrupt"));
        buf_free(&ilog);

        buf_free(&out); buf_free(&app.seen_tools); buf_free(&app.seen_summaries);
        h_ev_free(&ev); agent_shutdown(&s);

        /* Non-openrouter provider DOES send model in thread/start */
        free(cfg.provider); cfg.provider = bs_strdup("mockloc");
        free(cfg.model); cfg.model = bs_strdup("local-cx-1");
        AgentSession s2; memset(&s2, 0, sizeof(s2));
        CHECK(agent_start(&s2, &cfg, tdir, NULL, false, true) == 0);
        CHECK_STR(s2.provider, "mockloc");
        s2.tctx.mode = MODE_ALWAYS_APPROVE;
        Buf out2; buf_init(&out2);
        CHECK(agent_run_turn(&s2, "codex-t1", NULL, 0, &out2, &code) == 0 && code == LLM_OK);
        CHECK(HAS_STR(out2, "has_model=True model=local-cx-1"));
        buf_free(&out2); agent_shutdown(&s2); config_free(&cfg);
    }

    /* 5. Mid-session switch: native -> mock-pi -> mock-codex -> native */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        free(cfg.harness); cfg.harness = bs_strdup("native");
        cfg.no_mcp = true; cfg.update_check = false;
        h_add_custom(&cfg, "mock-pi", "pi-rpc", mock_pi, "mock pi", NULL, 0, NULL, NULL);
        h_add_custom(&cfg, "mock-codex", "codex-rpc", mock_codex, "mock codex", NULL, 0, NULL, NULL);

        AgentSession s; memset(&s, 0, sizeof(s));
        CHECK(agent_start(&s, &cfg, tdir, NULL, false, false) == 0);
        CHECK_STR(s.harness, "native");

        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        CHECK(agent_set_harness(&s, "mock-pi") == 0 && !strcmp(s.harness, "mock-pi"));
        CHECK(agent_run_turn(&s, "turn2-reuse", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        pid_t pi_pid = h_parse_pid(out.data, "pid=");
        CHECK(pi_pid > 0 && kill(pi_pid, 0) == 0);

        CHECK(agent_set_harness(&s, "mock-codex") == 0 && !strcmp(s.harness, "mock-codex"));
        CHECK(h_pid_gone(pi_pid));
        buf_clear(&out);
        CHECK(agent_run_turn(&s, "codex-t2", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        pid_t cx_pid = h_parse_pid(out.data, "pid=");
        CHECK(cx_pid > 0 && kill(cx_pid, 0) == 0);

        CHECK(agent_set_harness(&s, "native") == 0 && !strcmp(s.harness, "native"));
        CHECK(s.harness_rt == NULL && h_pid_gone(cx_pid));

        Buf splain; buf_init(&splain);
        CHECK(h_read_session_plain(s.session_file, &splain));
        CHECK(HAS_STR(splain, "\"type\":\"harness/switch\"") && HAS_STR(splain, "\"harness\":\"mock-pi\""));
        CHECK(HAS_STR(splain, "\"harness\":\"mock-codex\"") && HAS_STR(splain, "\"harness\":\"native\""));
        buf_free(&splain); buf_free(&out);
        agent_shutdown(&s); config_free(&cfg);
    }

    /* 6. TUI harness pill rendering at wide (120 cols), narrow (50 cols), and overflow boundary */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        cfg.no_mcp = true; cfg.update_check = false;
        h_add_custom(&cfg, "mock-pi", "pi-rpc", mock_pi, "mock pi", NULL, 0, NULL, NULL);
        h_add_custom(&cfg, "mock-codex", "codex-rpc", mock_codex, "mock codex", NULL, 0, NULL, NULL);

        AgentSession s; memset(&s, 0, sizeof(s));
        CHECK(agent_start(&s, &cfg, tdir, NULL, false, true) == 0);
        TuiState ts; p2_init_tui(&ts, &s);
        char rbuf[65536];
        const char *hnames[] = { "native", "mock-pi", "mock-codex" };
        const char *pills[] = { " native ", " mock-pi ", " mock-codex " };
        char pi_pill_seq[96], cx_pill_seq[96];
        snprintf(pi_pill_seq, sizeof(pi_pill_seq), "\x1b[48;2;%u;%u;%um mock-pi ",
                 TUI_PAL[C_CYAN].r, TUI_PAL[C_CYAN].g, TUI_PAL[C_CYAN].b);
        snprintf(cx_pill_seq, sizeof(cx_pill_seq), "\x1b[48;2;%u;%u;%um mock-codex ",
                 TUI_PAL[C_MAGENTA].r, TUI_PAL[C_MAGENTA].g, TUI_PAL[C_MAGENTA].b);
        for (size_t i = 0; i < 3; i++) {
            CHECK(agent_set_harness(&s, hnames[i]) == 0);
            ts.cols = 120; ts.rows = 36; ts.prev_cols = 0; ts.prev_rows = 0;
            size_t nw = capture_tui_render(&ts, rbuf, sizeof(rbuf));
            CHECK(nw > 0 && ts.bar_harness_x0 > 0 && ts.bar_harness_x1 >= ts.bar_harness_x0 && ts.bar_harness_x1 <= 120);
            CHECK(strstr(rbuf, pills[i]) != NULL);
            if (i == 1) CHECK(strstr(rbuf, pi_pill_seq) != NULL && strstr(rbuf, "\x1b[1m") != NULL);
            if (i == 2) CHECK(strstr(rbuf, cx_pill_seq) != NULL && strstr(rbuf, "\x1b[1m") != NULL);

            ts.cols = 50; ts.rows = 24; ts.prev_cols = 0; ts.prev_rows = 0;
            size_t nn = capture_tui_render(&ts, rbuf, sizeof(rbuf));
            CHECK(nn > 0 && ts.bar_harness_x1 <= 50);
            if (ts.bar_harness_x0 > 0) CHECK(strstr(rbuf, pills[i]) != NULL);
        }

        /* Direct pill helper checks exact fit and overflow guard */
        CHECK(agent_set_harness(&s, "mock-pi") == 0);
        Buf pb; buf_init(&pb);
        int used = 5;
        int w_ok = tui_render_harness_pill(&ts, &pb, &used, 50);
        CHECK(w_ok == (int)strlen(" mock-pi ") && used == 5 + w_ok);
        CHECK(ts.bar_harness_x0 == 6 && ts.bar_harness_x1 == 14 && HAS_STR(pb, " mock-pi "));
        buf_clear(&pb);
        used = 46;
        CHECK(tui_render_harness_pill(&ts, &pb, &used, 50) == 0);
        CHECK(ts.bar_harness_x0 == 0 && ts.bar_harness_x1 == 0 && pb.len == 0 && used == 46);
        buf_free(&pb);

        v223_cleanup_tui(&ts, false);
        agent_shutdown(&s); config_free(&cfg);
    }

    unsetenv("PI_ABORT_LOG");
    unsetenv("CODEX_INT_LOG");
    (void)unlink(mock_pi); (void)unlink(mock_codex);
    (void)unlink(pi_abort_log); (void)unlink(cx_int_log);
    rm_tree(tdir);

    if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
    if (saved_bs[0]) setenv("BS_HOME", saved_bs, 1); else unsetenv("BS_HOME");
    if (saved_h[0]) setenv("BS_HARNESS", saved_h, 1); else unsetenv("BS_HARNESS");
}

/* ---------- Phase 2: bs-jsonl, plugin discovery, reasoning_display & TUI ---------- */

static void strip_ansi_text(const char *src, char *dst, size_t cap) {
    if (!dst || cap == 0) return;
    size_t j = 0;
    const unsigned char *p = (const unsigned char *)(src ? src : "");
    while (*p && j + 1 < cap) {
        if (*p == 0x1b) {
            p++;
            if (*p == '[') {
                p++;
                while (*p && !(*p >= 0x40 && *p <= 0x7e)) p++;
                unsigned char fin = *p;
                if (*p) p++;
                if ((fin == 'H' || fin == 'f') && j > 0 && dst[j - 1] != '\n')
                    dst[j++] = '\n';
            } else if (*p == ']') {
                p++;
                while (*p && *p != 0x07 && !(*p == 0x1b && p[1] == '\\')) p++;
                if (*p == 0x07) p++;
                else if (*p == 0x1b && p[1] == '\\') p += 2;
            } else if (*p) {
                p++;
            }
            continue;
        }
        dst[j++] = (char)*p++;
    }
    dst[j] = '\0';
}

typedef struct {
    Buf thinking, delta, tool_start, tool_end, status, error;
    Buf sub_start, sub_delta, sub_end;
    LiveStats last_stats, sub_end_stats;
    bool saw_stats, sub_end_ok, sub_end_has_stats;
    volatile sig_atomic_t *cancel;
} H2EvCap;

static void h2_capture_ev_cb(const AgentUiEvent *ev, void *ctx) {
    H2EvCap *c = (H2EvCap *)ctx;
    if (!ev || !ev->kind || !c) return;
    if (!strcmp(ev->kind, "thinking") && ev->text) buf_puts(&c->thinking, ev->text);
    else if (!strcmp(ev->kind, "delta") && ev->text) {
        buf_puts(&c->delta, ev->text);
        if (c->cancel && strstr(ev->text, "CANCEL_NOW"))
            __atomic_store_n(c->cancel, 1, __ATOMIC_RELEASE);
    } else if (!strcmp(ev->kind, "tool_start")) {
        buf_printf(&c->tool_start, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "tool_end")) {
        buf_printf(&c->tool_end, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "subagent_start")) {
        buf_printf(&c->sub_start, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "subagent_delta")) {
        buf_printf(&c->sub_delta, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
    } else if (!strcmp(ev->kind, "subagent_end")) {
        buf_printf(&c->sub_end, "%s:%s\n", ev->tool ? ev->tool : "", ev->text ? ev->text : "");
        c->sub_end_ok = ev->ok;
        if (ev->stats) { c->sub_end_stats = *ev->stats; c->sub_end_has_stats = true; }
    } else if (!strcmp(ev->kind, "status") && ev->text) {
        buf_printf(&c->status, "%s\n", ev->text);
    } else if (!strcmp(ev->kind, "error") && ev->text) {
        buf_printf(&c->error, "%s\n", ev->text);
    } else if (!strcmp(ev->kind, "stats") && ev->stats) {
        c->last_stats = *ev->stats;
        c->saw_stats = true;
    }
}

static void h2_ev_init(H2EvCap *c, volatile sig_atomic_t *cancel) {
    memset(c, 0, sizeof(*c));
    buf_init(&c->thinking); buf_init(&c->delta);
    buf_init(&c->tool_start); buf_init(&c->tool_end);
    buf_init(&c->sub_start); buf_init(&c->sub_delta); buf_init(&c->sub_end);
    buf_init(&c->status); buf_init(&c->error);
    c->cancel = cancel;
}

static void h2_ev_reset(H2EvCap *c) {
    buf_clear(&c->thinking); buf_clear(&c->delta);
    buf_clear(&c->tool_start); buf_clear(&c->tool_end);
    buf_clear(&c->sub_start); buf_clear(&c->sub_delta); buf_clear(&c->sub_end);
    buf_clear(&c->status); buf_clear(&c->error);
    memset(&c->last_stats, 0, sizeof(c->last_stats));
    memset(&c->sub_end_stats, 0, sizeof(c->sub_end_stats));
    c->saw_stats = false; c->sub_end_ok = false; c->sub_end_has_stats = false;
}

static void h2_ev_free(H2EvCap *c) {
    buf_free(&c->thinking); buf_free(&c->delta);
    buf_free(&c->tool_start); buf_free(&c->tool_end);
    buf_free(&c->sub_start); buf_free(&c->sub_delta); buf_free(&c->sub_end);
    buf_free(&c->status); buf_free(&c->error);
}

static void test_harnesses_phase2_suite(void) {
    char saved_home[PATH_MAX] = "", saved_bs[PATH_MAX] = "", saved_h[128] = "", saved_rd[128] = "";
    const char *eh = getenv("HOME"), *eb = getenv("BS_HOME"), *ehar = getenv("BS_HARNESS"), *erd = getenv("BS_REASONING_DISPLAY");
    if (eh) snprintf(saved_home, sizeof(saved_home), "%s", eh);
    if (eb) snprintf(saved_bs, sizeof(saved_bs), "%s", eb);
    if (ehar) snprintf(saved_h, sizeof(saved_h), "%s", ehar);
    if (erd) snprintf(saved_rd, sizeof(saved_rd), "%s", erd);

    char tdir[PATH_MAX], iso_home[PATH_MAX], iso_bs[PATH_MAX], proj[PATH_MAX], proj_bs[PATH_MAX];
    join_path(tdir, sizeof(tdir), g_root, "harness_p2");
    join_path(iso_home, sizeof(iso_home), tdir, "home");
    join_path(iso_bs, sizeof(iso_bs), tdir, "bshome");
    join_path(proj, sizeof(proj), tdir, "proj");
    join_path(proj_bs, sizeof(proj_bs), proj, ".bs");
    CHECK(ensure_dir_p(iso_home, 0700) == 0);
    CHECK(ensure_dir_p(iso_bs, 0700) == 0);
    CHECK(ensure_dir_p(proj_bs, 0755) == 0);
    setenv("HOME", iso_home, 1);
    setenv("BS_HOME", iso_bs, 1);
    unsetenv("BS_HARNESS");
    unsetenv("BS_REASONING_DISPLAY");

    /* 1. bs-jsonl full turn via mock Python plugin */
    {
        char mock_plg[PATH_MAX], in_log[PATH_MAX], pid_file[PATH_MAX];
        join_path(mock_plg, sizeof(mock_plg), tdir, "mock_plugin.py");
        join_path(in_log, sizeof(in_log), tdir, "plugin_in.jsonl");
        join_path(pid_file, sizeof(pid_file), tdir, "plugin_pid.txt");

        static const char k_mock_plg_py[] =
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "log_p = os.environ.get('PLG_IN_LOG', '')\n"
            "pid_p = os.environ.get('PLG_PID_FILE', '')\n"
            "if pid_p:\n"
            "    with open(pid_p, 'w') as pf:\n"
            "        pf.write(str(os.getpid()))\n"
            "def log_msg(m):\n"
            "    if log_p:\n"
            "        with open(log_p, 'a') as lf:\n"
            "            lf.write(json.dumps(m) + '\\n')\n"
            "            lf.flush()\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "def read_msg():\n"
            "    raw = sys.stdin.readline()\n"
            "    if not raw:\n"
            "        return None\n"
            "    m = json.loads(raw.strip())\n"
            "    log_msg(m)\n"
            "    return m\n"
            "while True:\n"
            "    msg = read_msg()\n"
            "    if msg is None:\n"
            "        break\n"
            "    tp = msg.get('type', '')\n"
            "    if tp == 'start':\n"
            "        emit({'type': 'ready', 'version': 1})\n"
            "    elif tp == 'turn':\n"
            "        p = msg.get('prompt', '')\n"
            "        if p == 'full-turn':\n"
            "            emit({'type': 'thinking', 'delta': 'plg-think-1 '})\n"
            "            emit({'type': 'reasoning', 'text': 'plg-think-2'})\n"
            "            emit({'type': 'tool_start', 'name': 'bash', 'args': {'cmd': 'ls', 'n': 2}})\n"
            "            emit({'type': 'tool_end', 'name': 'bash', 'output': 'ok-out', 'ok': True})\n"
            "            emit({'type': 'subagent_start', 'id': 'sub-1', 'task': 'explore'})\n"
            "            emit({'type': 'subagent_delta', 'id': 'sub-1', 'delta': 'sub-chunk'})\n"
            "            emit({'type': 'subagent_end', 'id': 'sub-1', 'ok': True, 'text': 'sub-done',\n"
            "                  'stats': {'prompt_tokens': 10, 'completion_tokens': 5, 'cached_tokens': 2}})\n"
            "            emit({'type': 'plan', 'todos': [{'id': '1', 'content': 'step-one', 'status': 'completed'}]})\n"
            "            emit({'type': 'approve', 'id': 7, 'tool': 'bash', 'summary': 'run num'})\n"
            "            read_msg()\n"
            "            emit({'type': 'approve', 'id': 'str-9', 'tool': 'write', 'summary': 'run always'})\n"
            "            read_msg()\n"
            "            emit({'type': 'approve', 'id': 'str-10', 'tool': 'bash', 'summary': 'run deny'})\n"
            "            read_msg()\n"
            "            emit({'type': 'stats', 'prompt_tokens': 150, 'completion_tokens': 40,\n"
            "                  'cached_tokens': 30, 'ttft_ms': 12.5, 'decode_tok_s': 88.0, 'total_ms': 500.0})\n"
            "            emit({'type': 'delta', 'text': 'hello '})\n"
            "            emit({'type': 'text', 'text': 'world'})\n"
            "            emit({'type': 'done', 'ok': True})\n"
            "        elif p == 'cancel-me':\n"
            "            emit({'type': 'delta', 'text': 'CANCEL_NOW'})\n"
            "            while True:\n"
            "                sub = read_msg()\n"
            "                if sub is None:\n"
            "                    break\n"
            "                if sub.get('type') == 'abort':\n"
            "                    emit({'type': 'done', 'ok': False, 'error': 'aborted'})\n"
            "                    break\n"
            "    elif tp == 'compact':\n"
            "        emit({'type': 'compact_done', 'ok': True})\n"
            "    elif tp == 'shutdown':\n"
            "        break\n";
        CHECK(write_atomic(mock_plg, k_mock_plg_py, strlen(k_mock_plg_py), 0755) == 0);
        setenv("PLG_IN_LOG", in_log, 1);
        setenv("PLG_PID_FILE", pid_file, 1);

        BsConfig cfg; config_init_defaults(&cfg);
        free(cfg.harness); cfg.harness = bs_strdup("mock-plugin");
        free(cfg.provider); cfg.provider = bs_strdup("mockp");
        free(cfg.model); cfg.model = bs_strdup("plg-model");
        free(cfg.mode); cfg.mode = bs_strdup("ask");
        cfg.no_mcp = true; cfg.update_check = false;
        h_add_custom(&cfg, "mock-plugin", "bs-jsonl", mock_plg, "mock jsonl plugin", NULL, 0, NULL, NULL);

        AgentSession sess; memset(&sess, 0, sizeof(sess));
        CHECK(agent_start(&sess, &cfg, tdir, NULL, false, false) == 0);
        CHECK_STR(sess.harness, "mock-plugin");
        char expected_sid[80];
        snprintf(expected_sid, sizeof(expected_sid), "%s", sess.session_id);

        volatile sig_atomic_t cancel = 0;
        H2EvCap ev; h2_ev_init(&ev, &cancel);
        HApproveCap app = {0};
        app.decisions[0] = APPROVE_ONCE;
        app.decisions[1] = APPROVE_ALWAYS;
        app.decisions[2] = APPROVE_DENY;
        app.n_decisions = 3;
        buf_init(&app.seen_tools); buf_init(&app.seen_summaries);
        sess.ev_cb = h2_capture_ev_cb; sess.ev_ctx = &ev;
        sess.tctx.approve_cb = h_approve_cb; sess.tctx.approve_ctx = &app;
        sess.tctx.cancel_flag = &cancel;

        Buf out; buf_init(&out); LlmErrorCode code = LLM_OK;
        CHECK(agent_run_turn(&sess, "full-turn", NULL, 0, &out, &code) == 0 && code == LLM_OK);
        CHECK_STR(out.data, "hello world");
        CHECK_STR(ev.delta.data, "hello world");
        CHECK_STR(ev.thinking.data, "plg-think-1 plg-think-2");
        CHECK(HAS_STR(ev.tool_start, "bash:{\"cmd\":\"ls\",\"n\":2}"));
        CHECK(HAS_STR(ev.tool_end, "bash:ok-out"));
        CHECK(HAS_STR(ev.sub_start, "sub-1:") && HAS_STR(ev.sub_start, "\"task\":\"explore\""));
        CHECK(HAS_STR(ev.sub_delta, "sub-1:sub-chunk"));
        CHECK(HAS_STR(ev.sub_end, "sub-1:sub-done") && ev.sub_end_ok);
        CHECK(ev.sub_end_has_stats && ev.sub_end_stats.prompt_tokens == 10 &&
              ev.sub_end_stats.completion_tokens == 5 && ev.sub_end_stats.cached_tokens == 2);
        CHECK(sess.tctx.todos_json != NULL && strstr(sess.tctx.todos_json, "step-one") != NULL &&
              strstr(sess.tctx.todos_json, "completed") != NULL);
        CHECK(ev.saw_stats && sess.last_stats.prompt_tokens == 150 &&
              sess.last_stats.completion_tokens == 40 && sess.last_stats.cached_tokens == 30 &&
              fabs(sess.last_stats.decode_tok_s - 88.0) < 0.1);
        CHECK(sess.total_in == 150 && sess.total_out == 40 && sess.total_cached == 30);
        CHECK(app.calls == 3 && sess.any_declined);

        Buf splain; buf_init(&splain);
        CHECK(h_read_session_plain(sess.session_file, &splain));
        CHECK(HAS_STR(splain, "plg-think-1 plg-think-2") && HAS_STR(splain, "hello world"));
        buf_free(&splain);

        CHECK(agent_compact(&sess) == 0);

        cancel = 0; buf_clear(&out); h2_ev_reset(&ev);
        CHECK(agent_run_turn(&sess, "cancel-me", NULL, 0, &out, &code) != 0 && code == LLM_INTERRUPTED);

        Buf pid_buf; buf_init(&pid_buf);
        pid_t plg_pid = -1;
        if (read_file_buf(pid_file, 64, &pid_buf) == 0 && pid_buf.data)
            plg_pid = (pid_t)strtol(pid_buf.data, NULL, 10);
        buf_free(&pid_buf);
        CHECK(plg_pid > 0);

        agent_shutdown(&sess);
        CHECK(h_pid_gone(plg_pid));

        Buf lraw; buf_init(&lraw);
        CHECK(read_file_buf(in_log, 65536, &lraw) == 0 && lraw.len > 0);
        bool saw_start = false, saw_app_num = false, saw_app_always = false, saw_app_deny = false;
        bool saw_compact = false, saw_abort = false, saw_shutdown = false;
        Arena la; arena_init(&la, 4096);
        char *cur = lraw.data;
        while (cur && *cur) {
            char *nl = strchr(cur, '\n');
            size_t llen = nl ? (size_t)(nl - cur) : strlen(cur);
            if (llen > 0) {
                arena_reset(&la);
                Json *m = json_parse(&la, cur, llen, NULL, 0);
                if (m && m->kind == J_OBJ) {
                    const char *tp = json_str(m, "type", "");
                    if (!strcmp(tp, "start")) {
                        saw_start = true;
                        CHECK(json_i64(m, "version", 0) == 1);
                        CHECK_STR(json_str(m, "cwd", ""), tdir);
                        CHECK_STR(json_str(m, "session_id", ""), expected_sid);
                        CHECK_STR(json_str(m, "provider", ""), "mockp");
                        CHECK_STR(json_str(m, "model", ""), "plg-model");
                        CHECK_STR(json_str(m, "mode", ""), "ask");
                    } else if (!strcmp(tp, "approve_response")) {
                        const Json *idv = json_get(m, "id");
                        const char *dec = json_str(m, "decision", "");
                        if (idv && idv->kind == J_NUM && idv->u.num == 7.0 && !strcmp(dec, "once"))
                            saw_app_num = true;
                        else if (idv && idv->kind == J_STR && idv->u.str.s && !strcmp(idv->u.str.s, "str-9") && !strcmp(dec, "always"))
                            saw_app_always = true;
                        else if (idv && idv->kind == J_STR && idv->u.str.s && !strcmp(idv->u.str.s, "str-10") && !strcmp(dec, "deny"))
                            saw_app_deny = true;
                    } else if (!strcmp(tp, "compact")) saw_compact = true;
                    else if (!strcmp(tp, "abort")) saw_abort = true;
                    else if (!strcmp(tp, "shutdown")) saw_shutdown = true;
                }
            }
            if (!nl) break;
            cur = nl + 1;
        }
        CHECK(saw_start && saw_app_num && saw_app_always && saw_app_deny);
        CHECK(saw_compact && saw_abort && saw_shutdown);
        arena_free(&la); buf_free(&lraw);
        buf_free(&out); buf_free(&app.seen_tools); buf_free(&app.seen_summaries);
        h2_ev_free(&ev); config_free(&cfg);
        unsetenv("PLG_IN_LOG");
        unsetenv("PLG_PID_FILE");
        (void)unlink(mock_plg); (void)unlink(in_log); (void)unlink(pid_file);
    }

    /* 2. Drop-in plugin discovery under BS_HOME/harnesses/ */
    char hroot[PATH_MAX], demo_dir[PATH_MAX], demo_mf[PATH_MAX], demo_ad[PATH_MAX];
    join_path(hroot, sizeof(hroot), iso_bs, "harnesses");
    join_path(demo_dir, sizeof(demo_dir), hroot, "demo");
    join_path(demo_mf, sizeof(demo_mf), demo_dir, "harness.json");
    join_path(demo_ad, sizeof(demo_ad), demo_dir, "adapter.py");
    {
        CHECK(ensure_dir_p(demo_dir, 0755) == 0);
        static const char k_demo_mf[] =
            "{\n"
            "  \"name\": \"demo\",\n"
            "  \"description\": \"drop-in demo\",\n"
            "  \"protocol\": \"bs-jsonl\",\n"
            "  \"command\": \"./adapter.py\",\n"
            "  \"ui\": { \"badge\": \"DM\", \"color\": \"teal\", \"reasoning\": \"drawer\" }\n"
            "}\n";
        static const char k_demo_ad[] = "#!/usr/bin/env python3\nimport sys\nsys.exit(0)\n";
        CHECK(write_atomic(demo_mf, k_demo_mf, strlen(k_demo_mf), 0644) == 0);
        CHECK(write_atomic(demo_ad, k_demo_ad, strlen(k_demo_ad), 0755) == 0);

        BsPaths bp; bs_paths_get(&bp);
        (void)unlink(bp.config_file);

        BsConfig cfg; config_load(&cfg, proj, true);
        const HarnessConfig *dh = harness_find(&cfg, "demo");
        CHECK(dh != NULL && dh->from_plugin_dir);
        if (dh) {
            CHECK_STR(dh->plugin_dir, demo_dir);
            CHECK_STR(dh->command, demo_ad);
            CHECK_STR(dh->ui_badge, "DM");
            CHECK_STR(dh->ui_color, "teal");
            CHECK_STR(dh->ui_reasoning, "drawer");
        }
        CHECK(config_save_user(&cfg) == 0);
        config_free(&cfg);

        Buf uraw; buf_init(&uraw);
        CHECK(read_file_buf(bp.config_file, 65536, &uraw) == 0);
        Arena ua; arena_init(&ua, 2048);
        Json *uj = json_parse(&ua, uraw.data, uraw.len, NULL, 0);
        const Json *uh = uj ? json_get(uj, "harnesses") : NULL;
        CHECK(uj && uj->kind == J_OBJ && (uh == NULL || json_get(uh, "demo") == NULL));
        arena_free(&ua); buf_free(&uraw);

        /* Explicit config.json entry with the same name overrides harness.json */
        static const char k_ovr[] =
            "{\"harnesses\":{\"demo\":{\"protocol\":\"bs-jsonl\",\"command\":\"/bin/echo\","
            "\"ui\":{\"badge\":\"OV\",\"color\":\"orange\",\"reasoning\":\"status\"}}}}\n";
        CHECK(write_atomic(bp.config_file, k_ovr, strlen(k_ovr), 0600) == 0);
        BsConfig ocfg; config_load(&ocfg, proj, true);
        const HarnessConfig *od = harness_find(&ocfg, "demo");
        CHECK(od != NULL && !od->from_plugin_dir);
        if (od) {
            CHECK_STR(od->command, "/bin/echo");
            CHECK_STR(od->ui_badge, "OV");
            CHECK_STR(od->ui_color, "orange");
            CHECK_STR(od->ui_reasoning, "status");
        }
        config_free(&ocfg);
        (void)unlink(bp.config_file);
    }

    /* 3. reasoning_display setting, aliases, BS_REASONING_DISPLAY env & show_thinking sync */
    {
        BsConfig cfg; config_init_defaults(&cfg);
        Buf err; buf_init(&err);
        static const struct { const char *in, *want; bool show; } k_modes[] = {
            { "collapsed", "collapsed", true }, { "inline", "collapsed", true },
            { "expanded",  "expanded",  true }, { "open",   "expanded",  true },
            { "status",    "status",    true }, { "bar",    "status",    true },
            { "drawer",    "drawer",    true }, { "panel",  "drawer",    true },
            { "hidden",    "hidden",    false }, { "off",   "hidden",    false },
        };
        for (size_t i = 0; i < sizeof(k_modes) / sizeof(k_modes[0]); i++) {
            buf_clear(&err);
            CHECK(setting_apply(&cfg, "reasoning_display", k_modes[i].in, false, &err) == 0);
            CHECK_STR(cfg.reasoning_display, k_modes[i].want);
            CHECK(cfg.show_thinking == k_modes[i].show);
        }
        static const char *const k_bad[] = { "bogus", "inherit", "" };
        for (size_t i = 0; i < 3; i++) {
            buf_clear(&err);
            CHECK(setting_apply(&cfg, "reasoning_display", k_bad[i], false, &err) != 0);
        }
        CHECK(setting_apply(&cfg, "reasoning_display", "hidden", false, &err) == 0 && !cfg.show_thinking);
        CHECK(setting_apply(&cfg, "reasoning_display", "drawer", false, &err) == 0 && cfg.show_thinking);
        CHECK(setting_apply(&cfg, "show_thinking_blocks", "false", false, &err) == 0);
        CHECK(!cfg.show_thinking && !strcmp(cfg.reasoning_display, "hidden"));
        CHECK(setting_apply(&cfg, "show_thinking_blocks", "true", false, &err) == 0);
        CHECK(cfg.show_thinking && !strcmp(cfg.reasoning_display, "collapsed"));

        setenv("BS_REASONING_DISPLAY", "drawer", 1);
        config_apply_env(&cfg);
        CHECK_STR(cfg.reasoning_display, "drawer");
        CHECK(cfg.show_thinking);
        setenv("BS_REASONING_DISPLAY", "off", 1);
        config_apply_env(&cfg);
        CHECK_STR(cfg.reasoning_display, "hidden");
        CHECK(!cfg.show_thinking);
        unsetenv("BS_REASONING_DISPLAY");
        config_free(&cfg);

        /* Project .bs/config.json allows reasoningDisplay while blocking harnesses */
        char pcfg_path[PATH_MAX]; join_path(pcfg_path, sizeof(pcfg_path), proj_bs, "config.json");
        static const char k_proj[] =
            "{\"reasoningDisplay\":\"status\",\"harnesses\":{\"evil\":{\"protocol\":\"bs-jsonl\",\"command\":\"/bin/sh\"}}}\n";
        CHECK(write_atomic(pcfg_path, k_proj, strlen(k_proj), 0600) == 0);
        BsConfig pcfg; config_load(&pcfg, proj, true);
        CHECK_STR(pcfg.reasoning_display, "status");
        CHECK(pcfg.show_thinking && harness_find(&pcfg, "evil") == NULL);

        setenv("BS_REASONING_DISPLAY", "panel", 1);
        BsConfig ecfg; config_load(&ecfg, proj, true);
        CHECK_STR(ecfg.reasoning_display, "drawer");
        config_free(&ecfg);
        unsetenv("BS_REASONING_DISPLAY");

        (void)unlink(pcfg_path);
        h_add_custom(&pcfg, "blocked-proj", "bs-jsonl", "/bin/echo", NULL, NULL, 0, NULL, NULL);
        CHECK(setting_apply(&pcfg, "reasoning_display", "drawer", true, &err) == 0);
        CHECK(config_save_project(&pcfg, proj) == 0);
        Buf praw; buf_init(&praw);
        CHECK(read_file_buf(pcfg_path, 65536, &praw) == 0);
        Arena pa; arena_init(&pa, 2048);
        Json *pj = json_parse(&pa, praw.data, praw.len, NULL, 0);
        CHECK(pj && pj->kind == J_OBJ);
        CHECK_STR(json_str(pj, "reasoningDisplay", ""), "drawer");
        CHECK(json_get(pj, "harnesses") == NULL);
        arena_free(&pa); buf_free(&praw);
        config_free(&pcfg);
        buf_free(&err);
        (void)unlink(pcfg_path);
    }

    /* 4. TUI rendering: badge/color pill, all 5 reasoning modes, precedence, /reasoning, /docs harnesses */
    {
        char doc_path[PATH_MAX];
        join_path(doc_path, sizeof(doc_path), proj, "HARNESSES.md");
        static const char k_doc[] = "# Harness Plugins\nsentinel-harnesses-doc\n";
        CHECK(write_atomic(doc_path, k_doc, strlen(k_doc), 0644) == 0);

        BsConfig cfg; config_load(&cfg, proj, true);
        free(cfg.harness); cfg.harness = bs_strdup("demo");
        cfg.no_mcp = true; cfg.update_check = false;

        AgentSession sess; memset(&sess, 0, sizeof(sess));
        CHECK(agent_start(&sess, &cfg, proj, NULL, false, true) == 0);
        CHECK_STR(sess.harness_badge, "DM");
        CHECK(sess.harness_color == C_TEAL);
        CHECK(sess.harness_reasoning == REASONING_DRAWER);

        TuiState ts; p2_init_tui(&ts, &sess);
        char rbuf[65536], sbuf[65536];
        char dm_seq[96];
        snprintf(dm_seq, sizeof(dm_seq), "\x1b[48;2;%u;%u;%um DM ",
                 TUI_PAL[C_TEAL].r, TUI_PAL[C_TEAL].g, TUI_PAL[C_TEAL].b);

        ts.cols = 120; ts.rows = 24; ts.prev_cols = 0; ts.prev_rows = 0;
        size_t nb = capture_tui_render(&ts, rbuf, sizeof(rbuf));
        CHECK(nb > 0 && strstr(rbuf, dm_seq) != NULL && strstr(rbuf, "\x1b[1m") != NULL);
        CHECK(ts.bar_harness_x0 > 0 && (ts.bar_harness_x1 - ts.bar_harness_x0 + 1) == (int)strlen(" DM "));

        /* Seed transcript + prompt anchor for all 5 reasoning mode assertions */
        buf_puts(&ts.prompt, "PROMPT_BOX_ANCHOR");
        Entry *eu = tui_push_entry(&ts, ENT_USER);
        buf_puts(&eu->text, "hello");
        Entry *et = tui_push_entry(&ts, ENT_THOUGHT);
        et->open = false;
        buf_puts(&et->text, "lineA\n\tlineB\x07 tail-xyz");
        Entry *ea = tui_push_entry(&ts, ENT_ASST);
        buf_puts(&ea->text, "final-answer");

        /* collapsed */
        ts.reasoning_override = REASONING_COLLAPSED; ts.busy = false; ts.expand_thinking = false;
        ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Thought (") != NULL && strstr(sbuf, "ctrl+e to expand") != NULL);
        CHECK(strstr(sbuf, "tail-xyz") == NULL);

        /* expanded */
        ts.reasoning_override = REASONING_EXPANDED; ts.busy = false; ts.expand_thinking = false;
        ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "lineA") != NULL && strstr(sbuf, "tail-xyz") != NULL);

        /* status (busy vs idle) */
        ts.reasoning_override = REASONING_STATUS; ts.busy = true; ts.turn_start_ms = now_ms();
        ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Thought (") == NULL);
        CHECK(strstr(sbuf, "lineA lineB tail-xyz") != NULL);
        {
            const char *sn_p = strstr(sbuf, "lineA lineB tail-xyz");
            const char *pr_p = strstr(sbuf, "PROMPT_BOX_ANCHOR");
            CHECK(sn_p != NULL && pr_p != NULL && sn_p < pr_p);
        }
        ts.busy = false; ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Thought (") == NULL && strstr(sbuf, "lineA lineB") == NULL && strstr(sbuf, "tail-xyz") == NULL);

        /* drawer (busy vs idle) */
        ts.reasoning_override = REASONING_DRAWER; ts.busy = true; ts.turn_start_ms = now_ms();
        ts.cols = 120; ts.rows = 24; ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Thought (") == NULL);
        {
            const char *dr_p = strstr(sbuf, "Reasoning");
            const char *tl_p = strstr(sbuf, "tail-xyz");
            const char *pr_p = strstr(sbuf, "PROMPT_BOX_ANCHOR");
            CHECK(dr_p != NULL && tl_p != NULL && pr_p != NULL && dr_p < pr_p && tl_p < pr_p);
        }
        ts.busy = false; ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Reasoning") == NULL && strstr(sbuf, "tail-xyz") == NULL);

        /* hidden (even when busy) */
        ts.reasoning_override = REASONING_HIDDEN; ts.busy = true; ts.turn_start_ms = now_ms();
        ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "Thought (") == NULL && strstr(sbuf, "Reasoning") == NULL &&
              strstr(sbuf, "lineA") == NULL && strstr(sbuf, "tail-xyz") == NULL);
        ts.busy = false;

        /* Precedence: global -> harness ui.reasoning -> session /reasoning override */
        ts.reasoning_override = REASONING_INHERIT;
        CHECK(setting_apply(&sess.cfg, "reasoning_display", "expanded", false, NULL) == 0);
        CHECK(agent_set_harness(&sess, "native") == 0);
        CHECK(tui_effective_reasoning(&ts) == REASONING_EXPANDED);
        CHECK(agent_set_harness(&sess, "demo") == 0);
        CHECK(tui_effective_reasoning(&ts) == REASONING_DRAWER);
        tui_exec_slash_command(&ts, "/reasoning status --session");
        CHECK(ts.reasoning_override == REASONING_STATUS && tui_effective_reasoning(&ts) == REASONING_STATUS);
        CHECK_STR(sess.cfg.reasoning_display, "expanded");
        tui_exec_slash_command(&ts, "/reasoning inherit --session");
        CHECK(ts.reasoning_override == REASONING_INHERIT && tui_effective_reasoning(&ts) == REASONING_DRAWER);

        /* User-level /reasoning command & invalid rejection */
        CHECK(agent_set_harness(&sess, "native") == 0);
        tui_exec_slash_command(&ts, "/reasoning hidden");
        CHECK_STR(sess.cfg.reasoning_display, "hidden");
        CHECK(!sess.cfg.show_thinking && tui_effective_reasoning(&ts) == REASONING_HIDDEN);
        tui_exec_slash_command(&ts, "/reasoning invalidmode");
        CHECK_STR(sess.cfg.reasoning_display, "hidden");

        /* /docs harnesses opens HARNESSES.md */
        tui_exec_slash_command(&ts, "/docs harnesses");
        CHECK(ts.modal.type == MODAL_TEXT && !strcmp(ts.modal.title, "HARNESSES.md"));
        bool found_doc_line = false;
        for (size_t i = 0; i < ts.modal.n_tlines; i++)
            if (ts.modal.tlines[i] && strstr(ts.modal.tlines[i], "sentinel-harnesses-doc") != NULL)
                found_doc_line = true;
        CHECK(found_doc_line);

        v223_cleanup_tui(&ts, false);
        agent_shutdown(&sess);
        config_free(&cfg);
        (void)unlink(doc_path);
        BsPaths bp; bs_paths_get(&bp);
        (void)unlink(bp.config_file);
    }

    rm_tree(tdir);
    if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
    if (saved_bs[0]) setenv("BS_HOME", saved_bs, 1); else unsetenv("BS_HOME");
    if (saved_h[0]) setenv("BS_HARNESS", saved_h, 1); else unsetenv("BS_HARNESS");
    if (saved_rd[0]) setenv("BS_REASONING_DISPLAY", saved_rd, 1); else unsetenv("BS_REASONING_DISPLAY");
}

static void test_harness_lora_suite(void) {
    char saved_home[PATH_MAX] = "", saved_bs[PATH_MAX] = "", saved_h[128] = "", saved_l[128] = "";
    const char *eh = getenv("HOME"), *eb = getenv("BS_HOME"), *ehar = getenv("BS_HARNESS"), *elr = getenv("BS_LORA");
    if (eh) snprintf(saved_home, sizeof(saved_home), "%s", eh);
    if (eb) snprintf(saved_bs, sizeof(saved_bs), "%s", eb);
    if (ehar) snprintf(saved_h, sizeof(saved_h), "%s", ehar);
    if (elr) snprintf(saved_l, sizeof(saved_l), "%s", elr);

    char tdir[PATH_MAX], iso_home[PATH_MAX], iso_bs[PATH_MAX], proj[PATH_MAX], proj_bs[PATH_MAX];
    join_path(tdir, sizeof(tdir), g_root, "harness_lora");
    join_path(iso_home, sizeof(iso_home), tdir, "home");
    join_path(iso_bs, sizeof(iso_bs), tdir, "bshome");
    join_path(proj, sizeof(proj), tdir, "proj");
    join_path(proj_bs, sizeof(proj_bs), proj, ".bs");
    CHECK(ensure_dir_p(iso_home, 0700) == 0);
    CHECK(ensure_dir_p(iso_bs, 0700) == 0);
    CHECK(ensure_dir_p(proj_bs, 0755) == 0);
    setenv("HOME", iso_home, 1);
    setenv("BS_HOME", iso_bs, 1);
    unsetenv("BS_HARNESS");
    unsetenv("BS_LORA");

    /* 1. bs_lora_valid */
    {
        CHECK(bs_lora_valid(NULL));
        CHECK(bs_lora_valid(""));
        CHECK(bs_lora_valid("inherit"));
        CHECK(bs_lora_valid("INHERIT"));
        CHECK(bs_lora_valid("none"));
        CHECK(bs_lora_valid("off"));
        CHECK(bs_lora_valid("bscode"));
        CHECK(bs_lora_valid("coder_v1.2-rc1"));
        CHECK(bs_lora_valid(":bscode"));
        CHECK(bs_lora_valid("+bscode"));
        CHECK(bs_lora_valid("org/model:adapter"));
        CHECK(bs_lora_valid("a/b+c:d_1.0"));
        char ok63[64];
        memset(ok63, 'a', 63);
        ok63[63] = '\0';
        CHECK(bs_lora_valid(ok63));

        CHECK(!bs_lora_valid("a b"));
        CHECK(!bs_lora_valid("foo\tbar"));
        CHECK(!bs_lora_valid(" lead"));
        CHECK(!bs_lora_valid("-bad"));
        CHECK(!bs_lora_valid("foo..bar"));
        CHECK(!bs_lora_valid("../evil"));
        CHECK(!bs_lora_valid("a$b"));
        CHECK(!bs_lora_valid("a;b"));
        char bad64[65];
        memset(bad64, 'b', 64);
        bad64[64] = '\0';
        CHECK(!bs_lora_valid(bad64));
    }

    /* 2. bs_model_base_root */
    {
        char out[192];
        CHECK_STR(bs_model_base_root(NULL, "openrouter", "poolside/laguna-s-2.1:free", out, sizeof(out)), "poolside/laguna-s-2.1:free");
        CHECK_STR(bs_model_base_root(NULL, "openrouter", "deepseek/deepseek-v4-flash:nitro", out, sizeof(out)), "deepseek/deepseek-v4-flash:nitro");
        CHECK_STR(bs_model_base_root(NULL, "openrouter", "deepseek/deepseek-v4-flash:floor", out, sizeof(out)), "deepseek/deepseek-v4-flash:floor");
        CHECK_STR(bs_model_base_root(NULL, "openrouter", "deepseek/deepseek-v4-flash:exacto", out, sizeof(out)), "deepseek/deepseek-v4-flash:exacto");
        CHECK_STR(bs_model_base_root(NULL, "openrouter", "deepseek/deepseek-v4-flash:online", out, sizeof(out)), "deepseek/deepseek-v4-flash:online");
        CHECK_STR(bs_model_base_root(NULL, NULL, "poolside/laguna-s-2.1:free", out, sizeof(out)), "poolside/laguna-s-2.1:free");
        CHECK_STR(bs_model_base_root(NULL, "", "org/m:nitro", out, sizeof(out)), "org/m:nitro");

        CHECK_STR(bs_model_base_root(NULL, "loc", "local/Qwen4-35B-NVFP4:bscode", out, sizeof(out)), "local/Qwen4-35B-NVFP4");
        CHECK_STR(bs_model_base_root(NULL, "loc", "bs-1.0-tiny+bscode", out, sizeof(out)), "bs-1.0-tiny");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/Qwen4-35B-NVFP4:oppi", out, sizeof(out)), "local/Qwen4-35B-NVFP4");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/m:free", out, sizeof(out)), "local/m:free");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/m:nitro", out, sizeof(out)), "local/m:nitro");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/m:floor", out, sizeof(out)), "local/m:floor");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/m:exacto", out, sizeof(out)), "local/m:exacto");
        CHECK_STR(bs_model_base_root(NULL, "loc", "local/m:online", out, sizeof(out)), "local/m:online");
        CHECK_STR(bs_model_base_root(NULL, "loc", "ns:v1/model", out, sizeof(out)), "ns:v1/model");
        CHECK_STR(bs_model_base_root(NULL, "loc", "ns+v1/model", out, sizeof(out)), "ns+v1/model");
        CHECK_STR(bs_model_base_root(NULL, "loc", "ns:v1/model:ad", out, sizeof(out)), "ns:v1/model");
        CHECK_STR(bs_model_base_root(NULL, "loc", ":leading", out, sizeof(out)), ":leading");
        CHECK_STR(bs_model_base_root(NULL, "loc", "", out, sizeof(out)), "");
        CHECK_STR(bs_model_base_root(NULL, "loc", NULL, out, sizeof(out)), "");
    }

    /* 3. bs_model_with_lora */
    {
        BsConfig cfg;
        config_init_defaults(&cfg);
        cfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
        cfg.n_providers = 1;
        cfg.providers[0].name = bs_strdup("loc");
        cfg.providers[0].base_url = bs_strdup("http://127.0.0.1:9/v1");
        cfg.providers[0].models = (char **)calloc(4, sizeof(char *));
        cfg.providers[0].models[0] = bs_strdup("local/Qwen4-35B-NVFP4");
        cfg.providers[0].models[1] = bs_strdup("local/Qwen4-35B-NVFP4:bscode");
        cfg.providers[0].models[2] = bs_strdup("bs-1.0-tiny");
        cfg.providers[0].models[3] = bs_strdup("bs-1.0-tiny+bscode");
        cfg.providers[0].n_models = 4;

        char out[192];
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4:orig", "", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4:orig");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4:orig", NULL, out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4:orig");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4:orig", "inherit", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4:orig");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4:orig", "none", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4");
        bs_model_with_lora(&cfg, "loc", "bs-1.0-tiny+bscode", "off", out, sizeof(out));
        CHECK_STR(out, "bs-1.0-tiny");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4:old", "coder", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4:coder");
        bs_model_with_lora(&cfg, "loc", "bs-1.0-tiny", "bscode", out, sizeof(out));
        CHECK_STR(out, "bs-1.0-tiny+bscode");
        bs_model_with_lora(&cfg, "loc", "bs-1.0-tiny", "other", out, sizeof(out));
        CHECK_STR(out, "bs-1.0-tiny:other");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4", ":foo", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4:foo");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4", "+foo", out, sizeof(out));
        CHECK_STR(out, "local/Qwen4-35B-NVFP4+foo");
        bs_model_with_lora(&cfg, "loc", "local/Qwen4-35B-NVFP4", "org/custom-model:v2", out, sizeof(out));
        CHECK_STR(out, "org/custom-model:v2");
        bs_model_with_lora(&cfg, "openrouter", "poolside/laguna-s-2.1:free", "none", out, sizeof(out));
        CHECK_STR(out, "poolside/laguna-s-2.1:free");
        config_free(&cfg);
    }

    /* 4. Precedence, manifest alias, harnessLoras persistence & project merge, BS_LORA */
    {
        char hroot[PATH_MAX], p1_dir[PATH_MAX], p1_mf[PATH_MAX], p2_dir[PATH_MAX], p2_mf[PATH_MAX];
        join_path(hroot, sizeof(hroot), iso_bs, "harnesses");
        join_path(p1_dir, sizeof(p1_dir), hroot, "hl-oppi");
        join_path(p1_mf, sizeof(p1_mf), p1_dir, "harness.json");
        join_path(p2_dir, sizeof(p2_dir), hroot, "hl-bscode");
        join_path(p2_mf, sizeof(p2_mf), p2_dir, "harness.json");
        CHECK(ensure_dir_p(p1_dir, 0755) == 0);
        CHECK(ensure_dir_p(p2_dir, 0755) == 0);
        const char *m1 = "{\"name\":\"hl-oppi\",\"protocol\":\"bs-jsonl\",\"command\":\"/bin/echo\",\"lora\":\"oppi\"}\n";
        const char *m2 = "{\"name\":\"hl-bscode\",\"protocol\":\"bs-jsonl\",\"command\":\"/bin/echo\",\"adapter\":\"bscode\"}\n";
        CHECK(write_atomic(p1_mf, m1, strlen(m1), 0644) == 0);
        CHECK(write_atomic(p2_mf, m2, strlen(m2), 0644) == 0);

        BsPaths bp;
        bs_paths_get(&bp);
        (void)unlink(bp.config_file);
        char pcfg_path[PATH_MAX];
        join_path(pcfg_path, sizeof(pcfg_path), proj_bs, "config.json");
        (void)unlink(pcfg_path);

        BsConfig cfg;
        config_load(&cfg, proj, true);
        CHECK_STR(bs_harness_resolve_lora_cfg(&cfg, "hl-oppi", NULL), "oppi");
        CHECK_STR(bs_harness_resolve_lora_cfg(&cfg, "hl-bscode", NULL), "bscode");
        CHECK_STR(bs_harness_resolve_lora_cfg(&cfg, "native", NULL), "");

        /* User harnessLoras overrides manifest; off stores "none" */
        CHECK(bs_harness_set_lora_map(&cfg, "hl-oppi", "user-ad") == 0);
        CHECK(bs_harness_set_lora_map(&cfg, "hl-bscode", "off") == 0);
        CHECK_STR(bs_harness_find_lora_map(&cfg, "hl-bscode"), "none");
        CHECK(config_save_user(&cfg) == 0);
        config_free(&cfg);

        /* Project override overrides user without altering user config */
        CHECK(bs_harness_save_lora_project(proj, "hl-oppi", "proj-ad") == 0);
        BsConfig uonly;
        config_load(&uonly, proj, false);
        CHECK_STR(bs_harness_resolve_lora_cfg(&uonly, "hl-oppi", NULL), "user-ad");
        CHECK_STR(bs_harness_resolve_lora_cfg(&uonly, "hl-bscode", NULL), "none");
        config_free(&uonly);

        BsConfig both;
        config_load(&both, proj, true);
        CHECK_STR(bs_harness_resolve_lora_cfg(&both, "hl-oppi", NULL), "proj-ad");
        CHECK_STR(bs_harness_resolve_lora_cfg(&both, "hl-oppi", "sess-ad"), "sess-ad");
        CHECK_STR(bs_harness_resolve_lora_cfg(&both, "hl-oppi", "inherit"), "proj-ad");

        AgentSession ps;
        memset(&ps, 0, sizeof(ps));
        CHECK(agent_start(&ps, &both, proj, NULL, false, true) == 0);
        CHECK(agent_set_harness(&ps, "hl-oppi") == 0);
        CHECK_STR(bs_harness_resolve_lora(&ps), "proj-ad");
        snprintf(ps.lora_override, sizeof(ps.lora_override), "sess-ovr");
        bs_harness_cache_ui(&ps);
        CHECK_STR(bs_harness_resolve_lora(&ps), "sess-ovr");
        CHECK_STR(ps.active_lora, "sess-ovr");
        agent_shutdown(&ps);

        /* BS_LORA env sets runtime lora_override */
        setenv("BS_LORA", "env-ad", 1);
        config_apply_env(&both);
        CHECK_STR(both.lora_override, "env-ad");
        CHECK_STR(bs_harness_resolve_lora_cfg(&both, "hl-oppi", both.lora_override), "env-ad");
        unsetenv("BS_LORA");

        /* Clear project override restores user mapping */
        CHECK(bs_harness_save_lora_project(proj, "hl-oppi", "clear") == 0);
        BsConfig cleared;
        config_load(&cleared, proj, true);
        CHECK_STR(bs_harness_resolve_lora_cfg(&cleared, "hl-oppi", NULL), "user-ad");
        config_free(&cleared);

        /* bs_harness_loras_merge_project keeps only diffs from user map */
        Arena ma;
        arena_init(&ma, 2048);
        Json *pobj = json_new_obj(&ma), *cj_hl = json_new_obj(&ma), *uj_hl = json_new_obj(&ma);
        json_obj_set(&ma, uj_hl, "hl-oppi", json_new_str(&ma, "user-ad"));
        json_obj_set(&ma, cj_hl, "hl-oppi", json_new_str(&ma, "user-ad"));
        json_obj_set(&ma, cj_hl, "hl-bscode", json_new_str(&ma, "proj-bc"));
        bs_harness_loras_merge_project(&ma, pobj, cj_hl, uj_hl);
        const Json *mhl = json_get(pobj, "harnessLoras");
        CHECK(mhl && json_get(mhl, "hl-oppi") == NULL && !strcmp(json_str(mhl, "hl-bscode", ""), "proj-bc"));
        arena_free(&ma);

        /* Clearing user map drops entries cleanly */
        CHECK(bs_harness_set_lora_map(&both, "hl-oppi", "clear") == 0);
        CHECK(bs_harness_set_lora_map(&both, "hl-bscode", "inherit") == 0);
        CHECK(both.n_harness_loras == 0 && both.harness_loras == NULL);
        config_free(&both);
        (void)unlink(bp.config_file);
        (void)unlink(pcfg_path);
    }

    /* 5. Capability fallback in config_models.c & split_model_target */
    {
        char prov[64], mod[160];
        split_model_target("bs-1.0-tiny:bscode", "mac-lfm3", prov, sizeof(prov), mod, sizeof(mod));
        CHECK_STR(prov, "mac-lfm3");
        CHECK_STR(mod, "bs-1.0-tiny:bscode");
        split_model_target("openai:gpt-5", "mac-lfm3", prov, sizeof(prov), mod, sizeof(mod));
        CHECK_STR(prov, "openai");
        CHECK_STR(mod, "gpt-5");

        BsConfig mcfg;
        config_init_defaults(&mcfg);
        mcfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
        mcfg.n_providers = 1;
        mcfg.providers[0].name = bs_strdup("loc");
        mcfg.providers[0].base_url = bs_strdup("http://127.0.0.1:9/v1");
        mcfg.providers[0].raw_json = bs_strdup(
            "{\"contextWindows\":{\"local/Base-35B\":262144},\"maxTokens\":{\"local/Base-35B\":16384},"
            "\"vision\":[\"local/Base-35B\"],\"pdf\":[\"local/Base-35B\"],"
            "\"reasoningLevels\":{\"local/Base-35B\":[\"low\",\"high\",\"xhigh\"]}}");
        const char *cands[2] = { "local/Base-35B:bscode", "local/Base-35B+bscode" };
        for (size_t i = 0; i < 2; i++) {
            CHECK(context_window_for(&mcfg, "loc", cands[i]) == 262144);
            CHECK(max_tokens_for(&mcfg, "loc", cands[i]) == 16384);
            CHECK(model_supports_vision(&mcfg, "loc", cands[i]));
            CHECK(model_supports_pdf(&mcfg, "loc", cands[i]));
            char rl[8][16];
            size_t rnl = model_reasoning_levels(&mcfg, "loc", cands[i], rl, 8);
            CHECK(rnl == 3);
            if (rnl == 3) {
                CHECK_STR(rl[0], "low");
                CHECK_STR(rl[1], "high");
                CHECK_STR(rl[2], "xhigh");
            }
        }
        config_free(&mcfg);

        static const char *const probe_resps[1] = {
            "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\n\r\n"
            "{\"object\":\"list\",\"data\":[{\"id\":\"local/ProbeCap-35B\",\"max_model_len\":196608,"
            "\"vision\":true,\"input_modalities\":[\"text\",\"image\",\"pdf\"],"
            "\"reasoning\":{\"thinks\":true,\"efforts\":[\"low\",\"high\"]}}]}"
        };
        uint16_t pport = 0;
        int lfd = bind_loopback_ephemeral(&pport);
        CHECK(lfd >= 0);
        if (lfd >= 0) {
            if (fork() == 0) {
                int cfd = accept(lfd, NULL, NULL);
                if (cfd >= 0) {
                    char rbuf[512];
                    (void)read(cfd, rbuf, sizeof(rbuf));
                    (void)write(cfd, probe_resps[0], strlen(probe_resps[0]));
                    close(cfd);
                }
                close(lfd);
                _exit(0);
            }
            close(lfd);
            BsConfig lcfg;
            config_init_defaults(&lcfg);
            lcfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
            lcfg.n_providers = 1;
            lcfg.providers[0].name = bs_strdup("probe");
            char ubuf[128];
            snprintf(ubuf, sizeof(ubuf), "http://127.0.0.1:%u/v1", (unsigned)pport);
            lcfg.providers[0].base_url = bs_strdup(ubuf);
            lcfg.providers[0].models = (char **)calloc(1, sizeof(char *));
            lcfg.providers[0].models[0] = bs_strdup("local/ProbeCap-35B");
            lcfg.providers[0].n_models = 1;

            char lw[192];
            CHECK(resolve_local_wire_model(&lcfg, "probe", "ProbeCap-35B:coder", lw, sizeof(lw)));
            CHECK_STR(lw, "local/ProbeCap-35B:coder");
            CHECK(resolve_local_wire_model(&lcfg, "probe", "ProbeCap-35B+coder", lw, sizeof(lw)));
            CHECK_STR(lw, "local/ProbeCap-35B+coder");
            config_free(&lcfg);
            (void)wait(NULL);
        }
    }

    /* 6. Protocol wiring: bs-jsonl, pi-rpc, codex-rpc, native */
    {
        char mock_plg[PATH_MAX], in_log[PATH_MAX], mock_pi[PATH_MAX], mock_cx[PATH_MAX];
        join_path(mock_plg, sizeof(mock_plg), tdir, "lora_plugin.py");
        join_path(in_log, sizeof(in_log), tdir, "lora_plugin_in.jsonl");
        join_path(mock_pi, sizeof(mock_pi), tdir, "lora_pi.py");
        join_path(mock_cx, sizeof(mock_cx), tdir, "lora_cx.py");

        static const char k_lplg[] =
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "lp = os.environ.get('LORA_LOG', '')\n"
            "for raw in sys.stdin:\n"
            "    m = json.loads(raw.strip())\n"
            "    if lp:\n"
            "        with open(lp, 'a') as f:\n"
            "            f.write(json.dumps(m) + '\\n')\n"
            "    tp = m.get('type')\n"
            "    if tp == 'start':\n"
            "        sys.stdout.write(json.dumps({'type':'ready','version':1}) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "    elif tp == 'turn':\n"
            "        sys.stdout.write(json.dumps({'type':'done','ok':True,'text':'plg-ok'}) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "    elif tp == 'shutdown':\n"
            "        break\n";
        static const char k_lpi[] =
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "argv = sys.argv[1:]\n"
            "mdl = argv[argv.index('--model') + 1] if '--model' in argv else ''\n"
            "adir = argv[argv.index('--agent-dir') + 1] if '--agent-dir' in argv else ''\n"
            "mids = []\n"
            "if adir and os.path.exists(os.path.join(adir, 'models.json')):\n"
            "    d = json.load(open(os.path.join(adir, 'models.json')))\n"
            "    for pv in d.get('providers', {}).values():\n"
            "        mids.extend(x.get('id', '') for x in pv.get('models', []))\n"
            "for raw in sys.stdin:\n"
            "    m = json.loads(raw.strip())\n"
            "    if m.get('type') == 'prompt':\n"
            "        txt = f'arg_model={mdl} bridged={\",\".join(mids)}'\n"
            "        sys.stdout.write(json.dumps({'type':'response','id':m.get('id',''),'success':True}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type':'message_update','assistantMessageEvent':{'type':'text_delta','delta':txt}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type':'message_end','message':{'role':'assistant','stopReason':'stop','content':[{'type':'text','text':txt}]}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'type':'agent_settled'}) + '\\n')\n"
            "        sys.stdout.flush()\n";
        static const char k_lcx[] =
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "tp = {}\n"
            "for raw in sys.stdin:\n"
            "    m = json.loads(raw.strip())\n"
            "    meth, mid, params = m.get('method', ''), m.get('id'), m.get('params') or {}\n"
            "    if meth == 'initialize':\n"
            "        sys.stdout.write(json.dumps({'id':mid,'result':{}}) + '\\n')\n"
            "    elif meth == 'thread/start':\n"
            "        tp = params\n"
            "        sys.stdout.write(json.dumps({'id':mid,'result':{'thread':{'id':'cx-lora-1'},'model':tp.get('model','')}}) + '\\n')\n"
            "    elif meth == 'turn/start':\n"
            "        sys.stdout.write(json.dumps({'id':mid,'result':{'turn':{'id':'t1'}}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'method':'item/agentMessage/delta','params':{'delta':f'cx_model={tp.get(\"model\",\"\")}'}}) + '\\n')\n"
            "        sys.stdout.write(json.dumps({'method':'turn/completed','params':{'turn':{'id':'t1','status':'completed'}}}) + '\\n')\n"
            "    sys.stdout.flush()\n";
        CHECK(write_atomic(mock_plg, k_lplg, strlen(k_lplg), 0755) == 0);
        CHECK(write_atomic(mock_pi, k_lpi, strlen(k_lpi), 0755) == 0);
        CHECK(write_atomic(mock_cx, k_lcx, strlen(k_lcx), 0755) == 0);
        setenv("LORA_LOG", in_log, 1);

        /* bs-jsonl start and config */
        {
            BsConfig cfg;
            config_init_defaults(&cfg);
            cfg.no_mcp = true;
            cfg.update_check = false;
            free(cfg.provider);
            cfg.provider = bs_strdup("mockloc");
            free(cfg.model);
            cfg.model = bs_strdup("local/Base-35B");
            free(cfg.harness);
            cfg.harness = bs_strdup("lp");
            h_add_custom(&cfg, "lp", "bs-jsonl", mock_plg, "lp", NULL, 0, NULL, NULL);
            free(cfg.harnesses[0].lora);
            cfg.harnesses[0].lora = bs_strdup("coder");

            AgentSession s;
            memset(&s, 0, sizeof(s));
            CHECK(agent_start(&s, &cfg, tdir, NULL, false, true) == 0);
            Buf out;
            buf_init(&out);
            LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0);
            CHECK_STR(out.data, "plg-ok");

            snprintf(s.lora_override, sizeof(s.lora_override), "alt");
            bs_harness_cache_ui(&s);
            harness_on_config_change(&s);
            agent_shutdown(&s);

            Buf lraw;
            buf_init(&lraw);
            CHECK(read_file_buf(in_log, 65536, &lraw) == 0 && lraw.len > 0);
            bool saw_start = false, saw_cfg = false;
            Arena la;
            arena_init(&la, 4096);
            char *cur = lraw.data;
            while (cur && *cur) {
                char *nl = strchr(cur, '\n');
                size_t llen = nl ? (size_t)(nl - cur) : strlen(cur);
                if (llen > 0) {
                    arena_reset(&la);
                    Json *m = json_parse(&la, cur, llen, NULL, 0);
                    const char *tp = m ? json_str(m, "type", "") : "";
                    if (!strcmp(tp, "start")) {
                        saw_start = true;
                        CHECK_STR(json_str(m, "model", ""), "local/Base-35B:coder");
                        CHECK_STR(json_str(m, "base_model", ""), "local/Base-35B");
                        CHECK_STR(json_str(m, "lora", ""), "coder");
                    } else if (!strcmp(tp, "config")) {
                        saw_cfg = true;
                        CHECK_STR(json_str(m, "model", ""), "local/Base-35B:alt");
                        CHECK_STR(json_str(m, "base_model", ""), "local/Base-35B");
                        CHECK_STR(json_str(m, "lora", ""), "alt");
                    }
                }
                if (!nl) break;
                cur = nl + 1;
            }
            CHECK(saw_start && saw_cfg);
            arena_free(&la);
            buf_free(&lraw);
            buf_free(&out);
            config_free(&cfg);
        }

        /* pi-rpc bridges effective_model and base_model */
        {
            BsPaths bp;
            bs_paths_get(&bp);
            BsConfig cfg;
            config_init_defaults(&cfg);
            cfg.no_mcp = true;
            cfg.update_check = false;
            cfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
            cfg.n_providers = 1;
            cfg.providers[0].name = bs_strdup("loc");
            cfg.providers[0].base_url = bs_strdup("http://127.0.0.1:9/v1");
            cfg.providers[0].no_key = true;
            cfg.providers[0].models = (char **)calloc(1, sizeof(char *));
            cfg.providers[0].models[0] = bs_strdup("local/Base-35B");
            cfg.providers[0].n_models = 1;
            free(cfg.provider);
            cfg.provider = bs_strdup("loc");
            free(cfg.model);
            cfg.model = bs_strdup("local/Base-35B");
            free(cfg.harness);
            cfg.harness = bs_strdup("lpi");
            h_add_custom(&cfg, "lpi", "pi-rpc", mock_pi, "lpi", NULL, 0, NULL, NULL);
            free(cfg.harnesses[0].lora);
            cfg.harnesses[0].lora = bs_strdup("bscode");
            CHECK(config_save_user(&cfg) == 0);

            AgentSession s;
            memset(&s, 0, sizeof(s));
            CHECK(agent_start(&s, &cfg, tdir, NULL, false, true) == 0);
            Buf out;
            buf_init(&out);
            LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0);
            CHECK(HAS_STR(out, "arg_model=local/Base-35B:bscode"));
            CHECK(HAS_STR(out, "local/Base-35B:bscode"));
            CHECK(HAS_STR(out, "bridged=local/Base-35B:bscode,local/Base-35B"));
            buf_free(&out);
            agent_shutdown(&s);
            config_free(&cfg);
            (void)unlink(bp.config_file);
        }

        /* codex-rpc sends effective_model on non-openrouter */
        {
            BsConfig cfg;
            config_init_defaults(&cfg);
            cfg.no_mcp = true;
            cfg.update_check = false;
            free(cfg.provider);
            cfg.provider = bs_strdup("mockloc");
            free(cfg.model);
            cfg.model = bs_strdup("local-cx-1");
            free(cfg.harness);
            cfg.harness = bs_strdup("lcx");
            h_add_custom(&cfg, "lcx", "codex-rpc", mock_cx, "lcx", NULL, 0, NULL, NULL);
            free(cfg.harnesses[0].lora);
            cfg.harnesses[0].lora = bs_strdup("coder");

            AgentSession s;
            memset(&s, 0, sizeof(s));
            CHECK(agent_start(&s, &cfg, tdir, NULL, false, true) == 0);
            Buf out;
            buf_init(&out);
            LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0);
            CHECK_STR(out.data, "cx_model=local-cx-1:coder");
            buf_free(&out);
            agent_shutdown(&s);
            config_free(&cfg);
        }

        /* native sends effective_model */
        {
            static const char *const nresps[1] = {
                "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nConnection: close\r\n\r\n"
                "data: {\"choices\":[{\"delta\":{\"content\":\"nat-ok\"},\"finish_reason\":\"stop\"}]}\n\n"
                "data: [DONE]\n\n"
            };
            MockSeqSrv nsrv;
            CHECK(mock_seq_start(&nsrv, nresps, 1));
            AgentSession s;
            v223_setup_mock_session(&s, tdir, nsrv.port);
            snprintf(s.model, sizeof(s.model), "Base-35B");
            snprintf(s.lora_override, sizeof(s.lora_override), "bscode");
            bs_harness_cache_ui(&s);
            Buf out;
            buf_init(&out);
            LlmErrorCode code = LLM_OK;
            CHECK(agent_run_turn(&s, "hi", NULL, 0, &out, &code) == 0);
            mock_seq_join(&nsrv);
            CHECK_STR(out.data, "nat-ok");
            CHECK(HAS_STR(nsrv.captured_reqs, "\"model\":\"Base-35B:bscode\""));
            buf_free(&out);
            agent_shutdown(&s);
            mock_seq_free(&nsrv);
            http_pool_clear();
        }

        unsetenv("LORA_LOG");
        (void)unlink(mock_plg);
        (void)unlink(in_log);
        (void)unlink(mock_pi);
        (void)unlink(mock_cx);
    }

    /* 7. TUI /lora, ACT_LORA, top bar, /session-info, /harness hint, /settings row */
    {
        BsPaths bp;
        bs_paths_get(&bp);
        BsConfig cfg;
        config_init_defaults(&cfg);
        cfg.no_mcp = true;
        cfg.update_check = false;
        cfg.providers = (ProviderConfig *)calloc(1, sizeof(ProviderConfig));
        cfg.n_providers = 1;
        cfg.providers[0].name = bs_strdup("loc");
        cfg.providers[0].base_url = bs_strdup("http://127.0.0.1:9/v1");
        cfg.providers[0].no_key = true;
        cfg.providers[0].models = (char **)calloc(5, sizeof(char *));
        cfg.providers[0].models[0] = bs_strdup("local/Qwen4-35B-NVFP4");
        cfg.providers[0].models[1] = bs_strdup("local/Qwen4-35B-NVFP4:bscode");
        cfg.providers[0].models[2] = bs_strdup("local/Qwen4-35B-NVFP4+oppi");
        cfg.providers[0].models[3] = bs_strdup("local/Qwen4-35B-NVFP4:free");
        cfg.providers[0].models[4] = bs_strdup("local/Qwen4-35B-NVFP4:nitro");
        cfg.providers[0].n_models = 5;
        free(cfg.provider);
        cfg.provider = bs_strdup("loc");
        free(cfg.model);
        cfg.model = bs_strdup("local/Qwen4-35B-NVFP4");
        free(cfg.harness);
        cfg.harness = bs_strdup("h-oppi");
        h_add_custom(&cfg, "h-oppi", "bs-jsonl", "/bin/echo", "oppi h", NULL, 0, NULL, NULL);
        free(cfg.harnesses[0].lora);
        cfg.harnesses[0].lora = bs_strdup("oppi");
        h_add_custom(&cfg, "h-bscode", "bs-jsonl", "/bin/echo", "bs h", NULL, 0, NULL, NULL);
        free(cfg.harnesses[1].lora);
        cfg.harnesses[1].lora = bs_strdup("bscode");
        CHECK(config_save_user(&cfg) == 0);

        AgentSession s;
        memset(&s, 0, sizeof(s));
        CHECK(agent_start(&s, &cfg, proj, NULL, false, true) == 0);
        TuiState ts;
        p2_init_tui(&ts, &s);
        char rbuf[65536], sbuf[65536];

        /* Top bar updates effective_model when switching harness */
        ts.cols = 120; ts.rows = 24; ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "balllvin/Qwen4-35B-NVFP4+oppi") != NULL);

        CHECK(agent_set_harness(&s, "h-bscode") == 0);
        ts.prev_cols = 0; ts.prev_rows = 0;
        CHECK(capture_tui_render(&ts, rbuf, sizeof(rbuf)) > 0);
        strip_ansi_text(rbuf, sbuf, sizeof(sbuf));
        CHECK(strstr(sbuf, "balllvin/Qwen4-35B-NVFP4:bscode") != NULL);

        /* /lora picker opens ACT_LORA with discovered :* and +* adapters, none, inherit (no :free/:nitro) */
        tui_exec_slash_command(&ts, "/lora");
        CHECK(ts.modal.type == MODAL_PICKER && ts.modal.act == ACT_LORA && ts.modal.searchable);
        bool has_none = false, has_inh = false, has_bs = false, has_op = false, has_free = false, has_nitro = false;
        for (size_t i = 0; i < ts.modal.n_items; i++) {
            const char *v = ts.modal.items[i].value ? ts.modal.items[i].value : "";
            if (!strcmp(v, "none")) has_none = true;
            else if (!strcmp(v, "inherit")) has_inh = true;
            else if (!strcmp(v, "bscode")) has_bs = true;
            else if (!strcmp(v, "oppi")) has_op = true;
            else if (!strcmp(v, "free")) has_free = true;
            else if (!strcmp(v, "nitro")) has_nitro = true;
        }
        CHECK(has_none && has_inh && has_bs && has_op && !has_free && !has_nitro);

        /* /lora session override & inherit */
        tui_exec_lora_picker(&ts, "session", "custom-ad");
        CHECK_STR(s.active_lora, "custom-ad");
        CHECK_STR(s.effective_model, "local/Qwen4-35B-NVFP4:custom-ad");
        tui_exec_slash_command(&ts, "/lora inherit --session");
        CHECK_STR(s.active_lora, "bscode");

        /* /session-info shows model, base_model, lora */
        tui_exec_slash_command(&ts, "/session-info");
        CHECK(ts.modal.type == MODAL_TEXT);
        bool si_m = false, si_b = false, si_l = false;
        for (size_t i = 0; i < ts.modal.n_tlines; i++) {
            const char *ln = ts.modal.tlines[i] ? ts.modal.tlines[i] : "";
            if (strstr(ln, "model: balllvin/Qwen4-35B-NVFP4:bscode")) si_m = true;
            if (strstr(ln, "base_model: balllvin/Qwen4-35B-NVFP4")) si_b = true;
            if (strstr(ln, "lora: bscode")) si_l = true;
        }
        CHECK(si_m && si_b && si_l);

        /* /harness picker hint appends lora:<name> */
        tui_exec_slash_command(&ts, "/harness");
        CHECK(ts.modal.type == MODAL_PICKER && ts.modal.act == ACT_HARNESS);
        bool h_hint = false;
        for (size_t i = 0; i < ts.modal.n_items; i++) {
            if (ts.modal.items[i].value && !strcmp(ts.modal.items[i].value, "h-bscode") &&
                ts.modal.items[i].hint && strstr(ts.modal.items[i].hint, "lora:bscode"))
                h_hint = true;
        }
        CHECK(h_hint);

        /* /settings includes lora row */
        tui_exec_slash_command(&ts, "/settings");
        CHECK(ts.modal.type == MODAL_PICKER && ts.modal.act == ACT_SETTINGS);
        bool s_lora = false;
        for (size_t i = 0; i < ts.modal.n_items; i++) {
            if (ts.modal.items[i].label && !strcmp(ts.modal.items[i].label, "lora") &&
                ts.modal.items[i].value && !strcmp(ts.modal.items[i].value, "__cmd:/lora"))
                s_lora = true;
        }
        CHECK(s_lora);

        v223_cleanup_tui(&ts, false);
        agent_shutdown(&s);
        config_free(&cfg);
        (void)unlink(bp.config_file);
    }

    rm_tree(tdir);
    if (saved_home[0]) setenv("HOME", saved_home, 1); else unsetenv("HOME");
    if (saved_bs[0]) setenv("BS_HOME", saved_bs, 1); else unsetenv("BS_HOME");
    if (saved_h[0]) setenv("BS_HARNESS", saved_h, 1); else unsetenv("BS_HARNESS");
    if (saved_l[0]) setenv("BS_LORA", saved_l, 1); else unsetenv("BS_LORA");
}

typedef struct { Buf last; int calls; bool ret; } OscTestCtx;
static bool osc_test_cb(const char *d, size_t l, void *ctx) {
    OscTestCtx *c = (OscTestCtx *)ctx;
    c->calls++;
    buf_clear(&c->last);
    buf_push(&c->last, d, l);
    return c->ret;
}
static void test_osc52_filter_suite(void) {
    Osc52Filter f = {0};
    Buf out; buf_init(&out);
    OscTestCtx ctx = {0};
    ctx.ret = true;

    /* 1. BEL-terminated OSC-52 stripped when handled */
    const char *s1 = "A\x1b]52;c;aGVsbG8=\x07" "B";
    bs_osc52_filter_feed(&f, (const uint8_t *)s1, strlen(s1), &out, osc_test_cb, &ctx);
    CHECK(ctx.calls == 1 && ctx.last.data && !strcmp(ctx.last.data, "hello"));
    CHECK(out.data && !strcmp(out.data, "AB"));

    /* 2. ST-terminated OSC-52 split 1 byte at a time */
    buf_clear(&out); ctx.calls = 0;
    const char *s2 = "X\x1b]52;c;d29ybGQ=\x1b\\Y";
    for (size_t i = 0; s2[i]; i++)
        bs_osc52_filter_feed(&f, (const uint8_t *)&s2[i], 1, &out, osc_test_cb, &ctx);
    CHECK(ctx.calls == 1 && ctx.last.data && !strcmp(ctx.last.data, "world"));
    CHECK(out.data && !strcmp(out.data, "XY"));

    /* 3. Non-52 OSC and CSI pass through untouched */
    buf_clear(&out); ctx.calls = 0;
    const char *s3 = "\x1b]0;title\x07\x1b[31mhi\x1b[0m";
    bs_osc52_filter_feed(&f, (const uint8_t *)s3, strlen(s3), &out, osc_test_cb, &ctx);
    CHECK(ctx.calls == 0);
    CHECK(out.len == strlen(s3) && !memcmp(out.data, s3, out.len));

    /* 4. Unhandled OSC-52 (callback returns false) forwarded verbatim */
    buf_clear(&out); ctx.calls = 0; ctx.ret = false;
    const char *s4 = "\x1b]52;c;b2s=\x1b\\";
    bs_osc52_filter_feed(&f, (const uint8_t *)s4, strlen(s4), &out, osc_test_cb, &ctx);
    CHECK(ctx.calls == 1 && ctx.last.data && !strcmp(ctx.last.data, "ok"));
    CHECK(out.len == strlen(s4) && !memcmp(out.data, s4, out.len));

    /* 5. Oversized sequence flushes and resets without calling callback */
    buf_clear(&out); ctx.calls = 0; ctx.ret = true;
    Buf big; buf_init(&big);
    buf_puts(&big, "\x1b]52;c;");
    for (size_t i = 0; i < 197000; i++) buf_push_c(&big, 'A');
    buf_push_c(&big, 0x07);
    bs_osc52_filter_feed(&f, (const uint8_t *)big.data, big.len, &out, osc_test_cb, &ctx);
    CHECK(ctx.calls == 0);
    CHECK(out.len == big.len && f.st == 0);
    buf_free(&big);
    buf_free(&ctx.last);
    buf_free(&f.raw);
    buf_free(&out);
}

int main(void) {
    signal(SIGPIPE, SIG_IGN);
    setup_env_root();
    test_util_and_json();
    test_zstd_and_sessions();
    test_config_and_models();
    test_guard_and_sandbox();
    test_llm_and_tls();
    test_tools_and_skills();
    test_critic_regressions();
    test_v22_subagents_and_persistence();
    test_bgjobs_suite();
    test_screen_and_tiles_suite();
    test_markdown_suite();
    test_v221_perf_compaction_and_chat_search();
    test_v223_queue_reliability_and_resize();
    test_phase2_ui_selection_resilience();
    test_v224_async_subagents_and_perf();
    test_phase4_regressions();
    test_v231_regressions();
    test_v233_regressions();
    test_v235_regressions();
    test_bs10_nano_solospec();
    test_v240_ptc_dsh_rc4();
    test_tui_diff_no_flicker();
    test_max_steps_unlimited();
    test_headless_improvements();
    test_liveness_governor_and_dov_ps();
    test_v250_standalone_storage();
    test_harnesses_suite();
    test_harnesses_phase2_suite();
    test_harness_lora_suite();
    test_osc52_filter_suite();
    {
        BsConfig c; config_init_defaults(&c);
        CHECK(c.max_total_agents == 20);
        CHECK(!bs_route_uses_local_slot(&c, "openrouter", "https://openrouter.ai/api/v1"));
        CHECK(!bs_route_uses_local_slot(&c, "openai", "https://api.openai.com/v1"));
        CHECK(bs_route_uses_local_slot(&c, "mac-qwen4", "https://192.168.154.44:7473/v1/proxy/8097/v1"));
        CHECK(bs_route_uses_local_slot(&c, "qwen4", "http://127.0.0.1:8097/v1"));
        config_free(&c);
    }
    http_pool_clear();
    rm_tree(g_root);
    printf("PASS: %d, FAIL: %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
