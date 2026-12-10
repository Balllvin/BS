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
        free(att.path); free(att.b64);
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
    CHECK(fabs(cr0.stats.cache_hit_pct - 80.0) < 0.1 && fabs(cr0.stats.decode_tok_s - 150.5) < 0.2);
    CHECK(fabs(cr0.stats.ttft_ms - 42.0) < 0.2);
    CHECK(HAS_STR(srv0.captured_req, "\"include_usage\":true"));
    buf_free(&srv0.captured_req); chat_response_free(&cr0);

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
    char log_path[256]; snprintf(log_path, sizeof(log_path), "/tmp/bscode-bg-%ld-%s.log", (long)getpid(), id);
    struct stat st; CHECK(stat(log_path, &st) == 0);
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

    buf_free(&sr);
    agent_shutdown(&cs);
    config_free(&cfg);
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
    http_pool_clear();
    rm_tree(g_root);
    printf("PASS: %d, FAIL: %d\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
