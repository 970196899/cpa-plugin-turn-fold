#include <atomic>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <future>
#include <iostream>
#include <new>
#include <string>
#include <thread>
#include <vector>

#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include "base64.hpp"
#include "config.hpp"
#include "folder.hpp"
#include "json.hpp"
#include "local_http.hpp"
#include "management.hpp"
#include "plugin_core.hpp"
#include "provider_autodetect.hpp"
#include "sha256.hpp"
#include "state_store.hpp"
#include "session_observation.hpp"

namespace xctf {

thread_local std::function<void()> gpt_commit_hook, gpt_lifecycle_hook;
thread_local std::function<void()> observation_construct_hook, observation_publish_hook;
thread_local int observation_scans = 0;
void test_observation_construct() { if(auto hook=std::exchange(observation_construct_hook,{}))hook(); }
void test_observation_publish() { if(auto hook=std::exchange(observation_publish_hook,{}))hook(); }

void test_gpt_before_commit() {
    if (auto hook = std::exchange(gpt_commit_hook, {})) hook();
}

void test_gpt_after_lifecycle_advance() {
    if (auto hook = std::exchange(gpt_lifecycle_hook, {})) hook();
}

} // namespace xctf

namespace {

std::atomic<bool> g_fail_new{false};
std::atomic<int> g_fail_after_n_allocs{-1};
std::atomic<int> g_alloc_during_test{0};
std::atomic<int> g_failed_new_attempts{0};
std::atomic<int> g_live_allocs{0};

} // namespace

void* operator new(std::size_t sz) {
    if (g_fail_new.load(std::memory_order_relaxed)) {
        g_failed_new_attempts.fetch_add(1, std::memory_order_relaxed);
        throw std::bad_alloc();
    }
    int rem = g_fail_after_n_allocs.load(std::memory_order_relaxed);
    if (rem >= 0) {
        if (rem == 0) {
            g_failed_new_attempts.fetch_add(1, std::memory_order_relaxed);
            throw std::bad_alloc();
        }
        g_fail_after_n_allocs.store(rem - 1, std::memory_order_relaxed);
    }
    g_alloc_during_test.fetch_add(1, std::memory_order_relaxed);
    void* p = std::malloc(sz == 0 ? 1 : sz);
    if (!p) {
        throw std::bad_alloc();
    }
    g_live_allocs.fetch_add(1, std::memory_order_relaxed);
    return p;
}

void operator delete(void* p) noexcept {
    if (p) {
        g_live_allocs.fetch_sub(1, std::memory_order_relaxed);
        std::free(p);
    }
}

void operator delete(void* p, std::size_t) noexcept {
    if (p) {
        g_live_allocs.fetch_sub(1, std::memory_order_relaxed);
        std::free(p);
    }
}

namespace {

int g_failures = 0;

class ScopedTestWatchdog {
public:
    explicit ScopedTestWatchdog(int timeout_ms) : done_(false) {
        worker_ = std::thread([this, timeout_ms]() {
            std::unique_lock<std::mutex> lk(mu_);
            if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [this]() { return done_; })) {
                std::cerr << "[WATCHDOG] Test hung beyond " << timeout_ms << "ms; aborting.\n";
                std::_Exit(1);
            }
        });
    }
    ~ScopedTestWatchdog() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            done_ = true;
        }
        cv_.notify_all();
        if (worker_.joinable()) {
            worker_.join();
        }
    }

private:
    std::mutex mu_;
    std::condition_variable cv_;
    bool done_;
    std::thread worker_;
};

void check(bool cond, const char* expr, const char* file, int line, const std::string& msg = "") {
    if (!cond) {
        ++g_failures;
        std::cerr << "[FAIL] " << file << ":" << line << " (" << expr << ")";
        if (!msg.empty()) {
            std::cerr << " -- " << msg;
        }
        std::cerr << "\n";
    }
}

#define CHECK(expr) check((expr), #expr, __FILE__, __LINE__)
#define CHECK_EQ(a, b)                                                                            \
    do {                                                                                          \
        auto _va = (a);                                                                           \
        auto _vb = (b);                                                                           \
        if (!(_va == _vb)) {                                                                      \
            ++g_failures;                                                                         \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " (" << #a << " == " << #b   \
                      << ") got [" << _va << "] vs [" << _vb << "]\n";                            \
        }                                                                                         \
    } while (0)

void test_base64_roundtrip_and_invalid() {
    using namespace xctf;
    // Empty
    CHECK_EQ(base64_encode(""), std::string(""));
    std::string out;
    CHECK(base64_decode("", out));
    CHECK_EQ(out, std::string(""));

    // Standard RFC 4648 vectors + UTF-8 Chinese + binary bytes
    CHECK_EQ(base64_encode("f"), std::string("Zg=="));
    CHECK_EQ(base64_encode("fo"), std::string("Zm8="));
    CHECK_EQ(base64_encode("foo"), std::string("Zm9v"));
    CHECK_EQ(base64_encode("foobar"), std::string("Zm9vYmFy"));

    std::string utf8 = u8"星驰 100 轮折叠测试";
    std::string enc = base64_encode(utf8);
    CHECK(base64_decode(enc, out));
    CHECK_EQ(out, utf8);

    std::string bin;
    for (int i = 0; i < 256; ++i) {
        bin.push_back(static_cast<char>(i));
    }
    std::string bin_enc = base64_encode(bin);
    CHECK(base64_decode(bin_enc, out));
    CHECK_EQ(out, bin);

    // Invalid inputs must be rejected
    CHECK(!base64_decode("abc", out));       // non-multiple of 4
    CHECK(!base64_decode("ab=c", out));      // padding in middle
    CHECK(!base64_decode("ab==", out));      // non-zero unused bits? Wait: 'b' = 27 = 011011, low 4 bits non-zero
    CHECK(!base64_decode("!!!!", out));      // illegal chars
    CHECK(!base64_decode("====", out));      // all padding
}

void test_json_order_and_number_preservation() {
    using namespace xctf;
    std::string input = R"({"z":1.0,"a":0,"m":true,"n":null,"e":1e+05,"neg":-0.00})";
    JsonValue v;
    std::string err;
    CHECK(json_parse(input, v, &err));
    CHECK(v.is_object());
    CHECK_EQ(json_stringify(v), input);
}

void test_json_utf16_surrogate_and_escapes() {
    using namespace xctf;
    // Surrogate pair \uD83D\uDE00 -> UTF-8 😀 (F0 9F 98 80), plus control escapes
    std::string input = "{\"emoji\":\"\\uD83D\\uDE00\",\"ctrl\":\"a\\nb\\tc\\\"d\\\\e\\u0001\"}";
    JsonValue v;
    std::string err;
    CHECK(json_parse(input, v, &err));
    CHECK(v.is_object());
    const JsonValue* emoji = v.find("emoji");
    CHECK(emoji != nullptr && emoji->is_string());
    if (emoji && emoji->is_string()) {
        std::string expected_emoji("\xF0\x9F\x98\x80", 4);
        CHECK_EQ(emoji->as_string(), expected_emoji);
    }
    const JsonValue* ctrl = v.find("ctrl");
    CHECK(ctrl != nullptr && ctrl->is_string());
    if (ctrl && ctrl->is_string()) {
        std::string expected_ctrl = std::string("a\nb\tc\"d\\e") + std::string("\x01", 1);
        CHECK_EQ(ctrl->as_string(), expected_ctrl);
    }

    // Round-trip stringify -> parse
    std::string dumped = json_stringify(v);
    JsonValue v2;
    CHECK(json_parse(dumped, v2, &err));
    CHECK_EQ(json_stringify(v2), dumped);

    // Lone surrogates must fail
    JsonValue bad;
    CHECK(!json_parse("\"\\uD83D\"", bad, &err));
    CHECK(!json_parse("\"\\uDE00\"", bad, &err));
}

void test_json_invalid_and_deep_nesting() {
    using namespace xctf;
    JsonValue v;
    std::string err;

    // 600-level deep nesting must succeed without stack overflow (parse, stringify, destruct)
    std::string deep;
    deep.reserve(1300);
    for (int i = 0; i < 600; ++i) deep.push_back('[');
    deep += "{\"k\":1}";
    for (int i = 0; i < 600; ++i) deep.push_back(']');

    CHECK(json_parse(deep, v, &err));
    CHECK_EQ(json_stringify(v), deep);

    // Zero-allocation iterative destruction & exception unwinding under forced bad_alloc
    {
        JsonValue deep_v;
        CHECK(json_parse(deep, deep_v, &err));
        g_alloc_during_test.store(0);
        g_fail_new.store(true);
        deep_v.clear_iterative(); // Must NOT allocate and must NOT throw/terminate
        g_fail_new.store(false);
        CHECK_EQ(g_alloc_during_test.load(), 0);
        CHECK(deep_v.is_null());
    }
    {
        bool caught = false;
        try {
            JsonValue deep_v;
            CHECK(json_parse(deep, deep_v, &err));
            g_fail_new.store(true);
            throw std::bad_alloc(); // Destructor of deep_v runs while operator new fails
        } catch (const std::bad_alloc&) {
            g_fail_new.store(false);
            caught = true;
        }
        CHECK(caught);
    }

    // Mid-copy bad_alloc exception safety: copy-ctor & copy-assign must not leak partial subtree,
    // source stays unchanged, and failed copy-assign target stays unchanged.
    {
        std::string sample = R"({"outer":[1,2,{"nested":"value_long_enough_to_heap_allocate_1234567890","arr":[true,false,null,{"deep":"another_long_string_1234567890"}]}]})";
        JsonValue src;
        CHECK(json_parse(sample, src, &err));
        std::string target_orig = R"({"keep":"original_target_value_1234567890"})";
        JsonValue dst;
        CHECK(json_parse(target_orig, dst, &err));

        // Fail after 2 successful allocations inside copy constructor
        int live_before = g_live_allocs.load();
        bool ctor_threw = false;
        g_fail_after_n_allocs.store(2);
        try {
            JsonValue copy_val(src);
            (void)copy_val;
        } catch (const std::bad_alloc&) {
            ctor_threw = true;
        }
        g_fail_after_n_allocs.store(-1);
        CHECK(ctor_threw);
        CHECK_EQ(g_live_allocs.load(), live_before);
        CHECK_EQ(json_stringify(src), sample);

        // Fail after 3 successful allocations inside copy assignment
        live_before = g_live_allocs.load();
        bool assign_threw = false;
        g_fail_after_n_allocs.store(3);
        try {
            dst = src;
        } catch (const std::bad_alloc&) {
            assign_threw = true;
        }
        g_fail_after_n_allocs.store(-1);
        CHECK(assign_threw);
        CHECK_EQ(g_live_allocs.load(), live_before);
        CHECK_EQ(json_stringify(src), sample);
        CHECK_EQ(json_stringify(dst), target_orig);
    }

    // Malformed inputs must fail with non-empty error
    const char* bad_inputs[] = {
        "",
        "{",
        "[1,2,]",
        "{\"a\":1 \"b\":2}",
        "01",
        "\"unterminated",
        "true false",
        "{\"a\":undefined}"
    };
    for (const char* bad : bad_inputs) {
        JsonValue bv;
        std::string berr;
        CHECK(!json_parse(bad, bv, &berr));
        CHECK(!berr.empty());
    }
}

void test_config_yaml_parsing() {
    using namespace xctf;
    // Empty YAML -> defaults
    std::vector<std::string> warnings;
    PluginConfig cfg = parse_plugin_config_yaml("", &warnings);
    CHECK_EQ(cfg.target_host, std::string("api.xingchiapi.com"));
    CHECK_EQ(cfg.trigger_turns, 95);
    CHECK_EQ(cfg.keep_turns, 40);
    CHECK(warnings.empty());

    // Quoted values, trailing comments, nested store: block ignored
    std::string yaml =
        "enabled: true\n"
        "store:\n"
        "  name: fake\n"
        "  target_host: evil.example.com\n"
        "  trigger_turns: 10\n"
        "  keep_turns: 5\n"
        "target_host: \"API.XingChiAPI.com\" # host comment\n"
        "trigger_turns: 90 # comment\n"
        "keep_turns: 35\n";
    warnings.clear();
    cfg = parse_plugin_config_yaml(yaml, &warnings);
    CHECK_EQ(cfg.target_host, std::string("api.xingchiapi.com"));
    CHECK_EQ(cfg.trigger_turns, 90);
    CHECK_EQ(cfg.keep_turns, 35);
    CHECK(warnings.empty());

    // Invalid thresholds: keep >= trigger -> fallback to (95, 40) with warning
    warnings.clear();
    cfg = parse_plugin_config_yaml("trigger_turns: 40\nkeep_turns: 40\n", &warnings);
    CHECK_EQ(cfg.trigger_turns, 95);
    CHECK_EQ(cfg.keep_turns, 40);
    CHECK(!warnings.empty());

    // Invalid thresholds: keep <= 0
    warnings.clear();
    cfg = parse_plugin_config_yaml("trigger_turns: 95\nkeep_turns: 0\n", &warnings);
    CHECK_EQ(cfg.trigger_turns, 95);
    CHECK_EQ(cfg.keep_turns, 40);
    CHECK(!warnings.empty());

    // Invalid non-integer
    warnings.clear();
    cfg = parse_plugin_config_yaml("trigger_turns: abc\nkeep_turns: 40\n", &warnings);
    CHECK_EQ(cfg.trigger_turns, 95);
    CHECK_EQ(cfg.keep_turns, 40);
    CHECK(!warnings.empty());

    // Empty target_host falls back to default
    warnings.clear();
    cfg = parse_plugin_config_yaml("target_host: \"   \"\n", &warnings);
    CHECK_EQ(cfg.target_host, std::string("api.xingchiapi.com"));

    // target_auth_ids: comma-separated string, inline YAML array, and block sequence
    warnings.clear();
    cfg = parse_plugin_config_yaml(
        "target_auth_ids: \"codex:apikey:aaa111, claude:apikey:bbb222 , \"\n", &warnings);
    CHECK_EQ(cfg.target_auth_ids.size(), size_t(2));
    CHECK_EQ(cfg.target_auth_ids[0], std::string("codex:apikey:aaa111"));
    CHECK_EQ(cfg.target_auth_ids[1], std::string("claude:apikey:bbb222"));

    cfg = parse_plugin_config_yaml(
        "target_auth_ids:\n"
        "  - codex:apikey:ccc333\n"
        "  - \"claude:apikey:ddd444\" # comment\n"
        "store:\n"
        "  - ignored_nested_item\n",
        &warnings);
    CHECK_EQ(cfg.target_auth_ids.size(), size_t(2));
    CHECK_EQ(cfg.target_auth_ids[0], std::string("codex:apikey:ccc333"));
    CHECK_EQ(cfg.target_auth_ids[1], std::string("claude:apikey:ddd444"));

    cfg = parse_plugin_config_yaml("target_auth_ids: [\"id1\", 'id2']\n", &warnings);
    CHECK_EQ(cfg.target_auth_ids.size(), size_t(2));
    CHECK_EQ(cfg.target_auth_ids[0], std::string("id1"));
    CHECK_EQ(cfg.target_auth_ids[1], std::string("id2"));

    // v0.2 RequestConfigSnapshot / RefreshConfig split & new settings
    {
        warnings.clear();
        PluginConfig def_cfg = parse_plugin_config_yaml("", &warnings);
        RequestConfigSnapshot req_snap = def_cfg.request_snapshot();
        RefreshConfig ref_cfg = def_cfg.refresh_config();
        CHECK_EQ(req_snap.target_host, std::string("api.xingchiapi.com"));
        CHECK_EQ(req_snap.trigger_turns, 95);
        CHECK_EQ(req_snap.keep_turns, 40);
        CHECK_EQ(ref_cfg.target_name_prefix, std::string(u8"星驰API"));
        CHECK_EQ(ref_cfg.management_url, std::string("http://127.0.0.1:8317"));
        CHECK_EQ(ref_cfg.management_key, std::string(""));
        CHECK_EQ(ref_cfg.refresh_interval_seconds, 60);
        CHECK(warnings.empty());
    }
    {
        // Custom UTF-8 prefix, trailing slashes stripped on management_url, nested store ignored
        std::string y2 =
            "store:\n"
            "  target_name_prefix: WRONG_PREFIX\n"
            "  management_url: http://evil.local:9999\n"
            "  management_key: WRONG_KEY\n"
            "  refresh_interval_seconds: 5\n"
            "target_name_prefix: \"星驰API-自定义\"\n"
            "management_url: \"http://127.0.0.1:8317///\"\n"
            "management_key: \"secret_mgmt_tok_001\"\n"
            "refresh_interval_seconds: 30\n";
        warnings.clear();
        PluginConfig c2 = parse_plugin_config_yaml(y2, &warnings);
        CHECK_EQ(c2.target_name_prefix, std::string(u8"星驰API-自定义"));
        CHECK_EQ(c2.management_url, std::string("http://127.0.0.1:8317"));
        CHECK_EQ(c2.management_key, std::string("secret_mgmt_tok_001"));
        CHECK_EQ(c2.refresh_interval_seconds, 30);
        CHECK(warnings.empty());
    }
    {
        // Explicit empty target_name_prefix disables auto-detect (does NOT fall back to default)
        warnings.clear();
        PluginConfig c3 = parse_plugin_config_yaml("target_name_prefix: \"\"\n", &warnings);
        CHECK_EQ(c3.target_name_prefix, std::string(""));
        CHECK(warnings.empty());
    }
    {
        // Invalid refresh_interval_seconds and invalid management_url fall back with warnings (never leaking management_key)
        for (const char* bad_iv : {"0", "-5", "abc"}) {
            warnings.clear();
            std::string y = std::string("management_key: \"SUPER_SECRET_KEY_XYZ\"\n") +
                            "refresh_interval_seconds: " + bad_iv + "\n" +
                            "management_url: \"ftp://bad.host\"\n";
            PluginConfig c4 = parse_plugin_config_yaml(y, &warnings);
            CHECK_EQ(c4.refresh_interval_seconds, 60);
            CHECK_EQ(c4.management_url, std::string("http://127.0.0.1:8317"));
            CHECK(warnings.size() >= 2);
            for (const auto& w : warnings) {
                CHECK(w.find("SUPER_SECRET_KEY_XYZ") == std::string::npos);
            }
        }
    }
}

void test_url_host_extraction() {
    using namespace xctf;
    CHECK_EQ(extract_url_host("https://api.xingchiapi.com/v1"), std::string("api.xingchiapi.com"));
    CHECK_EQ(extract_url_host("HTTPS://API.XINGCHIAPI.COM:443/v1/responses?a=1#frag"),
             std::string("api.xingchiapi.com"));
    CHECK_EQ(extract_url_host("http://user:pass@api.xingchiapi.com:8080/v1"),
             std::string("api.xingchiapi.com"));
    CHECK_EQ(extract_url_host("api.xingchiapi.com."), std::string("api.xingchiapi.com"));
    CHECK_EQ(extract_url_host("https://[2001:db8::1]:8443/v1"), std::string("2001:db8::1"));
    CHECK_EQ(extract_url_host(""), std::string(""));
    CHECK_EQ(extract_url_host("   "), std::string(""));

    CHECK(host_matches("https://api.xingchiapi.com/v1", "api.xingchiapi.com"));
    CHECK(host_matches("https://API.XINGCHIAPI.COM", "api.xingchiapi.com"));
    CHECK(!host_matches("https://evil-api.xingchiapi.com/v1", "api.xingchiapi.com"));
    CHECK(!host_matches("https://api.xingchiapi.com.evil.com/v1", "api.xingchiapi.com"));
    CHECK(!host_matches("", "api.xingchiapi.com"));
}

std::string make_claude_tool_req(int turns, bool trailing_text_on_last = true, int parallel_calls = 1) {
    using namespace xctf;
    JsonValue root = JsonValue::make_object();
    root.set("model", JsonValue::make_string("gpt-6.1-sol"));
    root.set("max_tokens", JsonValue::make_int(64));
    root.set("system", JsonValue::make_string("You are helpful."));
    JsonValue msgs = JsonValue::make_array();
    {
        JsonValue u = JsonValue::make_object();
        u.set("role", JsonValue::make_string("user"));
        u.set("content", JsonValue::make_string("Start task"));
        msgs.as_array().push_back(std::move(u));
    }
    for (int i = 0; i < turns; ++i) {
        JsonValue a = JsonValue::make_object();
        a.set("role", JsonValue::make_string("assistant"));
        JsonValue acontent = JsonValue::make_array();
        JsonValue u = JsonValue::make_object();
        u.set("role", JsonValue::make_string("user"));
        JsonValue ucontent = JsonValue::make_array();
        for (int p = 0; p < parallel_calls; ++p) {
            std::string cid = "toolu_" + std::to_string(i) + "_" + std::to_string(p);
            JsonValue tu = JsonValue::make_object();
            tu.set("type", JsonValue::make_string("tool_use"));
            tu.set("id", JsonValue::make_string(cid));
            tu.set("name", JsonValue::make_string("read_file_" + std::to_string(i)));
            JsonValue inp = JsonValue::make_object();
            inp.set("path", JsonValue::make_string("f_" + std::to_string(i) + "_" + std::to_string(p)));
            tu.set("input", std::move(inp));
            acontent.as_array().push_back(std::move(tu));

            JsonValue tr = JsonValue::make_object();
            tr.set("type", JsonValue::make_string("tool_result"));
            tr.set("tool_use_id", JsonValue::make_string(cid));
            tr.set("content", JsonValue::make_string("res_" + std::to_string(i) + "_" + std::to_string(p)));
            ucontent.as_array().push_back(std::move(tr));
        }
        a.set("content", std::move(acontent));
        msgs.as_array().push_back(std::move(a));
        if (trailing_text_on_last && i == turns - 1) {
            JsonValue tb = JsonValue::make_object();
            tb.set("type", JsonValue::make_string("text"));
            tb.set("text", JsonValue::make_string("Final prompt"));
            ucontent.as_array().push_back(std::move(tb));
        }
        u.set("content", std::move(ucontent));
        msgs.as_array().push_back(std::move(u));
    }
    root.set("messages", std::move(msgs));
    return json_stringify(root);
}

std::string make_claude_chat_req(int turns) {
    using namespace xctf;
    JsonValue root = JsonValue::make_object();
    root.set("model", JsonValue::make_string("gpt-6.1-sol"));
    JsonValue msgs = JsonValue::make_array();
    for (int i = 0; i < turns; ++i) {
        JsonValue u = JsonValue::make_object();
        u.set("role", JsonValue::make_string("user"));
        u.set("content", JsonValue::make_string("ping " + std::to_string(i)));
        msgs.as_array().push_back(std::move(u));
        JsonValue a = JsonValue::make_object();
        a.set("role", JsonValue::make_string("assistant"));
        a.set("content", JsonValue::make_string("pong " + std::to_string(i)));
        msgs.as_array().push_back(std::move(a));
    }
    JsonValue last_u = JsonValue::make_object();
    last_u.set("role", JsonValue::make_string("user"));
    last_u.set("content", JsonValue::make_string("Reply OK"));
    msgs.as_array().push_back(std::move(last_u));
    root.set("messages", std::move(msgs));
    return json_stringify(root);
}

int count_claude_assistant_turns(std::string_view body) {
    using namespace xctf;
    JsonValue root;
    if (!json_parse(body, root)) return -1;
    const JsonValue* msgs = root.find("messages");
    if (!msgs || !msgs->is_array()) return -1;
    int n = 0;
    for (const auto& m : msgs->as_array()) {
        const JsonValue* r = m.find("role");
        if (r && r->is_string() && r->as_string() == "assistant") ++n;
    }
    return n;
}

void test_fold_turn_thresholds_and_step() {
    using namespace xctf;
    PluginConfig cfg; // 95 / 40 / step 55

    {
        auto r0 = fold_request_body("claude", make_claude_chat_req(0), cfg);
        CHECK(r0.status == FoldStatus::Unchanged);
        auto r94 = fold_request_body("claude", make_claude_tool_req(94), cfg);
        CHECK(r94.status == FoldStatus::Unchanged);
        CHECK_EQ(r94.total_turns, 94);
    }
    struct Case { int n; int expected_f; int expected_rem; };
    Case cases[] = {
        {95, 55, 40},
        {96, 55, 41},
        {149, 55, 94},
        {150, 110, 40},
        {200, 110, 90},
    };
    for (const auto& c : cases) {
        auto res = fold_request_body("claude", make_claude_tool_req(c.n), cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(res.total_turns, c.n);
        CHECK_EQ(res.folded_turns, c.expected_f);
        CHECK_EQ(count_claude_assistant_turns(res.body), c.expected_rem);
    }
    // 3 parallel tool_use in 1 assistant message counts as 1 turn (94 turns -> unchanged)
    auto rpar = fold_request_body("claude", make_claude_tool_req(94, true, 3), cfg);
    CHECK(rpar.status == FoldStatus::Unchanged);
    CHECK_EQ(rpar.total_turns, 94);
}

void test_fold_cache_prefix_byte_identical() {
    using namespace xctf;
    PluginConfig cfg;
    // Tool turns: 96 vs 149 (identical first 96 turns)
    auto r96 = fold_request_body("claude", make_claude_tool_req(96, false), cfg);
    auto r149 = fold_request_body("claude", make_claude_tool_req(149, false), cfg);
    CHECK(r96.status == FoldStatus::Folded);
    CHECK(r149.status == FoldStatus::Folded);
    JsonValue j96, j149;
    CHECK(json_parse(r96.body, j96));
    CHECK(json_parse(r149.body, j149));
    CHECK_EQ(json_stringify(j96.find("messages")->as_array()[0]),
             json_stringify(j149.find("messages")->as_array()[0]));

    // Chat turns: 96 vs 149
    auto c96 = fold_request_body("claude", make_claude_chat_req(96), cfg);
    auto c149 = fold_request_body("claude", make_claude_chat_req(149), cfg);
    CHECK(c96.status == FoldStatus::Folded);
    CHECK(c149.status == FoldStatus::Folded);
    JsonValue jc96, jc149;
    CHECK(json_parse(c96.body, jc96));
    CHECK(json_parse(c149.body, jc149));
    CHECK_EQ(json_stringify(jc96.find("messages")->as_array()[0]),
             json_stringify(jc149.find("messages")->as_array()[0]));

    // 150 turns switches to F=110
    auto r150 = fold_request_body("claude", make_claude_tool_req(150), cfg);
    CHECK(r150.status == FoldStatus::Folded);
    CHECK_EQ(r150.folded_turns, 110);
}

// 这些用例拦截系统提示误判、文本遗漏和非法边界被放宽。
xctf::JsonValue system_test_message(const std::string& role, const std::string& text, bool array_content = false) {
    using namespace xctf;
    JsonValue message = JsonValue::make_object();
    message.set("role", JsonValue::make_string(role));
    JsonValue content = JsonValue::make_string(text);
    if (array_content) {
        content = JsonValue::make_array();
        JsonValue block = JsonValue::make_object();
        block.set("type", JsonValue::make_string("text"));
        block.set("text", JsonValue::make_string(text));
        content.as_array().push_back(std::move(block));
    }
    message.set("content", std::move(content));
    return message;
}

void test_claude_system_developer_fold_and_boundary() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 4;
    cfg.keep_turns = 2;
    for (bool before_user : {true, false}) {
        for (bool array_content : {false, true}) {
            JsonValue input;
            CHECK(json_parse(make_claude_tool_req(4), input));
            auto& messages = input.find("messages")->as_array();
            messages.insert(messages.begin(), system_test_message("system", "CLAUDE_EARLY"));
            messages.insert(messages.begin() + 1, system_test_message("developer", "CLAUDE_EARLY_DEV"));
            const size_t boundary = before_user ? 6 : 7;
            messages.insert(messages.begin() + boundary, system_test_message("system", "CLAUDE_SYS_A", array_content));
            messages.insert(messages.begin() + boundary + 1, system_test_message("developer", "CLAUDE_DEV_B", array_content));
            auto result = fold_request_body("claude", json_stringify(input), cfg);
            CHECK(result.status == FoldStatus::Folded);
            if (result.status != FoldStatus::Folded) continue;
            CHECK_EQ(result.total_turns, 4);
            CHECK_EQ(result.folded_turns, 2);
            JsonValue output;
            CHECK(json_parse(result.body, output));
            const auto& retained = output.find("messages")->as_array();
            CHECK_EQ(retained[0].find("role")->as_string(), std::string("user"));
            CHECK_EQ(retained[1].find("role")->as_string(), std::string("assistant"));
            std::string text;
            for (const auto& block : retained[0].find("content")->as_array()) {
                if (const auto* value = block.find("text")) text += value->as_string() + "\n";
            }
            const auto early = text.find(u8"[系统]\nCLAUDE_EARLY");
            const auto sys = text.find(u8"[系统]\nCLAUDE_SYS_A");
            const auto dev = text.find(u8"[系统]\nCLAUDE_DEV_B");
            CHECK(early != std::string::npos && sys != std::string::npos && dev != std::string::npos);
            const auto early_dev = text.find(u8"[系统]\nCLAUDE_EARLY_DEV");
            CHECK(early < early_dev && early_dev < sys && sys < dev);
            CHECK(text.find("res_1_0") != std::string::npos);
        }
    }
    for (const auto& role : {"system", "developer"}) {
        JsonValue input;
        CHECK(json_parse(make_claude_tool_req(4), input));
        auto& messages = input.find("messages")->as_array();
        auto invalid = system_test_message(role, "must-not-relax");
        invalid.set("name", JsonValue::make_string("unexpected-field"));
        messages.insert(messages.begin() + 5, invalid);
        CHECK(fold_request_body("claude", json_stringify(input), cfg).status == FoldStatus::ParseError);
        messages[5] = system_test_message(role, "unknown-id-must-fail");
        messages[4].find("content")->as_array()[0].set("tool_use_id", JsonValue::make_string("unknown"));
        CHECK(fold_request_body("claude", json_stringify(input), cfg).status == FoldStatus::ParseError);
        // 系统提示中的工具块不能借助文本渲染绕过边界校验。
        for (const auto* block_json : {
            R"({"type":"tool_result","tool_use_id":"unknown","content":"bad"})",
            R"({"type":"tool_result","tool_use_id":"","content":"bad"})",
            R"({"type":"tool_result","content":"bad"})",
            R"({"type":"tool_result","tool_use_id":"toolu_1_0","content":"wrong-role"})",
            R"({"type":"tool_use","id":"unexpected","name":"f","input":{}})",
            R"({"type":"tool_call","id":"unexpected","name":"f"})"}) {
            for (bool before_result : {true, false}) {
                JsonValue request, block;
                CHECK(json_parse(make_claude_tool_req(4), request));
                CHECK(json_parse(block_json, block));
                auto system = system_test_message(role, "");
                JsonValue content = JsonValue::make_array();
                content.as_array().push_back(std::move(block));
                system.set("content", std::move(content));
                auto& boundary = request.find("messages")->as_array();
                boundary.insert(boundary.begin() + (before_result ? 4 : 5), std::move(system));
                const auto result = fold_request_body("claude", json_stringify(request), cfg);
                check(result.status == FoldStatus::ParseError, "system tool block rejected", __FILE__, __LINE__,
                      std::string(role) + ": " + block_json);
            }
        }
    }
}

void test_claude_boundary_system_110_turns_19_messages() {
    using namespace xctf;
    JsonValue input;
    CHECK(json_parse(make_claude_chat_req(110), input));
    auto& messages = input.find("messages")->as_array();
    for (int i = 0; i < 19; ++i) {
        const std::string marker = "SYS_BOUNDARY_" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        messages.insert(messages.begin() + 110 + i, system_test_message(i % 2 ? "developer" : "system", marker, i % 2 == 0));
    }
    auto result = fold_request_body("claude", json_stringify(input), PluginConfig{});
    CHECK(result.status == FoldStatus::Folded);
    CHECK_EQ(result.total_turns, 110);
    CHECK_EQ(result.folded_turns, 55);
    if (result.status != FoldStatus::Folded) return;
    JsonValue output;
    CHECK(json_parse(result.body, output));
    const auto& retained = output.find("messages")->as_array();
    CHECK_EQ(retained[0].find("role")->as_string(), std::string("user"));
    CHECK_EQ(retained[1].find("role")->as_string(), std::string("assistant"));
    size_t previous = 0;
    for (int i = 0; i < 19; ++i) {
        const std::string marker = "SYS_BOUNDARY_" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        const auto pos = result.body.find(marker);
        CHECK(pos != std::string::npos);
        CHECK(pos >= previous);
        CHECK(result.body.find(marker, pos + marker.size()) == std::string::npos);
        CHECK(json_stringify(retained[0]).find(marker) != std::string::npos);
        previous = pos;
    }
    CHECK_EQ(retained[0].find("content")->as_array().size(), size_t(21));
}

void test_fold_tool_boundary_and_role_alternation() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 4;
    cfg.keep_turns = 2; // step = 2, N=4 -> F=2

    // 1. Mixed tool_result + trailing user text at boundary (probe_via_cpa style)
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":[{"type":"tool_use","id":"t1","name":"fn","input":{"a":1}}]},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"r1"}]},
                {"role":"assistant","content":[{"type":"tool_use","id":"t2","name":"fn","input":{"a":2}}]},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"t2","content":"r2"},{"type":"text","text":"follow_up","cache_control":{"type":"ephemeral"}}]},
                {"role":"assistant","content":"a3"},
                {"role":"user","content":"u3"},
                {"role":"assistant","content":"a4"},
                {"role":"user","content":"u4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        JsonValue root;
        CHECK(json_parse(res.body, root));
        const auto& msgs = root.find("messages")->as_array();
        CHECK_EQ(msgs[0].find("role")->as_string(), std::string("user"));
        CHECK_EQ(msgs[1].find("role")->as_string(), std::string("assistant"));
        // Boundary trailing text block with cache_control preserved in msgs[0].content[1]
        const auto& c0 = msgs[0].find("content")->as_array();
        CHECK_EQ(c0.size(), size_t(2));
        CHECK_EQ(c0[1].find("text")->as_string(), std::string("follow_up"));
        CHECK(c0[1].find("cache_control") != nullptr);
        CHECK(c0[0].find("text")->as_string().find("r2") != std::string::npos);
    }

    // 2. Parallel tool_result split across TWO consecutive user messages at boundary
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":[{"type":"tool_use","id":"ta","name":"fa","input":{}},{"type":"tool_use","id":"tb","name":"fb","input":{}}]},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"ta","content":"res_a"}]},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"tb","content":"res_b"},{"type":"text","text":"after_both"}]},
                {"role":"assistant","content":"a3"},
                {"role":"user","content":"u3"},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        JsonValue root;
        CHECK(json_parse(res.body, root));
        const auto& msgs = root.find("messages")->as_array();
        const auto& c0 = msgs[0].find("content")->as_array();
        CHECK_EQ(c0.size(), size_t(2));
        CHECK(c0[0].find("text")->as_string().find("res_a") != std::string::npos);
        CHECK(c0[0].find("text")->as_string().find("res_b") != std::string::npos);
        CHECK_EQ(c0[1].find("text")->as_string(), std::string("after_both"));
        // Last message is assistant (preserved)
        CHECK_EQ(msgs.back().find("role")->as_string(), std::string("assistant"));
    }

    // 3. Consecutive user messages in retained tail preserved intact
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"user","content":"u2"},
                {"role":"assistant","content":"a3"},
                {"role":"user","content":"u3a"},
                {"role":"user","content":"u3b"},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(count_claude_assistant_turns(res.body), 2);
    }

    // 4. Boundary user message with unknown message-level field -> ParseError (fail-open)
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"user","name":"extra_field","content":"u2"},
                {"role":"assistant","content":"a3"},
                {"role":"user","content":"u3"},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::ParseError);
    }

    // 5. Unknown tool_use_id at boundary -> ParseError
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"unknown_id","content":"x"}]},
                {"role":"assistant","content":"a3"},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::ParseError);
    }

    // 6. 已折叠调用的迟到结果必须在保留区原位转成文本。
    [&]() {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":[{"type":"tool_use","id":"t1","name":"fn","input":{}}]},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"user","content":"u2"},
                {"role":"assistant","content":"a3"},
                {"role":"user","content":[{"type":"tool_result","tool_use_id":"t1","content":"late"}]},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(res.total_turns, 4);
        CHECK_EQ(res.folded_turns, 2);
        JsonValue root;
        bool parsed = json_parse(res.body, root);
        CHECK(parsed);
        if (!parsed) return;
        const auto& msgs = root.find("messages")->as_array();
        CHECK_EQ(msgs.size(), size_t(4));
        if (msgs.size() != 4) return;
        CHECK_EQ(json_stringify(msgs[2]),
                 std::string(R"({"role":"user","content":[{"type":"text","text":"[工具结果 tool_use_id=t1]\nlate"}]})"));
        CHECK(msgs[0].find("content")->as_array()[0].find("text")->as_string().find("late") == std::string::npos);
    }();

    // 7. 错误结果转换后，同条消息中的正常结果、文本、文档和元数据保持不变。
    [&]() {
        std::string req = u8R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":[{"type":"tool_use","id":"t1","name":"fn","input":{}}]},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"user","content":"u2"},
                {"role":"assistant","content":[{"type":"tool_use","id":"keep","name":"fn","input":{}}]},
                {"role":"user","sentinel":"message_kept","content":[
                    {"type":"tool_result","tool_use_id":"keep","content":"normal","sentinel":"result_kept"},
                    {"type":"tool_result","tool_use_id":"t1","is_error":true,"content":[{"type":"text","text":"甲"},{"type":"text","text":"乙"}]},
                    {"type":"text","text":"follow_up","cache_control":{"type":"ephemeral"}},
                    {"type":"document","context":"kept_context","source":{"type":"text","data":"document_body"}}
                ]},
                {"role":"assistant","content":"a4"}
            ]
        })";
        auto res = fold_request_body("claude", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(res.total_turns, 4);
        CHECK_EQ(res.folded_turns, 2);
        JsonValue root, original;
        bool parsed = json_parse(res.body, root) && json_parse(req, original);
        CHECK(parsed);
        if (!parsed) return;
        const auto& msgs = root.find("messages")->as_array();
        const auto& input = original.find("messages")->as_array();
        CHECK_EQ(msgs.size(), size_t(4));
        if (msgs.size() != 4) return;
        CHECK_EQ(json_stringify(msgs[1]), json_stringify(input[5]));
        CHECK_EQ(json_stringify(msgs[3]), json_stringify(input[7]));
        CHECK_EQ(msgs[2].find("role")->as_string(), std::string("user"));
        CHECK_EQ(msgs[2].find("sentinel")->as_string(), std::string("message_kept"));
        const auto& blocks = msgs[2].find("content")->as_array();
        const auto& before = input[6].find("content")->as_array();
        CHECK_EQ(blocks.size(), size_t(4));
        if (blocks.size() != 4) return;
        CHECK_EQ(json_stringify(blocks[1]),
                 std::string(u8R"({"type":"text","text":"[工具结果 tool_use_id=t1] [错误]\n甲\n乙"})"));
        for (size_t i : {size_t(0), size_t(2), size_t(3)}) {
            CHECK_EQ(json_stringify(blocks[i]), json_stringify(before[i]));
        }
        CHECK(msgs[0].find("content")->as_array()[0].find("text")->as_string().find(u8"甲") == std::string::npos);
    }();
}

void test_fold_content_fidelity_and_filtering() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 2;
    cfg.keep_turns = 1; // step=1, N=2 -> F=1

    std::string req = R"({
        "model":"gpt-6.1-sol",
        "system":"sys_keep",
        "messages":[
            {"role":"user","content":[
                {"type":"text","text":"user_hello"},
                {"type":"image","source":{"type":"base64","media_type":"image/png","data":"AAAA"}},
                {"type":"document","title":"spec","context":"UTC_TIMEZONE_CONTEXT","source":{"type":"text","data":"doc_body_1"}}
            ]},
            {"role":"assistant","content":[
                {"type":"thinking","thinking":"SECRET_THINKING_SHOULD_DROP"},
                {"type":"redacted_thinking","data":"REDACTED_DROP"},
                {"type":"text","text":"assistant_reply_text"},
                {"type":"tool_use","id":"tu1","name":"run_cmd","input":{"cmd":"ls -la","flag":true}}
            ]},
            {"role":"user","content":[
                {"type":"tool_result","tool_use_id":"tu1","is_error":true,"content":[
                    {"type":"text","text":"tool_err_output"},
                    {"type":"image","source":{"type":"base64","data":"BBBB"}},
                    {"type":"document","context":"NESTED_DOC_CTX","source":{"type":"text","data":"nested_doc_body"}}
                ]}
            ]},
            {"role":"assistant","content":"turn2_keep"},
            {"role":"user","content":"u2_keep"}
        ]
    })";
    auto res = fold_request_body("claude", req, cfg);
    CHECK(res.status == FoldStatus::Folded);
    JsonValue root;
    CHECK(json_parse(res.body, root));
    CHECK_EQ(root.find("system")->as_string(), std::string("sys_keep"));
    const std::string& fold_text =
        root.find("messages")->as_array()[0].find("content")->as_array()[0].find("text")->as_string();

    CHECK(fold_text.find("user_hello") != std::string::npos);
    CHECK(fold_text.find("assistant_reply_text") != std::string::npos);
    CHECK(fold_text.find("run_cmd") != std::string::npos);
    CHECK(fold_text.find(R"({"cmd":"ls -la","flag":true})") != std::string::npos);
    CHECK(fold_text.find("tool_err_output") != std::string::npos);
    CHECK(fold_text.find(u8"[错误]") != std::string::npos);
    CHECK(fold_text.find(u8"[图片已省略]") != std::string::npos);
    CHECK(fold_text.find("AAAA") == std::string::npos);
    CHECK(fold_text.find("BBBB") == std::string::npos);
    CHECK(fold_text.find("SECRET_THINKING_SHOULD_DROP") == std::string::npos);
    CHECK(fold_text.find("REDACTED_DROP") == std::string::npos);
    // Document with context preserved as full compact JSON (never omitted as image)
    CHECK(fold_text.find(R"({"type":"document","title":"spec","context":"UTC_TIMEZONE_CONTEXT","source":{"type":"text","data":"doc_body_1"}})") !=
          std::string::npos);
    CHECK(fold_text.find(R"({"type":"document","context":"NESTED_DOC_CTX","source":{"type":"text","data":"nested_doc_body"}})") !=
          std::string::npos);

    // Per-turn completeness check on 95-turn Claude tool request (all 55 folded turns searchable)
    {
        PluginConfig def_cfg;
        auto r95 = fold_request_body("claude", make_claude_tool_req(95), def_cfg);
        CHECK(r95.status == FoldStatus::Folded);
        CHECK_EQ(r95.folded_turns, 55);
        JsonValue j95;
        CHECK(json_parse(r95.body, j95));
        const std::string& ft95 =
            j95.find("messages")->as_array()[0].find("content")->as_array()[0].find("text")->as_string();
        for (int i = 0; i < 55; ++i) {
            std::string name_needle = std::string("name=read_file_") + std::to_string(i) + " ";
            std::string arg_needle = std::string(R"({"path":"f_)") + std::to_string(i) + R"(_0"})";
            std::string res_needle = std::string("res_") + std::to_string(i) + "_0";
            CHECK(ft95.find(name_needle) != std::string::npos);
            CHECK(ft95.find(arg_needle) != std::string::npos);
            CHECK(ft95.find(res_needle) != std::string::npos);
        }
    }
}

void test_fold_malformed_inputs() {
    using namespace xctf;
    PluginConfig cfg;
    CHECK(fold_request_body("claude", "{bad json", cfg).status == FoldStatus::ParseError);
    CHECK(fold_request_body("claude", "[]", cfg).status == FoldStatus::ParseError);
    CHECK(fold_request_body("claude", "{}", cfg).status == FoldStatus::ParseError);
    CHECK(fold_request_body("claude", R"({"messages":"not_array"})", cfg).status == FoldStatus::ParseError);
    CHECK(fold_request_body("gemini", R"({"contents":[]})", cfg).status == FoldStatus::Unchanged);
}

std::string make_openai_chat_tool_req(int turns) {
    using namespace xctf;
    JsonValue root = JsonValue::make_object();
    root.set("model", JsonValue::make_string("gpt-6.1-sol"));
    JsonValue msgs = JsonValue::make_array();
    {
        JsonValue s = JsonValue::make_object();
        s.set("role", JsonValue::make_string("system"));
        s.set("content", JsonValue::make_string("sys prompt"));
        msgs.as_array().push_back(std::move(s));
        JsonValue d = JsonValue::make_object();
        d.set("role", JsonValue::make_string("developer"));
        d.set("content", JsonValue::make_string("dev prompt"));
        msgs.as_array().push_back(std::move(d));
        JsonValue u = JsonValue::make_object();
        u.set("role", JsonValue::make_string("user"));
        u.set("content", JsonValue::make_string("start"));
        msgs.as_array().push_back(std::move(u));
    }
    for (int i = 0; i < turns; ++i) {
        std::string cid = "call_" + std::to_string(i);
        JsonValue a = JsonValue::make_object();
        a.set("role", JsonValue::make_string("assistant"));
        a.set("content", JsonValue::make_null());
        JsonValue tcs = JsonValue::make_array();
        JsonValue tc = JsonValue::make_object();
        tc.set("id", JsonValue::make_string(cid));
        tc.set("type", JsonValue::make_string("function"));
        JsonValue fn = JsonValue::make_object();
        fn.set("name", JsonValue::make_string("chat_tool_" + std::to_string(i)));
        fn.set("arguments", JsonValue::make_string("{\"i\":" + std::to_string(i) + "}"));
        tc.set("function", std::move(fn));
        tcs.as_array().push_back(std::move(tc));
        a.set("tool_calls", std::move(tcs));
        msgs.as_array().push_back(std::move(a));

        JsonValue t = JsonValue::make_object();
        t.set("role", JsonValue::make_string("tool"));
        t.set("tool_call_id", JsonValue::make_string(cid));
        t.set("content", JsonValue::make_string("tool_out_" + std::to_string(i)));
        msgs.as_array().push_back(std::move(t));
    }
    JsonValue ulast = JsonValue::make_object();
    ulast.set("role", JsonValue::make_string("user"));
    ulast.set("content", JsonValue::make_string("done"));
    msgs.as_array().push_back(std::move(ulast));
    root.set("messages", std::move(msgs));
    return json_stringify(root);
}

void test_fold_openai_chat_thresholds_and_cache_prefix() {
    using namespace xctf;
    PluginConfig cfg;
    CHECK(fold_request_body("openai", make_openai_chat_tool_req(94), cfg).status == FoldStatus::Unchanged);
    auto r95 = fold_request_body("openai", make_openai_chat_tool_req(95), cfg);
    CHECK(r95.status == FoldStatus::Folded);
    CHECK_EQ(r95.folded_turns, 55);
    // Per-turn tool name, full arguments, and full result fidelity check across all 55 folded turns
    {
        JsonValue j95;
        CHECK(json_parse(r95.body, j95));
        const std::string& ft95 = j95.find("messages")->as_array()[2].find("content")->as_string();
        for (int i = 0; i < 55; ++i) {
            CHECK(ft95.find("name=chat_tool_" + std::to_string(i) + " ") != std::string::npos);
            CHECK(ft95.find("{\"i\":" + std::to_string(i) + "}") != std::string::npos);
            CHECK(ft95.find("tool_out_" + std::to_string(i)) != std::string::npos);
        }
    }

    auto r96 = fold_request_body("openai", make_openai_chat_tool_req(96), cfg);
    auto r149 = fold_request_body("openai", make_openai_chat_tool_req(149), cfg);
    CHECK(r96.status == FoldStatus::Folded);
    CHECK(r149.status == FoldStatus::Folded);
    JsonValue j96, j149;
    CHECK(json_parse(r96.body, j96));
    CHECK(json_parse(r149.body, j149));
    const auto& m96 = j96.find("messages")->as_array();
    const auto& m149 = j149.find("messages")->as_array();
    // Leading system & developer preserved at indices 0, 1; folded user at index 2
    CHECK_EQ(m96[0].find("role")->as_string(), std::string("system"));
    CHECK_EQ(m96[1].find("role")->as_string(), std::string("developer"));
    CHECK_EQ(m96[2].find("role")->as_string(), std::string("user"));
    CHECK_EQ(json_stringify(m96[2]), json_stringify(m149[2]));

    auto r150 = fold_request_body("openai", make_openai_chat_tool_req(150), cfg);
    CHECK(r150.status == FoldStatus::Folded);
    CHECK_EQ(r150.folded_turns, 110);
    auto r200 = fold_request_body("openai", make_openai_chat_tool_req(200), cfg);
    CHECK(r200.status == FoldStatus::Folded);
    CHECK_EQ(r200.folded_turns, 110);
}

void test_fold_openai_chat_boundary_fidelity_and_fallback() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 2;
    cfg.keep_turns = 1; // N=2 -> F=1

    // 1. Boundary user with message-level "name" preserved verbatim, reasoning dropped, image omitted, document with context preserved
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"system","content":"sys"},
                {"role":"user","content":[
                    {"type":"text","text":"hi"},
                    {"type":"image_url","image_url":{"url":"data:image/png;base64,XYZ"}},
                    {"type":"document","context":"CHAT_DOC_CTX","source":{"type":"text","data":"chat_doc"}}
                ]},
                {"role":"assistant","reasoning_content":"DROP_REASONING","content":"ans1","tool_calls":[
                    {"id":"c1","type":"function","function":{"name":"f1","arguments":"{\"x\":1}"}},
                    {"id":"c2","type":"function","function":{"name":"f2","arguments":"{\"y\":2}"}}
                ]},
                {"role":"tool","tool_call_id":"c1","content":"out1"},
                {"role":"tool","tool_call_id":"c2","content":[{"type":"text","text":"out2"},{"type":"file","context":"TOOL_FILE_CTX","data":"raw"}]},
                {"role":"user","name":"client_a","content":"boundary_user_msg"},
                {"role":"assistant","content":"ans2"}
            ]
        })";
        auto res = fold_request_body("openai", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        JsonValue root;
        CHECK(json_parse(res.body, root));
        const auto& msgs = root.find("messages")->as_array();
        // [0]=system, [1]=folded user, [2]=boundary user with name="client_a", [3]=assistant ans2
        CHECK_EQ(msgs.size(), size_t(4));
        CHECK_EQ(msgs[2].find("role")->as_string(), std::string("user"));
        CHECK_EQ(msgs[2].find("name")->as_string(), std::string("client_a"));
        CHECK_EQ(msgs[2].find("content")->as_string(), std::string("boundary_user_msg"));
        const std::string& ft = msgs[1].find("content")->as_string();
        CHECK(ft.find("DROP_REASONING") == std::string::npos);
        CHECK(ft.find("XYZ") == std::string::npos);
        CHECK(ft.find(u8"[图片已省略]") != std::string::npos);
        CHECK(ft.find(R"({"type":"document","context":"CHAT_DOC_CTX","source":{"type":"text","data":"chat_doc"}})") !=
              std::string::npos);
        CHECK(ft.find(R"({"type":"file","context":"TOOL_FILE_CTX","data":"raw"})") != std::string::npos);
        CHECK(ft.find("out1") != std::string::npos);
        CHECK(ft.find("out2") != std::string::npos);
    }

    // 2. Legacy function_call + role:"function" valid pairing
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"function_call":{"name":"old_fn","arguments":"{}"}},
                {"role":"function","name":"old_fn","content":"old_res"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        auto res = fold_request_body("openai", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK(res.body.find("old_res") != std::string::npos);
    }

    // 3. Legacy function_call wrong name, missing name, duplicate function result, unclosed call -> ParseError
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"function_call":{"name":"old_fn","arguments":"{}"}},
                {"role":"function","name":"wrong_fn","content":"old_res"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req, cfg).status == FoldStatus::ParseError);
    }
    {
        std::string req_missing_name = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"function_call":{"arguments":"{}"}},
                {"role":"function","name":"old_fn","content":"old_res"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req_missing_name, cfg).status == FoldStatus::ParseError);
    }
    {
        std::string req_dup_fn = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"function_call":{"name":"old_fn","arguments":"{}"}},
                {"role":"function","name":"old_fn","content":"r1"},
                {"role":"function","name":"old_fn","content":"r2"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req_dup_fn, cfg).status == FoldStatus::ParseError);
    }
    {
        std::string req_unclosed = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"function_call":{"name":"old_fn","arguments":"{}"}},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req_unclosed, cfg).status == FoldStatus::ParseError);
    }

    // 4. Unknown boundary tool_call_id & delayed tool_call_id in retained tail -> ParseError
    {
        std::string req_unknown_tc = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"tool","tool_call_id":"unknown_cid","content":"x"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req_unknown_tc, cfg).status == FoldStatus::ParseError);
    }
    [&]() {
        std::string req_delayed_tc = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"tool_calls":[{"id":"c1","type":"function","function":{"name":"f","arguments":"{}"}}]},
                {"role":"assistant","content":"a2"},
                {"role":"tool","tool_call_id":"c1","content":"late_out"}
            ]
        })";
        auto res = fold_request_body("openai", req_delayed_tc, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(res.total_turns, 2);
        CHECK_EQ(res.folded_turns, 1);
        JsonValue root;
        bool parsed = json_parse(res.body, root);
        CHECK(parsed);
        if (!parsed) return;
        const auto& msgs = root.find("messages")->as_array();
        CHECK_EQ(msgs.size(), size_t(3));
        if (msgs.size() != 3) return;
        CHECK_EQ(json_stringify(msgs[2]),
                 std::string(R"({"role":"user","content":"[工具结果 tool_call_id=c1]\nlate_out"})"));
        CHECK(msgs[0].find("content")->as_string().find("late_out") == std::string::npos);
    }();

    // 5. 延迟调用结果就地文本化，正常配对结果和其余保留消息不变。
    [&]() {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"tool_calls":[{"id":"c1","type":"function","function":{"name":"old_fn","arguments":"{}"}}]},
                {"role":"assistant","content":null,"tool_calls":[{"id":"keep","type":"function","function":{"name":"current_fn","arguments":"{}"}}]},
                {"role":"tool","tool_call_id":"keep","content":"normal_out","sentinel":"normal_tool_kept"},
                {"role":"tool","tool_call_id":"c1","content":[{"type":"text","text":"late text"},{"type":"file","context":"TOOL_FILE_CTX","data":"raw"}]},
                {"role":"user","name":"client_a","content":"tail_user"}
            ]
        })";
        auto res = fold_request_body("openai", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        CHECK_EQ(res.total_turns, 2);
        CHECK_EQ(res.folded_turns, 1);
        JsonValue root, original;
        bool parsed = json_parse(res.body, root) && json_parse(req, original);
        CHECK(parsed);
        if (!parsed) return;
        const auto& msgs = root.find("messages")->as_array();
        const auto& input = original.find("messages")->as_array();
        CHECK_EQ(msgs.size(), size_t(5));
        if (msgs.size() != 5) return;
        CHECK_EQ(json_stringify(msgs[1]), json_stringify(input[2]));
        CHECK_EQ(json_stringify(msgs[2]), json_stringify(input[3]));
        CHECK_EQ(json_stringify(msgs[4]), json_stringify(input[5]));
        const std::string expected =
            u8"{\"role\":\"user\",\"content\":\"[工具结果 tool_call_id=c1]\\nlate text\\n"
            "{\\\"type\\\":\\\"file\\\",\\\"context\\\":\\\"TOOL_FILE_CTX\\\",\\\"data\\\":\\\"raw\\\"}\"}";
        CHECK_EQ(json_stringify(msgs[3]), expected);
        CHECK(msgs[0].find("content")->as_string().find("late text") == std::string::npos);
        CHECK(msgs[3].find("tool_call_id") == nullptr);
    }();

    // 4. Delayed legacy role:"function" in retained tail -> ParseError
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":"a1"},
                {"role":"user","content":"u1"},
                {"role":"assistant","content":"a2"},
                {"role":"function","name":"ghost","content":"late"}
            ]
        })";
        CHECK(fold_request_body("openai", req, cfg).status == FoldStatus::ParseError);
    }

    // 5. Out-of-order tool after user at boundary -> ParseError
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"tool_calls":[{"id":"c1","type":"function","function":{"name":"f","arguments":"{}"}}]},
                {"role":"user","content":"u1"},
                {"role":"tool","tool_call_id":"c1","content":"out1"},
                {"role":"assistant","content":"a2"}
            ]
        })";
        CHECK(fold_request_body("openai", req, cfg).status == FoldStatus::ParseError);
    }
}

std::string make_openai_responses_tool_req(int turns) {
    using namespace xctf;
    JsonValue root = JsonValue::make_object();
    root.set("model", JsonValue::make_string("gpt-6.1-sol"));
    root.set("instructions", JsonValue::make_string("keep_inst"));
    JsonValue inp = JsonValue::make_array();
    {
        JsonValue s = JsonValue::make_object();
        s.set("type", JsonValue::make_string("message"));
        s.set("role", JsonValue::make_string("developer"));
        s.set("content", JsonValue::make_string("dev_inst"));
        inp.as_array().push_back(std::move(s));
        JsonValue u = JsonValue::make_object();
        u.set("type", JsonValue::make_string("message"));
        u.set("role", JsonValue::make_string("user"));
        u.set("content", JsonValue::make_string("go"));
        inp.as_array().push_back(std::move(u));
    }
    for (int i = 0; i < turns; ++i) {
        std::string cid = "fc_" + std::to_string(i);
        JsonValue r = JsonValue::make_object();
        r.set("type", JsonValue::make_string("reasoning"));
        r.set("summary", JsonValue::make_array());
        inp.as_array().push_back(std::move(r));

        JsonValue fc = JsonValue::make_object();
        fc.set("type", JsonValue::make_string("function_call"));
        fc.set("call_id", JsonValue::make_string(cid));
        fc.set("name", JsonValue::make_string("resp_tool_" + std::to_string(i)));
        fc.set("arguments", JsonValue::make_string("{\"i\":" + std::to_string(i) + "}"));
        inp.as_array().push_back(std::move(fc));

        JsonValue fco = JsonValue::make_object();
        fco.set("type", JsonValue::make_string("function_call_output"));
        fco.set("call_id", JsonValue::make_string(cid));
        fco.set("output", JsonValue::make_string("resp_out_" + std::to_string(i)));
        inp.as_array().push_back(std::move(fco));
    }
    root.set("input", std::move(inp));
    return json_stringify(root);
}

void test_fold_openai_responses_thresholds_and_cache_prefix() {
    using namespace xctf;
    PluginConfig cfg;
    // String input -> Unchanged
    CHECK(fold_request_body("openai-response", R"({"model":"gpt-6.1-sol","input":"hello"})", cfg).status ==
          FoldStatus::Unchanged);
    // 94 -> Unchanged; 95/96/149/150/200 -> Folded
    CHECK(fold_request_body("openai-response", make_openai_responses_tool_req(94), cfg).status ==
          FoldStatus::Unchanged);
    auto r95 = fold_request_body("openai-response", make_openai_responses_tool_req(95), cfg);
    CHECK(r95.status == FoldStatus::Folded);
    CHECK_EQ(r95.total_turns, 95);
    CHECK_EQ(r95.folded_turns, 55);
    // Per-turn tool name, full function_call.arguments, and full output fidelity check across all 55 folded turns
    {
        JsonValue j95;
        CHECK(json_parse(r95.body, j95));
        const std::string& ft95 =
            j95.find("input")->as_array()[1].find("content")->as_array()[0].find("text")->as_string();
        for (int i = 0; i < 55; ++i) {
            CHECK(ft95.find("name=resp_tool_" + std::to_string(i) + " ") != std::string::npos);
            CHECK(ft95.find("{\"i\":" + std::to_string(i) + "}") != std::string::npos);
            CHECK(ft95.find("resp_out_" + std::to_string(i)) != std::string::npos);
        }
    }

    auto r96 = fold_request_body("openai-response", make_openai_responses_tool_req(96), cfg);
    auto r149 = fold_request_body("openai-response", make_openai_responses_tool_req(149), cfg);
    CHECK(r96.status == FoldStatus::Folded);
    CHECK(r149.status == FoldStatus::Folded);
    CHECK_EQ(r96.folded_turns, 55);
    CHECK_EQ(r149.folded_turns, 55);
    JsonValue j96, j149;
    CHECK(json_parse(r96.body, j96));
    CHECK(json_parse(r149.body, j149));
    CHECK_EQ(j96.find("instructions")->as_string(), std::string("keep_inst"));
    // [0]=developer, [1]=folded user
    CHECK_EQ(json_stringify(j96.find("input")->as_array()[1]),
             json_stringify(j149.find("input")->as_array()[1]));

    auto r150 = fold_request_body("codex", make_openai_responses_tool_req(150), cfg);
    CHECK(r150.status == FoldStatus::Folded);
    CHECK_EQ(r150.folded_turns, 110);

    auto r200 = fold_request_body("openai-response", make_openai_responses_tool_req(200), cfg);
    CHECK(r200.status == FoldStatus::Folded);
    CHECK_EQ(r200.total_turns, 200);
    CHECK_EQ(r200.folded_turns, 110);

    // Parallel tool calls in 1 turn (assistant message + 2 parallel function_calls) count as 1 turn
    {
        PluginConfig small_cfg;
        small_cfg.trigger_turns = 2;
        small_cfg.keep_turns = 1;
        std::string req_par = R"({
            "input":[
                {"type":"message","role":"user","content":"u0"},
                {"type":"reasoning","summary":[]},
                {"type":"message","role":"assistant","content":"calling two"},
                {"type":"function_call","call_id":"p1","name":"f1","arguments":"{}"},
                {"type":"function_call","call_id":"p2","name":"f2","arguments":"{}"},
                {"type":"function_call_output","call_id":"p1","output":"o1"},
                {"type":"function_call_output","call_id":"p2","output":"o2"}
            ]
        })";
        auto rp = fold_request_body("openai-response", req_par, small_cfg);
        CHECK(rp.status == FoldStatus::Unchanged);
        CHECK_EQ(rp.total_turns, 1);
    }

    // 101 consecutive assistant messages MUST count as N=101 and fold (NOT merged into 1 turn!)
    {
        JsonValue root = JsonValue::make_object();
        JsonValue inp = JsonValue::make_array();
        for (int i = 0; i < 101; ++i) {
            JsonValue a = JsonValue::make_object();
            a.set("type", JsonValue::make_string("message"));
            a.set("role", JsonValue::make_string("assistant"));
            a.set("content", JsonValue::make_string("msg_" + std::to_string(i)));
            inp.as_array().push_back(std::move(a));
        }
        JsonValue u = JsonValue::make_object();
        u.set("type", JsonValue::make_string("message"));
        u.set("role", JsonValue::make_string("user"));
        u.set("content", JsonValue::make_string("end"));
        inp.as_array().push_back(std::move(u));
        root.set("input", std::move(inp));
        auto r = fold_request_body("openai-response", json_stringify(root), cfg);
        CHECK(r.status == FoldStatus::Folded);
        CHECK_EQ(r.total_turns, 101);
        CHECK_EQ(r.folded_turns, 55);
    }
}

void test_fold_openai_responses_boundary_fidelity_and_fallback() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 2;
    cfg.keep_turns = 1; // N=2 -> F=1

    // 1. Boundary user with id/status preserved verbatim; reasoning dropped; input_image omitted; input_file/document with context preserved
    {
        std::string req = R"({
            "model":"gpt-6.1-sol",
            "input":[
                {"type":"message","role":"user","content":[
                    {"type":"input_text","text":"u_start"},
                    {"type":"input_image","image_url":"data:image/png;base64,IMGDATA"},
                    {"type":"input_file","context":"RESP_FILE_CTX","filename":"a.txt"}
                ]},
                {"type":"reasoning","id":"rs_1","summary":[{"type":"summary_text","text":"SECRET_REASONING"}]},
                {"type":"message","role":"assistant","content":[{"type":"output_text","text":"a1_text"}]},
                {"type":"custom_tool_call","call_id":"ct1","name":"patch","input":"diff_body"},
                {"type":"custom_tool_call_output","call_id":"ct1","output":[{"type":"input_text","text":"patch_ok"},{"type":"document","context":"OUT_DOC_CTX","source":{"type":"text","data":"doc2"}}]},
                {"type":"message","id":"msg_u2","status":"completed","role":"user","content":[{"type":"input_text","text":"next_q"}]},
                {"type":"message","role":"assistant","content":[{"type":"output_text","text":"a2_text"}]}
            ]
        })";
        auto res = fold_request_body("openai-response", req, cfg);
        CHECK(res.status == FoldStatus::Folded);
        JsonValue root;
        CHECK(json_parse(res.body, root));
        const auto& inp = root.find("input")->as_array();
        CHECK_EQ(inp.size(), size_t(3)); // [0]=folded user, [1]=boundary user (with id/status), [2]=a2
        CHECK_EQ(inp[1].find("id")->as_string(), std::string("msg_u2"));
        CHECK_EQ(inp[1].find("status")->as_string(), std::string("completed"));
        const std::string& ft = inp[0].find("content")->as_array()[0].find("text")->as_string();
        CHECK(ft.find("SECRET_REASONING") == std::string::npos);
        CHECK(ft.find("IMGDATA") == std::string::npos);
        CHECK(ft.find(u8"[图片已省略]") != std::string::npos);
        CHECK(ft.find(R"({"type":"input_file","context":"RESP_FILE_CTX","filename":"a.txt"})") !=
              std::string::npos);
        CHECK(ft.find(R"({"type":"document","context":"OUT_DOC_CTX","source":{"type":"text","data":"doc2"}})") !=
              std::string::npos);
        CHECK(ft.find("diff_body") != std::string::npos);
        CHECK(ft.find("patch_ok") != std::string::npos);
    }

    // 2. Unsupported item types (local_shell_call_output / mcp_approval_response) -> ParseError (fail-open)
    {
        std::string req1 = R"({"input":[{"type":"message","role":"assistant","content":"a1"},{"type":"local_shell_call_output","id":"l1","output":"ok"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req1, cfg).status == FoldStatus::ParseError);
        std::string req2 = R"({"input":[{"type":"message","role":"assistant","content":"a1"},{"type":"mcp_approval_response","approval_request_id":"m1","approve":true},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req2, cfg).status == FoldStatus::ParseError);
    }

    // 3. 缺失调用 ID、未知边界 ID 或边界结果乱序仍返回 ParseError。
    {
        std::string req_no_cid = R"({"input":[{"type":"function_call","name":"f","arguments":"{}"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_no_cid, cfg).status == FoldStatus::ParseError);
        std::string req_unk_cid = R"({"input":[{"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},{"type":"function_call_output","call_id":"unknown","output":"x"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_unk_cid, cfg).status == FoldStatus::ParseError);
        std::string req_ooo = R"({"input":[{"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},{"type":"message","role":"user","content":"u1"},{"type":"function_call_output","call_id":"c1","output":"x"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_ooo, cfg).status == FoldStatus::ParseError);
    }

    // 4. 两个入口均须转换迟到输出，对应保留调用的正常输出不变。
    const std::string_view function_result = R"({
        "input":[
            {"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},
            {"type":"message","role":"user","content":"u1"},
            {"type":"message","role":"assistant","content":"a2"},
            {"type":"function_call_output","call_id":"c1","output":"late"}
        ]
    })";
    const std::string_view mixed_results = R"({
        "input":[
            {"type":"custom_tool_call","call_id":"c1","name":"old_fn","input":"body"},
            {"type":"message","role":"user","content":"u1"},
            {"type":"function_call","call_id":"keep","name":"current_fn","arguments":"{}"},
            {"type":"function_call_output","call_id":"keep","output":"normal","sentinel":"result_kept"},
            {"type":"custom_tool_call_output","call_id":"c1","output":[{"type":"input_text","text":"late text"},{"type":"document","context":"OUT_DOC_CTX","source":{"type":"text","data":"document_body"}}]},
            {"type":"message","role":"user","content":"tail_user"}
        ]
    })";
    const std::string expected_function =
        u8R"({"type":"message","role":"user","content":[{"type":"input_text","text":"[工具结果 call_id=c1]\nlate"}]})";
    const std::string expected_custom =
        u8R"({"type":"message","role":"user","content":[{"type":"input_text","text":"[工具结果 call_id=c1]\nlate text\n{\"type\":\"document\",\"context\":\"OUT_DOC_CTX\",\"source\":{\"type\":\"text\",\"data\":\"document_body\"}}"}]})";
    auto check_delayed_output = [&](std::string_view format, std::string_view req, size_t output_idx,
                                    const std::string& expected) {
        const auto res = fold_request_body(format, req, cfg);
        check(res.status == FoldStatus::Folded, "res.status == FoldStatus::Folded", __FILE__, __LINE__,
              std::string(format) + ": " + res.error);
        CHECK_EQ(res.total_turns, 2);
        CHECK_EQ(res.folded_turns, 1);
        JsonValue root, original;
        bool parsed = json_parse(res.body, root) && json_parse(req, original);
        CHECK(parsed);
        if (!parsed) return;
        const JsonValue* output = root.find("input");
        CHECK(output && output->is_array());
        if (!output || !output->is_array()) return;
        const auto& inp = output->as_array();
        const auto& before = original.find("input")->as_array();
        CHECK_EQ(inp.size(), before.size());
        if (inp.size() != before.size()) return;
        CHECK_EQ(json_stringify(inp[output_idx]), expected);
        CHECK(inp[output_idx].find("call_id") == nullptr && inp[output_idx].find("output") == nullptr);
        CHECK(json_stringify(inp[0]).find("late") == std::string::npos);
        for (size_t i = 1; i < inp.size(); ++i) {
            if (i != output_idx) CHECK_EQ(json_stringify(inp[i]), json_stringify(before[i]));
        }
    };
    for (std::string_view format : {"openai-response", "codex"}) {
        check_delayed_output(format, function_result, 3, expected_function);
        check_delayed_output(format, mixed_results, 4, expected_custom);
    }
}

void test_chat_system_developer_boundary_tail() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 2;
    cfg.keep_turns = 1;
    for (bool before_user : {true, false}) {
        JsonValue input;
        CHECK(json_parse(make_openai_chat_tool_req(2), input));
        auto& messages = input.find("messages")->as_array();
        messages.insert(messages.begin() + 5, system_test_message("user", "boundary-user"));
        const size_t pos = before_user ? 5 : 6;
        messages.insert(messages.begin() + pos, system_test_message("system", "CHAT_SYS_A"));
        messages.insert(messages.begin() + pos + 1, system_test_message("developer", "CHAT_DEV_B", true));
        const auto result = fold_request_body("openai", json_stringify(input), cfg);
        CHECK(result.status == FoldStatus::Folded);
        if (result.status != FoldStatus::Folded) continue;
        JsonValue output;
        CHECK(json_parse(result.body, output));
        const auto& retained = output.find("messages")->as_array();
        CHECK_EQ(retained.size(), messages.size() - 2);
        if (retained.size() != messages.size() - 2) continue;
        CHECK_EQ(json_stringify(retained[0]), json_stringify(messages[0]));
        CHECK_EQ(json_stringify(retained[1]), json_stringify(messages[1]));
        for (size_t i = 5; i < messages.size(); ++i) CHECK_EQ(json_stringify(retained[i - 2]), json_stringify(messages[i]));
    }
    for (const auto& bad : {
        R"({"role":"tool","tool_call_id":"unknown","content":"bad"})",
        R"({"role":"tool","tool_call_id":"c1","content":"late-boundary"})",
        R"({"role":"tool_call","content":"illegal-role"})"}) {
        const std::string request = std::string(R"({"messages":[{"role":"user","content":"u"},{"role":"assistant","tool_calls":[{"id":"c1","type":"function","function":{"name":"f","arguments":"{}"}}]}, {"role":"tool","tool_call_id":"c1","content":"ok"},{"role":"system","content":"boundary"},)") + bad + R"(,{"role":"assistant","content":"next"}]})";
        CHECK(fold_request_body("openai", request, cfg).status == FoldStatus::ParseError);
    }
    CHECK(fold_request_body("openai", R"({"messages":[{"role":"user","content":"u"},{"role":"assistant","function_call":{"name":"legacy","arguments":"{}"}},{"role":"system","content":"not-a-result"},{"role":"assistant","content":"next"}]})", cfg).status == FoldStatus::ParseError);
}

void test_responses_system_developer_boundary_tail() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = 2;
    cfg.keep_turns = 1;
    for (const auto format : {"openai-response", "codex"}) {
        for (bool next_tool_call : {true, false}) {
            for (bool before_user : {true, false}) {
                JsonValue input;
                const std::string request = std::string(R"({"input":[{"type":"function_call","call_id":"c1","name":"first","arguments":"{}"},{"type":"function_call_output","call_id":"c1","output":"ok"},{"type":"message","role":"user","content":"boundary"},)") +
                    (next_tool_call ? R"({"type":"function_call","call_id":"c2","name":"next","arguments":"{}"},{"type":"function_call_output","call_id":"c2","output":"next-result"})" : R"({"type":"message","role":"assistant","content":"next"})") + "]}";
                CHECK(json_parse(request, input));
                auto& items = input.find("input")->as_array();
                const size_t pos = before_user ? 2 : 3;
                for (int i = 0; i < 2; ++i) {
                    auto message = system_test_message(i ? "developer" : "system", i ? "RESP_DEV_B" : "RESP_SYS_A", i != 0);
                    message.set("type", JsonValue::make_string("message"));
                    items.insert(items.begin() + pos + i, std::move(message));
                }
                const auto result = fold_request_body(format, json_stringify(input), cfg);
                CHECK(result.status == FoldStatus::Folded);
                CHECK_EQ(result.total_turns, 2);
                if (result.status != FoldStatus::Folded) continue;
                JsonValue output;
                CHECK(json_parse(result.body, output));
                const auto& retained = output.find("input")->as_array();
                CHECK_EQ(retained.size(), items.size() - 1);
                if (retained.size() != items.size() - 1) continue;
                for (size_t i = 2; i < items.size(); ++i) CHECK_EQ(json_stringify(retained[i - 1]), json_stringify(items[i]));
            }
        }
        for (const auto& bad : {
            R"({"type":"function_call_output","call_id":"unknown","output":"bad"})",
            R"({"type":"function_call_output","call_id":"c1","output":"out-of-order"})",
            R"({"type":"unsupported_item","content":"bad"})"}) {
            const std::string request = std::string(R"({"input":[{"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},{"type":"function_call_output","call_id":"c1","output":"ok"},{"type":"message","role":"system","content":"boundary"},)") + bad + R"(,{"type":"message","role":"assistant","content":"next"}]})";
            CHECK(fold_request_body(format, request, cfg).status == FoldStatus::ParseError);
        }
    }
}

void check_preserved_system_boundary_110(std::string_view format, bool responses) {
    using namespace xctf;
    JsonValue input;
    CHECK(json_parse(responses ? make_openai_responses_tool_req(110) : make_openai_chat_tool_req(110), input));
    const char* field = responses ? "input" : "messages";
    auto& items = input.find(field)->as_array();
    const size_t boundary = responses ? 167 : 113;
    for (int i = 0; i < 19; ++i) {
        const std::string marker = "SYS_BOUNDARY_" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        auto message = system_test_message(i % 2 ? "developer" : "system", marker, i % 2 != 0);
        if (responses) message.set("type", JsonValue::make_string("message"));
        items.insert(items.begin() + boundary + i, std::move(message));
    }
    const auto result = fold_request_body(format, json_stringify(input), PluginConfig{});
    CHECK(result.status == FoldStatus::Folded);
    CHECK_EQ(result.total_turns, 110);
    CHECK_EQ(result.folded_turns, 55);
    if (result.status != FoldStatus::Folded) return;
    JsonValue output;
    CHECK(json_parse(result.body, output));
    const auto& retained = output.find(field)->as_array();
    const size_t first = responses ? 2 : 3;
    for (size_t i = 0; i < 19; ++i) {
        const std::string marker = "SYS_BOUNDARY_" + std::string(i < 10 ? "0" : "") + std::to_string(i);
        const auto at = result.body.find(marker);
        CHECK(at != std::string::npos);
        CHECK(result.body.find(marker, at + marker.size()) == std::string::npos);
        CHECK_EQ(json_stringify(retained[first + i]), json_stringify(items[boundary + i]));
    }
}

void test_chat_boundary_system_110_turns_19_messages() {
    check_preserved_system_boundary_110("openai", false);
}

void test_responses_boundary_system_110_turns_19_messages() {
    check_preserved_system_boundary_110("openai-response", true);
    check_preserved_system_boundary_110("codex", true);
}

std::string make_intercept_req_json(std::string_view fmt, std::string_view auth_idx,
                                    std::string_view raw_body, bool raw_b64_override = false,
                                    std::string_view auth_id = "") {
    using namespace xctf;
    JsonValue req = JsonValue::make_object();
    req.set("RequestID", JsonValue::make_string("req-1"));
    req.set("TraceID", JsonValue::make_string("trace-1"));
    req.set("SourceFormat", JsonValue::make_string(std::string(fmt)));
    req.set("ToFormat", JsonValue::make_string("codex"));
    req.set("Model", JsonValue::make_string("gpt-6.1-sol"));
    req.set("Stream", JsonValue::make_bool(false));
    req.set("Body", JsonValue::make_string(raw_b64_override ? std::string(raw_body)
                                                            : base64_encode(raw_body)));
    JsonValue meta = JsonValue::make_object();
    if (!auth_idx.empty()) {
        meta.set("selected_auth_index", JsonValue::make_string(std::string(auth_idx)));
    }
    if (!auth_id.empty()) {
        meta.set("selected_auth_id", JsonValue::make_string(std::string(auth_id)));
    }
    req.set("Metadata", std::move(meta));
    req.set("host_callback_id", JsonValue::make_string("cb-123"));
    return json_stringify(req);
}

void test_rpc_register_and_reconfigure() {
    using namespace xctf;
    int64_t now = 1000;
    int auth_calls = 0;
    PluginCore core(
        [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.get_runtime") {
                ++auth_calls;
                resp = R"({"ok":true,"result":{"auth":{"auth_index":"xc","base_url":"https://api.xingchiapi.com/v1"}}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        [&]() { return now; });

    // plugin.register
    std::string out;
    int rc = core.handle_call("plugin.register", R"({"schema_version":7,"config_yaml":null})", out);
    CHECK_EQ(rc, 0);
    JsonValue env;
    CHECK(json_parse(out, env));
    CHECK(env.find("ok") && env.find("ok")->as_bool());
    const JsonValue* res = env.find("result");
    CHECK(res != nullptr);
    int64_t sv = 0;
    CHECK(res->find("schema_version") && res->find("schema_version")->as_int64(sv));
    CHECK_EQ(sv, int64_t(7));
    const JsonValue* meta = res->find("metadata");
    CHECK(meta && meta->find("Name") && meta->find("Name")->as_string() == u8"破除百限");
    const JsonValue* version = meta ? meta->find("Version") : nullptr;
    CHECK(version && version->is_string());
    if (version && version->is_string()) CHECK_EQ(version->as_string(), std::string("0.10.0"));
    CHECK(meta && meta->find("Author") && !meta->find("Author")->as_string().empty());
    CHECK(meta && meta->find("GitHubRepository") && !meta->find("GitHubRepository")->as_string().empty());
    CHECK(meta && meta->find("ConfigFields") && meta->find("ConfigFields")->as_array().size() == 4);
    bool has_data_dir_field = false;
    bool has_instance_field = false;
    if (meta && meta->find("ConfigFields")) for (const auto& field : meta->find("ConfigFields")->as_array()) {
        const auto* name = field.find("Name");
        if (name && name->is_string() && name->as_string() == "data-dir") has_data_dir_field = true;
        if (name && name->is_string() && name->as_string() == "management_server_id") has_instance_field = true;
    }
    CHECK(has_data_dir_field);
    CHECK(!has_instance_field);
    const JsonValue* caps = res->find("capabilities");
    CHECK(caps && caps->find("request_interceptor") && caps->find("request_interceptor")->as_bool());
    CHECK(caps && caps->find("response_stream_interceptor") && caps->find("response_stream_interceptor")->as_bool());
    CHECK(caps && caps->find("response_interceptor") && caps->find("response_interceptor")->as_bool());
    CHECK(caps && caps->find("websocket_response_observer") && caps->find("websocket_response_observer")->as_bool());
    CHECK(caps && caps->find("request_interceptor_omit_body_before") &&
          caps->find("request_interceptor_omit_body_before")->as_bool());

    // 1. Reconfigure updates thresholds & target_auth_ids with zero host.auth.get_runtime calls
    std::string ir = make_intercept_req_json("claude", "xc", make_claude_chat_req(5), false,
                                             "codex:apikey:xc0000000001");
    CHECK_EQ(core.handle_call("request.intercept_after", ir, out), 0);
    CHECK_EQ(auth_calls, 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));

    // plugin.reconfigure must return full registration object and apply new thresholds + target_auth_ids
    std::string new_yaml_b64 = base64_encode(
        "target_auth_ids: \"codex:apikey:xc0000000001\"\ntrigger_turns: 4\nkeep_turns: 2\n");
    std::string rec_req = std::string(R"({"schema_version":7,"config_yaml":")") + new_yaml_b64 + "\"}";
    CHECK_EQ(core.handle_call("plugin.reconfigure", rec_req, out), 0);
    JsonValue rec_env;
    CHECK(json_parse(out, rec_env));
    CHECK(rec_env.find("result")->find("capabilities")->find("request_interceptor")->as_bool());

    // Now 5 turns folds (because trigger=4, keep=2) and host.auth.get_runtime is still 0
    CHECK_EQ(core.handle_call("request.intercept_after", ir, out), 0);
    CHECK_EQ(auth_calls, 0);
    JsonValue ir_env;
    CHECK(json_parse(out, ir_env));
    CHECK(ir_env.find("result")->find("Body") != nullptr);
}

void test_rpc_quiesce_shutdown_and_before_auth() {
    using namespace xctf;
    PluginCore core(nullptr, nullptr);
    std::string out;
    CHECK_EQ(core.handle_call("plugin.quiesce", "{}", out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(core.handle_call("plugin.shutdown", "{}", out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(core.handle_call("request.intercept_before", R"({"RequestID":"1"})", out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
}

void test_rpc_intercept_after_host_routing_and_cache() {
    using namespace xctf;
    // v0.2 regression: non-xingchi provider that shares api.xingchiapi.com host MUST NOT be folded,
    // and request.intercept_after MUST NEVER invoke host.auth.get_runtime (O(1) non-blocking match).
    std::atomic<int> host_auth_calls{0};
    PluginCore core(
        [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.get_runtime") {
                host_auth_calls.fetch_add(1);
                resp = R"({"ok":true,"result":{"auth":{"auth_index":"same-host-other","base_url":"https://api.xingchiapi.com/v1"}}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr);

    std::string out;
    std::string reg_b64 = base64_encode("target_auth_ids: \"codex:apikey:xc_only_0001\"\n");
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + reg_b64 + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    // Non-xingchi provider with SAME api.xingchiapi.com host -> MUST pass through untouched, 0 host callbacks
    std::string same_host_non_xc = make_intercept_req_json(
        "claude", "same-host-other", make_claude_tool_req(200), false, "codex:apikey:non_xc_same_host");
    CHECK_EQ(core.handle_call("request.intercept_after", same_host_non_xc, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(host_auth_calls.load(), 0);

    // Matched selected_auth_id -> folded to 45 turns, 0 host callbacks
    std::string xc_req = make_intercept_req_json(
        "claude", "idx-xc", make_claude_tool_req(100), false, "codex:apikey:xc_only_0001");
    CHECK_EQ(core.handle_call("request.intercept_after", xc_req, out), 0);
    CHECK_EQ(host_auth_calls.load(), 0);
    JsonValue env;
    CHECK(json_parse(out, env));
    const JsonValue* b64 = env.find("result")->find("Body");
    CHECK(b64 != nullptr && b64->is_string());
    std::string decoded;
    CHECK(base64_decode(b64->as_string(), decoded));
    CHECK_EQ(count_claude_assistant_turns(decoded), 45);
}

const char* kSyntheticInstance = "87654321-1234-4234-8234-123456789abc";

std::string with_instance_id(std::string_view yaml) {
    xctf::JsonValue node;
    CHECK(xctf::parse_yaml_to_json(yaml, node));
    node.set("management_server_id", xctf::JsonValue::make_string(kSyntheticInstance));
    return xctf::json_stringify(node);
}

xctf::LocalHttpResult legacy_config_response(std::string_view url, std::string_view providers, std::string_view plugin_yaml) {
    using namespace xctf;
    LocalHttpResult response;
    response.ok = true;
    response.status_code = 200;
    response.server_id = kSyntheticInstance;
    if (url.find("/server/server-id") != std::string_view::npos) {
        response.body = "{\"server-id\":\"" + std::string(kSyntheticInstance) + "\"}";
        return response;
    }
    JsonValue root, node;
    CHECK(parse_yaml_to_json(providers, root));
    CHECK(parse_yaml_to_json(plugin_yaml, node));
    JsonValue configs = JsonValue::make_object();
    configs.set("xingchi-turn-fold", std::move(node));
    JsonValue plugins = JsonValue::make_object();
    plugins.set("configs", std::move(configs));
    root.set("plugins", std::move(plugins));
    response.body = json_stringify(root);
    response.etag = "\"" + sha256_hex(response.body) + "\"";
    return response;
}

void test_rpc_cache_invalidation_generation_interleaving() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    // Verify stale in-flight background refresh cannot overwrite newer generation after reconfigure
    std::promise<void> in_http_call;
    std::promise<void> release_http_call;
    auto in_http_fut = in_http_call.get_future();
    auto release_fut = release_http_call.get_future().share();
    std::atomic<int> call_num{0};
    const std::string plugin_yaml = with_instance_id("management_url: http://127.0.0.1:8317\nmanagement_key: tok\n");

    const std::string stale_yaml =
        "api-keys:\n  codex:\n    - name: \"星驰API-Stale\"\n      base-url: \"https://api.example-xc.test/v1\"\n      keys:\n        - api-key: \"sk-test-codex-001\"\n";
    const std::string fresh_yaml =
        "api-keys:\n  codex:\n    - name: \"其他供应商-Fresh\"\n      base-url: \"https://api.example-xc.test/v1\"\n      keys:\n        - api-key: \"sk-test-codex-001\"\n";

    PluginCore core(
        [](std::string_view, std::string_view, std::string& resp) {
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr,
        [&](std::string_view url, std::string_view, std::shared_ptr<HttpCancelState>) -> LocalHttpResult {
            if (url.find("/server/server-id") != std::string_view::npos) return legacy_config_response(url, {}, plugin_yaml);
            const int n = call_num.fetch_add(1);
            if (n == 0) {
                in_http_call.set_value();
                CHECK(release_fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
            }
            return legacy_config_response(url, n == 0 ? stale_yaml : fresh_yaml, plugin_yaml);
        });

    std::string cfg_b64 = base64_encode(plugin_yaml);
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_b64 + "\"}";
    std::string out;
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    CHECK(in_http_fut.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
    // Reconfigure increments cache_gen_ while call #0 is still in flight
    CHECK_EQ(core.handle_call("plugin.reconfigure", reg_req, out), 0);
    release_http_call.set_value();

    for (int i = 0; i < 200 && call_num.load() < 2; ++i) Sleep(10);
    CHECK(call_num.load() >= 2);
    Sleep(30);

    // Stale result MUST have been discarded; codex:apikey:68ef958fcde8 MUST NOT fold!
    std::string req = make_intercept_req_json("claude", "i1", make_claude_tool_req(100), false,
                                              "codex:apikey:68ef958fcde8");
    CHECK_EQ(core.handle_call("request.intercept_after", req, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    core.shutdown();
}

void test_rpc_selected_auth_id_exact_match() {
    using namespace xctf;
    int host_auth_calls = 0;
    PluginCore core(
        [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.get_runtime") {
                ++host_auth_calls;
                // Simulate CPA config.yaml API-key credential where host.auth.get_runtime returns ok=false
                resp = R"({"ok":false,"error":{"code":"not_found","message":"auth runtime info not found"}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr);

    std::string yaml_b64 = base64_encode("target_auth_ids: \"codex:apikey:862172e6b6ab,claude:apikey:13c07f8edde0\"\n");
    std::string out;
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + yaml_b64 + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    // Matching selected_auth_id folds even when host.auth.get_runtime is unavailable (and skips host lookup)
    std::string req_hit = make_intercept_req_json("claude", "idx-1", make_claude_tool_req(100), false,
                                                  "codex:apikey:862172e6b6ab");
    CHECK_EQ(core.handle_call("request.intercept_after", req_hit, out), 0);
    CHECK_EQ(host_auth_calls, 0);
    JsonValue env;
    CHECK(json_parse(out, env));
    const JsonValue* b64 = env.find("result")->find("Body");
    CHECK(b64 != nullptr && b64->is_string());
    std::string decoded;
    CHECK(base64_decode(b64->as_string(), decoded));
    CHECK_EQ(count_claude_assistant_turns(decoded), 45);

    // Non-matching selected_auth_id (even with same model!) passes through untouched
    std::string req_miss = make_intercept_req_json("claude", "idx-2", make_claude_tool_req(200), false,
                                                   "claude:apikey:other_provider");
    CHECK_EQ(core.handle_call("request.intercept_after", req_miss, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
}

void test_rpc_intercept_after_multi_format_and_error_fallback() {
    using namespace xctf;
    int log_calls = 0;
    std::string last_log;
    PluginCore core(
        [&](std::string_view method, std::string_view req, std::string& resp) -> bool {
            if (method == "host.log") {
                ++log_calls;
                last_log = std::string(req);
                resp = R"({"ok":true,"result":{}})";
                return true;
            }
            if (method == "host.auth.get_runtime") {
                JsonValue j;
                json_parse(req, j);
                std::string idx = j.find("auth_index")->as_string();
                if (idx == "xc") {
                    resp = R"({"ok":true,"result":{"auth":{"auth_index":"xc","base_url":"https://api.xingchiapi.com/v1"}}})";
                    return true;
                }
                resp = R"({"ok":true,"result":{"auth":{"auth_index":"other","base_url":"https://api.openai.com/v1"}}})";
                return true;
            }
            return false;
        },
        nullptr);

    std::string out;
    std::string reg_b64 = base64_encode("target_auth_ids: \"codex:apikey:xc_multi_0001\"\n");
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + reg_b64 + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    // OpenAI Chat / Responses / Codex on xingchi -> folded
    for (const char* fmt : {"openai", "openai-response", "codex"}) {
        std::string raw = (std::string(fmt) == "openai")
                              ? make_openai_chat_tool_req(100)
                              : make_openai_responses_tool_req(100);
        CHECK_EQ(core.handle_call("request.intercept_after",
                                  make_intercept_req_json(fmt, "xc", raw, false, "codex:apikey:xc_multi_0001"), out),
                 0);
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);

        // Non-xingchi 200 turns -> untouched {}
        std::string raw200 = (std::string(fmt) == "openai")
                                 ? make_openai_chat_tool_req(200)
                                 : make_openai_responses_tool_req(200);
        CHECK_EQ(core.handle_call("request.intercept_after",
                                  make_intercept_req_json(fmt, "other", raw200, false, "codex:apikey:other_0001"), out),
                 0);
        CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    }

    // Unrecognized format (gemini) -> untouched {} and NO error log
    int logs_before = log_calls;
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("gemini", "xc", R"({"contents":[]})", false,
                                                      "codex:apikey:xc_multi_0001"),
                              out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(log_calls, logs_before);

    // Corrupted Base64 -> warn log with host_callback_id + untouched {}
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "xc", "!!!bad_b64!!!", true,
                                                      "codex:apikey:xc_multi_0001"),
                              out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK(log_calls > logs_before);
    CHECK(last_log.find("cb-123") != std::string::npos);

    // Malformed JSON body -> warn log + untouched {}
    int logs_before2 = log_calls;
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "xc", "{not valid json", false,
                                                      "codex:apikey:xc_multi_0001"),
                              out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK(log_calls > logs_before2);

    PluginConfig small_cfg;
    small_cfg.trigger_turns = 2;
    small_cfg.keep_turns = 1;
    const std::string small_reg = std::string(R"({"schema_version":7,"config_yaml":")") +
        base64_encode("target_auth_ids: \"codex:apikey:xc_multi_0001\"\ntrigger_turns: 2\nkeep_turns: 1\n") + "\"}";
    CHECK_EQ(core.handle_call("plugin.reconfigure", small_reg, out), 0);

    struct Fixture {
        const char* format;
        const char* array_key;
        const char* id_key;
        const char* body_key;
        const char* output_type;
        const char* base;
    };
    const Fixture fixtures[] = {
        {"claude", "messages", "tool_use_id", "content", "tool_result", R"({"messages":[
            {"role":"user","content":"u0"},
            {"role":"assistant","content":[{"type":"tool_use","id":"old","name":"f","input":{}}]},
            {"role":"assistant","content":"a2"}
        ]})"},
        {"openai", "messages", "tool_call_id", "content", "tool", R"({"messages":[
            {"role":"user","content":"u0"},
            {"role":"assistant","tool_calls":[
                {"id":"old","type":"function","function":{"name":"f","arguments":"{}"}},
                {"id":"old_bad","type":"function","function":{"name":"f","arguments":"{}"}}
            ]},
            {"role":"assistant","tool_calls":[{"id":"keep","type":"function","function":{"name":"f","arguments":"{}"}}]}
        ]})"},
        {"openai-response", "input", "call_id", "output", "function_call_output", R"({"input":[
            {"type":"function_call","call_id":"old","name":"f","arguments":"{}"},
            {"type":"function_call","call_id":"old_bad","name":"f","arguments":"{}"},
            {"type":"message","role":"assistant","content":"a2"},
            {"type":"function_call","call_id":"keep","name":"f","arguments":"{}"}
        ]})"},
        {"openai-response", "input", "call_id", "output", "custom_tool_call_output", R"({"input":[
            {"type":"custom_tool_call","call_id":"old","name":"f","input":"raw"},
            {"type":"custom_tool_call","call_id":"old_bad","name":"f","input":"raw"},
            {"type":"message","role":"assistant","content":"a2"},
            {"type":"custom_tool_call","call_id":"keep","name":"f","input":"raw"}
        ]})"},
    };
    auto check_fallbacks = [&](const Fixture& fixture, std::string_view format) {
        const bool claude = format == "claude";
        const bool chat = format == "openai";
        JsonValue base;
        const bool parsed = json_parse(fixture.base, base);
        CHECK(parsed);
        if (!parsed) return;
        auto make_output = [&](const JsonValue* id, const JsonValue* body) {
            JsonValue result = JsonValue::make_object();
            result.set(chat ? "role" : "type", JsonValue::make_string(fixture.output_type));
            if (id) result.set(fixture.id_key, *id);
            if (body) result.set(fixture.body_key, *body);
            result.set("sentinel", JsonValue::make_string("result_kept"));
            if (!claude) return result;
            JsonValue user = JsonValue::make_object();
            user.set("role", JsonValue::make_string("user"));
            JsonValue blocks = JsonValue::make_array();
            blocks.as_array().push_back(std::move(result));
            user.set("content", std::move(blocks));
            return user;
        };
        const JsonValue old_id = JsonValue::make_string("old");
        const JsonValue empty = JsonValue::make_string("");
        const JsonValue old_output = make_output(&old_id, claude ? nullptr : &empty);
        auto request_body = [&](bool include_old, const JsonValue* trailing) {
            JsonValue root = base;
            auto& items = root.find(fixture.array_key)->as_array();
            if (include_old) items.push_back(old_output);
            if (trailing) items.push_back(*trailing);
            return " \n" + json_stringify(root) + "\n ";
        };
        auto intercept = [&](std::string_view raw, std::string& reply) {
            return core.handle_call("request.intercept_after",
                make_intercept_req_json(format, "xc", raw, false, "codex:apikey:xc_multi_0001"), reply);
        };
        auto check_unchanged = [&](const JsonValue& bad, const std::string& reason) {
            for (bool include_old : {false, true}) {
                const std::string label = std::string(format) + "/" + fixture.output_type + " " + reason +
                                          (include_old ? " 在合法迟到结果之后" : " 单独出现");
                const std::string raw = request_body(include_old, &bad);
                const auto folded = fold_request_body(format, raw, small_cfg);
                CHECK_EQ(folded.total_turns, 2);
                check(folded.status == FoldStatus::ParseError && folded.body.empty(),
                      "ParseError with no replacement body", __FILE__, __LINE__, label);
                const int before_log = log_calls;
                std::string reply;
                CHECK_EQ(intercept(raw, reply), 0);
                check(reply == R"({"ok":true,"result":{}})", "exact empty RPC envelope", __FILE__, __LINE__, label);
                check(log_calls == before_log + 1, "one new warning", __FILE__, __LINE__, label);
                if (log_calls == before_log + 1) {
                    JsonValue logged;
                    const bool log_parsed = json_parse(last_log, logged);
                    CHECK(log_parsed);
                    const auto* level = logged.find("level");
                    const auto* message = logged.find("message");
                    CHECK(level && level->is_string() && level->as_string() == "warn");
                    CHECK(message && message->is_string() && message->as_string().find("parse/validation") != std::string::npos);
                }
            }
        };
        auto check_positive = [&](const JsonValue* trailing, bool retained_pair) {
            std::string reply, decoded;
            JsonValue envelope, root;
            CHECK_EQ(intercept(request_body(true, trailing), reply), 0);
            const JsonValue* result = json_parse(reply, envelope) ? envelope.find("result") : nullptr;
            const JsonValue* body = result ? result->find("Body") : nullptr;
            CHECK(body && body->is_string());
            if (!body || !body->is_string()) return;
            const bool decoded_ok = base64_decode(body->as_string(), decoded) && json_parse(decoded, root);
            CHECK(decoded_ok);
            const JsonValue* items = decoded_ok ? root.find(fixture.array_key) : nullptr;
            const size_t tail_items = trailing ? 2 : 1;
            CHECK(items && items->is_array() && items->as_array().size() > tail_items);
            if (!items || !items->is_array() || items->as_array().size() <= tail_items) return;
            const auto& tail = items->as_array();
            const auto& old = tail[tail.size() - tail_items];
            const JsonValue* role = old.find("role");
            CHECK(role && role->as_string() == "user");
            const JsonValue* text = old.find("content");
            if (!chat) {
                text = text && text->is_array() && text->as_array().size() == 1
                    ? text->as_array()[0].find("text") : nullptr;
            }
            const std::string expected = std::string(u8"[工具结果 ") + fixture.id_key + "=old]" + (claude ? "" : "\n");
            CHECK(text && text->is_string());
            if (text && text->is_string()) CHECK_EQ(text->as_string(), expected);
            if (retained_pair) CHECK_EQ(json_stringify(tail.back()), json_stringify(*trailing));
        };

        check_positive(nullptr, false);
        const JsonValue number = JsonValue::make_int(7);
        for (const JsonValue* id : {static_cast<const JsonValue*>(nullptr), &number, &empty}) {
            check_unchanged(make_output(id, &empty), id ? "ID " + json_stringify(*id) : "缺失 ID");
        }
        if (claude) return;
        const JsonValue null_body = JsonValue::make_null();
        const JsonValue boolean = JsonValue::make_bool(true);
        const JsonValue object = JsonValue::make_object();
        for (const char* id : {"old_bad", "keep"}) {
            const JsonValue valid_id = JsonValue::make_string(id);
            const auto corrected = make_output(&valid_id, &empty);
            check_positive(&corrected, std::string_view(id) == "keep");
            for (const JsonValue* body : {static_cast<const JsonValue*>(nullptr), &null_body, &number, &boolean, &object}) {
                check_unchanged(make_output(&valid_id, body),
                                std::string(id) + (body ? " 正文 " + json_stringify(*body) : " 缺失正文"));
            }
        }
    };
    for (const auto& fixture : fixtures) {
        check_fallbacks(fixture, fixture.format);
        if (std::string_view(fixture.format) == "openai-response") check_fallbacks(fixture, "codex");
    }
}

struct test_cliproxy_buffer {
    void* ptr;
    size_t len;
};
typedef int (*test_host_call_fn)(void*, const char*, const uint8_t*, size_t, test_cliproxy_buffer*);
typedef void (*test_host_free_fn)(void*, size_t);
struct test_cliproxy_host_api {
    uint32_t abi_version;
    void* host_ctx;
    test_host_call_fn call;
    test_host_free_fn free_buffer;
};
typedef int (*test_plugin_call_fn)(const char*, const uint8_t*, size_t, test_cliproxy_buffer*);
typedef void (*test_plugin_free_fn)(void*, size_t);
typedef void (*test_plugin_shutdown_fn)(void);
struct test_cliproxy_plugin_api {
    uint32_t abi_version;
    test_plugin_call_fn call;
    test_plugin_free_fn free_buffer;
    test_plugin_shutdown_fn shutdown;
};
typedef int (*test_plugin_init_fn)(const test_cliproxy_host_api*, test_cliproxy_plugin_api*);

struct MockHostState {
    std::atomic<int> alloc_count{0};
    std::atomic<int> free_count{0};
    std::atomic<int> log_count{0};
};

MockHostState* g_mock_host_state = nullptr;

int mock_host_call(void* host_ctx, const char* method, const uint8_t* req, size_t req_len,
                   test_cliproxy_buffer* resp) {
    auto* st = static_cast<MockHostState*>(host_ctx);
    std::string m(method ? method : "");
    std::string body(req ? reinterpret_cast<const char*>(req) : "", req_len);
    std::string out = R"({"ok":true,"result":{}})";
    int rc = 0;
    if (m == "host.log") {
        st->log_count.fetch_add(1);
    } else if (m == "host.auth.get_runtime") {
        if (body.find("auth-fail-with-buf") != std::string::npos) {
            out = R"({"ok":false,"error":{"code":"err","message":"boom"}})";
            rc = 1; // Non-zero return code AFTER allocating response buffer
        } else if (body.find("auth-malformed-resp") != std::string::npos) {
            out = "{not valid json";
            rc = 0;
        } else if (body.find("auth-xc") != std::string::npos) {
            out = R"({"ok":true,"result":{"auth":{"auth_index":"auth-xc","base_url":"https://api.xingchiapi.com/v1"}}})";
        } else {
            out = R"({"ok":true,"result":{"auth":{"auth_index":"auth-other","base_url":"https://api.anthropic.com"}}})";
        }
    }
    void* buf = std::malloc(out.size());
    if (!buf) return 1;
    std::memcpy(buf, out.data(), out.size());
    resp->ptr = buf;
    resp->len = out.size();
    st->alloc_count.fetch_add(1);
    return rc;
}

void mock_host_free(void* ptr, size_t) {
    if (ptr) {
        std::free(ptr);
        if (g_mock_host_state) {
            g_mock_host_state->free_count.fetch_add(1);
        }
    }
}

std::string call_dll(const test_cliproxy_plugin_api& api, const char* method, std::string_view req,
                     int& out_rc) {
    test_cliproxy_buffer resp{nullptr, 0};
    out_rc = api.call(method, reinterpret_cast<const uint8_t*>(req.data()), req.size(), &resp);
    std::string s;
    if (resp.ptr && resp.len > 0) {
        s.assign(static_cast<const char*>(resp.ptr), resp.len);
    }
    if (resp.ptr) {
        api.free_buffer(resp.ptr, resp.len);
    }
    return s;
}

std::string get_dll_path_beside_exe() {
    char exe_path[MAX_PATH] = {};
    DWORD n = GetModuleFileNameA(nullptr, exe_path, MAX_PATH);
    std::string p(exe_path, n);
    size_t slash = p.find_last_of("\\/");
    if (slash != std::string::npos) {
        return p.substr(0, slash + 1) + "xingchi-turn-fold-v0.10.0.dll";
    }
    return "build\\xingchi-turn-fold-v0.10.0.dll";
}

void test_dll_c_abi_end_to_end() {
    using namespace xctf;
    char orig_cwd[MAX_PATH] = {};
    CHECK(GetCurrentDirectoryA(MAX_PATH, orig_cwd) > 0);
    char tmp_buf[MAX_PATH] = {};
    CHECK(GetTempPathA(MAX_PATH, tmp_buf) > 0);
    std::string work_dir = std::string(tmp_buf) + "xctf_dll_e2e_" + std::to_string(GetCurrentProcessId()) + "_" +
                           std::to_string(GetTickCount64());
    CHECK(CreateDirectoryA(work_dir.c_str(), nullptr) != 0);
    struct CwdGuard {
        std::string orig, dir;
        ~CwdGuard() {
            SetCurrentDirectoryA(orig.c_str());
            DeleteFileA((dir + "\\config.yaml").c_str());
            DeleteFileA((dir + "\\xingchi-turn-fold-data\\state.json").c_str());
            RemoveDirectoryA((dir + "\\xingchi-turn-fold-data").c_str());
            RemoveDirectoryA(dir.c_str());
        }
    } cwd_guard{orig_cwd, work_dir};

    std::string cfg_yaml =
        "claude-api-key:\n"
        "  - api-key: \"sk-dll-xc\"\n"
        "    base-url: \"https://api.dll.example\"\n"
        "    models:\n"
        "      - name: \"claude-sonnet-4\"\n"
        "plugins:\n"
        "  configs:\n"
        "    xingchi-turn-fold:\n"
        "      enabled: true\n"
        "      target_name_prefix: \"\"\n";
    ProviderCatalog cat;
    CHECK(extract_provider_catalog(cfg_yaml, cat));
    CHECK_EQ(cat.providers.size(), 1u);
    std::string auth_id = cat.providers[0].credentials[0].auth_id;
    cfg_yaml += "      target_auth_ids: \"" + auth_id + "\"\n";
    {
        HANDLE h = CreateFileA((work_dir + "\\config.yaml").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        DWORD w = 0;
        WriteFile(h, cfg_yaml.data(), static_cast<DWORD>(cfg_yaml.size()), &w, nullptr);
        CloseHandle(h);
    }
    CHECK(SetCurrentDirectoryA(work_dir.c_str()) != 0);

    std::string dll_path = get_dll_path_beside_exe();
    HMODULE mod = LoadLibraryA(dll_path.c_str());
    CHECK(mod != nullptr);
    if (!mod) return;

    auto init_fn = reinterpret_cast<test_plugin_init_fn>(GetProcAddress(mod, "cliproxy_plugin_init"));
    CHECK(init_fn != nullptr);
    if (!init_fn) {
        FreeLibrary(mod);
        return;
    }

    static std::string s_dll_auth_id;
    s_dll_auth_id = auth_id;
    auto dll_host_call = [](void* ctx, const char* method, const uint8_t* req, size_t req_len,
                            test_cliproxy_buffer* resp) -> int {
        if (method && std::strcmp(method, "host.auth.models") == 0) {
            std::string body = R"({"ok":true,"result":{"credentials":[{"id":")" + s_dll_auth_id +
                               R"(","models":["claude-sonnet-4"]}]}})";
            void* p = std::malloc(body.size());
            std::memcpy(p, body.data(), body.size());
            if (ctx) static_cast<MockHostState*>(ctx)->alloc_count.fetch_add(1);
            resp->ptr = p;
            resp->len = body.size();
            return 0;
        }
        return mock_host_call(ctx, method, req, req_len, resp);
    };

    MockHostState st;
    g_mock_host_state = &st;
    test_cliproxy_host_api host_api{1, &st, dll_host_call, mock_host_free};
    test_cliproxy_plugin_api plugin_api{};
    CHECK_EQ(init_fn(&host_api, &plugin_api), 0);
    CHECK_EQ(plugin_api.abi_version, uint32_t(1));
    CHECK(plugin_api.call != nullptr && plugin_api.free_buffer != nullptr && plugin_api.shutdown != nullptr);

    int rc = -1;
    std::string dll_cfg = base64_encode("enabled: true\ntarget_name_prefix: \"\"\ntarget_auth_ids: \"" + auth_id + "\"\n");
    std::string r = call_dll(plugin_api, "plugin.register",
                             std::string(R"({"schema_version":7,"config_yaml":")") + dll_cfg + "\"}", rc);
    CHECK_EQ(rc, 0);
    CHECK(r.find(u8"破除百限") != std::string::npos);
    JsonValue registration;
    const auto* registered = json_parse(r, registration) ? registration.find("result") : nullptr;
    const auto* metadata = registered ? registered->find("metadata") : nullptr;
    const auto* version = metadata ? metadata->find("Version") : nullptr;
    CHECK(version && version->is_string());
    if (version && version->is_string()) CHECK_EQ(version->as_string(), std::string("0.10.0"));
    const auto* name = metadata ? metadata->find("Name") : nullptr;
    CHECK(name && name->is_string() && name->as_string() == u8"破除百限");
    int64_t schema = 0;
    const auto* sv = registered ? registered->find("schema_version") : nullptr;
    CHECK(sv && sv->as_int64(schema) && schema == 7);
    r = call_dll(plugin_api, "management.register", "{}", rc);
    CHECK_EQ(rc, 0);
    JsonValue management;
    const auto* result = json_parse(r, management) ? management.find("result") : nullptr;
    const auto* routes = result ? result->find("Routes") : nullptr;
    CHECK(routes && routes->is_array() && std::any_of(routes->as_array().begin(), routes->as_array().end(), [](const auto& route) {
        const auto* path = route.find("Path");
        const auto* method = route.find("Method");
        return path && method && path->as_string() == "/plugins/xingchi-turn-fold/state" && method->as_string() == "GET";
    }));

    // intercept_before + intercept_after: matching 200 turns -> folded
    r = call_dll(plugin_api, "request.intercept_before",
                 R"({"RequestID":"req-1","Model":"claude-sonnet-4","RequestedModel":"claude-sonnet-4","SourceFormat":"claude"})", rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    JsonValue after_req = JsonValue::make_object();
    after_req.set("RequestID", JsonValue::make_string("req-1"));
    after_req.set("Model", JsonValue::make_string("claude-sonnet-4"));
    after_req.set("RequestedModel", JsonValue::make_string("claude-sonnet-4"));
    after_req.set("SourceFormat", JsonValue::make_string("claude"));
    after_req.set("Body", JsonValue::make_string(base64_encode(make_claude_tool_req(200))));
    JsonValue meta_obj = JsonValue::make_object();
    meta_obj.set("selected_auth_id", JsonValue::make_string(auth_id));
    after_req.set("Metadata", meta_obj);
    r = call_dll(plugin_api, "request.intercept_after", json_stringify(after_req), rc);
    CHECK_EQ(rc, 0);
    JsonValue env;
    CHECK(json_parse(r, env));
    CHECK(env.find("result")->find("Body") != nullptr);

    // intercept_after: non-matching auth -> untouched
    meta_obj.set("selected_auth_id", JsonValue::make_string("claude:apikey:other"));
    after_req.set("Metadata", meta_obj);
    r = call_dll(plugin_api, "request.intercept_after", json_stringify(after_req), rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    // intercept_after: malformed JSON -> fail-open + warn log
    int logs_before = st.log_count.load();
    meta_obj.set("selected_auth_id", JsonValue::make_string(auth_id));
    after_req.set("Metadata", meta_obj);
    after_req.set("Body", JsonValue::make_string(base64_encode("{broken")));
    r = call_dll(plugin_api, "request.intercept_after", json_stringify(after_req), rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));
    CHECK(st.log_count.load() > logs_before);

    // reconfigure -> quiesce -> shutdown -> api.shutdown()
    r = call_dll(plugin_api, "plugin.reconfigure", R"({"schema_version":7,"config_yaml":null})", rc);
    CHECK_EQ(rc, 0);
    CHECK(r.find("request_interceptor") != std::string::npos);
    r = call_dll(plugin_api, "plugin.quiesce", "{}", rc);
    CHECK_EQ(rc, 0);
    r = call_dll(plugin_api, "plugin.shutdown", "{}", rc);
    CHECK_EQ(rc, 0);
    plugin_api.shutdown();

    CHECK_EQ(st.free_count.load(), st.alloc_count.load());
    g_mock_host_state = nullptr;
    FreeLibrary(mod);
}

void test_dll_concurrent_reconfigure_and_shutdown() {
    using namespace xctf;
    SetEnvironmentVariableW(L"CPA_XINGCHI_TURN_FOLD_RUNTIME", nullptr);
    char orig_cwd[MAX_PATH] = {};
    CHECK(GetCurrentDirectoryA(MAX_PATH, orig_cwd) > 0);
    char tmp_buf[MAX_PATH] = {};
    CHECK(GetTempPathA(MAX_PATH, tmp_buf) > 0);
    std::string work_dir = std::string(tmp_buf) + "xctf_dll_conc_" + std::to_string(GetCurrentProcessId()) + "_" +
                           std::to_string(GetTickCount64());
    CHECK(CreateDirectoryA(work_dir.c_str(), nullptr) != 0);
    struct CwdGuard {
        std::string orig, dir;
        ~CwdGuard() {
            SetCurrentDirectoryA(orig.c_str());
            DeleteFileA((dir + "\\config.yaml").c_str());
            DeleteFileA((dir + "\\xingchi-turn-fold-data\\state.json").c_str());
            RemoveDirectoryA((dir + "\\xingchi-turn-fold-data").c_str());
            RemoveDirectoryA(dir.c_str());
        }
    } cwd_guard{orig_cwd, work_dir};

    std::string cfg_yaml =
        "claude-api-key:\n"
        "  - api-key: \"sk-dll-conc\"\n"
        "    base-url: \"https://api.conc.example\"\n"
        "    models:\n"
        "      - name: \"claude-sonnet-4\"\n"
        "plugins:\n"
        "  configs:\n"
        "    xingchi-turn-fold:\n"
        "      enabled: true\n"
        "      target_name_prefix: \"\"\n";
    ProviderCatalog cat;
    CHECK(extract_provider_catalog(cfg_yaml, cat));
    std::string auth_id = cat.providers[0].credentials[0].auth_id;
    cfg_yaml += "      target_auth_ids: \"" + auth_id + "\"\n";
    {
        HANDLE h = CreateFileA((work_dir + "\\config.yaml").c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        DWORD w = 0;
        WriteFile(h, cfg_yaml.data(), static_cast<DWORD>(cfg_yaml.size()), &w, nullptr);
        CloseHandle(h);
    }
    CHECK(SetCurrentDirectoryA(work_dir.c_str()) != 0);

    std::string dll_path = get_dll_path_beside_exe();
    HMODULE mod = LoadLibraryA(dll_path.c_str());
    CHECK(mod != nullptr);
    if (!mod) return;

    auto init_fn = reinterpret_cast<test_plugin_init_fn>(GetProcAddress(mod, "cliproxy_plugin_init"));
    CHECK(init_fn != nullptr);
    if (!init_fn) {
        FreeLibrary(mod);
        return;
    }

    static std::string s_conc_auth_id;
    s_conc_auth_id = auth_id;
    auto conc_host_call = [](void* ctx, const char* method, const uint8_t* req, size_t req_len,
                             test_cliproxy_buffer* resp) -> int {
        if (method && std::strcmp(method, "host.auth.models") == 0) {
            std::string body = R"({"ok":true,"result":{"credentials":[{"id":")" + s_conc_auth_id +
                               R"(","models":["claude-sonnet-4"]}]}})";
            void* p = std::malloc(body.size());
            std::memcpy(p, body.data(), body.size());
            if (ctx) static_cast<MockHostState*>(ctx)->alloc_count.fetch_add(1);
            resp->ptr = p;
            resp->len = body.size();
            return 0;
        }
        return mock_host_call(ctx, method, req, req_len, resp);
    };

    MockHostState st;
    g_mock_host_state = &st;
    test_cliproxy_host_api host_api{1, &st, conc_host_call, mock_host_free};
    test_cliproxy_plugin_api plugin_api{};
    CHECK_EQ(init_fn(&host_api, &plugin_api), 0);

    int rc = -1;
    std::string reg_cfg = base64_encode("enabled: true\ntarget_name_prefix: \"\"\ntarget_auth_ids: \"" + auth_id + "\"\n");
    std::string rec1 = std::string(R"({"schema_version":7,"config_yaml":")") + reg_cfg + "\"}";
    call_dll(plugin_api, "plugin.register", rec1, rc);
    CHECK_EQ(rc, 0);

    std::string body100_b64 = base64_encode(make_claude_tool_req(100));
    std::atomic<int> bad_responses{0};
    std::atomic<int> folded_count{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 40; ++i) {
                int lrc = -1;
                const bool is_xc = ((i + t) % 2 == 0);
                std::string rid = "conc-" + std::to_string(t) + "-" + std::to_string(i);
                call_dll(plugin_api, "request.intercept_before",
                         R"({"RequestID":")" + rid + R"(","Model":"claude-sonnet-4","RequestedModel":"claude-sonnet-4","SourceFormat":"claude"})", lrc);
                JsonValue after = JsonValue::make_object();
                after.set("RequestID", JsonValue::make_string(rid));
                after.set("Model", JsonValue::make_string("claude-sonnet-4"));
                after.set("RequestedModel", JsonValue::make_string("claude-sonnet-4"));
                after.set("SourceFormat", JsonValue::make_string("claude"));
                after.set("Body", JsonValue::make_string(body100_b64));
                JsonValue meta = JsonValue::make_object();
                meta.set("selected_auth_id", JsonValue::make_string(is_xc ? auth_id : "claude:apikey:other"));
                after.set("Metadata", std::move(meta));
                std::string out = call_dll(plugin_api, "request.intercept_after", json_stringify(after), lrc);
                JsonValue j;
                if (lrc != 0 || !json_parse(out, j) || !j.find("ok") || !j.find("ok")->as_bool()) {
                    bad_responses.fetch_add(1);
                    continue;
                }
                const JsonValue* res = j.find("result");
                const JsonValue* b64 = (res && res->is_object()) ? res->find("Body") : nullptr;
                if (!is_xc && b64 != nullptr) {
                    bad_responses.fetch_add(1);
                } else if (is_xc && b64 && b64->is_string()) {
                    std::string decoded;
                    if (!base64_decode(b64->as_string(), decoded) || count_claude_assistant_turns(decoded) != 45) {
                        bad_responses.fetch_add(1);
                    } else {
                        folded_count.fetch_add(1);
                    }
                }
            }
        });
    }
    std::thread reconf_thread([&]() {
        for (int i = 0; i < 6; ++i) {
            Sleep(5);
            int lrc = -1;
            std::string out = call_dll(plugin_api, "plugin.reconfigure", rec1, lrc);
            JsonValue j;
            if (lrc != 0 || !json_parse(out, j) || !j.find("ok") || !j.find("ok")->as_bool()) {
                bad_responses.fetch_add(1);
            }
        }
    });

    for (auto& w : workers) w.join();
    reconf_thread.join();

    CHECK_EQ(bad_responses.load(), 0);
    CHECK(folded_count.load() > 0);

    // Idempotent repeated shutdowns
    call_dll(plugin_api, "plugin.shutdown", "{}", rc);
    CHECK_EQ(rc, 0);
    call_dll(plugin_api, "plugin.shutdown", "{}", rc);
    CHECK_EQ(rc, 0);
    plugin_api.shutdown();
    plugin_api.shutdown();

    CHECK_EQ(st.free_count.load(), st.alloc_count.load());
    g_mock_host_state = nullptr;
    FreeLibrary(mod);
}

void test_sha256_vectors_and_secure_zero() {
    using namespace xctf;
    // RFC 6234 standard test vectors
    CHECK_EQ(sha256_hex(""),
             std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(sha256_hex("abc"),
             std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(sha256_hex("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));

    // 55, 56, 64, 112 byte boundary checks + NUL byte + chunked update equivalence
    for (size_t len : {size_t(55), size_t(56), size_t(64), size_t(112)}) {
        std::string data(len, 'a');
        data[len / 2] = '\0';
        std::string one_shot = sha256_hex(data);
        Sha256 h;
        h.update(data.data(), len / 3);
        h.update(data.data() + len / 3, len - len / 3);
        CHECK_EQ(h.final_hex(), one_shot);
    }

    // Verify secure_zero & ScopedStringZero / ScopedWStringZero actually overwrite memory with 0x00
    {
        std::string s(64, 'K');
        volatile const unsigned char* p = reinterpret_cast<volatile const unsigned char*>(s.data());
        secure_zero(s.data(), s.size());
        for (size_t i = 0; i < 64; ++i) {
            CHECK_EQ(static_cast<int>(p[i]), 0);
        }
    }
    {
        std::string s(64, 'S');
        {
            ScopedStringZero guard(s);
            CHECK_EQ(s.size(), size_t(64));
        }
        CHECK(s.empty());
        // Capacity buffer itself must have been zeroed before clear()
        if (s.capacity() >= 64) {
            volatile const unsigned char* p = reinterpret_cast<volatile const unsigned char*>(s.data());
            for (size_t i = 0; i < 64; ++i) {
                CHECK_EQ(static_cast<int>(p[i]), 0);
            }
        }
    }
    {
        std::wstring ws(64, L'W');
        {
            ScopedWStringZero guard(ws);
            CHECK_EQ(ws.size(), size_t(64));
        }
        CHECK(ws.empty());
        if (ws.capacity() >= 64) {
            volatile const wchar_t* p = ws.data();
            for (size_t i = 0; i < 64; ++i) {
                CHECK_EQ(static_cast<int>(p[i]), 0);
            }
        }
    }
}

class LoopbackHttpStub {
public:
    using HandlerFn = std::function<void(SOCKET client, const std::string& req)>;

    explicit LoopbackHttpStub(HandlerFn handler, int max_accepts = 1, int accept_timeout_ms = 4000)
        : handler_(std::move(handler)), max_accepts_(max_accepts), accept_timeout_ms_(accept_timeout_ms) {
        listen_sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (listen_sock_ == INVALID_SOCKET) return;
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = 0;
        if (bind(listen_sock_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 ||
            listen(listen_sock_, 8) != 0) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
            return;
        }
        int namelen = sizeof(addr);
        if (getsockname(listen_sock_, reinterpret_cast<sockaddr*>(&addr), &namelen) == 0) {
            port_ = ntohs(addr.sin_port);
        }
        server_thread_ = std::thread([this]() { run(); });
    }

    ~LoopbackHttpStub() {
        stop_.store(true);
        if (listen_sock_ != INVALID_SOCKET) {
            closesocket(listen_sock_);
            listen_sock_ = INVALID_SOCKET;
        }
        if (server_thread_.joinable()) {
            server_thread_.join();
        }
    }

    bool stopped() const { return stop_.load(); }
    void wait_bounded_or_stop(int max_ms) const {
        int steps = max_ms / 20;
        for (int i = 0; i < steps && !stop_.load(); ++i) {
            Sleep(20);
        }
    }

    uint16_t port() const { return port_; }
    std::string url(const std::string& path) const {
        return "http://127.0.0.1:" + std::to_string(port_) + path;
    }

private:
    void run() {
        int handled = 0;
        auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(accept_timeout_ms_);
        while (!stop_.load() && handled < max_accepts_ &&
               std::chrono::steady_clock::now() < deadline) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(listen_sock_, &rfds);
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 50000;
            int sel = select(0, &rfds, nullptr, nullptr, &tv);
            if (sel <= 0) continue;
            SOCKET c = accept(listen_sock_, nullptr, nullptr);
            if (c == INVALID_SOCKET) break;
            ++handled;
            std::string req;
            char buf[2048];
            auto r_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
            while (std::chrono::steady_clock::now() < r_deadline) {
                fd_set crfds;
                FD_ZERO(&crfds);
                FD_SET(c, &crfds);
                timeval rtv{0, 50000};
                if (select(0, &crfds, nullptr, nullptr, &rtv) <= 0) continue;
                int n = recv(c, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                const size_t header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string headers = req.substr(0, header_end);
                    for (char& ch : headers) {
                        if (ch >= 'A' && ch <= 'Z') ch = static_cast<char>(ch - 'A' + 'a');
                    }
                    size_t body_size = 0;
                    const size_t length_pos = headers.find("\r\ncontent-length:");
                    if (length_pos != std::string::npos) {
                        const auto value = headers.substr(length_pos + 17);
                        body_size = static_cast<size_t>(std::strtoull(value.c_str(), nullptr, 10));
                    }
                    if (req.size() - header_end - 4 >= body_size) break;
                }
            }
            if (handler_) {
                handler_(c, req);
            }
            closesocket(c);
        }
    }

    HandlerFn handler_;
    int max_accepts_;
    int accept_timeout_ms_;
    SOCKET listen_sock_ = INVALID_SOCKET;
    uint16_t port_ = 0;
    std::atomic<bool> stop_{false};
    std::thread server_thread_;
};

void test_loopback_http_stub_reads_fragmented_body() {
    ScopedTestWatchdog watchdog(6000);
    WSADATA wsa{};
    CHECK_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    {
        std::promise<std::string> captured;
        auto result = captured.get_future();
        LoopbackHttpStub stub([&](SOCKET, const std::string& request) {
            captured.set_value(request);
        });
        SOCKET client = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        CHECK(client != INVALID_SOCKET);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        addr.sin_port = htons(stub.port());
        CHECK_EQ(connect(client, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
        const std::string header = "PATCH /test HTTP/1.1\r\nHost: localhost\r\nContent-Length: 16384\r\n\r\n";
        CHECK_EQ(send(client, header.data(), static_cast<int>(header.size()), 0), static_cast<int>(header.size()));
        // 头和正文分开到达，旧桩会过早调用处理器并漏掉正文。
        Sleep(80);
        const std::string body(16384, 'x');
        for (size_t offset = 0; offset < body.size();) {
            const int count = send(client, body.data() + offset,
                                   static_cast<int>(std::min<size_t>(1024, body.size() - offset)), 0);
            if (count <= 0) break;
            offset += static_cast<size_t>(count);
        }
        shutdown(client, SD_SEND);
        CHECK(result.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        if (result.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            CHECK_EQ(result.get(), header + body);
        }
        closesocket(client);
    }
    WSACleanup();
}

void test_local_http_request_headers_body_and_cancel() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    WSADATA wsa{};
    CHECK_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);
    {
        std::promise<std::string> captured;
        auto incoming = captured.get_future();
        LoopbackHttpStub stub([&](SOCKET client, const std::string& request) {
            captured.set_value(request);
            const char* response = "HTTP/1.1 200 OK\r\nETag: \"revision-2\"\r\n"
                "X-Cpa-Server-Id: 87654321-1234-4234-8234-123456789abc\r\n"
                "Content-Length: 2\r\nConnection: close\r\n\r\n{}";
            send(client, response, static_cast<int>(std::strlen(response)), 0);
        });
        HttpRequest request;
        request.method = "PATCH";
        request.url = stub.url("/v8/management/config/plugins/configs/xingchi-turn-fold");
        request.bearer_token = "synthetic-write-token";
        request.body = "{\"rules\":[],\"padding\":\"" + std::string(8192, 'x') + "\"}";
        request.if_match = "\"revision-1\"";
        request.expected_server_id = "87654321-1234-4234-8234-123456789abc";
        const auto result = winhttp_local_request(request, std::make_shared<HttpCancelState>());
        CHECK(result.ok);
        CHECK(!result.cancelled);
        CHECK_EQ(result.status_code, 200);
        CHECK_EQ(result.body, std::string("{}"));
        CHECK_EQ(result.etag, std::string("\"revision-2\""));
        CHECK_EQ(result.server_id, request.expected_server_id);
        CHECK(incoming.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
        if (incoming.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
            const std::string wire = incoming.get();
            CHECK(wire.find("PATCH /v8/management/config/plugins/configs/xingchi-turn-fold HTTP/1.1\r\n") == 0);
            CHECK(wire.find("Authorization: Bearer synthetic-write-token\r\n") != std::string::npos);
            CHECK(wire.find("Content-Type: application/json\r\n") != std::string::npos);
            CHECK(wire.find("If-Match: \"revision-1\"\r\n") != std::string::npos);
            const size_t end = wire.find("\r\n\r\n");
            CHECK(end != std::string::npos);
            if (end != std::string::npos) CHECK_EQ(wire.substr(end + 4), request.body);
        }
        CHECK_EQ(winhttp_active_handle_count(), 0);
    }
    for (const int status : {400, 412, 500}) {
        LoopbackHttpStub stub([&](SOCKET client, const std::string&) {
            const std::string response = "HTTP/1.1 " + std::to_string(status) +
                " Error\r\nContent-Length: 5\r\nConnection: close\r\n\r\nerror";
            send(client, response.data(), static_cast<int>(response.size()), 0);
        });
        HttpRequest request;
        request.method = "PUT";
        request.url = stub.url("/write");
        request.body = "{}";
        const auto result = winhttp_local_request(request, std::make_shared<HttpCancelState>());
        // ok 表示完整 HTTP 交换，不替代管理层对状态码的判定。
        CHECK(result.ok);
        CHECK_EQ(result.status_code, status);
        CHECK_EQ(result.body, std::string("error"));
        CHECK_EQ(winhttp_active_handle_count(), 0);
    }
    {
        std::promise<void> accepted;
        auto accepted_event = accepted.get_future();
        auto cancel = std::make_shared<HttpCancelState>();
        std::atomic<bool> release{false};
        LoopbackHttpStub stub([&](SOCKET, const std::string&) {
            accepted.set_value();
            for (int step = 0; step < 100 && !release.load(); ++step) Sleep(10);
        });
        HttpRequest request;
        request.method = "PATCH";
        request.url = stub.url("/write");
        request.body = "{}";
        auto pending = std::async(std::launch::async, [&] {
            return winhttp_local_request(request, cancel);
        });
        CHECK(accepted_event.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        const auto started = std::chrono::steady_clock::now();
        cancel->cancel();
        CHECK(pending.wait_for(std::chrono::milliseconds(1500)) == std::future_status::ready);
        const auto result = pending.get();
        CHECK(!result.ok);
        CHECK(result.cancelled);
        CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(1500));
        CHECK_EQ(winhttp_active_handle_count(), 0);
        release.store(true);
    }
    WSACleanup();
}

void test_local_http_async_no_proxy_and_cancel() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);

    WSADATA wsa{};
    CHECK_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);

    // 1. Direct NO_PROXY bypasses blackhole HTTP_PROXY / HTTPS_PROXY env vars
    {
        SetEnvironmentVariableA("HTTP_PROXY", "http://127.0.0.1:1");
        SetEnvironmentVariableA("HTTPS_PROXY", "http://127.0.0.1:1");
        std::string got_req;
        LoopbackHttpStub stub([&](SOCKET c, const std::string& req) {
            got_req = req;
            const char* resp =
                "HTTP/1.1 200 OK\r\nContent-Type: application/yaml\r\nContent-Length: 12\r\nConnection: close\r\n\r\nhello: world";
            send(c, resp, static_cast<int>(std::strlen(resp)), 0);
        });
        CHECK(stub.port() != 0);
        auto cancel = std::make_shared<HttpCancelState>();
        auto res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "test-token-001", cancel);
        SetEnvironmentVariableA("HTTP_PROXY", nullptr);
        SetEnvironmentVariableA("HTTPS_PROXY", nullptr);
        CHECK(res.ok);
        CHECK(!res.cancelled);
        CHECK_EQ(res.status_code, 200);
        CHECK_EQ(res.body, std::string("hello: world"));
        CHECK(got_req.find("Authorization: Bearer test-token-001") != std::string::npos);
    }

    // 2. Redirects are NEVER followed (prevents Authorization leak)
    {
        std::atomic<int> redirected_hits{0};
        std::atomic<uint16_t> stub_port{0};
        LoopbackHttpStub stub(
            [&](SOCKET c, const std::string& req) {
                if (req.find("GET /redirected ") != std::string::npos) {
                    redirected_hits.fetch_add(1);
                    const char* resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nNO";
                    send(c, resp, static_cast<int>(std::strlen(resp)), 0);
                    return;
                }
                std::string loc = "http://127.0.0.1:" + std::to_string(stub_port.load()) + "/redirected";
                std::string resp = "HTTP/1.1 302 Found\r\nLocation: " + loc +
                                   "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n";
                send(c, resp.data(), static_cast<int>(resp.size()), 0);
            },
            2);
        stub_port.store(stub.port());
        auto cancel = std::make_shared<HttpCancelState>();
        auto res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "tok", cancel);
        CHECK(res.ok);
        CHECK_EQ(res.status_code, 302);
        CHECK_EQ(redirected_hits.load(), 0);
    }

    // 3. Stalled response cancelled cleanly via async hCancelEvent + HANDLE_CLOSING
    {
        std::atomic<bool> accepted{false};
        std::atomic<bool> release_server{false};
        LoopbackHttpStub stub([&](SOCKET, const std::string&) {
            accepted.store(true);
            for (int i = 0; i < 150 && !release_server.load(); ++i) {
                Sleep(20);
            }
        });
        auto cancel = std::make_shared<HttpCancelState>();
        auto t0 = std::chrono::steady_clock::now();
        std::thread canceller([&]() {
            for (int i = 0; i < 40 && !accepted.load(); ++i) Sleep(10);
            Sleep(50);
            cancel->cancel();
        });
        auto res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "tok", cancel);
        canceller.join();
        release_server.store(true);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(!res.ok);
        CHECK(res.cancelled);
        CHECK(elapsed_ms < 1500);
    }

    // 3b. Stalled mid-ReadData cancellation (headers + partial body sent, then stalls while ReadData waits)
    {
        std::atomic<bool> partial_sent{false};
        std::atomic<bool> release_server{false};
        LoopbackHttpStub stub([&](SOCKET c, const std::string&) {
            const char* hdr_and_part =
                "HTTP/1.1 200 OK\r\nContent-Length: 4096\r\nConnection: close\r\n\r\nPARTIAL123";
            send(c, hdr_and_part, static_cast<int>(std::strlen(hdr_and_part)), 0);
            partial_sent.store(true);
            for (int i = 0; i < 150 && !release_server.load(); ++i) Sleep(20);
        });
        auto cancel = std::make_shared<HttpCancelState>();
        auto t0 = std::chrono::steady_clock::now();
        std::thread canceller([&]() {
            for (int i = 0; i < 40 && !partial_sent.load(); ++i) Sleep(10);
            Sleep(50);
            cancel->cancel();
        });
        auto res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "tok", cancel);
        canceller.join();
        release_server.store(true);
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - t0)
                              .count();
        CHECK(!res.ok);
        CHECK(res.cancelled);
        CHECK(elapsed_ms < 1500);
        CHECK_EQ(winhttp_active_handle_count(), 0);
    }

    // 4. Cancel vs completion race + repeated cancel stress test (strict outcome + zero handle leak)
    {
        LoopbackHttpStub stub(
            [&](SOCKET c, const std::string&) {
                const char* resp =
                    "HTTP/1.1 200 OK\r\nContent-Length: 4\r\nConnection: close\r\n\r\nok!!";
                send(c, resp, static_cast<int>(std::strlen(resp)), 0);
            },
            6, 5000);
        for (int i = 0; i < 6; ++i) {
            auto cancel = std::make_shared<HttpCancelState>();
            std::thread racer([&]() {
                if (i % 2 == 0) Sleep(1);
                cancel->cancel();
                cancel->cancel();
                cancel->cancel();
            });
            auto res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "tok", cancel);
            racer.join();
            CHECK((res.ok && res.status_code == 200 && res.body == "ok!!") || res.cancelled);
            CHECK_EQ(winhttp_active_handle_count(), 0);
        }
    }

    // 5. Initialization fault injection: event creation, context set, callback registration, redirect policy
    {
        LoopbackHttpStub stub([&](SOCKET c, const std::string&) {
            const char* resp = "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok";
            send(c, resp, static_cast<int>(std::strlen(resp)), 0);
        });
        for (auto fault : {WinHttpInitFault::FailEventCreate, WinHttpInitFault::FailSetContext,
                           WinHttpInitFault::FailSetCallback, WinHttpInitFault::FailRedirectPolicy}) {
            auto cancel = std::make_shared<HttpCancelState>();
            auto t0 = std::chrono::steady_clock::now();
            auto res = winhttp_local_get_with_fault(stub.url("/v0/management/config.yaml"), "tok",
                                                    cancel, fault);
            auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - t0)
                                  .count();
            CHECK(!res.ok);
            CHECK(!res.cancelled);
            CHECK(!res.error_code.empty());
            CHECK(elapsed_ms < 200);
            CHECK_EQ(winhttp_active_handle_count(), 0);
        }
    }

    // 6. Negative proof: drive real winhttp_local_get against stalled server without cancelling;
    //    bounded wait detects non-completion deterministically, then cancels cleanly to tear down.
    {
        std::atomic<bool> accepted{false};
        std::atomic<bool> release_server{false};
        LoopbackHttpStub stub([&](SOCKET, const std::string&) {
            accepted.store(true);
            for (int i = 0; i < 150 && !release_server.load(); ++i) Sleep(20);
        });
        auto cancel = std::make_shared<HttpCancelState>();
        std::atomic<bool> req_done{false};
        LocalHttpResult res;
        std::thread runner([&]() {
            res = winhttp_local_get(stub.url("/v0/management/config.yaml"), "tok", cancel);
            req_done.store(true);
        });
        for (int i = 0; i < 40 && !accepted.load(); ++i) Sleep(10);
        CHECK(accepted.load());
        // Bounded wait without calling cancel() MUST time out with req_done == false
        int steps = 0;
        constexpr int kMaxSteps = 15;
        while (!req_done.load() && steps < kMaxSteps) {
            Sleep(5);
            ++steps;
        }
        CHECK(!req_done.load());
        CHECK_EQ(steps, kMaxSteps);
        // Now cancel so runner exits cleanly
        cancel->cancel();
        runner.join();
        release_server.store(true);
        CHECK(res.cancelled);
        CHECK_EQ(winhttp_active_handle_count(), 0);
    }

    WSACleanup();
}

struct SyntheticManagementHost {
    xctf::JsonValue plugin;
    std::string server_id = "87654321-1234-4234-8234-123456789abc";
    int revision = 1;
    int patch_status = 200;
    bool commit_patch = true;
    bool disconnect = false;
    bool unreadable = false;
    int requests = 0;
    int writes = 0;
    std::string last_patch;

    SyntheticManagementHost() {
        CHECK(xctf::json_parse(R"({"enabled":true,"priority":7,"opaque_host_field":{"keep":true},"trigger_turns":88,"keep_turns":33,"target_name_prefix":"old"})", plugin));
    }
    std::string etag() const { return "\"r" + std::to_string(revision) + "\""; }
    xctf::PluginConfig connection() const {
        xctf::PluginConfig cfg;
        cfg.management_url = "http://127.0.0.1:8317";
        cfg.management_key = "synthetic-management-key";
        cfg.management_server_id = "87654321-1234-4234-8234-123456789abc";
        return cfg;
    }
    xctf::LocalHttpResult request(const xctf::HttpRequest& req, std::shared_ptr<xctf::HttpCancelState>) {
        using namespace xctf;
        ++requests;
        LocalHttpResult result;
        result.ok = true;
        result.status_code = 200;
        result.server_id = server_id;
        result.etag = etag();
        CHECK_EQ(req.bearer_token, std::string("synthetic-management-key"));
        if (req.url == "http://127.0.0.1:8317/v8/management/server/server-id") {
            CHECK_EQ(req.method, std::string("GET"));
            result.body = "{\"server-id\":\"" + server_id + "\"}";
        } else if (req.url == "http://127.0.0.1:8317/v8/management/config.yaml") {
            CHECK_EQ(req.method, std::string("GET"));
            if (unreadable) { result.ok = false; return result; }
            result.body = "api-keys: {}\nplugins:\n  configs:\n    sibling: {sentinel: keep}\n    xingchi-turn-fold: " + json_stringify(plugin) + "\n";
        } else if (req.url == "http://127.0.0.1:8317/v8/management/config/plugins/configs/xingchi-turn-fold") {
            CHECK_EQ(req.method, std::string("PATCH"));
            ++writes;
            last_patch = req.body;
            if (req.if_match != etag()) { result.status_code = 412; return result; }
            JsonValue update;
            CHECK(json_parse(req.body, update));
            CHECK(update.find("enabled") == nullptr && update.find("priority") == nullptr);
            CHECK(update.find("management_key") == nullptr && update.find("opaque_host_field") == nullptr);
            if (commit_patch) {
                for (const auto& field : update.as_object()) plugin.set(field.first, field.second);
                ++revision;
            }
            result.status_code = patch_status;
            result.ok = !disconnect;
            result.etag = etag();
            result.body = "{}";
        } else {
            CHECK(false); // 固定端点之外的请求会使测试失败，不能吞掉供应商误写。
            result.status_code = 404;
        }
        return result;
    }
};

void test_persist_etag_conflict_and_protection() {
    using namespace xctf;
    SyntheticManagementHost remote;
    HostConfigClient client([&](const auto& req, auto cancel) { return remote.request(req, cancel); });
    client.configure(remote.connection());
    auto cancel = std::make_shared<HttpCancelState>();
    auto initial = client.read(cancel);
    CHECK(initial.ok);
    PluginConfig next;
    next.config_version = 2;
    next.rules_migrated = true;
    next.trigger_turns = 80;
    next.keep_turns = 30;
    // stale page revision: the real client must refuse before any PATCH.
    ++remote.revision;
    const auto conflict = client.persist(next, initial.snapshot.revision, cancel);
    CHECK(conflict.outcome == SaveOutcome::Conflict);
    CHECK_EQ(remote.writes, 0);
    const auto current = client.read(cancel);
    const auto saved = client.persist(next, current.snapshot.revision, cancel);
    CHECK(saved.outcome == SaveOutcome::WrittenPending);
    CHECK_EQ(remote.writes, 1);
    CHECK(remote.plugin.find("enabled")->as_bool());
    int64_t priority = 0;
    CHECK(remote.plugin.find("priority")->as_int64(priority));
    CHECK_EQ(priority, int64_t(7));
    CHECK(remote.plugin.find("opaque_host_field")->find("keep")->as_bool());
    CHECK_EQ(remote.plugin.find("target_name_prefix")->as_string(), std::string("old"));
    CHECK(remote.plugin.find("rules_migrated")->as_bool());
    CHECK_EQ(remote.plugin.find("last_commit_id")->as_string(), saved.commit_id);
    for (const int status : {409, 412}) {
        SyntheticManagementHost failed;
        failed.commit_patch = false;
        failed.patch_status = status;
        HostConfigClient other([&](const auto& req, auto token) { return failed.request(req, token); });
        other.configure(failed.connection());
        const auto read = other.read(cancel);
        CHECK(other.persist(next, read.snapshot.revision, cancel).outcome == SaveOutcome::Conflict);
        CHECK(failed.plugin.find("rules_migrated") == nullptr);
        CHECK_EQ(failed.writes, 1);
    }
}

void test_persist_disk_vs_runtime_confirmation() {
    using namespace xctf;
    for (int variant = 0; variant < 4; ++variant) {
        SyntheticManagementHost remote;
        remote.patch_status = 500;
        remote.disconnect = variant >= 2;
        remote.commit_patch = variant != 1;
        HostConfigClient client([&](const auto& req, auto cancel) {
            auto response = remote.request(req, cancel);
            if (req.method == "PATCH" && variant == 3) remote.unreadable = true;
            return response;
        });
        client.configure(remote.connection());
        auto cancel = std::make_shared<HttpCancelState>();
        const auto before = client.read(cancel);
        PluginConfig next;
        next.rules_migrated = true;
        next.config_version = 2;
        const auto result = client.persist(next, before.snapshot.revision, cancel);
        if (variant == 1 || variant == 3) {
            CHECK(result.outcome == SaveOutcome::Unknown);
            const int writes = remote.writes;
            CHECK(client.persist(next, before.snapshot.revision, cancel).outcome == SaveOutcome::Unknown);
            CHECK_EQ(remote.writes, writes);
            CHECK(!client.confirm_applied(result.commit_id, before.snapshot.catalog_fingerprint));
        } else {
            CHECK(result.outcome == SaveOutcome::WrittenPending);
            CHECK(client.save_state().outcome == SaveOutcome::WrittenPending);
            CHECK(!client.confirm_applied("stale-commit", before.snapshot.catalog_fingerprint));
            CHECK(client.confirm_applied(result.commit_id, before.snapshot.catalog_fingerprint));
            CHECK(client.save_state().outcome == SaveOutcome::Applied);
        }
    }
}

void test_management_target_identity() {
    using namespace xctf;
    SyntheticManagementHost remote;
    HostConfigClient client([&](const auto& req, auto cancel) { return remote.request(req, cancel); });
    auto cancel = std::make_shared<HttpCancelState>();
    auto connection = remote.connection();
    connection.management_server_id.clear();
    client.configure(connection);
    CHECK(!client.read(cancel).ok);
    CHECK_EQ(remote.requests, 0);
    connection.management_server_id = "87654321-1234-4234-8234-123456789abd";
    client.configure(connection);
    CHECK(!client.read(cancel).ok);
    CHECK_EQ(remote.requests, 1);
    client.configure(connection); // 同配置的重载不得清除错实例锁。
    CHECK(!client.read(cancel).ok);
    CHECK(!client.read(cancel).ok);
    CHECK_EQ(remote.requests, 1);
    connection = remote.connection();
    client.configure(connection);
    CHECK(client.read(cancel).ok);
    CHECK_EQ(remote.requests, 3); // 一次身份 + 一次配置；先前错实例那次不得访问配置。
    for (const char* address : {"http://192.0.2.1:8317", "http://localhost:8317", "http://127.0.0.1.evil.test", "http://user@127.0.0.1:8317", "http://127.0.0.1:8317?target=elsewhere"}) {
        connection.management_url = address;
        client.configure(connection);
        const int old_requests = remote.requests;
        CHECK(!client.read(cancel).ok);
        CHECK_EQ(remote.requests, old_requests);
    }
}

bool runtime_request(xctf::PluginCore& core, std::string_view id, std::string_view auth,
                     std::string_view routed, std::string_view actual, bool before);

void test_legacy_without_instance_id() {
    using namespace xctf;
    for (bool manual : {false, true}) {
        std::atomic<int> network{0};
        PluginCore core(nullptr, nullptr, [&](auto, auto, auto) {
            ++network;
            LocalHttpResult reply;
            reply.ok = true;
            reply.status_code = 200;
            reply.body = "api-keys: {}\n";
            return reply;
        });
        const std::string yaml = std::string("management_key: synthetic-local\ntrigger_turns: 4\nkeep_turns: 2\n") +
            (manual ? "target_auth_ids: [manual-key]\n" : "");
        std::string out;
        CHECK_EQ(core.handle_call("plugin.register", "{\"config_yaml\":\"" + base64_encode(yaml) + "\"}", out), 0);
        CHECK(runtime_request(core, "manual", "manual-key", "p/a", "m", false) == manual);
        CHECK(!runtime_request(core, "prefix", "prefix-key", "p/a", "m", false));
        core.shutdown();
        CHECK_EQ(network.load(), 0);
    }
}

struct RulesRuntimeFixture {
    xctf::ProviderCatalog catalog;
    xctf::PluginConfig config;
    std::string full_yaml;
    std::string plugin_yaml;
    std::shared_ptr<xctf::HostBootContext> boot;
    std::vector<std::string> target_ids;
    std::string other_id;

    RulesRuntimeFixture() {
        using namespace xctf;
        const std::string providers = R"(api-keys:
  openai-compatibility:
    - name: selected
      prefix: p
      base-url: https://selected.test/v1
      keys: [{api-key: first}, {api-key: second}]
      models: [{name: m, alias: a}, {name: n, alias: a}, {name: 'm(high)', alias: literal}]
    - name: other
      prefix: o
      base-url: https://other.test/v1
      keys: [{api-key: other}]
      models: [{name: m, alias: a}]
)";
        CHECK(extract_provider_catalog(providers, catalog));
        config.rules_migrated = true;
        config.config_version = 2;
        config.trigger_turns = 4;
        config.keep_turns = 2;
        config.management_url = "http://127.0.0.1:8317";
        config.management_key = "synthetic-runtime-admin";
        config.management_server_id = "87654321-1234-4234-8234-123456789abc";
        for (const auto& provider : catalog.providers) {
            if (provider.provider_name == "selected") {
                FoldRule rule;
                rule.id = "selected-rule";
                rule.provider_key = provider.provider_key;
                rule.provider_name = provider.provider_name;
                rule.models = {"m"};
                rule.enabled = true;
                config.rules.push_back(rule);
                for (const auto& key : provider.credentials) target_ids.push_back(key.auth_id);
            } else other_id = provider.credentials[0].auth_id;
        }
        config.target_auth_ids.push_back(other_id); // Rules 模式下旧名单不可绕过。
        JsonValue fields = plugin_config_write_fields(config, "startup-commit");
        fields.set("enabled", JsonValue::make_bool(true));
        fields.set("management_url", JsonValue::make_string(config.management_url));
        fields.set("management_key", JsonValue::make_string(config.management_key));
        fields.set("management_server_id", JsonValue::make_string(config.management_server_id));
        fields.set("target_auth_ids", JsonValue::make_string(other_id));
        plugin_yaml = json_stringify(fields);
        full_yaml = providers + "plugins:\n  configs:\n    xingchi-turn-fold: " + plugin_yaml + "\n";
        boot = std::make_shared<HostBootContext>();
        boot->process_id = 4100;
        boot->created_at = 100;
        boot->config_modified_at = 90;
        boot->config_path = "C:\\synthetic\\config.yaml";
        boot->config_sha256 = sha256_hex(full_yaml);
        JsonValue lifecycle_defaults = fields;
        lifecycle_defaults.set("priority", JsonValue::make_int(0));
        boot->plugin_fingerprint = configuration_fingerprint(lifecycle_defaults);
        boot->save_process_marker = [](std::string_view) { return true; };
        boot->startup_config_unchanged = [] { return true; };
    }

    std::string lifecycle() const {
        return "{\"schema_version\":7,\"config_yaml\":\"" + xctf::base64_encode(plugin_yaml) + "\"}";
    }
    bool host(std::string_view method, std::string_view, std::string& out) const {
        using namespace xctf;
        if (method != "host.auth.models") { out = R"({"ok":true,"result":{}})"; return true; }
        JsonValue rows = JsonValue::make_array();
        for (const auto& provider : catalog.providers) for (const auto& key : provider.credentials) {
            JsonValue row = JsonValue::make_object();
            row.set("id", JsonValue::make_string(key.auth_id));
            row.set("auth_index", JsonValue::make_string("synthetic-index"));
            row.set("provider", JsonValue::make_string(provider.provider_type));
            JsonValue models = JsonValue::make_array();
            for (const auto& model : key.routing_models) models.as_array().push_back(JsonValue::make_string(model.alias.empty() ? model.name : model.alias));
            row.set("models", std::move(models));
            rows.as_array().push_back(std::move(row));
        }
        JsonValue result = JsonValue::make_object();
        result.set("credentials", std::move(rows));
        JsonValue response = JsonValue::make_object();
        response.set("ok", JsonValue::make_bool(true));
        response.set("result", std::move(result));
        out = json_stringify(response);
        return true;
    }
    xctf::LocalHttpResult get(std::string_view url, std::string_view, std::shared_ptr<xctf::HttpCancelState>) const {
        xctf::LocalHttpResult response;
        response.ok = true;
        response.status_code = 200;
        response.body = url.find("/server/server-id") != std::string_view::npos
            ? "{\"server-id\":\"" + config.management_server_id + "\"}" : full_yaml;
        response.etag = "\"" + xctf::sha256_hex(full_yaml) + "\"";
        response.server_id = config.management_server_id;
        return response;
    }
};

bool runtime_request(xctf::PluginCore& core, std::string_view id, std::string_view auth,
                     std::string_view routed, std::string_view actual, bool before = true) {
    using namespace xctf;
    JsonValue request;
    CHECK(json_parse(make_intercept_req_json("claude", "index", make_claude_tool_req(10), false, auth), request));
    request.set("RequestID", JsonValue::make_string(std::string(id)));
    request.set("RequestedModel", JsonValue::make_string("client-original"));
    request.set("Model", JsonValue::make_string(std::string(routed)));
    std::string out;
    if (before) CHECK_EQ(core.handle_call("request.intercept_before", json_stringify(request), out), 0);
    request.set("Model", JsonValue::make_string(std::string(actual)));
    CHECK_EQ(core.handle_call("request.intercept_after", json_stringify(request), out), 0);
    JsonValue response;
    CHECK(json_parse(out, response));
    const auto* result = response.find("result");
    const bool folded = result && result->find("Body");
    if (folded) {
        std::string body;
        CHECK(base64_decode(result->find("Body")->as_string(), body));
        CHECK(body.find("assistant") != std::string::npos || body.find("tool") != std::string::npos);
    } else CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    return folded;
}

void test_migration_commit_before_snapshot() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    for (bool restart : {false, true}) {
        RulesRuntimeFixture fixture;
        JsonValue root;
        CHECK(parse_yaml_to_json(fixture.full_yaml, root));
        PluginConfig old = fixture.config;
        old.rules_migrated = false;
        old.config_version = 1;
        old.rules.clear();
        JsonValue node = plugin_config_write_fields(old, "");
        node.set("enabled", JsonValue::make_bool(true));
        node.set("management_url", JsonValue::make_string(old.management_url));
        node.set("management_key", JsonValue::make_string(old.management_key));
        node.set("management_server_id", JsonValue::make_string(old.management_server_id));
        node.set("target_name_prefix", JsonValue::make_string(""));
        JsonValue ids = JsonValue::make_array();
        ids.as_array().push_back(JsonValue::make_string(fixture.target_ids[0]));
        node.set("target_auth_ids", std::move(ids));
        root.find("plugins")->find("configs")->set("xingchi-turn-fold", node);
        const std::string startup = json_stringify(root);
        fixture.boot->config_sha256 = sha256_hex(startup);
        JsonValue with_defaults = node;
        with_defaults.set("priority", JsonValue::make_int(0));
        fixture.boot->plugin_fingerprint = configuration_fingerprint(with_defaults);
        std::mutex remote_mu;
        std::atomic<int> writes{0};
        std::promise<void> committed;
        auto committed_event = committed.get_future();
        const auto transfer = [&](const HttpRequest& req, std::shared_ptr<HttpCancelState>) {
            std::lock_guard<std::mutex> guard(remote_mu);
            LocalHttpResult response;
            response.ok = true;
            response.status_code = 200;
            response.server_id = old.management_server_id;
            response.etag = "\"" + sha256_hex(json_stringify(root)) + "\"";
            if (req.url.find("/server/server-id") != std::string::npos) {
                response.body = "{\"server-id\":\"" + old.management_server_id + "\"}";
            } else if (req.method == "PATCH") {
                CHECK_EQ(req.if_match, response.etag);
                JsonValue patch;
                CHECK(json_parse(req.body, patch));
                CHECK(patch.find("rules_migrated") && patch.find("rules"));
                for (const auto& field : patch.as_object()) node.set(field.first, field.second);
                root.find("plugins")->find("configs")->set("xingchi-turn-fold", node);
                ++writes;
                committed.set_value();
                response.status_code = 500; // 已落盘的错误响应，不能当作回滚。
            } else response.body = json_stringify(root);
            return response;
        };
        auto core = std::make_unique<PluginCore>([&](auto method, auto req, auto& out) { return fixture.host(method, req, out); },
            nullptr, nullptr, fixture.boot, transfer);
        std::string out;
        CHECK_EQ(core->handle_call("plugin.register", "{\"config_yaml\":\"" + base64_encode(json_stringify(node)) + "\"}", out), 0);
        CHECK(committed_event.wait_for(std::chrono::seconds(3)) == std::future_status::ready);
        CHECK_EQ(writes.load(), 1);
        CHECK(!runtime_request(*core, "before-application", fixture.target_ids[1], "p/a", "m"));
        std::string durable;
        {
            std::lock_guard<std::mutex> guard(remote_mu);
            durable = json_stringify(node);
            CHECK(node.find("rules_migrated")->as_bool());
        }
        if (restart) {
            core->shutdown();
            auto new_boot = std::make_shared<HostBootContext>(*fixture.boot);
            new_boot->created_at = 200;
            new_boot->previous_process_marker = "4100:100:restart";
            new_boot->config_modified_at = 150;
            {
                std::lock_guard<std::mutex> guard(remote_mu);
                new_boot->config_sha256 = sha256_hex(json_stringify(root));
                JsonValue normalized = node;
                normalized.set("priority", JsonValue::make_int(0));
                new_boot->plugin_fingerprint = configuration_fingerprint(normalized);
            }
            core = std::make_unique<PluginCore>([&](auto method, auto req, auto& value) { return fixture.host(method, req, value); },
                nullptr, nullptr, new_boot, transfer);
            CHECK_EQ(core->handle_call("plugin.register", "{\"config_yaml\":\"" + base64_encode(durable) + "\"}", out), 0);
        } else {
            CHECK_EQ(core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(durable) + "\"}", out), 0);
        }
        bool ready = false;
        for (int step = 0; step < 300; ++step) {
            if (runtime_request(*core, "after-application", fixture.target_ids[1], "p/a", "m")) { ready = true; break; }
            Sleep(5);
        }
        CHECK(ready);
        CHECK_EQ(writes.load(), 1); // 已落盘的迁移标记不能重播。
        core->shutdown();
    }
}

struct ManagementCallResult {
    int status = 0;
    xctf::JsonValue body;
    std::string text;
};

ManagementCallResult management_call(xctf::PluginCore& core, std::string_view method, std::string_view suffix,
                                      const xctf::JsonValue* body = nullptr) {
    using namespace xctf;
    JsonValue request = JsonValue::make_object();
    request.set("Method", JsonValue::make_string(std::string(method)));
    request.set("Path", JsonValue::make_string("/v0/management/plugins/xingchi-turn-fold" + std::string(suffix)));
    JsonValue headers = JsonValue::make_object();
    JsonValue auth = JsonValue::make_array();
    auth.as_array().push_back(JsonValue::make_string("Bearer page-key-must-never-leave"));
    headers.set("Authorization", std::move(auth));
    request.set("Headers", std::move(headers));
    if (body) request.set("Body", JsonValue::make_string(base64_encode(json_stringify(*body))));
    std::string out;
    CHECK_EQ(core.handle_call("management.handle", json_stringify(request), out), 0);
    JsonValue envelope;
    CHECK(json_parse(out, envelope));
    ManagementCallResult result;
    const auto* response = envelope.find("result");
    if (!response || !response->is_object()) { CHECK(false); return result; }
    int64_t status = 0;
    const auto* status_value = response->find("StatusCode");
    CHECK(status_value && status_value->as_int64(status));
    result.status = static_cast<int>(status);
    const auto* encoded = response->find("Body");
    CHECK(encoded && encoded->is_string());
    if (encoded && encoded->is_string()) CHECK(base64_decode(encoded->as_string(), result.text));
    CHECK(json_parse(result.text, result.body));
    return result;
}

struct ManagementRuntimeFixture {
    RulesRuntimeFixture original;
    xctf::JsonValue root;
    std::mutex remote_mu;
    std::unique_ptr<xctf::PluginCore> core;
    int patch_status = 200;
    bool apply_patch = true;
    bool confirm = true;
    std::atomic<int> writes{0};
    std::atomic<int> leaked_tokens{0};
    std::atomic<int> transfers{0};
    std::atomic<bool> startup_unchanged{true};
    std::string response_instance = "87654321-1234-4234-8234-123456789abc";
    std::function<void(const xctf::HttpRequest&, std::shared_ptr<xctf::HttpCancelState>)> before_transfer;
    std::vector<std::string> logs;
    std::mutex logs_mu;

    explicit ManagementRuntimeFixture(bool with_pending = false) {
        using namespace xctf;
        CHECK(parse_yaml_to_json(original.full_yaml, root));
        if (with_pending) {
            FoldRule pending;
            pending.id = "pending-rule";
            pending.pending_provider = true;
            pending.legacy_auth_ids = {"legacy-unknown"};
            original.config.rules.push_back(pending);
            JsonValue fields;
            CHECK(json_parse(original.plugin_yaml, fields));
            fields.set("rules", *plugin_config_write_fields(original.config, "startup-commit").find("rules"));
            original.plugin_yaml = json_stringify(fields);
            root.find("plugins")->find("configs")->set("xingchi-turn-fold", fields);
            fields.set("priority", JsonValue::make_int(0));
            original.boot->plugin_fingerprint = configuration_fingerprint(fields);
        }
        const auto normalized = json_stringify(root);
        original.boot->config_sha256 = sha256_hex(normalized);
        original.boot->startup_config_unchanged = [&] { return startup_unchanged.load(); };
        core = std::make_unique<PluginCore>([&](auto method, auto req, auto& out) {
            if (method == "host.log") { std::lock_guard<std::mutex> guard(logs_mu); logs.emplace_back(req); }
            return original.host(method, req, out);
        }, nullptr, nullptr, original.boot, [&](const HttpRequest& request, auto cancel) {
            if (before_transfer) before_transfer(request, cancel);
            LocalHttpResult response;
            response.ok = true;
            response.status_code = 200;
            response.server_id = response_instance;
            ++transfers;
            if (request.bearer_token != original.config.management_key) ++leaked_tokens;
            std::string callback;
            {
                std::lock_guard<std::mutex> guard(remote_mu);
                response.etag = "\"" + sha256_hex(json_stringify(root)) + "\"";
                if (request.url.find("/server/server-id") != std::string::npos) {
                    response.body = "{\"server-id\":\"" + response.server_id + "\"}";
                } else if (request.method == "PATCH") {
                    ++writes;
                    CHECK_EQ(request.if_match, response.etag);
                    JsonValue patch;
                    CHECK(json_parse(request.body, patch));
                    CHECK(patch.find("enabled") == nullptr && patch.find("priority") == nullptr);
                    CHECK(patch.find("management_key") == nullptr);
                    if (apply_patch) {
                        auto* node = root.find("plugins")->find("configs")->find("xingchi-turn-fold");
                        for (const auto& field : patch.as_object()) node->set(field.first, field.second);
                        callback = json_stringify(*node);
                    }
                    response.status_code = patch_status;
                    response.body = "{}";
                } else {
                    CHECK(request.url.find("/v8/management/config.yaml") != std::string::npos);
                    response.body = json_stringify(root);
                }
            }
            if (confirm && !callback.empty()) {
                std::string out;
                CHECK_EQ(core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(callback) + "\"}", out), 0);
            }
            return response;
        });
        std::string out;
        CHECK_EQ(core->handle_call("plugin.register", original.lifecycle(), out), 0);
    }

    xctf::JsonValue state_ready() {
        for (int step = 0; step < 300; ++step) {
            auto state = management_call(*core, "GET", "/state");
            if (state.status == 0) return xctf::JsonValue::make_object();
            const auto* status = state.body.find("directory_status");
            if (state.status == 200 && status && status->is_string() && status->as_string() == "ready") return std::move(state.body);
            Sleep(5);
        }
        CHECK(false);
        return xctf::JsonValue::make_object();
    }
    ~ManagementRuntimeFixture() { if (core) core->shutdown(); }
};

void test_review_same_node_disk_rollback_stays_paused() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    ManagementRuntimeFixture fixture;
    auto state = fixture.state_ready();
    JsonValue disabled = state.find("rules")->as_array()[0];
    disabled.set("enabled", JsonValue::make_bool(false));
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("rule", disabled);
    CHECK_EQ(management_call(*fixture.core, "PUT", "/rules", &update).status, 202);
    bool applied = false;
    for (int step = 0; step < 300; ++step) {
        state = management_call(*fixture.core, "GET", "/state").body;
        if (state.find("directory_status")->as_string() == "ready" &&
            state.find("save")->find("status")->as_string() == "applied" &&
            !state.find("rules")->as_array()[0].find("enabled")->as_bool()) { applied = true; break; }
        Sleep(5);
    }
    CHECK(applied);
    // 磁盘回到 A，但宿主仍用 B：别名的公开集合不变，实际模型映射互换。
    for (auto& provider : fixture.original.catalog.providers) if (provider.provider_name == "selected") {
        for (auto& key : provider.credentials) for (auto& model : key.routing_models) {
            if (model.name == "m") model.alias = "literal";
            else if (model.name == "m(high)") model.alias = "a";
        }
    }
    fixture.startup_unchanged.store(false);
    std::string callback;
    { std::lock_guard<std::mutex> lock(fixture.remote_mu);
      callback = json_stringify(*fixture.root.find("plugins")->find("configs")->find("xingchi-turn-fold")); }
    std::string out;
    CHECK_EQ(fixture.core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(callback) + "\"}", out), 0);
    CHECK_EQ(management_call(*fixture.core, "POST", "/refresh").status, 200);
    const auto after = management_call(*fixture.core, "GET", "/state");
    CHECK_EQ(after.body.find("directory_status")->as_string(), std::string("restart_required"));
    CHECK(!runtime_request(*fixture.core, "rolled-disk-only", fixture.original.target_ids[0], "p/a", "m"));
    fixture.core->shutdown();
}

void test_review_failed_reload_resumes_management_only() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    for (bool locked : {false, true}) {
        ManagementRuntimeFixture fixture;
        fixture.state_ready();
        if (locked) {
            fixture.response_instance = "87654321-1234-4234-8234-123456789abd";
            CHECK_EQ(management_call(*fixture.core, "POST", "/refresh").status, 200);
            CHECK_EQ(management_call(*fixture.core, "GET", "/state").body.find("directory_status")->as_string(), std::string("identity_locked"));
        }
        std::string out;
        CHECK_EQ(fixture.core->handle_call("plugin.quiesce", "{}", out), 0);
        CHECK_EQ(management_call(*fixture.core, "POST", "/refresh").status, 503);
        const int before = fixture.transfers.load();
        CHECK_EQ(fixture.core->handle_call("plugin.reconfigure", fixture.original.lifecycle(), out), 0);
        CHECK_EQ(management_call(*fixture.core, "POST", "/refresh").status, locked ? 503 : 200);
        if (locked) CHECK_EQ(fixture.transfers.load(), before);
        else CHECK(fixture.transfers.load() > before);
        const auto current = management_call(*fixture.core, "GET", "/state");
        CHECK_EQ(current.body.find("directory_status")->as_string(), std::string(locked ? "identity_locked" : "restart_required"));
        CHECK(!runtime_request(*fixture.core, "failed-load-rollback", fixture.original.target_ids[0], "p/a", "m"));
        fixture.core->shutdown();
        CHECK_EQ(fixture.core->handle_call("plugin.reconfigure", fixture.original.lifecycle(), out), 0);
        CHECK_EQ(management_call(*fixture.core, "POST", "/refresh").status, 503);
    }
}

void test_review_refresh_must_not_discard_callback() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(12000);
    ManagementRuntimeFixture fixture;
    auto state = fixture.state_ready();
    fixture.confirm = false;
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("trigger_turns", JsonValue::make_int(85));
    update.set("keep_turns", JsonValue::make_int(30));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/params", &update).status, 202);
    std::string callback;
    { std::lock_guard<std::mutex> lock(fixture.remote_mu); callback = json_stringify(*fixture.root.find("plugins")->find("configs")->find("xingchi-turn-fold")); }
    std::promise<void> first_read, callback_entered, second_refresh_entered, release_read, release_callback;
    auto read_started = first_read.get_future();
    auto callback_started = callback_entered.get_future();
    auto second_started = second_refresh_entered.get_future();
    auto read_release = release_read.get_future().share();
    auto callback_release = release_callback.get_future().share();
    std::atomic<bool> stall_first{true};
    std::atomic<int> cancellations{0};
    fixture.before_transfer = [&](const HttpRequest& req, auto cancel) {
        if (req.url.find("config.yaml") == std::string::npos || !stall_first.exchange(false)) return;
        cancel->set_on_cancel_hook([&] {
            const int n = cancellations.fetch_add(1);
            if (n == 0) {
                callback_entered.set_value();
                CHECK(callback_release.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
            } else if (n == 1) second_refresh_entered.set_value();
        });
        first_read.set_value();
        CHECK(read_release.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
    };
    auto refreshing = std::async(std::launch::async, [&] { return management_call(*fixture.core, "POST", "/refresh").status; });
    CHECK(read_started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto applying = std::async(std::launch::async, [&] {
        std::string out;
        return fixture.core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(callback) + "\"}", out);
    });
    CHECK(callback_started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto another_refresh = std::async(std::launch::async, [&] { return management_call(*fixture.core, "POST", "/refresh").status; });
    CHECK(second_started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    release_callback.set_value();
    CHECK_EQ(applying.get(), 0);
    release_read.set_value();
    CHECK_EQ(refreshing.get(), 200);
    CHECK_EQ(another_refresh.get(), 200);
    bool applied = false;
    for (int step = 0; step < 200; ++step) {
        const auto current = management_call(*fixture.core, "GET", "/state");
        int64_t trigger = 0;
        if (current.body.find("params")->find("trigger_turns")->as_int64(trigger) && trigger == 85 &&
            current.body.find("save")->find("status")->as_string() == "applied" &&
            current.body.find("directory_status")->as_string() == "ready") { applied = true; break; }
        Sleep(5);
    }
    CHECK(applied);
    fixture.core->shutdown();
}

void test_review_excluded_model_status_matches_runtime() {
    using namespace xctf;
    const auto parse = [](bool second_key) {
        const std::string yaml = "api-keys:\n  codex:\n    - name: excluded\n      base-url: https://codex.test/v1\n"
            "      models: [{name: m, alias: a}]\n      excluded-models: [a]\n      keys:\n        - api-key: synthetic\n" +
            std::string(second_key ? "        - api-key: available\n          excluded-models: []\n" : "");
        ProviderCatalog catalog;
        CHECK(extract_provider_catalog(yaml, catalog));
        return catalog;
    };
    for (bool second_key : {false, true}) {
        const auto catalog = parse(second_key);
        PluginConfig config;
        config.config_version = 2; config.rules_migrated = true;
        FoldRule rule; rule.id = "excluded"; rule.provider_key = catalog.providers[0].provider_key;
        rule.models = {"m"}; rule.enabled = true; config.rules = {rule};
        const auto view = management_state(config, catalog, "r", "ready", {});
        const auto& status = view.find("rules")->as_array()[0];
        CHECK_EQ(status.find("status")->as_string(), std::string(second_key ? "active" : "invalid_models"));
        int64_t effective = -1;
        CHECK(status.find("effective_model_count")->as_int64(effective));
        CHECK_EQ(effective, second_key ? int64_t(1) : int64_t(0));
        CHECK_EQ(status.find("invalid_models")->as_array().size(), second_key ? size_t(0) : size_t(1));
        const auto& model = view.find("providers")->as_array()[0].find("models")->as_array()[0];
        CHECK(model.find("available") && model.find("available")->is_bool());
        if (model.find("available")) CHECK_EQ(model.find("available")->as_bool(), second_key);
        const auto snapshot = build_runtime_match_snapshot(config, catalog);
        size_t matching = 0;
        for (const auto& key : snapshot->credentials) matching += key.second.selected_models.count("m");
        CHECK_EQ(matching, second_key ? size_t(1) : size_t(0));
    }
}

void test_review_identity_lock_survives_core_reload() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(9000);
    RulesRuntimeFixture fixture;
    std::string persistent_lock;
    fixture.boot->save_identity_lock = [&](std::string_view digest) { persistent_lock.assign(digest); return true; };
    std::atomic<int> requests{0};
    const auto transfer = [&](const HttpRequest& request, auto cancel) {
        ++requests;
        auto response = fixture.get(request.url, {}, cancel);
        response.server_id = "87654321-1234-4234-8234-123456789abd";
        if (request.url.find("/server/server-id") != std::string::npos)
            response.body = "{\"server-id\":\"" + response.server_id + "\"}";
        return response;
    };
    auto make_core = [&](std::shared_ptr<HostBootContext> boot) {
        return std::make_unique<PluginCore>([&](auto method, auto req, auto& out) { return fixture.host(method, req, out); },
            nullptr, nullptr, boot, transfer);
    };
    auto core = make_core(fixture.boot);
    std::string out;
    core->handle_call("plugin.register", fixture.lifecycle(), out);
    for (int step = 0; step < 100; ++step) {
        if (management_call(*core, "GET", "/state").body.find("directory_status")->as_string() == "identity_locked") break;
        Sleep(5);
    }
    CHECK_EQ(management_call(*core, "GET", "/state").body.find("directory_status")->as_string(), std::string("identity_locked"));
    core->shutdown();
    const int locked_requests = requests.load();
    CHECK(!persistent_lock.empty());
    CHECK(persistent_lock.find(fixture.config.management_key) == std::string::npos);
    auto same_process = std::make_shared<HostBootContext>(*fixture.boot);
    same_process->previous_process_marker = "4100:100:restart";
    same_process->previous_identity_lock = persistent_lock;
    core = make_core(same_process);
    core->handle_call("plugin.register", fixture.lifecycle(), out);
    CHECK_EQ(management_call(*core, "POST", "/refresh").status, 503);
    CHECK_EQ(requests.load(), locked_requests);
    JsonValue corrected;
    CHECK(json_parse(fixture.plugin_yaml, corrected));
    corrected.set("management_server_id", JsonValue::make_string("87654321-1234-4234-8234-123456789abd"));
    core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(json_stringify(corrected)) + "\"}", out);
    for (int step = 0; step < 100 && requests.load() == locked_requests; ++step) Sleep(5);
    CHECK(requests.load() > locked_requests);
    core->shutdown();
}

void test_review_identity_lock_handover_inflight() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    for (bool body_only : {false, true}) {
    RulesRuntimeFixture fixture;
    std::mutex slot_mu;
    std::string identity_slot;
    fixture.boot->save_identity_lock = [&](std::string_view digest) {
        std::lock_guard<std::mutex> lock(slot_mu); identity_slot.assign(digest); return true;
    };
    fixture.boot->read_identity_lock = [&] {
        std::lock_guard<std::mutex> lock(slot_mu); return identity_slot;
    };
    std::promise<void> entered, release;
    auto started = entered.get_future();
    auto released = release.get_future().share();
    std::atomic<int> network{0};
    std::atomic<bool> cancel_seen{false};
    const auto transfer = [&](const HttpRequest& req, auto cancel) {
        const int attempt = network.fetch_add(1);
        if (attempt == 0) {
            cancel->set_on_cancel_hook([&] { cancel_seen.store(true); });
            entered.set_value();
            CHECK(released.wait_for(std::chrono::seconds(4)) == std::future_status::ready);
        }
        auto result = fixture.get(req.url, {}, cancel);
        if (!body_only) result.server_id = "87654321-1234-4234-8234-123456789abd";
        result.body = "{\"server-id\":\"87654321-1234-4234-8234-123456789abd\"}";
        return result;
    };
    PluginCore old_core(nullptr, nullptr, nullptr, fixture.boot, transfer);
    std::string out;
    old_core.handle_call("plugin.register", fixture.lifecycle(), out);
    CHECK(started.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    auto retiring = std::async(std::launch::async, [&] {
        std::string ignored;
        return old_core.handle_call("plugin.quiesce", "{}", ignored);
    });
    // 交接必须等旧请求结清；新核心即使提前取到空快照，也要在鉴权前重读锁。
    CHECK(retiring.wait_for(std::chrono::milliseconds(120)) == std::future_status::timeout);
    auto fresh_boot = std::make_shared<HostBootContext>(*fixture.boot);
    fresh_boot->previous_process_marker = "4100:100:restart";
    { std::lock_guard<std::mutex> lock(slot_mu); fresh_boot->previous_identity_lock = identity_slot; }
    PluginCore replacement(nullptr, nullptr, nullptr, fresh_boot, transfer);
    release.set_value();
    CHECK_EQ(retiring.get(), 0);
    CHECK(cancel_seen.load());
    { std::lock_guard<std::mutex> lock(slot_mu); CHECK(!identity_slot.empty()); }
    replacement.handle_call("plugin.register", fixture.lifecycle(), out);
    CHECK_EQ(management_call(replacement, "POST", "/refresh").status, 503);
    CHECK_EQ(management_call(replacement, "GET", "/state").body.find("directory_status")->as_string(), std::string("identity_locked"));
    CHECK_EQ(network.load(), 1);
    replacement.shutdown();
    old_core.shutdown();
    }
}

void test_review_scalar_suffix_alias_identity() {
    using namespace xctf;
    ProviderCredential key;
    key.auth_id = "codex:apikey:synthetic";
    key.routing_models = {{"m(high)", "a(low)"}, {"m", "a"}};
    std::string resolved;
    const bool identified = resolve_selected_model(key, "a(high)", "m(high)", resolved);
    CHECK(!identified || resolved == "m(high)"); // 未选m(high)时不得认成已选m。
    CHECK(resolve_selected_model(key, "a(low)", "m(high)", resolved));
    CHECK_EQ(resolved, std::string("m(high)"));
}

void test_review_save_candidate_replaced() {
    using namespace xctf;
    SyntheticManagementHost remote;
    HostConfigClient client([&](const auto& req, auto cancel) { return remote.request(req, cancel); });
    client.configure(remote.connection());
    auto cancel = std::make_shared<HttpCancelState>();
    const auto before = client.read(cancel);
    PluginConfig next;
    next.config_version = 2;
    next.rules_migrated = true;
    next.trigger_turns = 80;
    next.keep_turns = 30;
    const auto saved = client.persist(next, before.snapshot.revision, cancel);
    CHECK(saved.outcome == SaveOutcome::WrittenPending);
    remote.plugin.set("trigger_turns", JsonValue::make_int(90)); // 保留旧commit而替换内容。
    ++remote.revision;
    CHECK(client.read(cancel).ok);
    CHECK(!client.confirm_applied(saved.commit_id, before.snapshot.catalog_fingerprint));
    CHECK(client.save_state().outcome != SaveOutcome::Applied);
}

void test_review_invalid_callback_pauses() {
    using namespace xctf;
    ManagementRuntimeFixture fixture;
    fixture.state_ready();
    CHECK(runtime_request(*fixture.core, "valid-before", fixture.original.target_ids[0], "p/a", "m"));
    JsonValue invalid;
    CHECK(json_parse(fixture.original.plugin_yaml, invalid));
    invalid.set("trigger_turns", JsonValue::make_int(4));
    invalid.set("keep_turns", JsonValue::make_int(4));
    std::string ignored;
    CHECK_EQ(fixture.core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(json_stringify(invalid)) + "\"}", ignored), 0);
    CHECK(!runtime_request(*fixture.core, "invalid-after", fixture.original.target_ids[0], "p/a", "m"));
    CHECK(management_call(*fixture.core, "GET", "/state").body.find("directory_status")->as_string() != "ready");
}

void test_review_excluded_unselected_provider() {
    using namespace xctf;
    RulesRuntimeFixture fixture;
    // 真实运行模型表是宿主对excluded-models过滤后的结果，不能直接镜像目录。
    const std::string yaml = fixture.full_yaml + "\n";
    JsonValue root;
    CHECK(parse_yaml_to_json(yaml, root));
    JsonValue group;
    CHECK(json_parse(R"({"name":"excluded-other","base-url":"https://codex.test/v1","keys":[{"api-key":"synthetic-excluded"}],"models":[{"name":"hidden","alias":"omit-a"}],"excluded-models":["omit-*"]})", group));
    JsonValue groups = JsonValue::make_array(); groups.as_array().push_back(group);
    root.find("api-keys")->set("codex", std::move(groups));
    fixture.full_yaml = json_stringify(root);
    CHECK(extract_provider_catalog(fixture.full_yaml, fixture.catalog));
    fixture.boot->config_sha256 = sha256_hex(fixture.full_yaml);
    PluginCore core([&](auto method, auto req, auto& out) {
        const bool ok = fixture.host(method, req, out);
        if (method == "host.auth.models") {
            JsonValue response;
            CHECK(json_parse(out, response));
            for (auto& row : response.find("result")->find("credentials")->as_array()) {
                if (row.find("provider")->as_string() == "codex") row.set("models", JsonValue::make_array());
            }
            out = json_stringify(response);
        }
        return ok;
    }, nullptr, [&](auto url, auto token, auto cancel) { return fixture.get(url, token, cancel); }, fixture.boot);
    std::string out; core.handle_call("plugin.register", fixture.lifecycle(), out);
    bool folded = false;
    for (int step = 0; step < 100 && !folded; ++step) { folded = runtime_request(core, "unrelated", fixture.target_ids[0], "p/a", "m"); Sleep(5); }
    CHECK(folded);
}

void test_review_instance_failure_pauses_all_entries() {
    using namespace xctf;
    {
        SyntheticManagementHost remote;
        HostConfigClient client([&](const auto& req, auto cancel) {
            auto result = remote.request(req, cancel);
            result.server_id = "87654321-1234-4234-8234-123456789abd";
            result.ok = false; // 已读到头，正文截断。
            return result;
        });
        client.configure(remote.connection());
        CHECK(!client.read(std::make_shared<HttpCancelState>()).ok);
        CHECK(!client.enabled());
        const int calls = remote.requests;
        CHECK(!client.read(std::make_shared<HttpCancelState>()).ok);
        CHECK_EQ(remote.requests, calls);
    }
    ManagementRuntimeFixture fixture;
    auto state = fixture.state_ready();
    fixture.response_instance = "87654321-1234-4234-8234-123456789abd";
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("trigger_turns", JsonValue::make_int(85));
    update.set("keep_turns", JsonValue::make_int(30));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/params", &update).status, 502);
    CHECK(!runtime_request(*fixture.core, "wrong-target-after-save", fixture.original.target_ids[0], "p/a", "m"));
}

void test_review_ambiguous_rule_can_disable() {
    using namespace xctf;
    ManagementRuntimeFixture fixture;
    fixture.state_ready();
    JsonValue root;
    { std::lock_guard<std::mutex> lock(fixture.remote_mu); root = fixture.root; }
    auto* groups = root.find("api-keys")->find("openai-compatibility");
    JsonValue duplicate = groups->as_array()[0];
    groups->as_array().push_back(duplicate);
    RulesRuntimeFixture boot_fixture;
    boot_fixture.full_yaml = json_stringify(root);
    CHECK(extract_provider_catalog(boot_fixture.full_yaml, boot_fixture.catalog));
    boot_fixture.boot->config_sha256 = sha256_hex(boot_fixture.full_yaml);
    auto core = std::make_unique<PluginCore>([&](auto method, auto req, auto& out) { return boot_fixture.host(method, req, out); },
        nullptr, nullptr, boot_fixture.boot, [&](const HttpRequest& req, auto) {
            auto result = boot_fixture.get(req.url, {}, nullptr);
            if (req.method == "PATCH") {
                JsonValue patch; CHECK(json_parse(req.body, patch));
                auto* node = root.find("plugins")->find("configs")->find("xingchi-turn-fold");
                for (const auto& field : patch.as_object()) node->set(field.first, field.second);
                result.body = "{}";
            }
            return result;
        });
    std::string out; core->handle_call("plugin.register", boot_fixture.lifecycle(), out);
    JsonValue state;
    for (int step = 0; step < 100; ++step) {
        state = std::move(management_call(*core, "GET", "/state").body);
        if (state.find("revision") && !state.find("revision")->as_string().empty()) break;
        Sleep(5);
    }
    CHECK(state.find("rules") && !state.find("rules")->as_array().empty());
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    JsonValue rule = state.find("rules")->as_array()[0];
    rule.set("enabled", JsonValue::make_bool(false));
    update.set("rule", rule);
    const auto disabled = management_call(*core, "PUT", "/rules", &update);
    CHECK(disabled.status == 200 || disabled.status == 202);
}

void test_review_recovery_readback_shutdown() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(8000);
    RulesRuntimeFixture fixture;
    JsonValue root; CHECK(parse_yaml_to_json(fixture.full_yaml, root));
    auto* node = root.find("plugins")->find("configs")->find("xingchi-turn-fold");
    node->set("config_version", JsonValue::make_int(1));
    node->set("rules_migrated", JsonValue::make_bool(false));
    node->set("rules", JsonValue::make_array());
    node->set("target_name_prefix", JsonValue::make_string("selected"));
    fixture.plugin_yaml = json_stringify(*node);
    fixture.full_yaml = json_stringify(root);
    fixture.boot->config_sha256 = sha256_hex(fixture.full_yaml);
    JsonValue defaults = *node; defaults.set("priority", JsonValue::make_int(0));
    fixture.boot->plugin_fingerprint = configuration_fingerprint(defaults);
    std::atomic<bool> patch{false}, recovery{false}, canceled{false};
    PluginCore core([&](auto method, auto req, auto& out) { return fixture.host(method, req, out); }, nullptr, nullptr, fixture.boot,
        [&](const HttpRequest& req, auto cancel) {
            if (req.method == "PATCH") { patch.store(true); LocalHttpResult r; r.ok=true; r.status_code=500; r.server_id=fixture.config.management_server_id; return r; }
            if (patch.load() && req.url.find("config.yaml") != std::string::npos) {
                recovery.store(true);
                for (int step = 0; step < 300 && !cancel->is_cancelled(); ++step) Sleep(5);
                canceled.store(cancel->is_cancelled());
                LocalHttpResult r; r.cancelled = canceled.load(); return r;
            }
            return fixture.get(req.url, {}, cancel);
        });
    std::string out; core.handle_call("plugin.register", fixture.lifecycle(), out);
    for (int step = 0; step < 300 && !recovery.load(); ++step) Sleep(5);
    CHECK(recovery.load());
    const auto start = std::chrono::steady_clock::now(); core.shutdown();
    CHECK(canceled.load());
    CHECK(std::chrono::steady_clock::now()-start < std::chrono::milliseconds(800));
}

void test_review_fill_instance_after_cold_start() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    for (bool change_provider : {false, true}) {
        RulesRuntimeFixture fixture;
        JsonValue root; CHECK(parse_yaml_to_json(fixture.full_yaml, root));
        auto* node = root.find("plugins")->find("configs")->find("xingchi-turn-fold");
        node->set("config_version", JsonValue::make_int(1));
        node->set("rules_migrated", JsonValue::make_bool(false));
        node->set("rules", JsonValue::make_array());
        node->set("target_name_prefix", JsonValue::make_string("selected"));
        const auto observation = [&](const HttpRequest& req, auto cancel) {
            auto result = fixture.get(req.url, {}, cancel);
            if (req.url.find("config.yaml") != std::string::npos) { result.body=json_stringify(root); result.etag="\""+sha256_hex(result.body)+"\""; }
            return result;
        };
        HostConfigClient probe(observation); probe.configure(fixture.config);
        const auto before = probe.read(std::make_shared<HttpCancelState>()); CHECK(before.ok);
        fixture.boot->startup_catalog_fingerprint = before.snapshot.catalog_fingerprint;
        JsonValue settings = *node;
        auto& fields = settings.as_object();
        fields.erase(std::remove_if(fields.begin(),fields.end(),[](const auto& f) { return f.first=="management_url"||f.first=="management_key"||f.first=="management_server_id"; }),fields.end());
        settings.set("priority",JsonValue::make_int(0));
        fixture.boot->startup_settings_fingerprint=configuration_fingerprint(settings);
        node->set("management_server_id",JsonValue::make_string(""));
        const auto old_yaml=json_stringify(*node);
        fixture.boot->config_sha256=sha256_hex(json_stringify(root));
        JsonValue defaults=*node; defaults.set("priority",JsonValue::make_int(0));
        fixture.boot->plugin_fingerprint=configuration_fingerprint(defaults);
        std::atomic<int> reads{0},writes{0};
        PluginCore core([&](auto method,auto req,auto& out) { return fixture.host(method,req,out); },nullptr,nullptr,fixture.boot,
            [&](const HttpRequest& req,auto cancel) {
                ++reads;
                if(req.method=="PATCH") { ++writes; LocalHttpResult r; r.ok=true;r.status_code=500;r.server_id=fixture.config.management_server_id;return r; }
                return observation(req,cancel);
            });
        std::string out;core.handle_call("plugin.register","{\"config_yaml\":\""+base64_encode(old_yaml)+"\"}",out);
        CHECK_EQ(reads.load(),0);
        node->set("management_server_id",JsonValue::make_string(fixture.config.management_server_id));
        root.set("config-version", JsonValue::make_int(8)); // 宿主首次v8保存仅新增格式标记。
        if(change_provider)root.find("api-keys")->find("openai-compatibility")->as_array()[0].set("models",JsonValue::make_array());
        core.handle_call("plugin.reconfigure","{\"config_yaml\":\""+base64_encode(json_stringify(*node))+"\"}",out);
        for(int step=0;step<150 && writes.load()==0;++step)Sleep(5);
        CHECK_EQ(writes.load(),change_provider?0:1);
        core.shutdown();
    }
}

void test_panel_html_contract() {
    using namespace xctf;
    PluginCore core(nullptr, nullptr);
    std::string out;
    CHECK_EQ(core.handle_call("management.handle", R"({"Method":"GET","Path":"/v0/resource/plugins/xingchi-turn-fold/open"})", out), 0);
    JsonValue envelope;
    CHECK(json_parse(out, envelope));
    const auto* response = envelope.find("result");
    CHECK(response && response->is_object());
    if (!response) return;
    int64_t status = 0;
    CHECK(response->find("StatusCode") && response->find("StatusCode")->as_int64(status));
    CHECK_EQ(status, int64_t(200));
    const auto* headers = response->find("Headers");
    CHECK(headers && headers->find("Content-Type") && headers->find("Cache-Control"));
    if (headers && headers->find("Content-Type")) CHECK_EQ(headers->find("Content-Type")->as_array()[0].as_string(), std::string("text/html; charset=utf-8"));
    if (headers && headers->find("Cache-Control")) CHECK_EQ(headers->find("Cache-Control")->as_array()[0].as_string(), std::string("no-store"));
    std::string html;
    const auto* body = response->find("Body");
    CHECK(body && body->is_string() && base64_decode(body->as_string(), html));
    for (const char* label : {u8"破除百限",u8"添加生效站点",u8"刷新供应商",u8"修改模型",u8"删除",u8"保存",u8"取消",u8"触发轮数",u8"保留轮数",u8"保存参数",u8"待选择供应商",u8"待选择模型",u8"供应商已失效",u8"模型已失效"})
        check(html.find(label) != std::string::npos, "panel response must contain specified control", __FILE__, __LINE__, label);
    CHECK(html.find("localStorage") == std::string::npos);
    CHECK(html.find("sessionStorage") == std::string::npos);
    CHECK(html.find("<script src=") == std::string::npos);
    CHECK(html.find("keydown") == std::string::npos);
}

void test_management_routes_and_redaction() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(12000);
    ManagementRuntimeFixture fixture;
    std::string out;
    CHECK_EQ(fixture.core->handle_call("management.register", "{}", out), 0);
    JsonValue envelope;
    CHECK(json_parse(out, envelope));
    const auto* result = envelope.find("result");
    CHECK(result && result->find("Routes") && result->find("Routes")->as_array().size() == 11);
    CHECK(result && result->find("Resources"));
    if (result && result->find("Resources")) {
        const auto& resources = result->find("Resources")->as_array();
        CHECK_EQ(resources.size(), size_t(1));
        if (!resources.empty()) CHECK_EQ(resources[0].find("Menu")->as_string(), std::string(u8"破除百限"));
    }
    auto state = fixture.state_ready();
    CHECK(state.find("revision") && state.find("params") && state.find("rules") && state.find("providers"));
    if (!state.find("revision") || !state.find("rules") || state.find("rules")->as_array().empty()) return;
    const auto text = json_stringify(state);
    CHECK(text.find("synthetic-runtime-admin") == std::string::npos);
    CHECK(text.find("management_key") == std::string::npos);
    CHECK(text.find("page-key-must-never-leave") == std::string::npos);
    CHECK(text.find(fixture.original.config.management_server_id) == std::string::npos);
    auto unknown = management_call(*fixture.core, "GET", "/unknown");
    CHECK_EQ(unknown.status, 404);
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    JsonValue rule = state.find("rules")->as_array()[0];
    rule.set("models", JsonValue::make_array());
    rule.set("enabled", JsonValue::make_bool(true));
    update.set("rule", std::move(rule));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/rules", &update).status, 400);
    CHECK_EQ(fixture.writes.load(), 0);
    CHECK_EQ(fixture.leaked_tokens.load(), 0);
}

void test_management_pending_repair_and_refresh_lock() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    ManagementRuntimeFixture fixture(true);
    auto state = fixture.state_ready();
    CHECK_EQ(state.find("rules")->as_array().size(), size_t(2));
    if (state.find("rules")->as_array().size() != 2) return;
    JsonValue rule = state.find("rules")->as_array()[1];
    CHECK(rule.find("pending_provider")->as_bool());
    rule.set("provider_key", *state.find("rules")->as_array()[0].find("provider_key"));
    JsonValue models = JsonValue::make_array();
    models.as_array().push_back(JsonValue::make_string("m"));
    rule.set("models", std::move(models));
    rule.set("enabled", JsonValue::make_bool(true));
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("rule", rule);
    const auto saved = management_call(*fixture.core, "PUT", "/rules", &update);
    CHECK(saved.status == 200 || saved.status == 202);
    state = fixture.state_ready();
    const auto& repaired = state.find("rules")->as_array()[1];
    CHECK(!repaired.find("pending_provider")->as_bool());
    CHECK(repaired.find("legacy_auth_ids")->as_array().empty());
    CHECK(repaired.find("enabled")->as_bool());
    // 手动刷新也必须经过实例冻结门禁，不能用按钮重试错实例。
    fixture.response_instance = "87654321-1234-4234-8234-123456789abd";
    management_call(*fixture.core, "POST", "/refresh");
    const int before = fixture.transfers.load();
    const auto locked = management_call(*fixture.core, "POST", "/refresh");
    CHECK_EQ(locked.status, 503);
    CHECK_EQ(fixture.transfers.load(), before);
    CHECK(!runtime_request(*fixture.core, "identity-failed", fixture.original.target_ids[0], "p/a", "m"));
}

void test_management_crud_and_concurrency() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    ManagementRuntimeFixture fixture;
    auto state = fixture.state_ready();
    CHECK(state.find("revision") && state.find("rules") && state.find("params"));
    if (!state.find("revision") || !state.find("rules") || !state.find("params")) return;
    JsonValue update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("trigger_turns", JsonValue::make_int(85));
    update.set("keep_turns", JsonValue::make_int(30));
    auto saved = management_call(*fixture.core, "PUT", "/params", &update);
    CHECK(saved.status == 200 || saved.status == 202);
    state = fixture.state_ready();
    int64_t trigger = 0;
    CHECK(state.find("params")->find("trigger_turns")->as_int64(trigger));
    CHECK_EQ(trigger, int64_t(85));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/params", &update).status, 409); // 陈旧页面。
    update.set("revision", *state.find("revision"));
    update.set("trigger_turns", JsonValue::make_number_raw("1.5"));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/params", &update).status, 400);
    JsonValue rule = state.find("rules")->as_array()[0];
    rule.set("enabled", JsonValue::make_bool(false));
    update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("rule", rule);
    saved = management_call(*fixture.core, "PUT", "/rules", &update);
    CHECK(saved.status == 200 || saved.status == 202);
    state = fixture.state_ready();
    CHECK_EQ(state.find("rules")->as_array()[0].find("runtime_status")->as_string(), std::string("disabled"));
    CHECK(!runtime_request(*fixture.core, "off", fixture.original.target_ids[0], "p/a", "m"));
    update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("id", *rule.find("id"));
    CHECK(management_call(*fixture.core, "DELETE", "/rules", &update).status < 300);
    state = fixture.state_ready();
    CHECK(state.find("rules")->as_array().empty());
    rule.set("id", JsonValue::make_string(""));
    rule.set("models", [] { auto array = JsonValue::make_array(); array.as_array().push_back(JsonValue::make_string("m")); return array; }());
    rule.set("enabled", JsonValue::make_bool(true));
    update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("rule", rule);
    CHECK(management_call(*fixture.core, "POST", "/rules", &update).status < 300);
    state = fixture.state_ready();
    CHECK_EQ(state.find("rules")->as_array().size(), size_t(1));
    CHECK(state.find("rules")->as_array()[0].find("id")->as_string() != "selected-rule");
    fixture.apply_patch = false;
    fixture.patch_status = 412;
    update = JsonValue::make_object();
    update.set("revision", *state.find("revision"));
    update.set("trigger_turns", JsonValue::make_int(90));
    update.set("keep_turns", JsonValue::make_int(40));
    CHECK_EQ(management_call(*fixture.core, "PUT", "/params", &update).status, 409);
    const auto after = management_call(*fixture.core, "GET", "/state");
    CHECK(after.body.find("params")->find("trigger_turns")->as_int64(trigger));
    CHECK_EQ(trigger, int64_t(85));
    std::vector<std::future<int>> reads;
    for (int i = 0; i < 6; ++i) reads.push_back(std::async(std::launch::async, [&] { return management_call(*fixture.core, "GET", "/state").status; }));
    for (auto& read : reads) CHECK_EQ(read.get(), 200);
    CHECK_EQ(fixture.leaked_tokens.load(), 0);
    for (const auto& log : fixture.logs) CHECK(log.find("synthetic-runtime-admin") == std::string::npos);
}

void test_runtime_provider_model_dual_match() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    RulesRuntimeFixture fixture;
    CHECK_EQ(fixture.target_ids.size(), size_t(2));
    int forbidden_host_calls = 0;
    PluginCore core([&](std::string_view method, std::string_view req, std::string& out) {
        if (method == "host.auth.get_runtime") ++forbidden_host_calls;
        return fixture.host(method, req, out);
    }, nullptr, [&](auto url, auto token, auto cancel) { return fixture.get(url, token, cancel); }, fixture.boot);
    std::string out;
    CHECK_EQ(core.handle_call("plugin.register", fixture.lifecycle(), out), 0);
    bool ready = false;
    for (int step = 0; step < 200; ++step) {
        if (runtime_request(core, "startup", fixture.target_ids[0], "p/a", "m")) { ready = true; break; }
        Sleep(5);
    }
    CHECK(ready);
    CHECK(runtime_request(core, "second-key", fixture.target_ids[1], "p/a(high)", "m(high)"));
    CHECK(!runtime_request(core, "unselected-pool", fixture.target_ids[0], "p/a", "n"));
    CHECK(!runtime_request(core, "other-provider", fixture.other_id, "o/a", "m"));
    CHECK(!runtime_request(core, "unselected-literal", fixture.target_ids[0], "p/literal", "m(high)"));
    CHECK(!runtime_request(core, "missing-actual", fixture.target_ids[0], "p/a", ""));
    CHECK(!runtime_request(core, "no-before", fixture.target_ids[0], "p/a", "m", false));
    CHECK_EQ(forbidden_host_calls, 0);
}

void test_runtime_snapshot_invalidation() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    RulesRuntimeFixture fixture;
    std::atomic<bool> stalled{false}, release{false};
    std::atomic<bool> stall_next{false};
    PluginCore core([&](auto method, auto req, auto& out) { return fixture.host(method, req, out); }, nullptr, [&](auto url, auto token, auto cancel) {
        if (stall_next.load()) {
            stalled.store(true);
            for (int step = 0; step < 500 && !release.load() && !cancel->is_cancelled(); ++step) Sleep(5);
            LocalHttpResult failure;
            failure.ok = true;
            failure.status_code = 500;
            failure.server_id = fixture.config.management_server_id;
            return failure;
        }
        return fixture.get(url, token, cancel);
    }, fixture.boot);
    std::string out;
    CHECK_EQ(core.handle_call("plugin.register", fixture.lifecycle(), out), 0);
    bool ready = false;
    for (int step = 0; step < 200; ++step) {
        if (runtime_request(core, "before-change", fixture.target_ids[0], "p/a", "m")) { ready = true; break; }
        Sleep(5);
    }
    CHECK(ready);
    stall_next.store(true);
    CHECK_EQ(core.handle_call("plugin.reconfigure", fixture.lifecycle(), out), 0);
    for (int step = 0; step < 200 && !stalled.load(); ++step) Sleep(5);
    CHECK(stalled.load());
    CHECK(!runtime_request(core, "during-refresh", fixture.target_ids[0], "p/a", "m"));
    release.store(true);
    CHECK(!runtime_request(core, "refresh-failed", fixture.target_ids[0], "p/a", "m"));
    stall_next.store(false);
    CHECK_EQ(management_call(core, "POST", "/refresh").status, 200);
    bool recovered = false;
    for (int step = 0; step < 200; ++step) {
        if (runtime_request(core, "unchanged-callback-recovered", fixture.target_ids[0], "p/a", "m")) { recovered = true; break; }
        Sleep(5);
    }
    CHECK(recovered); // 重复相同回调且完整目录未变，刷新核对通过后恢复。
    core.shutdown();
}

void test_route_context_lifecycle() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    RulesRuntimeFixture fixture;
    PluginCore core([&](auto method, auto req, auto& out) { return fixture.host(method, req, out); }, nullptr, [&](auto url, auto token, auto cancel) { return fixture.get(url, token, cancel); }, fixture.boot);
    std::string out;
    CHECK_EQ(core.handle_call("plugin.register", fixture.lifecycle(), out), 0);
    bool ready = false;
    for (int step = 0; step < 200; ++step) {
        if (runtime_request(core, "warm", fixture.target_ids[0], "p/a", "m")) { ready = true; break; }
        Sleep(5);
    }
    CHECK(ready);
    for (const char* outcome : {"success", "error", "canceled"}) {
        CHECK(runtime_request(core, outcome, fixture.target_ids[0], "p/a", "m"));
        CHECK(runtime_request(core, outcome, fixture.target_ids[1], "p/a", "m", false));
        const auto completed = std::string("{\"RequestID\":\"") + outcome + "\",\"Outcome\":\"" + outcome + "\"}";
        CHECK_EQ(core.handle_call("request.complete", completed, out), 0);
        CHECK_EQ(core.handle_call("request.complete", completed, out), 0);
        CHECK(!runtime_request(core, outcome, fixture.target_ids[0], "p/a", "m", false));
    }
    CHECK(!runtime_request(core, "inconsistent-suffix", fixture.target_ids[0], "p/a", "m(high)"));
    std::vector<std::future<bool>> calls;
    for (int i = 0; i < 8; ++i) calls.push_back(std::async(std::launch::async, [&, i] {
        const std::string id = "parallel-" + std::to_string(i);
        const bool expected = (i % 2) == 0;
        const bool folded = runtime_request(core, id, fixture.target_ids[0], expected ? "p/a(high)" : "p/literal", "m(high)");
        std::string ignored;
        core.handle_call("request.complete", "{\"RequestID\":\"" + id + "\"}", ignored);
        return folded == expected;
    }));
    for (size_t i = 0; i < calls.size(); ++i) {
        check(calls[i].get(), "concurrent route must match its own requested model", __FILE__, __LINE__,
              "parallel-" + std::to_string(i));
    }
    CHECK_EQ(core.handle_call("plugin.quiesce", "{}", out), 0);
    CHECK(!runtime_request(core, "warm", fixture.target_ids[0], "p/a", "m", false));
}

void test_runtime_host_defaults_and_startup_validation() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    RulesRuntimeFixture fixture;
    JsonValue fields;
    CHECK(json_parse(fixture.plugin_yaml, fields));
    fields.set("enabled", JsonValue::make_bool(true));
    fields.set("priority", JsonValue::make_int(0));
    fixture.plugin_yaml = json_stringify(fields);
    fixture.boot->plugin_fingerprint = configuration_fingerprint(fields);
    // 宿主向 DLL 下发默认字段，磁盘不一定显式写 priority；此处 full_yaml 故意不补。
    for (int variant = 0; variant < 3; ++variant) {
        auto boot = std::make_shared<HostBootContext>(*fixture.boot);
        if (variant == 1) boot->previous_process_marker = "4100:100:restart";
        PluginCore core([&](auto method, auto req, auto& out) {
            if (variant == 2 && method == "host.auth.models") {
                out = R"({"ok":true,"result":{"credentials":[]}})";
                return true;
            }
            return fixture.host(method, req, out);
        }, nullptr, [&](auto url, auto token, auto cancel) { return fixture.get(url, token, cancel); }, boot);
        std::string out;
        CHECK_EQ(core.handle_call("plugin.register", fixture.lifecycle(), out), 0);
        bool folded = false;
        for (int step = 0; step < 80; ++step) {
            folded = runtime_request(core, "boot-check", fixture.target_ids[0], "p/a", "m");
            if (folded) break;
            Sleep(5);
        }
        check(folded == (variant == 0), "startup must normalize host defaults and require process/runtime evidence", __FILE__, __LINE__, std::to_string(variant));
        if (variant == 1) {
            const auto state = management_call(core, "GET", "/state");
            const auto* directory = state.body.find("directory_status");
            CHECK(directory && directory->is_string());
            if (directory && directory->is_string()) CHECK_EQ(directory->as_string(), std::string("restart_required"));
        }
    }
}

void test_restart_gate_uses_cpa_process_identity() {
    using namespace xctf;
    RulesRuntimeFixture fixture;
    const auto fields = plugin_config_write_fields(fixture.config, "startup-commit");
    const auto fingerprint = fixture.boot->plugin_fingerprint;
    const auto etag = "\"" + fixture.boot->config_sha256 + "\"";
    auto valid_boot = *fixture.boot;
    CHECK(startup_evidence_matches(valid_boot, etag, fingerprint));
    for (int variant = 0; variant < 5; ++variant) {
        auto observation = valid_boot;
        if (variant == 0) observation.previous_process_marker = "4100:100:restart";
        if (variant == 1) observation.previous_process_marker = "4100:100:seen";
        if (variant == 2) observation.config_path.clear();
        if (variant == 3) observation.config_modified_at = 101;
        if (variant == 4) observation.plugin_fingerprint = "wrong";
        CHECK(!startup_evidence_matches(observation, etag, fingerprint));
    }
    for (const char* broken : {"broken", "4100:not-a-time:restart", "0:0:seen", "4100:100:unknown"}) {
        auto observation = valid_boot;
        observation.previous_process_marker = broken;
        check(!startup_evidence_matches(observation, etag, fingerprint), "malformed process marker must keep rules paused", __FILE__, __LINE__, broken);
    }
    CHECK(!startup_evidence_matches(valid_boot, "\"wrong\"", fingerprint));
    valid_boot.created_at = 200;
    valid_boot.previous_process_marker = "4100:100:restart";
    CHECK(startup_evidence_matches(valid_boot, etag, fingerprint));
}

void test_v2_config_roundtrip_and_migration() {
    using namespace xctf;
    std::vector<std::string> warnings;
    const std::string yaml = R"(enabled: true
priority: 7
config_version: 2
rules_migrated: true
trigger_turns: 88
keep_turns: 33
management_server_id: '87654321-1234-4234-8234-123456789abc'
management_key: synthetic-key
custom_host_flag: keep
last_commit_id: commit-one
rules:
  - id: selected
    provider_key: '["codex","站","https://a.test",""]'
    provider_type: codex
    provider_name: 站
    base_url: https://a.test
    models: [m, 'm(high)']
    enabled: true
  - id: pending
    provider_key: ''
    models: []
    enabled: false
    pending_provider: true
    legacy_auth_ids: [unknown-id]
)";
    const auto parsed = parse_plugin_config_yaml(yaml, &warnings);
    CHECK(parsed.valid);
    CHECK(parsed.rules_migrated);
    CHECK_EQ(parsed.config_version, 2);
    CHECK_EQ(parsed.trigger_turns, 88);
    CHECK_EQ(parsed.keep_turns, 33);
    CHECK_EQ(parsed.management_server_id, std::string("87654321-1234-4234-8234-123456789abc"));
    CHECK_EQ(parsed.last_commit_id, std::string("commit-one"));
    CHECK_EQ(parsed.rules.size(), size_t(2));
    CHECK(warnings.empty());
    if (parsed.rules.size() == 2) {
        CHECK_EQ(parsed.rules[0].models.size(), size_t(2));
        CHECK(parsed.rules[0].enabled);
        CHECK(parsed.rules[1].pending_provider);
        CHECK_EQ(parsed.rules[1].legacy_auth_ids[0], std::string("unknown-id"));
    }
    // JSON 也是 YAML；往返只序列化插件自有保存字段，不复制口令或宿主字段。
    const auto own_fields = plugin_config_write_fields(parsed, "commit-two");
    CHECK(own_fields.find("management_key") == nullptr);
    CHECK(own_fields.find("priority") == nullptr);
    CHECK(own_fields.find("enabled") == nullptr);
    const auto roundtrip = parse_plugin_config_yaml(json_stringify(own_fields));
    CHECK(roundtrip.valid && roundtrip.rules_migrated);
    CHECK_EQ(roundtrip.rules.size(), size_t(2));
    CHECK_EQ(roundtrip.last_commit_id, std::string("commit-two"));
    CHECK_EQ(roundtrip.trigger_turns, 88);
    for (const char* invalid : {
        "config_version: 2\nrules_migrated: true\nrules: wrong\n",
        "config_version: 2\nrules_migrated: true\nrules: [{id: x, models: [], enabled: true}]\n",
        "config_version: 2\nrules_migrated: true\nrules: [{id: x, models: [m], enabled: false}, {id: x, models: []}]\n",
        "config_version: 2\nrules_migrated: true\nrules: [{id: x, models: [17], enabled: false}]\n",
        "config_version: 2\nrules_migrated: true\nrules: [{id: x, models: [m], enabled: 'yes'}]\n",
        "config_version: 3\nrules_migrated: true\nrules: []\n"
    }) {
        warnings.clear();
        const auto bad = parse_plugin_config_yaml(invalid, &warnings);
        check(!bad.valid, "invalid v2 config must not activate", __FILE__, __LINE__, invalid);
        CHECK(!warnings.empty());
    }
    ProviderCatalog catalog;
    CHECK(extract_provider_catalog(R"(api-keys:
  codex:
    - name: 星驰API
      base-url: https://a.test
      models: [{name: m, alias: a}, {name: n, alias: b}, {name: m, alias: c}]
      keys: [{api-key: synthetic-first}, {api-key: synthetic-second}]
    - name: 星驰API-无模型
      base-url: https://empty.test
      keys: [{api-key: empty-models}]
    - name: chat公益站
      base-url: https://chat.test
      models: [{name: c}]
      keys: [{api-key: synthetic-chat}]
)", catalog));
    CHECK_EQ(catalog.providers.size(), size_t(3));
    if (catalog.providers.size() != 3) return;
    PluginConfig legacy;
    legacy.trigger_turns = 88;
    legacy.keep_turns = 33;
    legacy.management_server_id = "87654321-1234-4234-8234-123456789abc";
    for (const auto& provider : catalog.providers) {
        if (provider.provider_name == u8"chat公益站") legacy.target_auth_ids.push_back(provider.credentials[0].auth_id);
    }
    legacy.target_auth_ids.push_back("unknown-id");
    legacy.target_auth_ids.push_back("unknown-id");
    const auto migrated = migrate_legacy_config(legacy, catalog);
    CHECK(migrated.valid && migrated.rules_migrated);
    CHECK_EQ(migrated.config_version, 2);
    CHECK_EQ(migrated.rules.size(), size_t(4));
    CHECK_EQ(migrated.trigger_turns, 88);
    CHECK_EQ(migrated.keep_turns, 33);
    std::unordered_set<std::string> ids;
    size_t active = 0, pending = 0, no_models = 0;
    for (const auto& rule : migrated.rules) {
        CHECK(!rule.id.empty());
        CHECK(ids.insert(rule.id).second);
        if (rule.pending_provider) {
            ++pending;
            CHECK(!rule.enabled && rule.models.empty());
            CHECK_EQ(rule.legacy_auth_ids.size(), size_t(1));
            CHECK_EQ(rule.legacy_auth_ids[0], std::string("unknown-id"));
        } else if (rule.models.empty()) {
            ++no_models;
            CHECK(!rule.enabled);
        } else {
            ++active;
            CHECK(rule.enabled);
            if (rule.provider_name == u8"星驰API") CHECK_EQ(rule.models.size(), size_t(2));
        }
    }
    CHECK_EQ(active, size_t(2));
    CHECK_EQ(pending, size_t(1));
    CHECK_EQ(no_models, size_t(1));
    PluginConfig deleted = migrated;
    deleted.rules.clear();
    const auto again = migrate_legacy_config(deleted, catalog);
    CHECK(again.rules_migrated && again.rules.empty());
    const auto empty = parse_plugin_config_yaml("config_version: 2\nrules_migrated: true\nrules: []\n");
    CHECK(empty.valid && migrate_legacy_config(empty, catalog).rules.empty());
    const auto high = parse_plugin_config_yaml("trigger_turns: 500\nkeep_turns: 200\n");
    CHECK_EQ(high.trigger_turns, 500);
    CHECK_EQ(high.keep_turns, 200);
}

void test_model_resolution_is_unique_or_passthrough() {
    using namespace xctf;
    ProviderCredential credential;
    credential.auth_id = "openai-compatibility:site:synthetic";
    credential.prefix = "p";
    credential.routing_models = {{"m", "a"}, {"m(high)", "literal"}, {"n", "pool"}, {"m", "pool"}};
    std::string selected = "unchanged";
    CHECK(resolve_selected_model(credential, "p/a(high)", "m(high)", selected));
    CHECK_EQ(selected, std::string("m"));
    CHECK(resolve_selected_model(credential, "p/literal", "m(high)", selected));
    CHECK_EQ(selected, std::string("m(high)"));
    CHECK(resolve_selected_model(credential, "p/pool", "n", selected));
    CHECK_EQ(selected, std::string("n"));
    CHECK(resolve_selected_model(credential, "p/pool", "m", selected));
    CHECK_EQ(selected, std::string("m"));
    CHECK(!resolve_selected_model(credential, "p/pool", "unselected", selected));
    CHECK(!resolve_selected_model(credential, "p/unknown", "m", selected));
    CHECK(resolve_selected_model(credential, "p/A(HIGH)", "m(HIGH)", selected));
    CHECK_EQ(selected, std::string("m"));
    credential.routing_models = {{"m", "a"}, {"m(high)", "a"}};
    CHECK(!resolve_selected_model(credential, "p/a(high)", "m(high)", selected));
    CHECK(selected.empty());
    std::reverse(credential.routing_models.begin(), credential.routing_models.end());
    CHECK(!resolve_selected_model(credential, "p/a(high)", "m(high)", selected));
    CHECK(resolve_selected_model(credential, "p/a", "m", selected));
    CHECK_EQ(selected, std::string("m"));
    // 两个别名可以指向同一真实模型；不得把重复映射当成不同模型。
    credential.routing_models = {{"m", "a"}, {"m", "a"}, {"m", "b"}};
    CHECK(resolve_selected_model(credential, "p/a(high)", "m(high)", selected));
    CHECK_EQ(selected, std::string("m"));
    credential.routing_models = {{"m", "a(high)"}, {"n", "a"}};
    CHECK(resolve_selected_model(credential, "p/a(high)", "m(high)", selected));
    CHECK_EQ(selected, std::string("m"));
    CHECK(!resolve_selected_model(credential, "p/a(high)", "n(high)", selected));
}

void test_provider_catalog_v8_families_and_rotation() {
    using namespace xctf;
    // 期望值根据目标宿主的逐族输入字段独立计算，不调用待测 ID 生成器。
    const std::pair<const char*, const char*> vectors[] = {
        {"codex", "codex:apikey:098d7bb7c01d"},
        {"claude", "claude:apikey:00b570a901fe"},
        {"gemini", "gemini:apikey:250950a6fe75"},
        {"vertex", "vertex:apikey:9ac305e23ffb"},
        {"xai", "xai:apikey:2450c3d29776"},
        {"interactions", "gemini-interactions:apikey:adab87892aff"},
        {"meta", "meta:apikey:08649b249da3"},
        {"openai-compatibility", "openai-compatibility:shared:5c396b7df634"},
    };
    for (const auto& vector : vectors) {
        const std::string family = vector.first;
        const std::string yaml = "api-keys:\n  " + family + ":\n"
            "    - name: shared\n      base-url: https://catalog.test/v1\n      prefix: /team/\n"
            "      models: [{name: m, alias: a}, {name: m, alias: b}, {name: n, alias: a}]\n"
            "      keys: [{api-key: gold-" + family + "}]\n";
        ProviderCatalog catalog;
        std::string err;
        CHECK(extract_provider_catalog(yaml, catalog, &err));
        CHECK_EQ(catalog.providers.size(), size_t(1));
        if (catalog.providers.size() != 1) continue;
        const auto& provider = catalog.providers[0];
        CHECK_EQ(provider.provider_type, family);
        CHECK_EQ(provider.provider_name, std::string("shared"));
        CHECK_EQ(provider.prefix, std::string("team"));
        CHECK(!provider.ambiguous);
        CHECK_EQ(provider.provider_key, "[\"" + family + "\",\"shared\",\"https://catalog.test/v1\",\"team\"]");
        CHECK_EQ(provider.credentials.size(), size_t(1));
        if (provider.credentials.size() == 1) {
            CHECK_EQ(provider.credentials[0].auth_id, std::string(vector.second));
            CHECK_EQ(provider.credentials[0].identity_digest.size(), size_t(64));
            CHECK_EQ(provider.credentials[0].prefix, std::string("team"));
            CHECK_EQ(provider.credentials[0].routing_models.size(), size_t(3));
            CHECK_EQ(catalog.by_auth_id.at(vector.second).size(), size_t(1));
        }
        CHECK_EQ(provider.models.size(), size_t(2));
        if (provider.models.size() == 2) {
            CHECK_EQ(provider.models[0].name, std::string("m"));
            CHECK_EQ(provider.models[0].aliases.size(), size_t(2));
            CHECK_EQ(provider.models[0].aliases[0], std::string("a"));
            CHECK_EQ(provider.models[0].aliases[1], std::string("b"));
        }
        std::string rotated_yaml = yaml;
        const auto key_pos = rotated_yaml.find("gold-" + family);
        rotated_yaml.replace(key_pos, 5 + family.size(), "rotated-key");
        ProviderCatalog rotated;
        CHECK(extract_provider_catalog(rotated_yaml, rotated));
        CHECK_EQ(rotated.providers[0].provider_key, provider.provider_key);
        CHECK(rotated.providers[0].credentials[0].auth_id != provider.credentials[0].auth_id);
    }
    {
        const std::string yaml = R"(api-keys:
  codex:
    - name: shared
      base-url: https://catalog.test/v1
      prefix: grp
      models: [{name: m, alias: a}]
      keys:
        - api-key: first
        - api-key: second
          prefix: key
          models: [{name: n, alias: b}]
  claude:
    - name: shared
      base-url: https://claude.test
      keys: [{api-key: third}]
codex-api-key:
  - api-key: ignored
    base-url: https://ignored.test
    name: legacy-shadowed
openai-compatibility:
  - name: compat-legacy
    base-url: https://compat.test
    api-key-entries: [{api-key: c1}, {api-key: c2}]
  - name: hidden
    disabled: true
    base-url: https://hidden.test
)";
        ProviderCatalog catalog;
        CHECK(extract_provider_catalog(yaml, catalog));
        CHECK_EQ(catalog.providers.size(), size_t(3));
        if (catalog.providers.size() == 3) {
            const auto& codex = catalog.providers[catalog.by_key.at("[\"codex\",\"shared\",\"https://catalog.test/v1\",\"grp\"]")];
            CHECK_EQ(codex.credentials.size(), size_t(2));
            CHECK_EQ(codex.models.size(), size_t(2));
            CHECK_EQ(codex.credentials[0].routing_models[0].name, std::string("m"));
            CHECK_EQ(codex.credentials[1].routing_models[0].name, std::string("n"));
            CHECK_EQ(codex.credentials[1].prefix, std::string("key"));
            bool saw_no_models = false;
            bool saw_compat = false;
            for (const auto& p : catalog.providers) {
                if (p.provider_type == "claude") saw_no_models = p.models.empty();
                if (p.provider_name == "compat-legacy") saw_compat = p.credentials.size() == 2;
                CHECK(p.provider_name != "hidden" && p.provider_name != "legacy-shadowed");
            }
            CHECK(saw_no_models);
            CHECK(saw_compat);
        }
    }
    {
        // Gemini/Interactions 及 Vertex 的重复 key 被宿主去重，而非加位置后缀。
        for (const char* family : {"gemini", "interactions", "vertex"}) {
            const std::string yaml = std::string("api-keys:\n  ") + family +
                ":\n    - name: dedup\n      base-url: https://dedup.test\n"
                "      keys: [{api-key: repeated}, {api-key: repeated}, {api-key: unique}]\n";
            ProviderCatalog catalog;
            CHECK(extract_provider_catalog(yaml, catalog));
            CHECK_EQ(catalog.providers.size(), size_t(1));
            if (catalog.providers.size() == 1) CHECK_EQ(catalog.providers[0].credentials.size(), size_t(2));
        }
        ProviderCatalog meta;
        CHECK(extract_provider_catalog("api-keys:\n  meta:\n    - name: meta-default\n      keys: [{api-key: valid}, {api-key: 'dca:skip'}]\n", meta));
        CHECK_EQ(meta.providers.size(), size_t(1));
        if (meta.providers.size() == 1) {
            CHECK_EQ(meta.providers[0].credentials.size(), size_t(1));
            CHECK_EQ(meta.providers[0].base_url, std::string("https://api.meta.ai/v1"));
        }
    }
}

void test_provider_catalog_indented_flow_value() {
    using namespace xctf;
    ProviderCatalog catalog;
    std::string error;
    CHECK(extract_provider_catalog("api-keys:\n  codex:\n    - name: no-models\n      base-url: https://catalog.test\n      models:\n        []\n      keys: [{api-key: synthetic}]\n", catalog, &error));
    CHECK_EQ(catalog.providers.size(), size_t(1));
    if (catalog.providers.size() == 1) CHECK(catalog.providers[0].models.empty());
}

void test_provider_catalog_fail_closed() {
    using namespace xctf;
    for (const char* invalid : {
        "api-keys: wrong\n",
        "api-keys:\n\tcodex: []\n",
        "api-keys: {codex: [{name: bad, keys: wrong}]}\n",
        "api-keys: {codex: [{name: bad, keys: [{api-key: [bad]}]}]}\n",
        "api-keys: {codex: [{name: bad, keys: [], models: wrong}]}\n",
        "api-keys: {claude: [{disabled: true, keys: []}]}\n",
        "api-keys: {vertex: [{keys: [{api-key: k, base-url: https://wrong.test}]}]}\n"
    }) {
        ProviderCatalog catalog;
        std::string err;
        check(!extract_provider_catalog(invalid, catalog, &err),
              "invalid provider config must be rejected", __FILE__, __LINE__, invalid);
        CHECK(catalog.providers.empty());
        check(!err.empty(), "invalid provider config must explain failure", __FILE__, __LINE__, invalid);
    }
    const std::string collision = R"(api-keys:
  openai-compatibility:
    - name: same
      prefix: one
      base-url: https://same.test/v1
      models: [{name: m}]
      keys: [{api-key: repeated}]
    - name: same
      prefix: two
      base-url: https://same.test/v1
      models: [{name: m}]
      keys: [{api-key: repeated}]
)";
    ProviderCatalog catalog;
    CHECK(extract_provider_catalog(collision, catalog));
    CHECK_EQ(catalog.providers.size(), size_t(2));
    if (catalog.providers.size() == 2) {
        CHECK(catalog.providers[0].provider_key != catalog.providers[1].provider_key);
        CHECK(catalog.providers[0].ambiguous && catalog.providers[1].ambiguous);
        CHECK_EQ(catalog.providers[0].credentials[0].identity_digest,
                 catalog.providers[1].credentials[0].identity_digest);
        CHECK_EQ(catalog.providers[1].credentials[0].auth_id,
                 catalog.providers[0].credentials[0].auth_id + "-1");
    }
    CHECK(extract_provider_catalog(R"(api-keys:
  codex:
    - {name: same, base-url: 'https://same.test', keys: [{api-key: first}]}
    - {name: same, base-url: 'https://same.test', keys: [{api-key: second}]}
)", catalog));
    CHECK_EQ(catalog.providers.size(), size_t(2));
    if (catalog.providers.size() == 2) CHECK(catalog.providers[0].ambiguous && catalog.providers[1].ambiguous);
    // 分隔符在字段内不能造成复合身份碰撞。
    CHECK(extract_provider_catalog(R"(api-keys:
  codex:
    - {name: 'one|two', base-url: 'https://a.test', prefix: x, keys: [{api-key: first}]}
    - {name: one, base-url: 'two|https://a.test', prefix: x, keys: [{api-key: second}]}
)", catalog));
    CHECK_EQ(catalog.providers.size(), size_t(2));
    if (catalog.providers.size() == 2) CHECK(catalog.providers[0].provider_key != catalog.providers[1].provider_key);
}

void test_provider_autodetect_golden_and_yaml() {
    using namespace xctf;

    // 1. Go UpperLower alternating-case + invalid UTF-8 -> U+FFFD assertions
    CHECK_EQ(go_to_lower_utf8("\xC4\x80"), std::string("\xC4\x81"));
    CHECK_EQ(go_to_lower_utf8("\xC4\x81"), std::string("\xC4\x81"));
    CHECK_EQ(go_to_lower_utf8("\xFF"), std::string("\xEF\xBF\xBD"));
    CHECK_EQ(go_to_lower_utf8(u8"星驰API-Ä-Compat"), std::string(u8"星驰api-ä-compat"));

    // 2. Golden CPA auth_id vectors (independently precomputed from Go 1.25 / CPA StableIDGenerator)
    {
        std::string yaml =
            "api-keys:\n"
            "  codex:\n"
            "    - name: \"其他供应商-前导碰撞\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n"
            "        - api-key: \"sk-test-codex-001\"\n"
            "    - name: \"星驰API-Codex-碰撞第二条\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n"
            "        - api-key: \"sk-test-codex-001\"\n"
            "    - name: \"星驰API-Unicode空白\"\n"
            "      base-url: \"\\u3000https://api.example-xc.test/v1\\u00a0\"\n"
            "      keys:\n"
            "        - api-key: \"\\u00a0sk-test-unicode-001\\u3000\"\n"
            "  claude:\n"
            "    - name: \"星驰API-Claude-Full\"\n"
            "      base-url: \"https://api.example-xc.test\"\n"
            "      proxy-url: \"http://127.0.0.1:9999\"\n"
            "      prefix: \"/teamA/\"\n"
            "      headers:\n"
            "        X-B: \"2\"\n"
            "        X-A: \"1\"\n"
            "      connection-pool:\n"
            "        enabled: true\n"
            "        idle-conn-timeout: \"120s\"\n"
            "        max-idle-conns-per-host: 4\n"
            "      keys:\n"
            "        - api-key: \"sk-test-claude-001\"\n"
            "    - name: \"星驰API-Claude-EmptyPool\"\n"
            "      base-url: \"https://api.example-xc.test\"\n"
            "      connection-pool: {}\n"
            "      keys:\n"
            "        - api-key: \"sk-test-claude-002\"\n"
            "    - name: \"星驰API-Claude-NoPool\"\n"
            "      base-url: \"https://api.example-xc.test\"\n"
            "      keys:\n"
            "        - api-key: \"sk-test-claude-002\"\n"
            "  openai-compatibility:\n"
            "    - name: \" \\u3000星驰API-Ä-Compat\\u00a0\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n"
            "        - api-key: \"sk-test-compat-001\"\n"
            "    - name: \"星驰API-NoKey\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys: []\n"
            "    - name: \"星驰API-Disabled\"\n"
            "      disabled: true\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n"
            "        - api-key: \"sk-disabled\"\n";
        std::vector<std::string> ids;
        std::string err;
        CHECK(extract_matching_auth_ids(yaml, u8"星驰API", ids, &err));
        auto has_id = [&](const std::string& target) {
            return std::find(ids.begin(), ids.end(), target) != ids.end();
        };
        CHECK_EQ(ids.size(), size_t(7));
        CHECK(has_id("codex:apikey:68ef958fcde8-1"));
        CHECK(!has_id("codex:apikey:68ef958fcde8")); // non-xingchi first entry advanced counter only
        CHECK(has_id("codex:apikey:2bc9812b67c4"));
        CHECK(has_id("claude:apikey:a337611c991b"));
        CHECK(has_id("claude:apikey:5e2c47075052"));
        CHECK(has_id("claude:apikey:12c8961beb42"));
        CHECK(has_id(u8"openai-compatibility:星驰api-ä-compat:2b509293980d"));
        CHECK(has_id(u8"openai-compatibility:星驰api-nokey:e754622deefe"));
    }

    // 3. Alternating-case U+0100 / U+0101 in openai-compatibility produce same kind
    {
        std::string y_upper =
            "api-keys:\n  openai-compatibility:\n"
            "    - name: \"星驰API-\xC4\x80\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n        - api-key: \"k1\"\n";
        std::string y_lower =
            "api-keys:\n  openai-compatibility:\n"
            "    - name: \"星驰API-\xC4\x81\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      keys:\n        - api-key: \"k1\"\n";
        std::vector<std::string> ids1, ids2;
        CHECK(extract_matching_auth_ids(y_upper, u8"星驰API", ids1));
        CHECK(extract_matching_auth_ids(y_lower, u8"星驰API", ids2));
        CHECK_EQ(ids1.size(), size_t(1));
        CHECK_EQ(ids2.size(), size_t(1));
        CHECK_EQ(ids1[0], ids2[0]);
    }

    // 4. Dual-track connection-pool inheritance (codex YAML override vs openai-compatibility whitespace inherit)
    {
        std::string yaml =
            "api-keys:\n"
            "  codex:\n"
            "    - name: \"星驰API-CodexPool\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      connection-pool:\n"
            "        enabled: true\n"
            "        idle-conn-timeout: \"90s\"\n"
            "        max-idle-conns-per-host: 8\n"
            "      keys:\n"
            "        - api-key: \"sk-test-codex-pool\"\n"
            "        - api-key: \"sk-test-codex-pool\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: null\n"
            "        - api-key: \"sk-test-codex-pool\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: \"\"\n"
            "        - api-key: \"sk-test-codex-pool\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: \"  \\u3000\"\n"
            "  openai-compatibility:\n"
            "    - name: \"星驰API-Pool\"\n"
            "      base-url: \"https://api.example-xc.test/v1\"\n"
            "      connection-pool:\n"
            "        enabled: true\n"
            "        idle-conn-timeout: \"90s\"\n"
            "        max-idle-conns-per-host: 8\n"
            "      keys:\n"
            "        - api-key: \"sk-test-compat-002\"\n"
            "        - api-key: \"sk-test-compat-002\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: null\n"
            "        - api-key: \"sk-test-compat-002\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: \"\"\n"
            "        - api-key: \"sk-test-compat-002\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: \"  \\u3000\\u00a0\"\n"
            "        - api-key: \"sk-test-compat-002\"\n"
            "          connection-pool:\n"
            "            idle-conn-timeout: \"45s\"\n";
        std::vector<std::string> ids;
        std::string err;
        CHECK(extract_matching_auth_ids(yaml, u8"星驰API", ids, &err));
        auto has_id = [&](const std::string& target) {
            return std::find(ids.begin(), ids.end(), target) != ids.end();
        };
        // Codex: omitted + null inherit 90s -> e359da336efc & -1; "" + "  \u3000" override empty -> d46e1149b028 & -1
        CHECK(has_id("codex:apikey:e359da336efc"));
        CHECK(has_id("codex:apikey:e359da336efc-1"));
        CHECK(has_id("codex:apikey:d46e1149b028"));
        CHECK(has_id("codex:apikey:d46e1149b028-1"));
        // Compat: omitted, null, "", whitespace ALL inherit 90s -> eaf8db7a7e68, -1, -2, -3; explicit "45s" differs
        CHECK(has_id(u8"openai-compatibility:星驰api-pool:eaf8db7a7e68"));
        CHECK(has_id(u8"openai-compatibility:星驰api-pool:eaf8db7a7e68-1"));
        CHECK(has_id(u8"openai-compatibility:星驰api-pool:eaf8db7a7e68-2"));
        CHECK(has_id(u8"openai-compatibility:星驰api-pool:eaf8db7a7e68-3"));
        CHECK_EQ(ids.size(), size_t(9));
    }

    // 5. Full YAML syntax: block scalars (>- / |-), flow root mapping, anchors/aliases/<< merge,
    //    models[].name immunity, legacy top-level & v8 override, legacy sequence api-keys skipped
    {
        std::string yaml =
            "plugins:\n"
            "  configs:\n"
            "    other-plugin:\n"
            "      custom_mappings:\n"
            "        Anthropic's: Antigravity's\n"
            "defaults: &xc_base\n"
            "  base-url: |-\n"
            "    https://api.example-xc.test/v1\n"
            "api-keys:\n"
            "  codex:\n"
            "    - <<: *xc_base\n"
            "      name: >-\n"
            "        星驰API-BlockScalar\n"
            "      models:\n"
            "        - name: \"not-a-provider-name\"\n"
            "      keys:\n"
            "        - api-key: \"sk-test-codex-001\"\n";
        std::vector<std::string> ids;
        CHECK(extract_matching_auth_ids(yaml, u8"星驰API", ids));
        CHECK_EQ(ids.size(), size_t(1));
        CHECK_EQ(ids[0], std::string("codex:apikey:68ef958fcde8"));

        // Flow root mapping (valid YAML!)
        std::string flow_root =
            u8R"({"api-keys":{"codex":[{"name":"星驰API-Flow","base-url":"https://api.example-xc.test/v1","keys":[{"api-key":"sk-test-codex-001"}]}]}})";
        ids.clear();
        CHECK(extract_matching_auth_ids(flow_root, u8"星驰API", ids));
        CHECK_EQ(ids.size(), size_t(1));
        CHECK_EQ(ids[0], std::string("codex:apikey:68ef958fcde8"));

        // Legacy sequence api-keys skipped cleanly + legacy top-level codex-api-key works
        std::string legacy_yaml =
            "api-keys:\n"
            "  - client-key-1\n"
            "codex-api-key:\n"
            "  - name: \"星驰API-Legacy\"\n"
            "    base-url: \"https://api.example-xc.test/v1\"\n"
            "    api-key: \"sk-test-codex-001\"\n";
        ids.clear();
        CHECK(extract_matching_auth_ids(legacy_yaml, u8"星驰API", ids));
        CHECK_EQ(ids.size(), size_t(1));
        CHECK_EQ(ids[0], std::string("codex:apikey:68ef958fcde8"));
    }

    // 6. 200-level deep nested YAML succeeds iteratively without stack overflow or artificial depth cap
    {
        std::string deep = "deep_unrelated: ";
        for (int i = 0; i < 200; ++i) deep += "[";
        deep += "1";
        for (int i = 0; i < 200; ++i) deep += "]";
        deep += "\napi-keys:\n  codex:\n    - name: \"星驰API-Deep\"\n      base-url: \"https://api.example-xc.test/v1\"\n      keys:\n        - api-key: \"sk-test-codex-001\"\n";
        std::vector<std::string> ids;
        std::string err;
        CHECK(extract_matching_auth_ids(deep, u8"星驰API", ids, &err));
        CHECK_EQ(ids.size(), size_t(1));
        CHECK_EQ(ids[0], std::string("codex:apikey:68ef958fcde8"));
    }

    // 7. Strict Fail-Closed on invalid/unsupported YAML constructs
    {
        const char* bad_yamls[] = {
            "<html><body>502 Bad Gateway</body></html>",
            "[1, 2, 3]",
            "api-keys:\n  codex:\n    - name: \"unterminated",
            "api-keys:\n\tcodex: []\n",
            "a: *undefined_alias\n",
            "a: &cyc\n  x: *cyc\n",
            "? [a, b]\n: val\n",
            "a: !custom_tag value\n",
            "{unclosed: 1",
            "api-keys: \"not_a_map_or_seq\"\n",
            "api-keys:\n  codex:\n    - scalar_entry_not_map\n",
            "api-keys:\n  codex:\n    - name: \"星驰API-BadKeys\"\n      base-url: \"https://a.test\"\n      keys: \"not_a_seq\"\n",
            "api-keys:\n  claude:\n    - name: \"星驰API-BadHdrs\"\n      base-url: \"https://a.test\"\n      headers: [1, 2]\n",
            "api-keys:\n  codex:\n    - name: [1, 2]\n      base-url: \"https://a.test\"\n      keys:\n        - api-key: \"k\"\n",
            "api-keys:\n  codex:\n    - name: \"星驰API-BadBase\"\n      base-url: {a: 1}\n      keys:\n        - api-key: \"k\"\n",
            "api-keys:\n  claude:\n    - name: \"星驰API-BadHdrVal\"\n      base-url: \"https://a.test\"\n      headers:\n        X-A: [1, 2]\n",
            "api-keys:\n  codex:\n    - name: \"星驰API-BadPoolBool\"\n      base-url: \"https://a.test\"\n      connection-pool:\n        enabled: not_a_bool\n",
            "api-keys:\n  codex:\n    - name: \"星驰API-BadPoolInt\"\n      base-url: \"https://a.test\"\n      connection-pool:\n        max-idle-conns-per-host: abc\n",
        };
        for (const char* bad : bad_yamls) {
            std::vector<std::string> ids;
            std::string err;
            CHECK(!extract_matching_auth_ids(bad, u8"星驰API", ids, &err));
            CHECK(!err.empty());
        }
    }
}

void test_rpc_bg_refresh_zero_traffic_and_lifecycle() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);

    std::atomic<int64_t> fake_now{1000};
    std::mutex mock_mu;
    std::vector<std::string> all_logs;
    std::atomic<int> host_auth_calls{0};
    std::atomic<int> http_calls{0};
    std::string plugin_yaml;
    int mode = 0; // 0=conn fail, 1=yaml1, 2=yaml2(new provider), 3=http500, 4=bad yaml, 5=throw runtime_error, 6=throw bad_alloc

    const std::string yaml_v1 =
        "api-keys:\n"
        "  codex:\n"
        "    - name: \"星驰API-One\"\n"
        "      base-url: \"https://api.example-xc.test/v1\"\n"
        "      keys:\n"
        "        - api-key: \"sk-test-codex-001\"\n";
    const std::string yaml_v2 =
        "api-keys:\n"
        "  codex:\n"
        "    - name: \"星驰API-One\"\n"
        "      base-url: \"https://api.example-xc.test/v1\"\n"
        "      keys:\n"
        "        - api-key: \"sk-test-codex-001\"\n"
        "    - name: \"星驰API-Two\"\n"
        "      base-url: \"https://api.example-xc.test/v1\"\n"
        "      keys:\n"
        "        - api-key: \"sk-test-codex-002-new\"\n";

    PluginCore core(
        [&](std::string_view method, std::string_view req, std::string& resp) -> bool {
            if (method == "host.log") {
                std::lock_guard<std::mutex> lk(mock_mu);
                all_logs.emplace_back(req);
                resp = R"({"ok":true,"result":{}})";
                return true;
            }
            if (method == "host.auth.get_runtime") {
                host_auth_calls.fetch_add(1);
                resp = R"({"ok":false,"error":{"code":"not_found","message":"not found"}})";
                return true;
            }
            return false;
        },
        [&]() { return fake_now.load(); },
        [&](std::string_view url, std::string_view, std::shared_ptr<HttpCancelState>) -> LocalHttpResult {
            int cur_mode = 0;
            {
                std::lock_guard<std::mutex> lk(mock_mu);
                cur_mode = mode;
            }
            if (cur_mode != 0 && url.find("/server/server-id") != std::string_view::npos)
                return legacy_config_response(url, {}, plugin_yaml);
            http_calls.fetch_add(1);
            LocalHttpResult r;
            r.server_id = kSyntheticInstance;
            r.etag = "\"synthetic-failure\"";
            if (cur_mode == 0) {
                r.ok = false;
                r.error_code = "conn_refused";
                return r;
            }
            if (cur_mode == 1) return legacy_config_response(url, yaml_v1, plugin_yaml);
            if (cur_mode == 2) return legacy_config_response(url, yaml_v2, plugin_yaml);
            if (cur_mode == 3) {
                r.ok = true;
                r.status_code = 500;
                r.body = "internal error";
                return r;
            }
            if (cur_mode == 4) {
                r.ok = true;
                r.status_code = 200;
                r.body = "<html>bad</html>";
                return r;
            }
            if (cur_mode == 5) {
                throw std::runtime_error("injected runtime_error");
            }
            throw std::bad_alloc();
        });

    auto wait_http_calls = [&](int target) -> bool {
        for (int i = 0; i < 400; ++i) {
            if (http_calls.load() >= target) return true;
            Sleep(5);
        }
        return false;
    };

    // 1. Startup with mode=0 (port not ready yet): zero traffic triggers attempt #1, then 1s backoff retries
    plugin_yaml = with_instance_id(
        "management_url: \"http://127.0.0.1:8317\"\n"
        "management_key: \"SECRET_MGMT_KEY_999\"\n"
        "target_name_prefix: \"星驰API\"\n"
        "target_auth_ids: \"manual:apikey:111111111111\"\n"
        "refresh_interval_seconds: 60\n");
    std::string cfg_b64 = base64_encode(plugin_yaml);
    std::string out;
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_b64 + "\"}";
    auto t0 = std::chrono::steady_clock::now();
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t0)
              .count() < 200);
    CHECK(wait_http_calls(1)); // zero-traffic startup refresh occurred!

    // Advance 1s -> startup retry #2 (now switch to yaml_v1 so it succeeds)
    {
        std::lock_guard<std::mutex> lk(mock_mu);
        mode = 1;
    }
    fake_now.fetch_add(2);
    CHECK(wait_http_calls(2));
    Sleep(30); // let commit finish

    // Verify auto-detected codex:apikey:68ef958fcde8 folds WITHOUT calling host.auth.get_runtime!
    std::string req_v1 = make_intercept_req_json("claude", "idx1", make_claude_tool_req(100), false,
                                                 "codex:apikey:68ef958fcde8");
    CHECK_EQ(core.handle_call("request.intercept_after", req_v1, out), 0);
    CHECK_EQ(host_auth_calls.load(), 0);
    {
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);
    }

    // Manual target_auth_ids also works (merged)
    std::string req_manual = make_intercept_req_json("claude", "idxm", make_claude_tool_req(100), false,
                                                     "manual:apikey:111111111111");
    CHECK_EQ(core.handle_call("request.intercept_after", req_manual, out), 0);
    {
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);
    }

    // Non-xingchi 200 turns passes through untouched
    std::string req_other = make_intercept_req_json("claude", "idxo", make_claude_tool_req(200), false,
                                                    "codex:apikey:ffffffffffff");
    CHECK_EQ(core.handle_call("request.intercept_after", req_other, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));

    // 2. Switch server to yaml_v2 (new provider added without touching plugin config); advance 61s -> periodic refresh
    {
        std::lock_guard<std::mutex> lk(mock_mu);
        mode = 2;
    }
    fake_now.fetch_add(61);
    CHECK(wait_http_calls(3));
    Sleep(30);

    // Compute expected id for sk-test-codex-002-new
    std::vector<std::string> v2_ids;
    CHECK(extract_matching_auth_ids(yaml_v2, u8"星驰API", v2_ids));
    CHECK_EQ(v2_ids.size(), size_t(2));
    std::string req_v2_new = make_intercept_req_json("claude", "idx2", make_claude_tool_req(100), false, v2_ids[1]);
    CHECK_EQ(core.handle_call("request.intercept_after", req_v2_new, out), 0);
    {
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);
    }

    // 3. Failure preservation: HTTP 500, bad YAML, runtime_error, bad_alloc MUST keep existing auto list & keep thread alive!
    for (int err_mode : {3, 4, 5, 6}) {
        int prev_calls = http_calls.load();
        {
            std::lock_guard<std::mutex> lk(mock_mu);
            mode = err_mode;
        }
        fake_now.fetch_add(61);
        CHECK(wait_http_calls(prev_calls + 1));
        Sleep(30);
        // Existing auto-detected provider MUST still fold!
        CHECK_EQ(core.handle_call("request.intercept_after", req_v2_new, out), 0);
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);
    }

    // 3b. Real bad_alloc injection during refresh preparation/candidate_set construction:
    //     thread must survive, preserve old auto_auth_ids_, and recover on next refresh!
    {
        int prev_calls = http_calls.load();
        {
            std::lock_guard<std::mutex> lk(mock_mu);
            mode = 1; // valid yaml_v1 (different hash from yaml_v2 so extract + candidate_set runs)
        }
        g_fail_after_n_allocs.store(1); // fail inside refresh_loop preparation or candidate_set
        fake_now.fetch_add(61);
        Sleep(80);
        g_fail_after_n_allocs.store(-1);

        // Existing v2 auto list MUST still be preserved!
        CHECK_EQ(core.handle_call("request.intercept_after", req_v2_new, out), 0);
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);

        // Background thread MUST still be alive and complete next refresh after recovery!
        int calls_before_rec = http_calls.load();
        {
            std::lock_guard<std::mutex> lk(mock_mu);
            mode = 1;
        }
        fake_now.fetch_add(61);
        CHECK(wait_http_calls(calls_before_rec + 1));
        Sleep(30);
        (void)prev_calls;
    }

    // 4. Verify ZERO API key or management key leaked into any host.log call
    {
        std::lock_guard<std::mutex> lk(mock_mu);
        CHECK(!all_logs.empty());
        for (const auto& l : all_logs) {
            CHECK(l.find("sk-test-codex-001") == std::string::npos);
            CHECK(l.find("sk-test-codex-002-new") == std::string::npos);
            CHECK(l.find("SECRET_MGMT_KEY_999") == std::string::npos);
        }
    }

    // 5. Sustained bad_alloc during preparation MUST trigger one failed attempt, obey backoff
    //    (zero tight-spin retries while fake_now is stationary), and complete shutdown() while
    //    g_fail_new is STILL active!
    {
        int failed_before = g_failed_new_attempts.load();
        g_fail_new.store(true);
        fake_now.fetch_add(61);
        // Wait (bounded) until at least one failed allocation actually occurred in background thread
        for (int i = 0; i < 200 && g_failed_new_attempts.load() == failed_before; ++i) {
            Sleep(5);
        }
        Sleep(20); // let catch/emit_log_nothrow finish its single failed attempt
        int failed_after_first = g_failed_new_attempts.load();
        // Hold 80ms with fake_now stationary: backoff must prevent any further allocation attempts!
        Sleep(80);
        int failed_after_hold = g_failed_new_attempts.load();

        // Call core.shutdown() while g_fail_new is STILL true -> must return cleanly < 1000ms
        auto t_sd = std::chrono::steady_clock::now();
        core.shutdown();
        auto sd_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                         std::chrono::steady_clock::now() - t_sd)
                         .count();
        g_fail_new.store(false);

        CHECK(failed_after_first > failed_before);
        CHECK_EQ(failed_after_hold, failed_after_first);
        CHECK(sd_ms < 1000);
    }

    // Idempotent plugin.shutdown after core.shutdown()
    CHECK_EQ(core.handle_call("plugin.shutdown", "{}", out), 0);
}

void test_rpc_bg_refresh_stalled_nonblocking_and_shutdown_cancel() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);

    WSADATA wsa{};
    CHECK_EQ(WSAStartup(MAKEWORD(2, 2), &wsa), 0);

    // Stalled old server (bounded 4s hold) + healthy new server
    std::atomic<bool> stalled_accepted{false};
    LoopbackHttpStub stalled_stub([&](SOCKET, const std::string&) {
        stalled_accepted.store(true);
        for (int i = 0; i < 80; ++i) Sleep(50);
    });
    const std::string healthy_yaml =
        "api-keys:\n"
        "  codex:\n"
        "    - name: \"星驰API-NewHealthy\"\n"
        "      base-url: \"https://api.example-xc.test/v1\"\n"
        "      keys:\n"
        "        - api-key: \"sk-test-codex-001\"\n";
    std::atomic<int> healthy_hits{0};
    std::string healthy_plugin_yaml;
    LoopbackHttpStub healthy_stub(
        [&](SOCKET c, const std::string& request) {
            const bool identity = request.find("GET /v8/management/server/server-id ") == 0;
            if (!identity) healthy_hits.fetch_add(1);
            const auto reply = legacy_config_response(identity ? "/server/server-id" : "/config.yaml", healthy_yaml, healthy_plugin_yaml);
            std::string resp = "HTTP/1.1 200 OK\r\nX-Cpa-Server-Id: " + std::string(kSyntheticInstance) +
                               "\r\nETag: " + reply.etag + "\r\nContent-Length: " + std::to_string(reply.body.size()) +
                               "\r\nConnection: close\r\n\r\n" + reply.body;
            send(c, resp.data(), static_cast<int>(resp.size()), 0);
        },
        4, 6000);

    PluginCore core(
        [](std::string_view, std::string_view, std::string& resp) {
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr); // Uses real async winhttp_local_get!

    std::string cfg_stalled = base64_encode(with_instance_id(
        "management_url: \"" + stalled_stub.url("") + "\"\nmanagement_key: \"tok\"\n"));
    std::string out;
    std::string reg_stalled = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_stalled + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_stalled, out), 0);

    // Wait for stalled server to accept connection
    for (int i = 0; i < 200 && !stalled_accepted.load(); ++i) Sleep(10);
    CHECK(stalled_accepted.load());

    // While stalled HTTP is in-flight, BOTH matched AND unmatched request.intercept_after MUST return < 100ms!
    auto t_req = std::chrono::steady_clock::now();
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "i1", make_claude_tool_req(100), false,
                                                      "codex:apikey:68ef958fcde8"),
                              out),
             0);
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "i2", make_claude_tool_req(200), false,
                                                      "codex:apikey:unmatched_non_xc"),
                              out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t_req)
              .count() < 100);

    // Reconfigure to healthy server while old request is still stalled -> MUST cancel old request
    // and fetch from healthy server WITHOUT waiting 4s for stalled_stub!
    auto t_rec = std::chrono::steady_clock::now();
    healthy_plugin_yaml = with_instance_id(
        "management_url: \"" + healthy_stub.url("") + "\"\nmanagement_key: \"tok\"\n");
    std::string cfg_healthy = base64_encode(healthy_plugin_yaml);
    std::string rec_healthy = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_healthy + "\"}";
    CHECK_EQ(core.handle_call("plugin.reconfigure", rec_healthy, out), 0);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - t_rec)
              .count() < 100);

    for (int i = 0; i < 200 && healthy_hits.load() == 0; ++i) Sleep(10);
    CHECK(healthy_hits.load() >= 1);
    auto rec_to_healthy_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::steady_clock::now() - t_rec)
                                 .count();
    CHECK(rec_to_healthy_ms < 1500);
    Sleep(30);

    // New list from healthy server is now active
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "i1", make_claude_tool_req(100), false,
                                                      "codex:apikey:68ef958fcde8"),
                              out),
             0);
    {
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);
    }

    // Real shutdown() cancelling an in-flight stalled request (stalled mid-body read) < 1500ms!
    {
        std::atomic<bool> body_stalled{false};
        std::atomic<bool> release_server{false};
        LoopbackHttpStub body_stall_stub([&](SOCKET c, const std::string&) {
            const char* hdr = "HTTP/1.1 200 OK\r\nContent-Length: 4096\r\nConnection: close\r\n\r\nPART";
            send(c, hdr, static_cast<int>(std::strlen(hdr)), 0);
            body_stalled.store(true);
            for (int i = 0; i < 200 && !release_server.load(); ++i) Sleep(20);
        });
        std::string cfg_stall2 = base64_encode(with_instance_id(
            "management_url: \"" + body_stall_stub.url("") + "\"\nmanagement_key: \"tok\"\n"));
        std::string rec_stall2 = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_stall2 + "\"}";
        CHECK_EQ(core.handle_call("plugin.reconfigure", rec_stall2, out), 0);
        for (int i = 0; i < 200 && !body_stalled.load(); ++i) Sleep(10);
        CHECK(body_stalled.load());
        Sleep(30);

        auto t_sd = std::chrono::steady_clock::now();
        CHECK_EQ(core.handle_call("plugin.shutdown", "{}", out), 0);
        core.shutdown();
        core.shutdown();
        release_server.store(true);
        CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(
                  std::chrono::steady_clock::now() - t_sd)
                  .count() < 1500);
        CHECK_EQ(winhttp_active_handle_count(), 0);
    }

    WSACleanup();
}

void test_zero_config_locator_and_non_file_modes() {
    using namespace xctf;
    const std::string work_dir = R"(C:\work\cpa)";
    // 1. No -config -> strictly <working_dir>\config.yaml (never exe_dir)
    {
        auto r = locate_host_config({"cli-proxy-api.exe"}, work_dir, {});
        CHECK(!r.is_non_file_mode);
        CHECK(r.config_error.empty());
        CHECK_EQ(r.config_path, R"(C:\work\cpa\config.yaml)");
        CHECK_EQ(r.config_dir, R"(C:\work\cpa)");
    }
    // 2. Go flag: multiple -config takes last; -- stops scanning; empty "" falls back to working_dir
    {
        auto r1 = locate_host_config({"exe", "-config", "a.yaml", "--config=sub\\b.yaml", "--", "-config", "c.yaml"}, work_dir, {});
        CHECK(!r1.is_non_file_mode);
        CHECK(r1.config_error.empty());
        CHECK_EQ(r1.config_path, R"(C:\work\cpa\sub\b.yaml)");
        CHECK_EQ(r1.config_dir, R"(C:\work\cpa\sub)");

        auto r2 = locate_host_config({"exe", "-config", ""}, work_dir, {});
        CHECK(r2.config_error.empty());
        CHECK_EQ(r2.config_path, R"(C:\work\cpa\config.yaml)");

        auto r3 = locate_host_config({"exe", "-config"}, work_dir, {});
        CHECK_EQ(r3.config_error, "invalid_config_flag");
    }
    // 3. Non-file modes: -home-jwt, PGSTORE_DSN, OBJECTSTORE_ENDPOINT, GITSTORE_GIT_URL (env & .env)
    {
        CHECK(locate_host_config({"exe", "-home-jwt", "tok"}, work_dir, {}).is_non_file_mode);
        CHECK(locate_host_config({"exe"}, work_dir, {{"PGSTORE_DSN", "postgres://127.0.0.1/x"}}).is_non_file_mode);
        CHECK(locate_host_config({"exe"}, work_dir, {}, "OBJECTSTORE_ENDPOINT=http://127.0.0.1:9\n").is_non_file_mode);
        CHECK(locate_host_config({"exe"}, work_dir, {{"gitstore_git_url", "file:///repo.git"}}).is_non_file_mode);
    }
    // 4. resolve_state_file_path: data-dir relative/absolute/empty/.shadow/both-empty
    {
        std::string out, err;
        CHECK(resolve_state_file_path("", R"(C:\work\cpa)", out, err));
        CHECK_EQ(out, R"(C:\work\cpa\xingchi-turn-fold-data\state.json)");

        CHECK(resolve_state_file_path("custom_data", R"(C:\work\cpa)", out, err));
        CHECK_EQ(out, R"(C:\work\cpa\custom_data\xingchi-turn-fold-data\state.json)");

        CHECK(resolve_state_file_path(R"(D:\abs_data)", "", out, err));
        CHECK_EQ(out, R"(D:\abs_data\xingchi-turn-fold-data\state.json)");

        CHECK(!resolve_state_file_path("", "", out, err));
        CHECK(!resolve_state_file_path(R"(C:\work\.shadow\bin)", R"(C:\work\cpa)", out, err));
        CHECK(!resolve_state_file_path("", R"(C:\work\.shadow)", out, err));
    }
}

void test_state_store_cross_instance_cas_and_faults() {
    using namespace xctf;
    char tmp_buf[MAX_PATH] = {};
    CHECK(GetTempPathA(MAX_PATH, tmp_buf) > 0);
    std::string dir = std::string(tmp_buf) + "xctf_t1_" + std::to_string(GetCurrentProcessId()) + "_" +
                      std::to_string(GetTickCount64());
    CHECK(CreateDirectoryA(dir.c_str(), nullptr) != 0);
    std::string state_path = dir + "\\state.json";

    // 1. NotFound on fresh path
    PersistedState loaded;
    std::string err;
    CHECK(load_state_file(state_path, loaded, err) == StateLoadOutcome::NotFound);

    // 2. Atomic create with expected_disk_version == 0 -> disk_version == 1
    PersistedState s1;
    s1.imported = true;
    s1.imported_source = "v0.3.0";
    s1.trigger_turns = 80;
    s1.keep_turns = 30;
    s1.refresh_interval_seconds = 120;
    FoldRule r;
    r.id = "r1";
    r.provider_key = "claude:apikey:a";
    r.models = {"claude-sonnet-4"};
    r.enabled = true;
    r.auto_enrolled = true;
    r.allowed_auth_ids = {"claude:apikey:a"};
    s1.rules.push_back(r);
    uint64_t obs = 999;
    CHECK(save_state_cas(state_path, 0, s1, obs, err) == StateWriteOutcome::Ok);
    CHECK_EQ(obs, 1u);
    CHECK_EQ(s1.disk_version, 1u);

    // 3. Roundtrip load
    PersistedState s2;
    CHECK(load_state_file(state_path, s2, err) == StateLoadOutcome::Ok);
    CHECK_EQ(s2.disk_version, 1u);
    CHECK_EQ(s2.trigger_turns, 80);
    CHECK_EQ(s2.keep_turns, 30);
    CHECK_EQ(s2.refresh_interval_seconds, 120);
    CHECK_EQ(s2.rules.size(), 1u);
    CHECK(s2.rules[0].auto_enrolled);
    CHECK_EQ(s2.rules[0].allowed_auth_ids.size(), 1u);

    // 4. Stale expected_disk_version == 0 returns DiskVersionConflict without overwriting
    PersistedState stale = s2;
    stale.trigger_turns = 50;
    uint64_t obs_conflict = 0;
    CHECK(save_state_cas(state_path, 0, stale, obs_conflict, err) == StateWriteOutcome::DiskVersionConflict);
    CHECK_EQ(obs_conflict, 1u);
    PersistedState check_unchanged;
    CHECK(load_state_file(state_path, check_unchanged, err) == StateLoadOutcome::Ok);
    CHECK_EQ(check_unchanged.trigger_turns, 80);

    // 5. Injected write fault cleans up .tmp and leaves disk intact
    PersistedState s3 = s2;
    s3.trigger_turns = 70;
    CHECK(save_state_cas(state_path, 1, s3, obs, err, [](std::string_view) { return false; }) == StateWriteOutcome::WriteFailed);
    CHECK(load_state_file(state_path, check_unchanged, err) == StateLoadOutcome::Ok);
    CHECK_EQ(check_unchanged.trigger_turns, 80);

    // 6. Corrupt JSON and unsupported version > 1 -> CorruptOrUnsupportedVersion (and save_state_cas refuses overwrite)
    {
        HANDLE h = CreateFileA(state_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        const char* bad = "{not-json";
        DWORD w = 0;
        WriteFile(h, bad, static_cast<DWORD>(std::strlen(bad)), &w, nullptr);
        CloseHandle(h);
        CHECK(load_state_file(state_path, loaded, err) == StateLoadOutcome::CorruptOrUnsupportedVersion);
        CHECK(save_state_cas(state_path, 1, s3, obs, err) == StateWriteOutcome::CorruptOrUnsupportedVersion);
    }
    {
        HANDLE h = CreateFileA(state_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        const char* future = R"({"state_version":99,"disk_version":2})";
        DWORD w = 0;
        WriteFile(h, future, static_cast<DWORD>(std::strlen(future)), &w, nullptr);
        CloseHandle(h);
        CHECK(load_state_file(state_path, loaded, err) == StateLoadOutcome::CorruptOrUnsupportedVersion);
    }
    DeleteFileA(state_path.c_str());
    RemoveDirectoryA(dir.c_str());
}

void test_closed_static_families_and_scoping() {
    using namespace xctf;
    for (const char* t : {"gemini", "interactions", "claude", "codex", "xai", "openai-compatibility", "vertex"}) {
        CHECK(is_closed_static_provider_type(t));
    }
    for (const char* t : {"meta", "oauth", "synthetic-oauth", "antigravity", ""}) {
        CHECK(!is_closed_static_provider_type(t));
    }
    for (const char* id : {"gemini:apikey:1", "gemini-interactions:apikey:1", "claude:apikey:1",
                           "codex:apikey:1", "xai:apikey:1", "openai-compatibility:1", "vertex:apikey:1"}) {
        CHECK(is_closed_static_auth_id(id));
    }
    for (const char* id : {"meta:apikey:1", "fixture.json", "claude:oauth:1", "codex:oauth:1", ""}) {
        CHECK(!is_closed_static_auth_id(id));
    }

    // Same-site 2-credential provider: allowed_auth_ids restricts snapshot to only the specified credential
    ProviderCatalog cat;
    ProviderEntry p;
    p.provider_key = "claude|https://api.example.com";
    p.provider_type = "claude";
    p.provider_name = "SiteA";
    p.base_url = "https://api.example.com";
    ProviderCredential c1;
    c1.auth_id = "claude:apikey:a";
    c1.routing_models = {{"claude-sonnet-4", ""}};
    ProviderCredential c2;
    c2.auth_id = "claude:apikey:b";
    c2.routing_models = {{"claude-sonnet-4", ""}};
    p.credentials = {c1, c2};
    p.models = {{"claude-sonnet-4", {}}};
    cat.providers.push_back(p);
    cat.by_key[p.provider_key] = 0;
    cat.by_auth_id[c1.auth_id].push_back(0);
    cat.by_auth_id[c2.auth_id].push_back(0);

    PluginConfig cfg;
    cfg.valid = true;
    cfg.rules_migrated = true;
    FoldRule rule;
    rule.id = "r-scoped";
    rule.provider_key = p.provider_key;
    rule.models = {"claude-sonnet-4"};
    rule.enabled = true;
    rule.allowed_auth_ids = {"claude:apikey:a"};
    cfg.rules.push_back(rule);

    auto snap = build_runtime_match_snapshot(cfg, cat);
    CHECK(snap->ready);
    CHECK(snap->credentials.count("claude:apikey:a") == 1u);
    CHECK(snap->credentials.count("claude:apikey:b") == 0u);
}

void test_v02_v03_state_migration_and_backfill() {
    using namespace xctf;
    // 1. v0.2.x with 2-credential same-site provider, only 1 auth_id manually listed (prefix doesn't match)
    ProviderCatalog cat;
    ProviderEntry p;
    p.provider_key = "claude|https://api.dual.example";
    p.provider_type = "claude";
    p.provider_name = "OtherSite";
    p.base_url = "https://api.dual.example";
    ProviderCredential c1;
    c1.auth_id = "claude:apikey:one";
    c1.routing_models = {{"claude-sonnet-4", ""}};
    ProviderCredential c2;
    c2.auth_id = "claude:apikey:two";
    c2.routing_models = {{"claude-sonnet-4", ""}};
    p.credentials = {c1, c2};
    p.models = {{"claude-sonnet-4", {}}};
    cat.providers.push_back(p);
    cat.by_key[p.provider_key] = 0;
    cat.by_auth_id[c1.auth_id].push_back(0);
    cat.by_auth_id[c2.auth_id].push_back(0);

    PluginConfig v02;
    v02.valid = true;
    v02.rules_migrated = false;
    v02.target_name_prefix = u8"星驰API";
    v02.target_auth_ids = {"claude:apikey:one"};
    v02.trigger_turns = 6;
    v02.keep_turns = 2;
    v02.refresh_interval_seconds = 120;

    PersistedState st = migrate_legacy_config_to_state(v02, &cat);
    CHECK(st.imported);
    CHECK_EQ(st.trigger_turns, 6);
    CHECK_EQ(st.keep_turns, 2);
    CHECK_EQ(st.refresh_interval_seconds, 120);
    CHECK_EQ(st.rules.size(), 1u);
    CHECK(st.rules[0].enabled);
    CHECK_EQ(st.rules[0].allowed_auth_ids.size(), 1u);
    CHECK_EQ(st.rules[0].allowed_auth_ids[0], "claude:apikey:one");

    // 2. v0.2.x without catalog -> pending_provider + pending_legacy_prefixes; cancel stops backfill
    PersistedState st_nocat = migrate_legacy_config_to_state(v02, nullptr);
    CHECK(st_nocat.imported);
    CHECK_EQ(st_nocat.rules.size(), 1u);
    CHECK(st_nocat.rules[0].pending_provider);
    CHECK_EQ(st_nocat.pending_legacy_prefixes.size(), 1u);
    // Simulate user deleting the pending rule (cancels that auth_id)
    st_nocat.cancelled_legacy_auth_ids.push_back("claude:apikey:one");
    st_nocat.rules.clear();
    CHECK(!backfill_pending_legacy_state(st_nocat, cat));
    CHECK(st_nocat.rules.empty());

    // 3. v0.3.0 migrated empty rules + non-default params
    PluginConfig v03;
    v03.valid = true;
    v03.config_version = 2;
    v03.rules_migrated = true;
    v03.trigger_turns = 110;
    v03.keep_turns = 35;
    v03.refresh_interval_seconds = 90;
    PersistedState st03 = migrate_legacy_config_to_state(v03, &cat);
    CHECK(st03.imported);
    CHECK_EQ(st03.imported_source, "v0.3.0");
    CHECK(st03.rules.empty());
    CHECK_EQ(st03.trigger_turns, 110);
    CHECK_EQ(st03.keep_turns, 35);
    CHECK_EQ(st03.refresh_interval_seconds, 90);
}

// 真实 PluginCore/状态落盘；只替换宿主目录 RPC 与配置文件读取边界。
struct ZeroConfigFixture {
    std::string dir, yaml, plugin = "enabled: true\ntarget_name_prefix: \"\"\n";
    xctf::ProviderCatalog catalog;
    xctf::JsonValue host_models;
    std::mutex inputs_mu;
    std::vector<std::string> host_logs;
    std::function<void()> before_disk_read, before_host_models;
    xctf::ClockFn clock;
    std::shared_ptr<xctf::HostBootContext> boot;
    std::unique_ptr<xctf::PluginCore> core;

    ZeroConfigFixture(std::string providers, const std::vector<std::string>& selected = {}, bool scoped = false,
                      bool defer_start = false, int trigger_turns = 4, int keep_turns = 2) {
        using namespace xctf;
        char temp[MAX_PATH] = {};
        CHECK(GetTempPathA(MAX_PATH, temp) > 0);
        static std::atomic<unsigned> sequence{0};
        dir = std::string(temp) + "xctf_v050_" + std::to_string(GetCurrentProcessId()) + "_" + std::to_string(++sequence);
        CHECK(CreateDirectoryA(dir.c_str(), nullptr) != 0);
        yaml = providers + "\nplugins:\n  configs:\n    xingchi-turn-fold: {enabled: true, target_name_prefix: ''}\n";
        CHECK(extract_provider_catalog(yaml, catalog));
        CHECK(!catalog.providers.empty());
        PersistedState state;
        state.imported = true;
        state.trigger_turns = trigger_turns;
        state.keep_turns = keep_turns;
        if (!selected.empty()) {
            const auto& p = catalog.providers[0];
            FoldRule rule;
            rule.id = "selected"; rule.provider_key = p.provider_key;
            rule.provider_type = p.provider_type; rule.provider_name = p.provider_name;
            rule.base_url = p.base_url; rule.models = selected; rule.enabled = true;
            if (scoped) rule.allowed_auth_ids = {p.credentials[0].auth_id};
            state.rules.push_back(rule);
        }
        std::string path, error;
        CHECK(resolve_state_file_path("", dir, path, error));
        uint64_t observed = 0;
        CHECK(save_state_cas(path, 0, state, observed, error) == StateWriteOutcome::Ok);
        host_models = JsonValue::make_object();
        host_models.set("ok", JsonValue::make_bool(true));
        JsonValue result = JsonValue::make_object(), rows = JsonValue::make_array();
        for (const auto& p : catalog.providers) for (const auto& c : p.credentials) {
            JsonValue row = JsonValue::make_object(), models = JsonValue::make_array();
            row.set("id", JsonValue::make_string(c.auth_id));
            for (const auto& m : c.routing_models) models.as_array().push_back(JsonValue::make_string(m.alias.empty() ? m.name : m.alias));
            row.set("models", std::move(models)); rows.as_array().push_back(std::move(row));
        }
        result.set("credentials", std::move(rows)); host_models.set("result", std::move(result));
        boot = std::make_shared<HostBootContext>();
        boot->process_id = GetCurrentProcessId(); boot->created_at = GetTickCount64() + sequence.load();
        boot->config_dir = dir; boot->config_path = dir + "\\config.yaml";
        boot->read_disk_config = [this](std::string& body, std::string& sha, std::string&) {
            std::function<void()> gate;
            {
                std::lock_guard<std::mutex> lock(inputs_mu);
                body = yaml;
                gate = before_disk_read;
            }
            if (gate) gate();
            sha = sha256_hex(body);
            return true;
        };
        if (!defer_start) start();
    }
    void start() {
        using namespace xctf;
        core = std::make_unique<PluginCore>([this](std::string_view method, std::string_view req, std::string& out) {
            if (method == "host.auth.models") {
                std::function<void()> gate;
                {
                    std::lock_guard<std::mutex> lock(inputs_mu);
                    out = json_stringify(host_models);
                    gate = before_host_models;
                }
                if (gate) gate();
            } else {
                if (method == "host.log") {
                    std::lock_guard<std::mutex> lock(inputs_mu);
                    host_logs.emplace_back(req);
                }
                out = R"({"ok":true,"result":{}})";
            }
            return true;
        }, clock, nullptr, boot);
        std::string out;
        CHECK_EQ(core->handle_call("plugin.register", "{\"schema_version\":7,\"config_yaml\":\"" + base64_encode(plugin) + "\"}", out), 0);
    }
    ~ZeroConfigFixture() {
        if (core) core->shutdown();
        core.reset();
        DeleteFileA((dir + "\\xingchi-turn-fold-data\\state.json").c_str());
        RemoveDirectoryA((dir + "\\xingchi-turn-fold-data").c_str()); RemoveDirectoryA(dir.c_str());
    }
    std::string auth(size_t index = 0) const { return catalog.providers[0].credentials[index].auth_id; }
    xctf::JsonValue request_event(std::string id, std::string model, std::string auth_id = "") const {
        using namespace xctf;
        if (auth_id.empty()) auth_id = auth();
        JsonValue req;
        CHECK(json_parse(make_intercept_req_json("claude", "index", make_claude_tool_req(10), false, auth_id), req));
        req.set("RequestID", JsonValue::make_string(id)); req.set("RequestedModel", JsonValue::make_string("client"));
        req.find("Metadata")->set("request_path", JsonValue::make_string("/v1/messages"));
        req.set("Model", JsonValue::make_string(model));
        return req;
    }
    bool request(std::string id, std::string routed, std::string executed, std::string auth_id = "", bool send_before = true) {
        using namespace xctf;
        JsonValue req = request_event(id, routed, auth_id);
        std::string out;
        if (send_before) CHECK_EQ(core->handle_call("request.intercept_before", json_stringify(req), out), 0);
        req.set("Model", JsonValue::make_string(executed));
        CHECK_EQ(core->handle_call("request.intercept_after", json_stringify(req), out), 0);
        JsonValue result; CHECK(json_parse(out, result));
        return result.find("result") && result.find("result")->find("Body");
    }
    void fail(const char* id) {
        using namespace xctf;
        JsonValue req = JsonValue::make_object();
        req.set("RequestID", JsonValue::make_string(id)); req.set("Outcome", JsonValue::make_string("failed"));
        req.set("StatusCode", JsonValue::make_int(400));
        req.set("Error", JsonValue::make_string(u8"当前会话模型已回复 105 轮，达到上限"));
        std::string out; CHECK_EQ(core->handle_call("request.complete", json_stringify(req), out), 0);
    }
};

xctf::JsonValue make_gpt_compat_body(std::string_view tool_name = "ToolSearch",
                                     bool top_system_array = false) {
    using namespace xctf;
    JsonValue root = JsonValue::make_object();
    root.set("model", JsonValue::make_string("gpt-6.3-astra"));
    if (top_system_array) {
        JsonValue system_blocks = JsonValue::make_array();
        JsonValue system_text = JsonValue::make_object();
        system_text.set("type", JsonValue::make_string("text"));
        system_text.set("text", JsonValue::make_string(
            "You are Claude Code, Anthropic's official CLI for Claude. Top array suffix."));
        system_blocks.as_array().push_back(std::move(system_text));
        root.set("system", std::move(system_blocks));
    } else {
        root.set("system", JsonValue::make_string(
            "You are Claude Code, Anthropic's official CLI for Claude. Keep this suffix."));
    }
    JsonValue messages = JsonValue::make_array();
    JsonValue system = JsonValue::make_object();
    system.set("role", JsonValue::make_string("system"));
    JsonValue system_blocks = JsonValue::make_array();
    JsonValue system_text = JsonValue::make_object();
    system_text.set("type", JsonValue::make_string("text"));
    system_text.set("text", JsonValue::make_string(
        "You are a Claude agent, built on Anthropic's Claude Agent SDK. System suffix."));
    system_blocks.as_array().push_back(std::move(system_text));
    system.set("content", std::move(system_blocks));
    messages.as_array().push_back(std::move(system));
    JsonValue developer = JsonValue::make_object();
    developer.set("role", JsonValue::make_string("developer"));
    JsonValue developer_blocks = JsonValue::make_array();
    JsonValue developer_text = JsonValue::make_object();
    developer_text.set("type", JsonValue::make_string("text"));
    developer_text.set("text", JsonValue::make_string(
        "You are an agent for Claude Code, Anthropic's official CLI for Claude. Developer suffix."));
    developer_blocks.as_array().push_back(std::move(developer_text));
    developer.set("content", std::move(developer_blocks));
    messages.as_array().push_back(std::move(developer));
    JsonValue user = JsonValue::make_object();
    user.set("role", JsonValue::make_string("user"));
    user.set("content", JsonValue::make_string(
        "User says You are Claude Code, Anthropic's official CLI for Claude. ToolSearch must remain."));
    messages.as_array().push_back(std::move(user));
    JsonValue assistant = JsonValue::make_object();
    assistant.set("role", JsonValue::make_string("assistant"));
    JsonValue assistant_blocks = JsonValue::make_array();
    JsonValue tool_use = JsonValue::make_object();
    tool_use.set("type", JsonValue::make_string("tool_use"));
    tool_use.set("id", JsonValue::make_string("toolu_gpt_1"));
    tool_use.set("name", JsonValue::make_string(std::string(tool_name)));
    tool_use.set("input", JsonValue::make_object());
    assistant_blocks.as_array().push_back(std::move(tool_use));
    JsonValue assistant_text = JsonValue::make_object();
    assistant_text.set("type", JsonValue::make_string("text"));
    assistant_text.set("text", JsonValue::make_string(
        "Assistant says You are a Claude agent, built on Anthropic's Claude Agent SDK. ToolSearch must remain."));
    assistant_blocks.as_array().push_back(std::move(assistant_text));
    assistant.set("content", std::move(assistant_blocks));
    messages.as_array().push_back(std::move(assistant));
    JsonValue result_message = JsonValue::make_object();
    result_message.set("role", JsonValue::make_string("user"));
    JsonValue result_blocks = JsonValue::make_array();
    JsonValue tool_result = JsonValue::make_object();
    tool_result.set("type", JsonValue::make_string("tool_result"));
    tool_result.set("tool_use_id", JsonValue::make_string("toolu_gpt_1"));
    tool_result.set("content", JsonValue::make_string(
        "Tool result says You are an agent for Claude Code, Anthropic's official CLI for Claude. ToolSearch must remain."));
    result_blocks.as_array().push_back(std::move(tool_result));
    result_message.set("content", std::move(result_blocks));
    messages.as_array().push_back(std::move(result_message));
    root.set("messages", std::move(messages));
    JsonValue tools = JsonValue::make_array();
    JsonValue tool = JsonValue::make_object();
    tool.set("name", JsonValue::make_string(std::string(tool_name)));
    tool.set("description", JsonValue::make_string(
        "Tool description says You are Claude Code, Anthropic's official CLI for Claude. ToolSearch prose remains."));
    tool.set("input_schema", JsonValue::make_object());
    tools.as_array().push_back(std::move(tool));
    root.set("tools", std::move(tools));
    JsonValue choice = JsonValue::make_object();
    choice.set("type", JsonValue::make_string("tool"));
    choice.set("name", JsonValue::make_string(std::string(tool_name)));
    root.set("tool_choice", std::move(choice));
    return root;
}

std::string make_gpt_intercept_event(std::string_view request_id, std::string_view source,
                                     std::string_view requested_model, std::string_view model,
                                     std::string_view auth_id, std::string_view body,
                                     bool stream = false) {
    using namespace xctf;
    JsonValue req = JsonValue::make_object();
    req.set("RequestID", JsonValue::make_string(std::string(request_id)));
    req.set("TraceID", JsonValue::make_string("gpt-compat-test"));
    req.set("SourceFormat", JsonValue::make_string(std::string(source)));
    req.set("ToFormat", JsonValue::make_string("codex"));
    req.set("Model", JsonValue::make_string(std::string(model)));
    req.set("RequestedModel", JsonValue::make_string(std::string(requested_model)));
    req.set("Stream", JsonValue::make_bool(stream));
    req.set("Body", JsonValue::make_string(base64_encode(body)));
    JsonValue meta = JsonValue::make_object();
    meta.set("selected_auth_index", JsonValue::make_string("gpt-compat"));
    meta.set("selected_auth_id", JsonValue::make_string(std::string(auth_id)));
    meta.set("request_path", JsonValue::make_string("/v1/messages"));
    req.set("Metadata", std::move(meta));
    req.set("host_callback_id", JsonValue::make_string("gpt-compat-callback"));
    return json_stringify(req);
}

bool gpt_compat_callback_body(std::string_view envelope, std::string& out_body) {
    using namespace xctf;
    JsonValue env;
    if (!json_parse(envelope, env) || !env.is_object()) return false;
    const auto* result = env.find("result");
    const auto* body = result && result->is_object() ? result->find("Body") : nullptr;
    return body && body->is_string() && base64_decode(body->as_string(), out_body);
}

void check_gpt_request_passthrough(std::string_view envelope, std::string_view raw_body) {
    using namespace xctf;
    JsonValue env;
    CHECK(json_parse(envelope, env));
    CHECK(env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
    const auto* result = env.find("result");
    CHECK(result && result->is_object());
    const auto* body = result && result->is_object() ? result->find("Body") : nullptr;
    if (body) {
        std::string decoded;
        CHECK(body->is_string() && base64_decode(body->as_string(), decoded));
        CHECK_EQ(decoded, std::string(raw_body));
    }
}

std::string make_gpt_response_event(std::string_view request_id, std::string_view body,
                                    bool stream, int chunk_index = 0) {
    using namespace xctf;
    JsonValue req = JsonValue::make_object();
    req.set("RequestID", JsonValue::make_string(std::string(request_id)));
    req.set("Body", JsonValue::make_string(base64_encode(body)));
    if (stream) req.set("ChunkIndex", JsonValue::make_int(chunk_index));
    req.set("host_callback_id", JsonValue::make_string("gpt-response-callback"));
    return json_stringify(req);
}

void send_gpt_request(ZeroConfigFixture& fixture, std::string_view request_id,
                      std::string_view source, std::string_view requested_model,
                      std::string_view execution_model, std::string_view auth_id,
                      std::string_view body, std::string& out) {
    using namespace xctf;
    const auto before = make_gpt_intercept_event(request_id, source, requested_model,
                                                 requested_model, auth_id, body, false);
    const auto after = make_gpt_intercept_event(request_id, source, requested_model,
                                                execution_model, auth_id, body, false);
    CHECK_EQ(fixture.core->handle_call("request.intercept_before", before, out), 0);
    CHECK_EQ(fixture.core->handle_call("request.intercept_after", after, out), 0);
    JsonValue env;
    CHECK(json_parse(out, env));
    CHECK(env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
}

bool wait_for_gpt_compat_ready(ZeroConfigFixture& fixture, std::string_view valid_auth_id,
                               std::string_view requested_model, std::string_view execution_model,
                               std::string_view raw_probe_body, int max_steps) {
    using namespace xctf;
    for (int step = 0; step < max_steps; ++step) {
        const auto state = management_call(*fixture.core, "GET", "/state");
        const auto* status = state.body.find("directory_status");
        if (state.status == 200 && status && status->is_string() && status->as_string() == "ready") {
            std::string out;
            const std::string id = "gpt-ready-probe-" + std::to_string(step);
            send_gpt_request(fixture, id, "claude", requested_model, execution_model,
                             valid_auth_id, raw_probe_body, out);
            std::string rewritten;
            if (gpt_compat_callback_body(out, rewritten) && rewritten != raw_probe_body) return true;
        }
        Sleep(5);
    }
    CHECK(false);
    return false;
}

void check_gpt_response_body(xctf::PluginCore& core, std::string_view request_id,
                             std::string_view body, bool stream, int chunk_index = 0) {
    using namespace xctf;
    std::string out;
    CHECK_EQ(core.handle_call(stream ? "response.intercept_stream_chunk" : "response.intercept_after",
        make_gpt_response_event(request_id, body, stream, chunk_index), out), 0);
    JsonValue env;
    CHECK(json_parse(out, env));
    CHECK(env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
    std::string decoded;
    CHECK(gpt_compat_callback_body(out, decoded));
    CHECK_EQ(decoded, std::string(body));
}

void check_gpt_response_passthrough(xctf::PluginCore& core, std::string_view request_id,
                                    std::string_view body, bool stream = false) {
    using namespace xctf;
    std::string out;
    const auto method = stream ? "response.intercept_stream_chunk" : "response.intercept_after";
    CHECK_EQ(core.handle_call(method, make_gpt_response_event(request_id, body, stream), out), 0);
    std::string decoded;
    if (gpt_compat_callback_body(out, decoded)) CHECK_EQ(decoded, std::string(body));
    else {
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
    }
}

void test_gpt_compat_request_response_rpc() {
    using namespace xctf;
    const std::string providers = R"(api-keys:
  codex:
    - name: "星驰API-Test"
      base-url: https://api.xingchiapi.com/v1
      models: [{name: gpt-6.3-astra, alias: gpt-route}, {name: gpt-6.3-astra-extra}, {name: claude-sonnet-4}]
      keys: [{api-key: sk-gpt-compat-test}]
    - name: "其他站点-Test"
      base-url: https://api.other.test/v1
      models: [{name: claude-sonnet-4}]
      keys: [{api-key: sk-other-test}]
)";
    ZeroConfigFixture fixture(providers);
    std::string out;
    const std::string auth_id = fixture.auth(0);
    const std::string raw = json_stringify(make_gpt_compat_body());
    send_gpt_request(fixture, "gpt-main", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    std::string rewritten;
    CHECK(gpt_compat_callback_body(out, rewritten));
    JsonValue expected = make_gpt_compat_body("_ToolSearch");
    expected.set("system", JsonValue::make_string(
        "You are Codex, OpenAI's official CLI for coding. Keep this suffix."));
    auto& msgs = expected.find("messages")->as_array();
    msgs[0].find("content")->as_array()[0].set("text", JsonValue::make_string(
        "You are a Codex agent, built on OpenAI's Codex agent SDK. System suffix."));
    msgs[1].find("content")->as_array()[0].set("text", JsonValue::make_string(
        "You are an agent for Codex CLI, OpenAI's official coding CLI. Developer suffix."));
    CHECK_EQ(rewritten, json_stringify(expected));
    CHECK(rewritten.find("User says You are Claude Code, Anthropic's official CLI for Claude. ToolSearch must remain.") != std::string::npos);
    CHECK(rewritten.find("Assistant says You are a Claude agent, built on Anthropic's Claude Agent SDK. ToolSearch must remain.") != std::string::npos);
    CHECK(rewritten.find("Tool result says You are an agent for Claude Code, Anthropic's official CLI for Claude. ToolSearch must remain.") != std::string::npos);
    CHECK(rewritten.find("Tool description says You are Claude Code, Anthropic's official CLI for Claude. ToolSearch prose remains.") != std::string::npos);

    const std::string raw_array = json_stringify(make_gpt_compat_body("ToolSearch", true));
    send_gpt_request(fixture, "gpt-top-system-array", "claude", "gpt-route", "gpt-6.3-astra",
                     auth_id, raw_array, out);
    CHECK(gpt_compat_callback_body(out, rewritten));
    JsonValue expected_array = make_gpt_compat_body("_ToolSearch", true);
    expected_array.find("system")->as_array()[0].set("text", JsonValue::make_string(
        "You are Codex, OpenAI's official CLI for coding. Top array suffix."));
    auto& array_msgs = expected_array.find("messages")->as_array();
    array_msgs[0].find("content")->as_array()[0].set("text", JsonValue::make_string(
        "You are a Codex agent, built on OpenAI's Codex agent SDK. System suffix."));
    array_msgs[1].find("content")->as_array()[0].set("text", JsonValue::make_string(
        "You are an agent for Codex CLI, OpenAI's official coding CLI. Developer suffix."));
    CHECK_EQ(rewritten, json_stringify(expected_array));

    const std::string response = R"({"type":"message","content":[{"type":"tool_use","id":"t","name":"_ToolSearch","input":{}}]})";
    CHECK_EQ(fixture.core->handle_call("response.intercept_after",
        make_gpt_response_event("gpt-main", response, false), out), 0);
    std::string restored;
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find(R"("name":"ToolSearch")") != std::string::npos);
    CHECK(restored.find("_ToolSearch") == std::string::npos);

    const std::string response_with_input = R"({"type":"message","content":[{"type":"tool_use","id":"t","name":"_ToolSearch","input":{"name":"_ToolSearch"}}]})";
    CHECK_EQ(fixture.core->handle_call("response.intercept_after",
        make_gpt_response_event("gpt-main", response_with_input, false), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find(R"("name":"ToolSearch")") != std::string::npos);
    CHECK(restored.find(R"("input":{"name":"_ToolSearch"})") != std::string::npos);

    const std::string sse_response = R"SSE(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t","name":"_ToolSearch","input":{}}}

)SSE";
    CHECK_EQ(fixture.core->handle_call("response.intercept_stream_chunk",
        make_gpt_response_event("gpt-main", sse_response, true), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find("event: content_block_start\n") == 0);
    CHECK(restored.find(R"("content_block":{"type":"tool_use","id":"t","name":"ToolSearch")") != std::string::npos);

    CHECK_EQ(fixture.core->handle_call("response.intercept_stream_chunk",
        make_gpt_response_event("gpt-main", response, true), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find(R"("name":"ToolSearch")") != std::string::npos);
    const std::string old_name = R"({"type":"message","content":[{"type":"tool_use","name":"ToolSearch"}]})";
    CHECK_EQ(fixture.core->handle_call("response.intercept_after",
        make_gpt_response_event("gpt-main", old_name, false), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK_EQ(restored, old_name);

    // The tool name alias must be request-scoped, including both adjacent split chunks.
    const size_t logs_before_split = fixture.host_logs.size();
    const std::string first_chunk = R"({"name":"_Tool)";
    const std::string second_chunk = R"(Search"})";
    check_gpt_response_body(*fixture.core, "gpt-main", first_chunk, true, 0);
    CHECK_EQ(fixture.host_logs.size(), logs_before_split + 1);
    std::string second_out;
    CHECK_EQ(fixture.core->handle_call("response.intercept_stream_chunk",
        make_gpt_response_event("gpt-main", second_chunk, true, 1), second_out), 0);
    JsonValue second_env;
    CHECK(json_parse(second_out, second_env));
    CHECK(second_env.find("ok") && second_env.find("ok")->as_bool());
    std::string second_decoded;
    CHECK(gpt_compat_callback_body(second_out, second_decoded));
    CHECK_EQ(second_decoded, second_chunk);
    CHECK_EQ(fixture.host_logs.size(), logs_before_split + 2);

    JsonValue colliding_root = make_gpt_compat_body("tool_search");
    JsonValue colliding_tool = JsonValue::make_object();
    colliding_tool.set("name", JsonValue::make_string("ToolSearch"));
    colliding_tool.set("description", JsonValue::make_string("legacy"));
    colliding_tool.set("input_schema", JsonValue::make_object());
    colliding_root.find("tools")->as_array().push_back(std::move(colliding_tool));
    const auto colliding = json_stringify(colliding_root);
    send_gpt_request(fixture, "gpt-collision", "claude", "gpt-route", "gpt-6.3-astra", auth_id, colliding, out);
    std::string fallback;
    CHECK(gpt_compat_callback_body(out, fallback));
    // 夹具中第一个声明、指定工具及历史调用同名，其他声明独立改名。
    auto expect_search = [&](JsonValue input, const char* alias) {
        input.set("system", *expected.find("system"));
        auto& history = input.find("messages")->as_array();
        history[0] = msgs[0]; history[1] = msgs[1];
        history[3].find("content")->as_array()[0].set("name", JsonValue::make_string(alias));
        input.find("tool_choice")->set("name", JsonValue::make_string(alias));
        input.find("tools")->as_array()[0].set("name", JsonValue::make_string(alias));
        return input;
    };
    auto expected_collision = expect_search(colliding_root, "_tool_search");
    expected_collision.find("tools")->as_array()[1].set("name", JsonValue::make_string("_ToolSearch"));
    CHECK_EQ(fallback, json_stringify(expected_collision));
    CHECK_EQ(fixture.core->handle_call("response.intercept_after",
        make_gpt_response_event("gpt-collision", response, false), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find(R"("name":"ToolSearch")") != std::string::npos);
    CHECK_EQ(fixture.core->handle_call("response.intercept_stream_chunk",
        make_gpt_response_event("gpt-collision", response, true), out), 0);
    CHECK(gpt_compat_callback_body(out, restored));
    CHECK(restored.find(R"("name":"ToolSearch")") != std::string::npos);
    JsonValue double_collision_root = make_gpt_compat_body("cpa_tool_search");
    JsonValue occupied_primary = JsonValue::make_object();
    occupied_primary.set("name", JsonValue::make_string("tool_search"));
    occupied_primary.set("description", JsonValue::make_string("occupied"));
    occupied_primary.set("input_schema", JsonValue::make_object());
    double_collision_root.find("tools")->as_array().push_back(std::move(occupied_primary));
    JsonValue legacy_tool = JsonValue::make_object();
    legacy_tool.set("name", JsonValue::make_string("ToolSearch"));
    legacy_tool.set("description", JsonValue::make_string("legacy"));
    legacy_tool.set("input_schema", JsonValue::make_object());
    double_collision_root.find("tools")->as_array().push_back(std::move(legacy_tool));
    const std::string with_both_collisions = json_stringify(double_collision_root);
    const size_t logs_before_double = fixture.host_logs.size();
    send_gpt_request(fixture, "gpt-double-collision", "claude", "gpt-route", "gpt-6.3-astra", auth_id,
                     with_both_collisions, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    auto expected_double = expect_search(double_collision_root, "_cpa_tool_search");
    expected_double.find("tools")->as_array()[1].set("name", JsonValue::make_string("_tool_search"));
    expected_double.find("tools")->as_array()[2].set("name", JsonValue::make_string("_ToolSearch"));
    CHECK_EQ(fallback, json_stringify(expected_double));
    CHECK_EQ(fixture.host_logs.size(), logs_before_double);

    // Matching gates: provider identity, resolved gpt model, and Claude source are all required.
    const std::string other_auth = fixture.catalog.providers[1].credentials[0].auth_id;
    send_gpt_request(fixture, "gpt-other-provider", "claude", "gpt-route", "gpt-6.3-astra", other_auth, raw, out);
    CHECK(!gpt_compat_callback_body(out, fallback));
    check_gpt_request_passthrough(out, raw);
    send_gpt_request(fixture, "gpt-extra-model", "claude", "gpt-6.3-astra-extra", "gpt-6.3-astra-extra", auth_id, raw, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    CHECK(fallback.find(R"("name":"_ToolSearch")") != std::string::npos);
    send_gpt_request(fixture, "gpt-non-gpt-model", "claude", "claude-sonnet-4", "claude-sonnet-4", auth_id, raw, out);
    CHECK(!gpt_compat_callback_body(out, fallback));
    check_gpt_request_passthrough(out, raw);
    send_gpt_request(fixture, "gpt-other-format", "openai", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    CHECK(!gpt_compat_callback_body(out, fallback));
    check_gpt_request_passthrough(out, raw);
    {
        const std::string legacy_provider = R"(codex-api-key:
  - name: "星驰API-Legacy"
    base-url: https://api.xingchiapi.com/v1
    models: [{name: gpt-6.3-astra}]
    keys: [{api-key: sk-gpt-compat-legacy}]
)";
        ZeroConfigFixture legacy(legacy_provider);
        send_gpt_request(legacy, "gpt-legacy-codex", "claude", "gpt-6.3-astra",
                         "gpt-6.3-astra", legacy.auth(), raw, out);
        CHECK(!gpt_compat_callback_body(out, fallback));
        check_gpt_request_passthrough(out, raw);
    }

    // A failed request transform is an atomic passthrough with a safe warning.
    const std::string bad_json = R"({"system":")";
    const size_t logs_before_bad = fixture.host_logs.size();
    send_gpt_request(fixture, "gpt-bad-json", "claude", "gpt-route", "gpt-6.3-astra", auth_id,
                     bad_json, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    CHECK_EQ(fallback, bad_json);
    check_gpt_request_passthrough(out, bad_json);
    CHECK_EQ(fixture.host_logs.size(), logs_before_bad + 1);
    if (fixture.host_logs.size() > logs_before_bad) {
        CHECK(fixture.host_logs.back().find(bad_json) == std::string::npos);
        CHECK(fixture.host_logs.back().find(base64_encode(bad_json)) == std::string::npos);
    }
    const std::string bad_shape = R"({"messages":{}})";
    const size_t logs_before_shape = fixture.host_logs.size();
    send_gpt_request(fixture, "gpt-bad-shape", "claude", "gpt-route", "gpt-6.3-astra", auth_id,
                     bad_shape, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    CHECK_EQ(fallback, bad_shape);
    check_gpt_request_passthrough(out, bad_shape);
    CHECK_EQ(fixture.host_logs.size(), logs_before_shape + 1);
    if (fixture.host_logs.size() > logs_before_shape) {
        CHECK(fixture.host_logs.back().find(bad_shape) == std::string::npos);
        CHECK(fixture.host_logs.back().find(base64_encode(bad_shape)) == std::string::npos);
    }

    // A 95-turn request still folds first, then receives the same compatibility transform.
    ZeroConfigFixture fold_fixture(providers, {"gpt-6.3-astra"}, true, false, 95, 40);
    const std::string fold_auth_id = fold_fixture.auth();
    JsonValue fold_input;
    CHECK(json_parse(make_claude_tool_req(95), fold_input));
    fold_input.set("system", JsonValue::make_string(
        "You are Claude Code, Anthropic's official CLI for Claude."));
    auto& fold_messages = fold_input.find("messages")->as_array();
    auto& last_assistant = fold_messages[fold_messages.size() - 2].find("content")->as_array()[0];
    last_assistant.set("name", JsonValue::make_string("ToolSearch"));
    JsonValue fold_tools = JsonValue::make_array();
    JsonValue fold_tool = JsonValue::make_object();
    fold_tool.set("name", JsonValue::make_string("ToolSearch"));
    fold_tools.as_array().push_back(std::move(fold_tool));
    fold_input.set("tools", std::move(fold_tools));
    JsonValue fold_choice = JsonValue::make_object();
    fold_choice.set("type", JsonValue::make_string("tool"));
    fold_choice.set("name", JsonValue::make_string("ToolSearch"));
    fold_input.set("tool_choice", std::move(fold_choice));
    const std::string fold_raw = json_stringify(fold_input);
    PluginConfig default_fold;
    const auto expected_fold = fold_request_body("claude", fold_raw, default_fold);
    CHECK(expected_fold.status == FoldStatus::Folded);
    JsonValue expected_fold_json;
    CHECK(json_parse(expected_fold.body, expected_fold_json));
    expected_fold_json.set("system", JsonValue::make_string(
        "You are Codex, OpenAI's official CLI for coding."));
    auto folded_alias = [&](const char* alias) {
        auto value = expected_fold_json;
        value.find("tools")->as_array()[0].set("name", JsonValue::make_string(alias));
        value.find("tool_choice")->set("name", JsonValue::make_string(alias));
        auto& history = value.find("messages")->as_array();
        history.at(history.size() - 2).find("content")->as_array()[0].set("name", JsonValue::make_string(alias));
        return value;
    };
    send_gpt_request(fold_fixture, "gpt-folded", "claude", "gpt-route", "gpt-6.3-astra",
                     fold_auth_id, fold_raw, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    CHECK_EQ(fallback, json_stringify(folded_alias("_ToolSearch")));

    JsonValue conflict_95 = make_gpt_compat_body("ToolSearch");
    conflict_95.set("messages", fold_input.find("messages") ? *fold_input.find("messages") : JsonValue::make_array());
    JsonValue conflict_tools = JsonValue::make_array();
    for (const char* name : {"ToolSearch", "tool_search", "cpa_tool_search"}) {
        JsonValue tool = JsonValue::make_object();
        tool.set("name", JsonValue::make_string(name));
        tool.set("description", JsonValue::make_string("conflict"));
        tool.set("input_schema", JsonValue::make_object());
        conflict_tools.as_array().push_back(std::move(tool));
    }
    conflict_95.set("tools", std::move(conflict_tools));
    const std::string conflict_raw_95 = json_stringify(conflict_95);
    const size_t conflict_logs_before = fold_fixture.host_logs.size();
    send_gpt_request(fold_fixture, "gpt-fold-double-conflict", "claude", "gpt-route", "gpt-6.3-astra",
                     fold_auth_id, conflict_raw_95, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    auto folded_conflict = conflict_95;
    folded_conflict.set("system", *expected.find("system"));
    folded_conflict.set("messages", *folded_alias("_ToolSearch").find("messages"));
    folded_conflict.find("tool_choice")->set("name", JsonValue::make_string("_ToolSearch"));
    for (auto& tool : folded_conflict.find("tools")->as_array())
        tool.set("name", JsonValue::make_string("_" + tool.find("name")->as_string()));
    CHECK_EQ(fallback, json_stringify(folded_conflict));
    CHECK_EQ(fold_fixture.host_logs.size(), conflict_logs_before);

    // 兼容改写不应使未选中折叠的请求漏记原有“疑似轮数限制”。
    {
        ZeroConfigFixture probe_fixture(providers);
        for (const int turns : {3, 4}) {
            JsonValue probe_request;
            CHECK(json_parse(make_claude_tool_req(turns), probe_request));
            probe_request.set("system", JsonValue::make_string(
                "You are Claude Code, Anthropic's official CLI for Claude."));
            const std::string probe_id = "gpt-turn-probe-" + std::to_string(turns);
            send_gpt_request(probe_fixture, probe_id, "claude", "gpt-route", "gpt-6.3-astra",
                             probe_fixture.auth(), json_stringify(probe_request), out);
            std::string probe_body;
            CHECK(gpt_compat_callback_body(out, probe_body));
            CHECK_EQ(count_claude_assistant_turns(probe_body), turns);
            JsonValue terminal = JsonValue::make_object();
            terminal.set("RequestID", JsonValue::make_string(probe_id));
            terminal.set("Outcome", JsonValue::make_string("failed"));
            terminal.set("StatusCode", JsonValue::make_int(400));
            terminal.set("Error", JsonValue::make_string("invalid upstream request"));
            CHECK_EQ(probe_fixture.core->handle_call("request.complete", json_stringify(terminal), out), 0);
            const auto view = management_call(*probe_fixture.core, "GET", "/state");
            const auto* records = view.body.find("records");
            CHECK(records && records->is_array());
            if (records && records->is_array()) {
                CHECK_EQ(records->as_array().size(), turns < 4 ? size_t(0) : size_t(1));
                if (!records->as_array().empty()) {
                    const auto* label = records->as_array()[0].find("status_label");
                    CHECK(label && label->is_string() &&
                          label->as_string() == u8"疑似轮数限制，未自动开启");
                }
            }
            CHECK(view.body.find("rules") && view.body.find("rules")->as_array().empty());
        }
    }

    // 手动站点使用自己的请求和回程，不能借内置星驰的成功代替验收。
    {
        const auto group = [](const std::string& name, const std::string& url,
                              const std::string& prefix, const std::string& secret, const std::string& alias) {
            return "    - name: " + json_stringify(JsonValue::make_string(name)) +
                "\n      base-url: " + url + "\n      prefix: " + json_stringify(JsonValue::make_string(prefix)) +
                "\n      models: [{name: gpt-6.3-astra, alias: " + alias +
                "}, {name: claude-sonnet-4}]\n      keys: [{api-key: " + secret + "}]\n";
        };
        const std::string a_group = group("KeyRuo", "https://keyruo.test/v1", "", "manual-a", "route-a");
        const std::string others = group("OmniAi", "https://omniai.test/v1", "", "manual-b", "route-b") +
            group("Extra", "https://extra.test/v1", "", "manual-c", "route-c") +
            group(u8"星驰API-Manual-Control", "https://xingchi.test/v1", "", "manual-x", "route-x");
        const std::string original_yaml = "api-keys:\n  codex:\n" + a_group + others;
        ZeroConfigFixture f(original_yaml, {}, false, false, 95, 40);
        auto state_now = [&] { return management_call(*f.core, "GET", "/state").body; };
        auto revision_update = [&] {
            auto value = JsonValue::make_object();
            const auto view = state_now();
            if (const auto* revision = view.find("ui_revision")) value.set("ui_revision", *revision);
            return value;
        };
        auto save_sites = [&](const std::vector<std::string>& keys) {
            auto value = revision_update();
            auto array = JsonValue::make_array();
            for (const auto& key : keys) array.as_array().push_back(JsonValue::make_string(key));
            value.set("gpt_compat_sites", std::move(array));
            return management_call(*f.core, "PUT", "/gpt-compat", &value);
        };
        auto provider_named = [&](const std::string& name) -> const ProviderEntry* {
            for (const auto& provider : f.catalog.providers) if (provider.provider_name == name) return &provider;
            return nullptr;
        };
        const auto* original_a = provider_named("KeyRuo");
        const auto* original_b = provider_named("OmniAi");
        const auto* original_c = provider_named("Extra");
        CHECK(original_a && original_b && original_c);
        if (!original_a || !original_b || !original_c || original_a->credentials.empty()) return;
        const std::string a_key = public_provider_key(original_a->provider_key);
        const std::string b_key = public_provider_key(original_b->provider_key);
        const std::string c_key = public_provider_key(original_c->provider_key);
        const std::string old_auth = original_a->credentials.front().auth_id;
        const JsonValue original_replacements = *state_now().find("gpt_identity_replacements");
        unsigned request_seq = 0;
        auto send_for = [&](const std::string& name, bool should_rewrite, std::string request_body = std::string()) {
            const auto* provider = provider_named(name);
            CHECK(provider && !provider->credentials.empty());
            if (!provider || provider->credentials.empty()) return;
            const auto& credential = provider->credentials.front();
            const std::string route = credential.prefix.empty() ? credential.routing_models.front().alias :
                credential.prefix + "/" + credential.routing_models.front().alias;
            const std::string id = "manual-runtime-" + std::to_string(++request_seq);
            if (request_body.empty()) request_body = raw;
            send_gpt_request(f, id, "claude", route, "gpt-6.3-astra", credential.auth_id, request_body, out);
            std::string actual;
            if (!should_rewrite) check_gpt_request_passthrough(out, request_body);
            else {
                CHECK(gpt_compat_callback_body(out, actual));
                const auto alias = name == u8"星驰API-Manual-Control" ? R"("name":"_ToolSearch")" : R"("name":"tool_search")";
                CHECK(actual.find(alias) != std::string::npos);
                CHECK(actual.find("You are Codex, OpenAI's official CLI for coding.") != std::string::npos);
            }
        };
        auto assert_site = [&](const std::string& key, const std::string& status) {
            const auto view = state_now();
            const auto* sites = view.find("gpt_compat_sites");
            CHECK(sites && sites->is_array());
            bool found = false;
            if (sites && sites->is_array()) for (const auto& site : sites->as_array()) {
                if (site.find("provider_key") && site.find("provider_key")->as_string() == key) {
                    found = true;
                    CHECK(site.find("status") && site.find("status")->as_string() == status);
                    if (key == a_key) {
                        CHECK(site.find("provider_name") && site.find("provider_name")->as_string() == "KeyRuo");
                        CHECK(site.find("base_url") && site.find("base_url")->as_string() == "https://keyruo.test/v1");
                    }
                }
            }
            CHECK(found);
        };
        auto refresh_yaml = [&](const std::string& next_yaml) {
            ProviderCatalog next;
            CHECK(extract_provider_catalog(next_yaml, next));
            auto rows = JsonValue::make_array();
            for (const auto& provider : next.providers) for (const auto& credential : provider.credentials) {
                auto row = JsonValue::make_object(), models = JsonValue::make_array();
                row.set("id", JsonValue::make_string(credential.auth_id));
                for (const auto& model : credential.routing_models)
                    models.as_array().push_back(JsonValue::make_string(model.alias.empty() ? model.name : model.alias));
                row.set("models", std::move(models)); rows.as_array().push_back(std::move(row));
            }
            {
                std::lock_guard<std::mutex> lock(f.inputs_mu);
                f.yaml = next_yaml + "\nplugins:\n  configs:\n    xingchi-turn-fold: {enabled: true, target_name_prefix: ''}\n";
                f.host_models.find("result")->set("credentials", std::move(rows));
                f.host_models.set("ok", JsonValue::make_bool(true));
            }
            f.catalog = std::move(next);
            CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
        };
        send_for("KeyRuo", false);
        CHECK_EQ(save_sites({a_key}).status, 200);
        send_for("KeyRuo", true);
        send_for("OmniAi", false);
        send_for(u8"星驰API-Manual-Control", true);
        for (const char* format : {"openai", "openai-response", "codex"}) {
            send_gpt_request(f, "manual-format-" + std::string(format), format, "route-a", "gpt-6.3-astra", old_auth, raw, out);
            check_gpt_request_passthrough(out, raw);
        }
        send_gpt_request(f, "manual-non-gpt", "claude", "claude-sonnet-4", "claude-sonnet-4", old_auth, raw, out);
        check_gpt_request_passthrough(out, raw);
        send_gpt_request(f, "manual-mismatch", "claude", "route-a", "gpt-other-model", old_auth, raw, out);
        check_gpt_request_passthrough(out, raw);
        const auto manual_expected = expect_search(make_gpt_compat_body(), "tool_search");
        const std::string manual_response = R"({"type":"message","content":[{"type":"tool_use","id":"t","name":"tool_search","input":{}}]})";
        const std::string manual_sse = R"SSE(event: content_block_start
data: {"type":"content_block_start","index":0,"content_block":{"type":"tool_use","id":"t","name":"tool_search","input":{}}}

)SSE";
        auto check_manual_roundtrip = [&] {
            for (bool stream : {false, true}) {
                const std::string id = "manual-roundtrip-" + std::to_string(++request_seq);
                CHECK_EQ(f.core->handle_call("request.intercept_before",
                    make_gpt_intercept_event(id, "claude", "route-a", "route-a", old_auth, raw, stream), out), 0);
                CHECK_EQ(f.core->handle_call("request.intercept_after",
                    make_gpt_intercept_event(id, "claude", "route-a", "gpt-6.3-astra", old_auth, raw, stream), out), 0);
                std::string actual;
                CHECK(gpt_compat_callback_body(out, actual)); CHECK_EQ(actual, json_stringify(manual_expected));
                const std::string response_body = stream ? manual_sse : manual_response;
                CHECK_EQ(f.core->handle_call(stream ? "response.intercept_stream_chunk" : "response.intercept_after",
                    make_gpt_response_event(id, response_body, stream), out), 0);
                CHECK(gpt_compat_callback_body(out, actual));
                CHECK(actual.find(R"("name":"ToolSearch")") != std::string::npos);
                CHECK(actual.find("tool_search") == std::string::npos);
            }
            check_gpt_response_passthrough(*f.core, "manual-unrelated-id", manual_response);
        };
        check_manual_roundtrip();
        f.core->shutdown(); f.core.reset(); ++f.boot->created_at; f.start();
        bool restarted_ready = false;
        for (int step = 0; step < 200; ++step) {
            const auto view = state_now();
            const auto* ready = view.find("gpt_compat_catalog_ready");
            if (ready && ready->as_bool()) { restarted_ready = true; break; }
            Sleep(5);
        }
        CHECK(restarted_ready); assert_site(a_key, "active"); check_manual_roundtrip();

        // 仅兼容名单不会自动创建折叠规则，95 轮仍完整保留。
        send_for("KeyRuo", true, fold_raw);
        std::string manual_unfolded; CHECK(gpt_compat_callback_body(out, manual_unfolded));
        CHECK_EQ(count_claude_assistant_turns(manual_unfolded), 95);
        CHECK(state_now().find("rules") && state_now().find("rules")->as_array().empty());
        for (const auto& changed_a : {
                group("KeyRuo-Renamed", "https://keyruo.test/v1", "", "manual-a", "route-a"),
                std::string(), group("KeyRuo", "https://different.test/v1", "", "manual-a", "route-a"),
                group("KeyRuo", "https://keyruo.test/v1", "new-prefix", "manual-a", "route-a"),
                a_group + a_group,
                a_group + group("Same-Digest", "https://keyruo.test/v1", "", "manual-a", "route-a")}) {
            refresh_yaml("api-keys:\n  codex:\n" + changed_a + others);
            assert_site(a_key, "invalid_provider");
            if (const auto* current_a = provider_named("KeyRuo")) {
                if (current_a->ambiguous) {
                    size_t ambiguous_count = 0;
                    for (const auto& provider : f.catalog.providers) if (provider.ambiguous) ++ambiguous_count;
                    CHECK(ambiguous_count >= size_t(2));
                }
                send_for("KeyRuo", false);
            } else if (provider_named("KeyRuo-Renamed")) send_for("KeyRuo-Renamed", false);
            else {
                send_gpt_request(f, "manual-deleted-" + std::to_string(++request_seq), "claude", "route-a",
                                 "gpt-6.3-astra", old_auth, raw, out);
                check_gpt_request_passthrough(out, raw);
            }
            CHECK_EQ(save_sites({a_key, b_key}).status, 200);
            assert_site(a_key, "invalid_provider"); send_for("OmniAi", true);
            send_for(u8"星驰API-Manual-Control", true);
            refresh_yaml(original_yaml); assert_site(a_key, "active"); send_for("KeyRuo", true);
        }
        // 人工多 owner 边界与真实 YAML 歧义分开，先断言合成前提。
        ProviderCatalog multi = f.catalog;
        const auto* single_a = provider_named("KeyRuo"); CHECK(single_a);
        if (single_a) {
            CHECK(manual_gpt_compat_site_matches(multi, single_a->provider_key, old_auth));
            auto& owners = multi.by_auth_id.at(old_auth);
            CHECK_EQ(owners.size(), size_t(1));
            const size_t second = owners.front() == 0 ? 1 : 0;
            owners.push_back(second);
            CHECK_EQ(owners.size(), size_t(2)); CHECK(owners[0] != owners[1]);
            CHECK(!multi.providers[owners[0]].ambiguous);
            CHECK(!manual_gpt_compat_site_matches(multi, single_a->provider_key, old_auth));
        }
        // 目录暂停的 A/B/C 均非星驰；星驰另作对照。
        CHECK_EQ(save_sites({a_key, b_key}).status, 200);
        {
            std::lock_guard<std::mutex> lock(f.inputs_mu);
            f.host_models.set("ok", JsonValue::make_bool(false));
        }
        CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
        CHECK(state_now().find("gpt_compat_catalog_ready") && !state_now().find("gpt_compat_catalog_ready")->as_bool());
        assert_site(a_key, "invalid_provider"); assert_site(b_key, "invalid_provider");
        send_for("KeyRuo", false); send_for("OmniAi", false);
        CHECK_EQ(save_sites({a_key, b_key, c_key}).status, 409);
        CHECK_EQ(save_sites({a_key, b_key}).status, 200); CHECK_EQ(save_sites({a_key}).status, 200);
        for (bool enabled : {false, true}) {
            auto value = revision_update(); value.set("gpt_client_compat", JsonValue::make_bool(enabled));
            CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &value).status, 200);
        }
        auto replacement_update = revision_update(); replacement_update.set("gpt_identity_replacements", original_replacements);
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &replacement_update).status, 200);
        refresh_yaml(original_yaml); assert_site(a_key, "active"); send_for("KeyRuo", true);
        send_for("OmniAi", false); send_for("Extra", false);

        // 普通校验/写盘失败保留实际运行名单；磁盘 CAS 冲突遵循既有暂停保护。
        auto invalid_update = revision_update();
        auto forged = JsonValue::make_array(); forged.as_array().push_back(JsonValue::make_object());
        invalid_update.set("gpt_compat_sites", forged);
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &invalid_update).status, 400);
        send_for("KeyRuo", true); send_for("OmniAi", false);
        auto stale_page = revision_update(); CHECK_EQ(save_sites({a_key}).status, 200);
        stale_page.set("gpt_compat_sites", JsonValue::make_array());
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &stale_page).status, 409);
        send_for("KeyRuo", true); send_for("OmniAi", false);
        std::string path, error; CHECK(resolve_state_file_path("", f.dir, path, error));
        struct HeldStateFile {
            HANDLE handle;
            explicit HeldStateFile(const std::string& path) : handle(CreateFileA(path.c_str(), GENERIC_READ,
                FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
            ~HeldStateFile() { if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle); }
        };
        {
            HeldStateFile held(path); CHECK(held.handle != INVALID_HANDLE_VALUE);
            if (held.handle != INVALID_HANDLE_VALUE) {
                CHECK_EQ(save_sites({b_key}).status, 502);
                send_for("KeyRuo", true); send_for("OmniAi", false);
            }
        }
        PersistedState external; CHECK(load_state_file(path, external, error) == StateLoadOutcome::Ok);
        TriggerRecord external_record; external_record.id = "manual-runtime-external";
        external_record.stable_key = "manual-runtime-external"; external.records.push_back(external_record);
        uint64_t observed = 0;
        CHECK(save_state_cas(path, external.disk_version, external, observed, error) == StateWriteOutcome::Ok);
        CHECK_EQ(save_sites({b_key}).status, 409); send_for("KeyRuo", false); send_for("OmniAi", false);
        CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
        CHECK(state_now().find("disk_conflict") && state_now().find("disk_conflict")->as_bool());
        send_for("KeyRuo", false); send_for("OmniAi", false);
        auto recover = revision_update(); recover.set("action", JsonValue::make_string("reload_disk"));
        CHECK_EQ(management_call(*f.core, "POST", "/state/confirm-recover", &recover).status, 200);
        CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
        send_for("KeyRuo", true); send_for("OmniAi", false);
        PersistedState recovered_disk; CHECK(load_state_file(path, recovered_disk, error) == StateLoadOutcome::Ok);
        CHECK_EQ(recovered_disk.records.back().id, std::string("manual-runtime-external"));

        // 移除失效项后，即使恢复原身份也不再自动绑定。
        refresh_yaml("api-keys:\n  codex:\n" + others); CHECK_EQ(save_sites({}).status, 200);
        refresh_yaml(original_yaml); send_for("KeyRuo", false); CHECK_EQ(save_sites({a_key}).status, 200);
        auto add_rule = revision_update(), rule = JsonValue::make_object(), models = JsonValue::make_array();
        rule.set("provider_key", JsonValue::make_string(a_key)); rule.set("enabled", JsonValue::make_bool(true));
        models.as_array().push_back(JsonValue::make_string("gpt-6.3-astra")); rule.set("models", models);
        add_rule.set("rule", rule);
        CHECK_EQ(management_call(*f.core, "POST", "/rules", &add_rule).status, 200);
        // 手动站仍按主备规则处理，双占时连同已经完成的折叠一起回退。
        const auto conflict_logs = f.host_logs.size();
        send_gpt_request(f, "manual-fold-conflict", "claude", "route-a", "gpt-6.3-astra", old_auth, conflict_raw_95, out);
        CHECK(gpt_compat_callback_body(out, fallback));
        CHECK_EQ(fallback, conflict_raw_95);
        CHECK_EQ(f.host_logs.size(), conflict_logs + 1);
        if (f.host_logs.size() > conflict_logs) {
            CHECK(f.host_logs.back().find("warn") != std::string::npos);
            CHECK(f.host_logs.back().find(conflict_raw_95) == std::string::npos);
            CHECK(f.host_logs.back().find(base64_encode(conflict_raw_95)) == std::string::npos);
        }
        check_gpt_response_body(*f.core, "manual-fold-conflict", manual_response, false);
        for (bool keep_manual_site : {true, false}) {
            const std::string id = "manual-fold-save-" + std::to_string(++request_seq);
            CHECK_EQ(f.core->handle_call("request.intercept_before",
                make_gpt_intercept_event(id, "claude", "route-a", "route-a", old_auth, fold_raw), out), 0);
            CHECK_EQ(save_sites(keep_manual_site ? std::vector<std::string>{a_key} : std::vector<std::string>{}).status, 200);
            CHECK_EQ(f.core->handle_call("request.intercept_after",
                make_gpt_intercept_event(id, "claude", "route-a", "gpt-6.3-astra", old_auth, fold_raw), out), 0);
            std::string actual; CHECK(gpt_compat_callback_body(out, actual));
            CHECK_EQ(actual, keep_manual_site ? json_stringify(folded_alias("tool_search")) : expected_fold.body);
        }
        send_for("KeyRuo", false);
        CHECK_EQ(save_sites({a_key}).status, 200);
        auto disable = revision_update(); disable.set("gpt_client_compat", JsonValue::make_bool(false));
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &disable).status, 200);
        send_for("KeyRuo", false);
        send_for("KeyRuo", false, raw);
        send_gpt_request(f, "manual-disabled-fold", "claude", "route-a", "gpt-6.3-astra", old_auth, fold_raw, out);
        std::string actual; CHECK(gpt_compat_callback_body(out, actual)); CHECK_EQ(actual, expected_fold.body);
    }

    // Retry, request-id separation, completion, reconfigure, and shutdown cannot reuse an alias.
    send_gpt_request(fixture, "gpt-retry", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    send_gpt_request(fixture, "gpt-retry", "claude", "claude-sonnet-4", "claude-sonnet-4", auth_id, raw, out);
    check_gpt_response_passthrough(*fixture.core, "gpt-retry", response);
    send_gpt_request(fixture, "gpt-model-retry", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    send_gpt_request(fixture, "gpt-model-retry", "claude", "gpt-6.3-astra-extra", "gpt-6.3-astra-extra", auth_id, raw, out);
    check_gpt_response_body(*fixture.core, "gpt-model-retry", old_name, false);
    send_gpt_request(fixture, "gpt-other-id", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    check_gpt_response_passthrough(*fixture.core, "gpt-no-alias", response);
    send_gpt_request(fixture, "gpt-complete", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    JsonValue complete = JsonValue::make_object();
    complete.set("RequestID", JsonValue::make_string("gpt-complete"));
    complete.set("Outcome", JsonValue::make_string("success"));
    CHECK_EQ(fixture.core->handle_call("request.complete", json_stringify(complete), out), 0);
    check_gpt_response_passthrough(*fixture.core, "gpt-complete", response);
    send_gpt_request(fixture, "gpt-reconfigure", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    CHECK_EQ(fixture.core->handle_call("plugin.reconfigure",
        "{\"schema_version\":7,\"config_yaml\":\"" + base64_encode(fixture.plugin) + "\"}", out), 0);
    check_gpt_response_passthrough(*fixture.core, "gpt-reconfigure", response);
    send_gpt_request(fixture, "gpt-quiesce", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    CHECK_EQ(fixture.core->handle_call("plugin.quiesce", "{}", out), 0);
    check_gpt_response_passthrough(*fixture.core, "gpt-quiesce", response);
    fixture.core->shutdown();
    fixture.core.reset();
    fixture.start();
    CHECK(wait_for_gpt_compat_ready(fixture, fixture.auth(), "gpt-route", "gpt-6.3-astra", raw, 200));
    send_gpt_request(fixture, "gpt-after-quiesce", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    CHECK(gpt_compat_callback_body(out, fallback));
    send_gpt_request(fixture, "gpt-shutdown", "claude", "gpt-route", "gpt-6.3-astra", auth_id, raw, out);
    fixture.core->shutdown();
    check_gpt_response_passthrough(*fixture.core, "gpt-shutdown", response);
}

const char* mapping_providers = u8R"(api-keys:
  codex:
    - name: 星驰API-Map
      base-url: https://map.test/v1
      models: [{name: gpt-6.1-sol, alias: route-x}, {name: other-model}]
      keys: [{api-key: map-x}]
    - name: Manual
      base-url: https://manual.test/v1
      models: [{name: gpt-6.1-sol, alias: route-m}]
      keys: [{api-key: map-m}]
    - name: Other
      base-url: https://other.test/v1
      models: [{name: gpt-6.1-sol, alias: route-o}]
      keys: [{api-key: map-o}]
)";

using MappingNames = std::vector<std::string>;
const MappingNames original_names{"Read", "Skill", "ToolSearch"};
const MappingNames mapped_names{"_Read", "_Skill", "_ToolSearch"};
const MappingNames occupied_names{"__Read", "__Skill", "__ToolSearch"};
const MappingNames mapped_tools{"_Read", "_Skill", "_ToolSearch", "_Edit"};
const MappingNames occupied_tools{"__Read", "__Skill", "__ToolSearch", "_Edit", "___Read", "___Skill", "___ToolSearch"};

void add_mapping_tools(xctf::JsonValue& root, const MappingNames& names) {
    using namespace xctf;
    for (const auto& name : names) {
        JsonValue tool;
        CHECK(json_parse(R"({"description":"Read _Skill ToolSearch 私有标记","input_schema":{"type":"object","properties":{"name":{"type":"string","enum":["Read","_Skill"]}},"required":["name"]}})", tool));
        tool.set("name", JsonValue::make_string(name));
        root.find("tools")->as_array().push_back(std::move(tool));
    }
}

xctf::JsonValue mapping_body(int turns = 1) {
    using namespace xctf;
    JsonValue body;
    CHECK(json_parse(make_claude_tool_req(turns, true, 3), body));
    body.set("tools", JsonValue::make_array());
    add_mapping_tools(body, {"Read", "Skill", "ToolSearch", "Edit"});
    auto& msgs = body.find("messages")->as_array();
    for (int turn : {0, turns - 1}) {
        auto& calls = msgs[1 + 2 * turn].find("content")->as_array();
        for (size_t i = 0; i < original_names.size(); ++i) {
            calls[i].set("name", JsonValue::make_string(original_names[i]));
            calls[i].set("call_id", JsonValue::make_string("call_Read_" + std::to_string(i)));
            calls[i].find("input")->set("name", JsonValue::make_string("_Skill"));
        }
    }
    auto& results = msgs.back().find("content")->as_array();
    results[0].set("content", JsonValue::make_string("Read _Skill ToolSearch"));
    results.back().set("text", JsonValue::make_string("_Skill ToolSearch Read"));
    return body;
}

// 只按夹具固定下标填写预期，不从实际输出推导别名。
void expect_mapping_names(xctf::JsonValue& expected, const MappingNames& tools, const MappingNames& history) {
    using namespace xctf;
    auto& msgs = expected.find("messages")->as_array();
    auto& calls = msgs.at(msgs.size() - 2).find("content")->as_array();
    for (size_t i = 0; i < tools.size(); ++i)
        expected.find("tools")->as_array().at(i).set("name", JsonValue::make_string(tools[i]));
    for (size_t i = 0; i < history.size(); ++i)
        calls.at(i).set("name", JsonValue::make_string(history[i]));
}

std::string mapping_rpc(ZeroConfigFixture& f, const char* method, const std::string& req) {
    using namespace xctf;
    std::string out;
    CHECK_EQ(f.core->handle_call(method, req, out), 0);
    JsonValue env;
    CHECK(json_parse(out, env) && env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
    return out;
}

std::string mapping_request(ZeroConfigFixture& f, const std::string& id, const std::string& raw,
                            bool stream = false, size_t site = 0, std::string source = "claude",
                            std::string model = "gpt-6.1-sol", std::string route = "") {
    const auto& auth = f.catalog.providers.at(site).credentials.at(0).auth_id;
    if (route.empty()) route = MappingNames{"route-x", "route-m", "route-o"}.at(site);
    mapping_rpc(f, "request.intercept_before", make_gpt_intercept_event(id, source, route, route, auth, raw, stream));
    return mapping_rpc(f, "request.intercept_after", make_gpt_intercept_event(id, source, route, model, auth, raw, stream));
}

std::string mapping_decoded(const std::string& out) {
    std::string body;
    CHECK(gpt_compat_callback_body(out, body));
    return body;
}

std::string mapping_response(ZeroConfigFixture& f, const std::string& id, const std::string& raw, bool stream) {
    return mapping_decoded(mapping_rpc(f, stream ? "response.intercept_stream_chunk" : "response.intercept_after",
        make_gpt_response_event(id, raw, stream)));
}

size_t mapping_logs(ZeroConfigFixture& f) {
    std::lock_guard<std::mutex> lock(f.inputs_mu);
    return f.host_logs.size();
}

void check_mapping_warning(ZeroConfigFixture& f, size_t before, const std::string& raw) {
    std::lock_guard<std::mutex> lock(f.inputs_mu);
    CHECK_EQ(f.host_logs.size(), before + 1);
    if (f.host_logs.size() <= before) return;
    const auto& log = f.host_logs.back();
    CHECK(log.find("warn") != std::string::npos);
    CHECK(log.find(u8"私有标记") == std::string::npos);
    CHECK(log.find(raw) == std::string::npos && log.find(xctf::base64_encode(raw)) == std::string::npos);
}

void test_gpt_tool_mapping_request() {
    using namespace xctf;
    ZeroConfigFixture f(mapping_providers);
    int seq = 0;
    auto check_body = [&](const JsonValue& input, const JsonValue& expected) {
        const auto raw = json_stringify(input);
        const auto out = mapping_request(f, "fields-" + std::to_string(++seq), raw);
        const auto actual = mapping_decoded(out);
        CHECK_EQ(actual, json_stringify(expected));
        JsonValue parsed;
        CHECK(json_parse(actual, parsed));
        const auto* tools = parsed.find("tools");
        const auto& original = input.find("tools")->as_array();
        CHECK(tools && tools->is_array() && tools->as_array().size() == original.size());
        if (!tools || !tools->is_array() || tools->as_array().size() != original.size()) return;
        for (size_t i = 0; i < original.size(); ++i) {
            for (const char* field : {"description", "input_schema"}) {
                const auto* after = tools->as_array()[i].find(field);
                CHECK(after != nullptr);
                if (after) CHECK_EQ(json_stringify(*after), json_stringify(*original[i].find(field)));
            }
        }
    };
    for (size_t i = 0; i < original_names.size(); ++i) {
        auto body = mapping_body();
        JsonValue choice = JsonValue::make_object();
        choice.set("type", JsonValue::make_string("tool"));
        choice.set("name", JsonValue::make_string(original_names[i]));
        body.set("tool_choice", choice);
        auto expected = body;
        expect_mapping_names(expected, mapped_tools, mapped_names);
        expected.find("tool_choice")->set("name", JsonValue::make_string(mapped_names[i]));
        check_body(body, expected);
    }
    auto body = mapping_body();
    body.set("tool_choice", JsonValue::make_string("Read"));
    add_mapping_tools(body, {"_Read", "__Read", "_Skill", "tool_search"});
    auto expected = body;
    expect_mapping_names(expected, {"___Read", "__Skill", "_ToolSearch", "_Edit", "____Read", "_____Read", "___Skill", "_tool_search"},
                         {"___Read", "__Skill", "_ToolSearch"});
    check_body(body, expected);
    body = mapping_body();
    body.set("tool_choice", JsonValue::make_object());
    body.find("tool_choice")->set("name", JsonValue::make_string("_Read"));
    expected = body;
    expect_mapping_names(expected, {"__Read", "_Skill", "_ToolSearch", "_Edit"}, {"__Read", "_Skill", "_ToolSearch"});
    check_body(body, expected);
    for (size_t i = 0; i < 2; ++i) {
        body = mapping_body();
        body.set("tools", JsonValue::make_array());
        add_mapping_tools(body, {original_names[i], "tool_search", "cpa_tool_search"});
        expected = body;
        expect_mapping_names(expected, {mapped_names[i], "_tool_search", "_cpa_tool_search"}, {});
        expected.find("messages")->as_array()[1].find("content")->as_array()[i].set("name", JsonValue::make_string(mapped_names[i]));
        check_body(body, expected);
        const std::string other = i == 0 ? "_Skill" : "_Read";
        check_gpt_response_body(*f.core, "fields-" + std::to_string(seq),
            "{\"content\":[{\"type\":\"tool_use\",\"name\":\"" + other + "\"}]}", false);
    }
    body.set("tools", JsonValue::make_array());
    add_mapping_tools(body, {"read", "SKILL", "Toolsearch", "Edit"});
    expected = body;
    expect_mapping_names(expected, {"_read", "_SKILL", "_Toolsearch", "_Edit"}, {});
    check_body(body, expected);
    body.set("tools", JsonValue::make_array());
    const auto raw = json_stringify(body);
    check_gpt_request_passthrough(mapping_request(f, "none", raw), raw);
}

std::string mapping_reply(const MappingNames& names) {
    using namespace xctf;
    JsonValue root, block;
    CHECK(json_parse(R"({"content":[{"type":"text","text":"data: _Read\n_Skill","name":"_Read"}]})", root));
    CHECK(json_parse(R"({"type":"tool_use","input":{"name":"_Skill","path":"data:abc"},"tool_use_id":"_Read"})", block));
    for (size_t i = 0; i < names.size(); ++i) {
        block.set("id", JsonValue::make_string("toolu_" + std::to_string(i)));
        block.set("call_id", JsonValue::make_string("call_" + std::to_string(i)));
        block.set("name", JsonValue::make_string(names[i]));
        root.find("content")->as_array().push_back(block);
    }
    return json_stringify(root);
}

std::string mapping_start(const std::string& name) {
    return "{\"type\":\"content_block_start\",\"content_block\":{\"type\":\"tool_use\",\"name\":\"" + name +
        R"(","id":"toolu_Skill","input":{"path":"data:abc","name":"_Skill"}}})";
}

std::string mapping_frames(const MappingNames& names, const std::string& message) {
    std::string s;
    for (const auto& name : names) s += "event: content_block_start\r\ndata: " + mapping_start(name) + "\r\n\r\n";
    return s + "data:" + message + "\n\ndata: {\"type\":\"input_json_delta\",\"name\":\"_Read\"}\n\ndata: [DONE]\n\n";
}

void test_gpt_tool_mapping_all_names() {
    using namespace xctf;
    ZeroConfigFixture f(mapping_providers);
    const MappingNames names{"Read", "Skill", "ToolSearch", "Bash", "Edit", "Write", "Glob", "Grep", "Agent",
        "AskUserQuestion", "WebFetch", "WebSearch", "DeferredToolPlaceholder", "mcp__local__lookup",
        "PowerShell", "NotebookEdit", "TaskCreate", "TaskList", "TaskUpdate"};
    MappingNames aliases;
    for (const auto& name : names) aliases.push_back("_" + name);
    JsonValue body;
    if (!json_parse(make_claude_tool_req(1, true, 19), body)) { CHECK(false); return; }
    body.set("tools", JsonValue::make_array());
    add_mapping_tools(body, names);
    expect_mapping_names(body, {}, names);
    auto choice = JsonValue::make_object();
    choice.set("type", JsonValue::make_string("tool"));
    choice.set("name", JsonValue::make_string("Bash"));
    body.set("tool_choice", choice);
    auto expected = body;
    expect_mapping_names(expected, aliases, aliases);
    expected.find("tool_choice")->set("name", JsonValue::make_string("_Bash"));
    for (bool stream : {false, true}) {
        const std::string id = stream ? "all-stream" : "all-body";
        const auto decoded = mapping_decoded(mapping_request(f, id, json_stringify(body), stream));
        CHECK_EQ(decoded, json_stringify(expected));
        JsonValue parsed;
        if (!json_parse(decoded, parsed)) { CHECK(false); return; }
        const auto* tools = parsed.find("tools");
        if (!tools || !tools->is_array() || tools->as_array().size() != names.size()) { CHECK(false); return; }
        for (size_t i = 0; i < names.size(); ++i) {
            for (const char* key : {"description", "input_schema"}) {
                const auto* after = tools->as_array()[i].find(key);
                const auto* before = body.find("tools")->as_array()[i].find(key);
                CHECK(after && before);
                if (after && before) CHECK_EQ(json_stringify(*after), json_stringify(*before));
            }
        }
        const auto wire = mapping_reply(aliases), restored = mapping_reply(names);
        CHECK_EQ(mapping_response(f, id, wire, stream), restored);
        if (stream) CHECK_EQ(mapping_response(f, id, mapping_frames(aliases, wire), true), mapping_frames(names, restored));
    }
    const std::string invalid = R"({"tools":[{"type":"custom"},{"name":""},{"name":12},{"name":null}]})";
    const auto unchanged = rewrite_gpt_compat_request(invalid, {}, true);
    CHECK(!unchanged.changed && unchanged.tool_aliases.empty() && unchanged.error.empty());
    CHECK_EQ(unchanged.body, invalid);
    JsonValue extra;
    if (!json_parse(invalid, extra)) { CHECK(false); return; }
    add_mapping_tools(body, {"NewTool"});
    add_mapping_tools(expected, {"_NewTool"});
    for (const auto& tool : extra.find("tools")->as_array()) {
        body.find("tools")->as_array().push_back(tool);
        expected.find("tools")->as_array().push_back(tool);
    }
    CHECK_EQ(mapping_decoded(mapping_request(f, "extra", json_stringify(body))), json_stringify(expected));
}

std::string mapping_config(const ZeroConfigFixture& f);

void test_gpt_tool_mapping_routes() {
    using namespace xctf;
    ZeroConfigFixture f(mapping_providers, {"gpt-6.1-sol"}, true, false, 95, 40);
    CHECK_EQ(f.catalog.providers.size(), size_t(3));
    if (f.catalog.providers.size() != 3) return;
    auto update = [&](bool enable) {
        auto state = management_call(*f.core, "GET", "/state");
        auto* revision = state.body.find("ui_revision");
        CHECK(revision != nullptr);
        if (!revision) return;
        JsonValue patch = JsonValue::make_object(), sites = JsonValue::make_array();
        patch.set("ui_revision", *revision);
        for (size_t i : {0, 1}) sites.as_array().push_back(JsonValue::make_string(public_provider_key(f.catalog.providers[i].provider_key)));
        patch.set("gpt_compat_sites", std::move(sites));
        patch.set("gpt_client_compat", JsonValue::make_bool(enable));
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &patch).status, 200);
    };
    auto body = mapping_body();
    body.set("system", JsonValue::make_string("You are Claude Code, Anthropic's official CLI for Claude."));
    const auto raw = json_stringify(body);
    auto expected = body;
    expected.set("system", JsonValue::make_string("You are Codex, OpenAI's official CLI for coding."));
    expect_mapping_names(expected, mapped_tools, mapped_names);
    CHECK_EQ(mapping_decoded(mapping_request(f, "builtin", raw)), json_stringify(expected));
    update(true);
    const auto reply = " \n" + mapping_reply(mapped_names);
    auto passthrough = [&](std::string id, size_t site, std::string source, std::string model, std::string route = "") {
        check_gpt_request_passthrough(mapping_request(f, id, raw, true, site, source, model, route), raw);
        const auto logs = mapping_logs(f);
        CHECK_EQ(mapping_response(f, id, reply, true), reply);
        CHECK_EQ(mapping_logs(f), logs);
    };
    CHECK_EQ(mapping_decoded(mapping_request(f, "overlap", raw, true)), json_stringify(expected));
    const auto overlap_logs = mapping_logs(f);
    CHECK_EQ(mapping_response(f, "overlap", reply, true), mapping_reply(original_names));
    CHECK_EQ(mapping_logs(f), overlap_logs);
    const auto manual_wire = mapping_reply({"_Read", "_Skill", "_ToolSearch", "tool_search", "cpa_tool_search"});
    for (bool backup : {false, true}) {
        auto manual = body;
        if (backup) add_mapping_tools(manual, {"tool_search"});
        const std::string alias = backup ? "cpa_tool_search" : "tool_search";
        auto target = manual;
        target.set("system", *expected.find("system"));
        expect_mapping_names(target, {"Read", "Skill", alias, "Edit"}, {"Read", "Skill", alias});
        const auto restored = mapping_reply({"_Read", "_Skill", "_ToolSearch", backup ? "tool_search" : "ToolSearch",
                                             backup ? "ToolSearch" : "cpa_tool_search"});
        for (bool stream : {false, true}) {
            const auto id = alias + (stream ? "-stream" : "-body");
            CHECK_EQ(mapping_decoded(mapping_request(f, id, json_stringify(manual), stream, 1)), json_stringify(target));
            const auto logs = mapping_logs(f);
            CHECK_EQ(mapping_response(f, id, " \n" + manual_wire, stream), restored);
            CHECK_EQ(mapping_logs(f), logs);
        }
        if (backup) continue;
        manual.find("messages")->as_array()[1].find("content")->as_array()[0].set("name", JsonValue::make_string("tool_search"));
        target.find("messages")->as_array()[1].find("content")->as_array()[0].set("name", JsonValue::make_string("tool_search"));
        CHECK_EQ(mapping_decoded(mapping_request(f, "history-only", json_stringify(manual), false, 1)), json_stringify(target));
    }
    auto both = body;
    add_mapping_tools(both, {"tool_search", "cpa_tool_search"});
    const auto both_raw = json_stringify(both);
    for (bool retry : {false, true}) {
        const auto logs = mapping_logs(f);
        const auto out = retry ? mapping_rpc(f, "request.intercept_after", make_gpt_intercept_event(
            "tool_search-body", "claude", "route-m", "gpt-6.1-sol", f.catalog.providers.at(1).credentials.at(0).auth_id, both_raw)) :
            mapping_request(f, "manual-double", both_raw, false, 1);
        CHECK_EQ(mapping_decoded(out), both_raw);
        check_mapping_warning(f, logs, both_raw);
        CHECK_EQ(mapping_response(f, retry ? "tool_search-body" : "manual-double", manual_wire, false), manual_wire);
    }
    both.find("tools")->as_array()[2].set("name", JsonValue::make_string("Bash"));
    const auto no_search = json_stringify(both);
    both.set("system", *expected.find("system"));
    const auto no_search_logs = mapping_logs(f);
    CHECK_EQ(mapping_decoded(mapping_request(f, "manual-no-search", no_search, false, 1)), json_stringify(both));
    CHECK_EQ(mapping_logs(f), no_search_logs);
    passthrough("other", 2, "claude", "gpt-6.1-sol");
    passthrough("source", 0, "openai", "gpt-6.1-sol");
    passthrough("model", 0, "claude", "other-model", "other-model");
    passthrough("mismatch", 0, "claude", "gpt-6.1-sol-extra");

    auto long_body = mapping_body(95);
    long_body.set("system", *body.find("system"));
    long_body.find("messages")->as_array()[3].find("content")->as_array()[0].set("name", JsonValue::make_string("_Read"));
    const auto long_raw = json_stringify(long_body);
    const auto fold = fold_request_body("claude", long_raw, PluginConfig{});
    CHECK(fold.status == FoldStatus::Folded);
    if (fold.status != FoldStatus::Folded || !json_parse(fold.body, expected)) { CHECK(false); return; }
    expect_mapping_names(expected, mapped_tools, mapped_names);
    expected.set("system", JsonValue::make_string("You are Codex, OpenAI's official CLI for coding."));
    CHECK_EQ(mapping_decoded(mapping_request(f, "long", long_raw)), json_stringify(expected));
    add_mapping_tools(long_body, {"tool_search", "cpa_tool_search"});
    const auto conflict = json_stringify(long_body);
    const auto logs = mapping_logs(f);
    add_mapping_tools(expected, {"_tool_search", "_cpa_tool_search"});
    CHECK_EQ(mapping_decoded(mapping_request(f, "both", conflict)), json_stringify(expected));
    CHECK_EQ(mapping_logs(f), logs);
    CHECK_EQ(mapping_response(f, "both", mapping_reply({"_ToolSearch", "_tool_search", "_cpa_tool_search"}), false),
             mapping_reply({"ToolSearch", "tool_search", "cpa_tool_search"}));
    update(false);
    CHECK_EQ(mapping_decoded(mapping_request(f, "off-fold", long_raw)), fold.body);
    passthrough("off", 0, "claude", "gpt-6.1-sol");
    passthrough("off-manual", 1, "claude", "gpt-6.1-sol");
    update(true);
    const auto executed = mapping_decoded(mapping_request(f, "manual-reload", raw, false, 1));
    CHECK_EQ(mapping_response(f, "manual-reload", manual_wire, false),
             mapping_reply({"_Read", "_Skill", "_ToolSearch", "ToolSearch", "cpa_tool_search"}));
    mapping_rpc(f, "plugin.reconfigure", mapping_config(f));
    JsonValue evidence;
    CHECK(json_parse(make_gpt_response_event("manual-reload", manual_wire, false), evidence));
    evidence.set("RequestBody", JsonValue::make_string(base64_encode(executed)));
    CHECK_EQ(mapping_decoded(mapping_rpc(f, "response.intercept_after", json_stringify(evidence))), manual_wire);
}

void test_gpt_tool_mapping_roundtrip() {
    using namespace xctf;
    ZeroConfigFixture f(mapping_providers);
    for (int mode : {0, 1, 2}) {
        // 同名声明不消耗新别名；已撤下的引用只占位，不能用于回程还原。
        const bool history = mode == 2;
        const MappingNames tools = history ? MappingNames{"Foo"} :
            mode == 0 ? MappingNames{"Foo", "Foo", "_Foo"} : MappingNames{"_Foo", "Foo"};
        const MappingNames targets = mode == 0 ? MappingNames{"__Foo", "__Foo", "___Foo"} :
            history ? MappingNames{"___Foo"} : MappingNames{"__Foo", "___Foo"};
        auto input = mapping_body();
        input.set("tools", JsonValue::make_array());
        add_mapping_tools(input, tools);
        expect_mapping_names(input, {}, {"Foo", history ? "__Foo" : "_Foo", "Foo"});
        auto choice = JsonValue::make_object();
        choice.set("name", JsonValue::make_string(history ? "_Foo" : "Foo"));
        input.set("tool_choice", choice);
        auto expected = input;
        const std::string foo = mode == 0 ? "__Foo" : "___Foo";
        const std::string other = mode == 0 ? "___Foo" : "__Foo";
        expect_mapping_names(expected, targets, {foo, other, foo});
        if (!history) expected.find("tool_choice")->set("name", JsonValue::make_string(foo));
        GptToolAliases aliases{{foo, "Foo"}};
        if (!history) aliases.emplace(other, "_Foo");
        const auto raw = json_stringify(input);
        const auto result = rewrite_gpt_compat_request(raw, {}, true);
        CHECK(result.changed && result.error.empty() && result.tool_aliases == aliases);
        const MappingNames wire{foo, other, "_Foo", "Foo"}, restored{"Foo", history ? "__Foo" : "_Foo", "_Foo", "Foo"};
        for (bool stream : {false, true}) {
            const auto id = "foo-" + std::to_string(mode) + (stream ? "-stream" : "-body");
            CHECK_EQ(mapping_decoded(mapping_request(f, id, raw, stream)), json_stringify(expected));
            CHECK_EQ(mapping_response(f, id, mapping_reply(wire), stream), mapping_reply(restored));
            if (stream) CHECK_EQ(mapping_response(f, id, mapping_frames(wire, mapping_reply(wire)), true),
                                 mapping_frames(restored, mapping_reply(restored)));
        }
    }
    for (int mode : {0, 1, 2}) {
        auto body = mapping_body(mode == 2 ? 2 : 1);
        auto names = mapped_names;
        if (mode == 1) {
            add_mapping_tools(body, mapped_names);
            names = occupied_names;
        } else if (mode == 2) {
            auto& old = body.find("messages")->as_array()[1].find("content")->as_array();
            for (size_t i = 0; i < 3; ++i) old[i].set("name", JsonValue::make_string(mapped_names[i]));
            names = occupied_names;
        }
        add_mapping_tools(body, {"Bash"});
        auto expected = body;
        auto targets = mode == 1 ? occupied_tools : MappingNames{names[0], names[1], names[2], "_Edit"};
        targets.push_back("_Bash");
        expect_mapping_names(expected, targets, names);
        auto reply = [&](const MappingNames& trio) {
            auto all = trio;
            all.insert(all.end(), {"Grep", "Read", "Skill", "ToolSearch", mode ? "_Read" : "__Read", mode ? "_Skill" : "__Skill"});
            JsonValue decoded;
            CHECK(json_parse(mapping_reply(all), decoded));
            for (const char* type : {"server_tool_use", "mcp_tool_use"}) {
                for (const auto& name : MappingNames{names[0], names[1], trio[2], "_Bash", "___ToolSearch"}) {
                    JsonValue block = JsonValue::make_object();
                    block.set("type", JsonValue::make_string(type));
                    block.set("name", JsonValue::make_string(name));
                    decoded.find("content")->as_array().push_back(std::move(block));
                }
            }
            return json_stringify(decoded);
        };
        const auto wire = reply(names), restored = reply(original_names);
        for (bool stream : {false, true}) {
            const auto id = "round-" + std::to_string(mode) + (stream ? "-stream" : "-body");
            CHECK_EQ(mapping_decoded(mapping_request(f, id, json_stringify(body), stream)), json_stringify(expected));
            const auto logs = mapping_logs(f);
            CHECK_EQ(mapping_response(f, id, " \n" + wire, stream), restored);
            if (stream) {
                CHECK_EQ(mapping_response(f, id, "\t" + mapping_start(names[0]), true), mapping_start("Read"));
                CHECK_EQ(mapping_response(f, id, mapping_frames(names, wire), true), mapping_frames(original_names, restored));
            }
            CHECK_EQ(mapping_logs(f), logs);
        }
    }
}

struct MappingHook {
    std::function<void()>& slot;
    MappingHook(std::function<void()>& target, std::function<void()> fn) : slot(target) { slot = std::move(fn); }
    ~MappingHook() { slot = {}; }
};

struct MappingRpcResult {
    int rc = -1;
    std::string out;
    std::string checked() const {
        xctf::JsonValue env;
        CHECK_EQ(rc, 0);
        CHECK(xctf::json_parse(out, env) && env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
        return out;
    }
};

// 工作线程不调用 CHECK，所有断言均在收回 future 后由主线程执行。
MappingRpcResult mapping_worker(ZeroConfigFixture& f, const char* method, const std::string& event) {
    MappingRpcResult result;
    result.rc = f.core->handle_call(method, event, result.out);
    return result;
}

std::string mapping_config(const ZeroConfigFixture& f) {
    return "{\"schema_version\":7,\"config_yaml\":\"" + xctf::base64_encode(f.plugin) + "\"}";
}

void test_gpt_tool_mapping_reconfigure_singletons() {
    using namespace xctf;
    for (const std::string name : {"Bash", "ToolSearch"}) {
        for (int mode : {0, 1, 2}) {
            ZeroConfigFixture f(mapping_providers);
            const bool stream = mode != 0;
            const auto id = name + std::to_string(mode);
            const auto alias = "_" + name;
            const auto wire = stream ? "data: " + mapping_start(alias) + "\n\n" : mapping_reply({alias});
            const auto restored = stream ? "data: " + mapping_start(name) + "\n\n" : mapping_reply({name});
            auto body = mapping_body();
            body.set("tools", JsonValue::make_array());
            add_mapping_tools(body, {name});
            const auto raw = json_stringify(body);
            auto execute = [&](bool retry) {
                if (retry) body.find("messages")->as_array()[0].set("content", JsonValue::make_string("Retry task"));
                const auto out = retry ? mapping_rpc(f, "request.intercept_after", make_gpt_intercept_event(
                    id, "claude", "route-x", "gpt-6.1-sol", f.auth(), json_stringify(body), stream)) : mapping_request(f, id, raw, stream);
                auto expected = body;
                expect_mapping_names(expected, {alias}, {"Read", "Skill", name == "ToolSearch" ? alias : "ToolSearch"});
                CHECK_EQ(mapping_decoded(out), json_stringify(expected));
                JsonValue env;
                if (!json_parse(out, env)) { CHECK(false); return std::string(); }
                const auto* result = env.find("result");
                const auto* sent = result && result->is_object() ? result->find("Body") : nullptr;
                if (!sent || !sent->is_string()) { CHECK(false); return std::string(); }
                return sent->as_string();
            };
            auto reload = [&] { mapping_rpc(f, "plugin.reconfigure", mapping_config(f)); };
            auto response = [&](const std::string& proof) {
                JsonValue event;
                CHECK(json_parse(make_gpt_response_event(id, wire, stream, -1), event));
                if (!proof.empty()) event.set("RequestBody", JsonValue::make_string(proof));
                if (!stream) return mapping_decoded(mapping_rpc(f, "response.intercept_after", json_stringify(event)));
                event.set("Body", JsonValue::make_null());
                mapping_rpc(f, "response.intercept_stream_chunk", json_stringify(event));
                return mapping_response(f, id, wire, true);
            };
            const auto first = execute(false);
            if (first.empty()) continue;
            const auto wrong = base64_encode(raw);
            CHECK(first != wrong);
            if (mode == 2) {
                CHECK_EQ(response(first), restored);
                reload();
                CHECK_EQ(mapping_response(f, id, wire, true), restored);
            } else {
                reload();
                if (stream) CHECK_EQ(mapping_response(f, id, wire, true), wire);
                CHECK_EQ(response(""), wire);
                CHECK_EQ(response(wrong), wire);
                CHECK_EQ(response(first), restored);
            }
            CHECK_EQ(response(wrong), wire);
            CHECK_EQ(response(first), restored);
            // 同 ID 仅变正文，不重发 before。再次重配后须按新执行请求验明归属。
            const auto second = execute(true);
            CHECK(!second.empty() && first != second);
            reload();
            if (stream) CHECK_EQ(mapping_response(f, id, wire, true), wire);
            CHECK_EQ(response(first), wire);
            CHECK_EQ(response(second), restored);
            mapping_rpc(f, "request.complete", "{\"RequestID\":\"" + id + "\",\"Outcome\":\"succeeded\"}");
            CHECK_EQ(response(second), wire);
        }
    }
}

void test_gpt_tool_mapping_isolation() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    ZeroConfigFixture f(mapping_providers);
    auto body = mapping_body(), other = body;
    add_mapping_tools(other, mapped_names);
    const auto raw = json_stringify(body), occupied = json_stringify(other);
    expect_mapping_names(body, mapped_tools, mapped_names);
    expect_mapping_names(other, occupied_tools, occupied_names);
    const auto first = json_stringify(body), second = json_stringify(other);
    const auto wire = mapping_reply({"_Read", "_Skill", "_ToolSearch", "__Read", "__Skill", "__ToolSearch", "___Read", "___Skill", "___ToolSearch"});
    const auto reply_a = mapping_reply({"Read", "Skill", "ToolSearch", "__Read", "__Skill", "__ToolSearch", "___Read", "___Skill", "___ToolSearch"});
    const auto reply_b = mapping_reply({"_Read", "_Skill", "_ToolSearch", "Read", "Skill", "ToolSearch", "_Read", "_Skill", "_ToolSearch"});
    auto event = [&](const char* id, const std::string& input, const char* model = "gpt-6.1-sol") {
        return make_gpt_intercept_event(id, "claude", "route-x", model, f.auth(), input, true);
    };
    auto complete = [&](const std::string& outcome) {
        mapping_rpc(f, "request.complete", "{\"RequestID\":\"A\",\"Outcome\":\"" + outcome + "\"}");
    };
    for (const char* outcome : {"succeeded", "failed", "canceled"}) {
        mapping_rpc(f, "request.intercept_before", event("A", raw, "route-x"));
        mapping_rpc(f, "request.intercept_before", event("B", occupied, "route-x"));
        auto a = std::async(std::launch::async, mapping_worker, std::ref(f), "request.intercept_after", event("A", raw));
        auto b = std::async(std::launch::async, mapping_worker, std::ref(f), "request.intercept_after", event("B", occupied));
        CHECK_EQ(mapping_decoded(a.get().checked()), first);
        CHECK_EQ(mapping_decoded(b.get().checked()), second);
        auto rb = std::async(std::launch::async, mapping_worker, std::ref(f), "response.intercept_stream_chunk", make_gpt_response_event("B", wire, true));
        auto ra = std::async(std::launch::async, mapping_worker, std::ref(f), "response.intercept_stream_chunk", make_gpt_response_event("A", wire, true));
        CHECK_EQ(mapping_decoded(ra.get().checked()), reply_a);
        CHECK_EQ(mapping_decoded(rb.get().checked()), reply_b);
        complete(outcome);
        complete(outcome);
        CHECK_EQ(mapping_response(f, "A", wire, true), wire);
        CHECK_EQ(mapping_response(f, "unknown", wire, false), wire);
        CHECK_EQ(mapping_response(f, "B", wire, true), reply_b);
    }
    auto retry = [&](const std::string& input, const char* model = "gpt-6.1-sol") {
        return mapping_rpc(f, "request.intercept_after", event("A", input, model));
    };
    CHECK_EQ(mapping_decoded(mapping_request(f, "A", raw, true)), first);
    CHECK_EQ(mapping_decoded(retry(occupied)), second);
    CHECK_EQ(mapping_response(f, "A", wire, true), reply_b);
    check_gpt_request_passthrough(retry(raw, "other-model"), raw);
    CHECK_EQ(mapping_response(f, "A", wire, true), wire);
    CHECK_EQ(mapping_decoded(retry(raw)), first);
    auto conflict = mapping_body();
    add_mapping_tools(conflict, {"tool_search", "cpa_tool_search"});
    auto conflict_expected = body;
    add_mapping_tools(conflict_expected, {"_tool_search", "_cpa_tool_search"});
    CHECK_EQ(mapping_decoded(retry(json_stringify(conflict))), json_stringify(conflict_expected));
    CHECK_EQ(mapping_response(f, "A", wire, false), reply_a);
    conflict.set("tool_choice", JsonValue::make_int(42));
    const auto logs = mapping_logs(f);
    CHECK_EQ(mapping_decoded(retry(json_stringify(conflict))), json_stringify(conflict));
    check_mapping_warning(f, logs, json_stringify(conflict));
    CHECK_EQ(mapping_response(f, "A", wire, false), wire);

    for (int mode : {0, 1, 2}) {
        bool hit = false;
        MappingHook hook(gpt_commit_hook, [&] {
            hit = true;
            if (mode == 0) complete("succeeded");
            else if (mode == 1) CHECK_EQ(mapping_decoded(mapping_request(f, "A", occupied, true)), second);
            else CHECK_EQ(mapping_decoded(retry(occupied)), second);
        });
        const auto late = mapping_request(f, "A", raw, true);
        CHECK(hit);
        check_gpt_request_passthrough(late, raw);
        CHECK_EQ(mapping_response(f, "A", wire, true), mode == 0 ? wire : reply_b);
    }
    // CPA 8.1.15 在非流回调及流头（-1）带回实际执行请求，后续流块不再携带。
    auto evidence = [&](const std::string& executed, bool header) {
        JsonValue msg;
        CHECK(json_parse(make_gpt_response_event("A", wire, header, -1), msg));
        msg.set("RequestBody", JsonValue::make_string(base64_encode(executed)));
        if (header) msg.set("Body", JsonValue::make_null());
        return mapping_rpc(f, header ? "response.intercept_stream_chunk" : "response.intercept_after", json_stringify(msg));
    };
    auto reload = [&] { mapping_rpc(f, "plugin.reconfigure", mapping_config(f)); };
    CHECK_EQ(mapping_decoded(mapping_request(f, "A", occupied)), second);
    reload();
    CHECK_EQ(mapping_decoded(evidence(first, false)), wire);
    CHECK_EQ(mapping_decoded(evidence(second, false)), reply_b);
    complete("succeeded");
    CHECK_EQ(mapping_decoded(evidence(second, false)), wire);
    for (bool mid_stream : {false, true}) {
        CHECK_EQ(mapping_decoded(mapping_request(f, "A", occupied, true)), second);
        if (!mid_stream) {
            reload();
            evidence(first, true);
            CHECK_EQ(mapping_response(f, "A", wire, true), wire);
        }
        evidence(second, true);
        if (mid_stream) {
            CHECK_EQ(mapping_response(f, "A", wire, true), reply_b);
            reload();
        }
        CHECK_EQ(mapping_response(f, "A", wire, true), reply_b);
        CHECK_EQ(mapping_decoded(retry(raw)), first);
        reload();
        evidence(second, true);
        CHECK_EQ(mapping_response(f, "A", wire, true), wire);
        evidence(first, true);
        CHECK_EQ(mapping_response(f, "A", wire, true), reply_a);
        complete("canceled");
        CHECK_EQ(mapping_response(f, "A", wire, true), wire);
    }
    // 仅声明 ToolSearch 时，正证也仅授权还原该请求实际分配的别名。
    const auto old = json_stringify(make_gpt_compat_body());
    const auto search_only = mapping_decoded(mapping_request(f, "A", old));
    CHECK(search_only.find("_ToolSearch") != std::string::npos);
    reload();
    CHECK_EQ(mapping_decoded(evidence(search_only, false)), mapping_reply({"_Read", "_Skill", "ToolSearch",
        "__Read", "__Skill", "__ToolSearch", "___Read", "___Skill", "___ToolSearch"}));
    for (const std::string method : {"plugin.reconfigure", "plugin.quiesce", "plugin.shutdown"}) {
        ZeroConfigFixture local(mapping_providers);
        CHECK_EQ(mapping_decoded(mapping_request(local, "clear", raw)), first);
        mapping_rpc(local, method.c_str(), method == "plugin.reconfigure" ? mapping_config(local) : "{}");
        CHECK_EQ(mapping_response(local, "clear", wire, false), wire);
    }
}

void test_gpt_tool_mapping_failures() {
    using namespace xctf;
    ZeroConfigFixture f(mapping_providers);
    const auto raw = json_stringify(mapping_body());
    const auto wire = mapping_reply(mapped_names);
    const auto normal = mapping_reply(original_names);
    auto request = [&](const std::string& text) { return mapping_request(f, "error", text, true); };
    JsonValue bad;
    CHECK(json_parse(make_gpt_intercept_event("error", "claude", "route-x", "gpt-6.1-sol", f.auth(), raw), bad));
    bad.set("Body", JsonValue::make_string("%%%"));
    mapping_rpc(f, "request.intercept_before", make_gpt_intercept_event("error", "claude", "route-x", "route-x", f.auth(), raw));
    auto logs = mapping_logs(f);
    const auto out = mapping_rpc(f, "request.intercept_after", json_stringify(bad));
    CHECK(out.find("\"Body\"") == std::string::npos);
    check_mapping_warning(f, logs, "%%%");
    for (const std::string invalid : {u8"{私有标记", R"({"tools":[1]})", R"({"tools":[{"name":"Read"}],"tool_choice":42})"}) {
        logs = mapping_logs(f);
        CHECK_EQ(mapping_decoded(request(invalid)), invalid);
        check_mapping_warning(f, logs, invalid);
        CHECK_EQ(mapping_response(f, "error", wire, false), wire);
    }
    auto expected = mapping_body();
    expect_mapping_names(expected, mapped_tools, mapped_names);
    CHECK_EQ(mapping_decoded(request(raw)), json_stringify(expected));
    const auto mixed = "data: " + wire + u8"\n\ndata: {私有标记\n\n";
    for (const auto& invalid : MappingNames{R"({"content":123})", "data: {\"content\":[", "]}", mixed}) {
        logs = mapping_logs(f);
        CHECK_EQ(mapping_response(f, "error", invalid, invalid.front() != '{'), invalid);
        check_mapping_warning(f, logs, invalid);
        CHECK_EQ(mapping_response(f, "error", wire, true), normal);
    }
    const auto partial = restore_gpt_compat_response(mixed, {{"_Read", "Read"}}, true);
    CHECK(!partial.error.empty() && !partial.changed);
    CHECK_EQ(partial.body, mixed);
    for (int mode : {0, 1, 2}) {
        CHECK_EQ(mapping_decoded(request(raw)), json_stringify(expected));
        logs = mapping_logs(f);
        bool hit = false;
        {
            MappingHook hook(gpt_commit_hook, [&] { hit = true; throw std::runtime_error(u8"私有标记"); });
            try {
                const auto result = mode == 0 ? mapping_decoded(request(raw)) : mapping_response(f, "error", wire, mode == 2);
                CHECK_EQ(result, mode == 0 ? raw : wire);
            } catch (...) { CHECK(false); }
        }
        CHECK(hit);
        check_mapping_warning(f, logs, mode == 0 ? raw : wire);
        CHECK_EQ(mapping_response(f, "error", wire, true), mode == 0 ? wire : normal);
    }
}

void test_gpt_tool_mapping_deferred_references() {
    using namespace xctf;
    JsonValue base;
    if (!json_parse(R"({"tools":[{"name":"Read","defer_loading":true,"input_schema":{"type":"object","properties":{"name":{"const":"Read"},"tool_name":{"const":"Read"}}}},{"name":"ToolSearch"}],"tool_choice":{"type":"tool","name":"Read"},"messages":[{"role":"assistant","content":[{"type":"tool_use","id":"Read","name":"Read","input":{"name":"Read","query":"select:Read"}}]},{"role":"user","content":[]}]})", base)) { CHECK(false); return; }
    auto wrap = [](int entry, JsonValue refs) {
        auto block = JsonValue::make_object();
        if (entry == 0) return refs;
        block.set("type", JsonValue::make_string(entry == 1 ? "tool_search_tool_result" : "tool_result"));
        if (entry == 1) {
            auto content = JsonValue::make_object();
            content.set("tool_references", std::move(refs));
            block.set("content", std::move(content));
        } else block.set("content", std::move(refs));
        auto content = JsonValue::make_array();
        content.as_array().push_back(std::move(block));
        return content;
    };
    for (int entry : {0, 1, 2}) for (int field : {0, 1, 2}) {
        auto refs = JsonValue::make_array(), expected_refs = refs;
        for (const std::string name : {"Read", "Read", "GhostOnly"}) {
            auto ref = JsonValue::make_object();
            ref.set("type", JsonValue::make_string("tool_reference"));
            ref.set("input", *base.find("tools"));
            if (field != 1) ref.set("tool_name", JsonValue::make_string(name));
            if (field != 0) ref.set("name", JsonValue::make_string(name));
            refs.as_array().push_back(ref);
            if (name == "Read") {
                if (field != 1) ref.set("tool_name", JsonValue::make_string("_Read"));
                if (field != 0) ref.set("name", JsonValue::make_string("_Read"));
            }
            expected_refs.as_array().push_back(std::move(ref));
        }
        auto input = base, expected = base;
        input.find("messages")->as_array()[1].set("content", wrap(entry, refs));
        expected.find("messages")->as_array()[1].set("content", wrap(entry, expected_refs));
        expected.find("tools")->as_array()[0].set("name", JsonValue::make_string("_Read"));
        expected.find("tools")->as_array()[1].set("name", JsonValue::make_string("_ToolSearch"));
        expected.find("tool_choice")->set("name", JsonValue::make_string("_Read"));
        expected.find("messages")->as_array()[0].find("content")->as_array()[0].set("name", JsonValue::make_string("_Read"));
        const auto result = rewrite_gpt_compat_request(json_stringify(input), {}, true);
        CHECK(result.changed && result.error.empty());
        CHECK_EQ(result.body, json_stringify(expected));
        CHECK(result.tool_aliases == GptToolAliases({{"_Read", "Read"}, {"_ToolSearch", "ToolSearch"}}));
    }
    // 两名称字段分别精确匹配，空值、空格及大小写不被规范化。
    JsonValue input, expected;
    if (!json_parse(R"({"tools":[{"name":"Foo"}],"messages":[{"role":"assistant","content":[{"type":"tool_use","name":"__Foo"}]},{"role":"user","content":[{"type":"tool_reference","tool_name":"Foo","name":"_Foo"},{"type":"tool_reference","tool_name":"_Foo","name":"Foo"},{"type":"tool_reference","tool_name":"","name":"Foo"},{"type":"tool_reference","tool_name":" Foo","name":"foo"},{"type":"tool_reference","name":null}]}]})", input)) { CHECK(false); return; }
    expected = input;
    expected.find("tools")->as_array()[0].set("name", JsonValue::make_string("___Foo"));
    auto& refs = expected.find("messages")->as_array()[1].find("content")->as_array();
    refs[0].set("tool_name", JsonValue::make_string("___Foo"));
    refs[1].set("name", JsonValue::make_string("___Foo"));
    refs[2].set("name", JsonValue::make_string("___Foo"));
    const auto result = rewrite_gpt_compat_request(json_stringify(input), {}, true);
    CHECK_EQ(result.body, json_stringify(expected));
    CHECK(result.error.empty() && result.tool_aliases == GptToolAliases({{"___Foo", "Foo"}}));
    input.as_object().erase(input.as_object().begin()); // 无声明时只有未知引用，不建立反向表。
    const auto raw = json_stringify(input);
    const auto unknown = rewrite_gpt_compat_request(raw, {}, true);
    CHECK(!unknown.changed && unknown.error.empty() && unknown.tool_aliases.empty());
    CHECK_EQ(unknown.body, raw);
}

void test_gpt_tool_mapping_dynamic_additions() {
    using namespace xctf;
    JsonValue base;
    if (!json_parse(R"({"messages":[{"role":"assistant","content":[{"type":"tool_use","name":"InlineRun","input":{"name":"InlineRun"}}]},{"role":"system","content":[{"type":"tool_addition","tool":{"type":"tool_reference","name":"InlineRun","tool_name":"InlineRun"}},{"type":"tool_addition","tool":{"type":"tool_definition","definition":{"name":"InlineRun","description":"InlineRun","input_schema":{"type":"object","properties":{"name":{"const":"InlineRun"},"tool_name":{"const":"InlineRun"}}}}}},{"type":"tool_addition","tool":{"type":"tool_reference","tool_name":"InlineRun","name":"GhostOnly","definition":{"name":"GhostDefinition"}}}]},{"role":"user","content":[{"type":"tool_reference","name":"InlineRun"},{"type":"text","text":"{\"name\":\"InlineRun\"}","name":"InlineRun"},{"type":"tool_result","content":"InlineRun","input":{"name":"InlineRun"}},{"type":"tool_addition","tool":{"definition":{"name":"InlineRun"}}},{"type":"tool_removal","tool":{"name":"InlineRun"}},{"type":"tool_result","content":[{"type":"tool_search_tool_result","content":{"tool_references":[{"type":"tool_reference","name":"InlineRun"}]}}]}]}],"system":[{"type":"tool_addition","tool":{"definition":{"name":"InlineRun"}}}]})", base)) { CHECK(false); return; }
    for (int kind : {0, 1, 2}) for (int top : {0, 1, 2}) {
        auto input = base;
        auto& tool = *input.find("messages")->as_array()[1].find("content")->as_array()[1].find("tool");
        if (kind == 1) tool.as_object().erase(tool.as_object().begin());
        if (kind == 2) tool.set("type", JsonValue::make_string("custom_definition"));
        if (top != 0) {
            auto tools = JsonValue::make_array();
            if (top == 2) {
                JsonValue invalid;
                if (!json_parse(R"([{}, {"name":""}, {"name":12}, {"name":null}])", invalid)) { CHECK(false); return; }
                tools = std::move(invalid);
            }
            input.set("tools", std::move(tools));
        }
        auto expected = input;
        auto& msgs = expected.find("messages")->as_array();
        msgs[0].find("content")->as_array()[0].set("name", JsonValue::make_string("_InlineRun"));
        auto& additions = msgs[1].find("content")->as_array();
        additions[0].find("tool")->set("name", JsonValue::make_string("_InlineRun"));
        additions[0].find("tool")->set("tool_name", JsonValue::make_string("_InlineRun"));
        additions[1].find("tool")->find("definition")->set("name", JsonValue::make_string("_InlineRun"));
        additions[2].find("tool")->set("tool_name", JsonValue::make_string("_InlineRun"));
        msgs[2].find("content")->as_array()[0].set("name", JsonValue::make_string("_InlineRun"));
        const auto raw = json_stringify(input);
        const auto result = rewrite_gpt_compat_request(raw, {}, true);
        CHECK(result.changed && result.error.empty());
        CHECK_EQ(result.body, json_stringify(expected));
        CHECK(result.tool_aliases == GptToolAliases({{"_InlineRun", "InlineRun"}}));
        const auto manual = rewrite_gpt_compat_request(raw, {}, false);
        CHECK(!manual.changed && manual.error.empty() && manual.tool_aliases.empty());
        CHECK_EQ(manual.body, raw);
    }
    for (bool duplicate : {false, true}) {
        JsonValue input;
        const char* raw = duplicate ?
            R"({"tools":[{"name":"Foo"},{"name":"Foo"},{"name":"_Foo"}],"messages":[{"role":"system","content":[{"type":"tool_addition","tool":{"definition":{"name":"Foo"}}},{"type":"tool_addition","tool":{"type":"tool_reference","name":"_Foo","tool_name":"Foo"}}]}]})" :
            R"({"tools":[{"name":"Foo"}],"messages":[{"role":"system","content":[{"type":"tool_addition","tool":{"definition":{"name":"_Foo"}}},{"type":"tool_addition","tool":{"type":"tool_reference","name":"_Foo","tool_name":"Foo"}}]}]})";
        if (!json_parse(raw, input)) { CHECK(false); return; }
        auto expected = input;
        auto& tools = expected.find("tools")->as_array();
        tools[0].set("name", JsonValue::make_string("__Foo"));
        if (duplicate) {
            tools[1].set("name", JsonValue::make_string("__Foo"));
            tools[2].set("name", JsonValue::make_string("___Foo"));
        }
        auto& blocks = expected.find("messages")->as_array()[0].find("content")->as_array();
        blocks[0].find("tool")->find("definition")->set("name", JsonValue::make_string(duplicate ? "__Foo" : "___Foo"));
        blocks[1].find("tool")->set("name", JsonValue::make_string("___Foo"));
        blocks[1].find("tool")->set("tool_name", JsonValue::make_string("__Foo"));
        const auto result = rewrite_gpt_compat_request(raw, {}, true);
        CHECK_EQ(result.body, json_stringify(expected));
        CHECK(result.error.empty() && result.tool_aliases == GptToolAliases({{"__Foo", "Foo"}, {"___Foo", "_Foo"}}));
    }
    // 有声明作为观察点，排除结构不能偷偷建表或改正文。
    JsonValue negative;
    if (!json_parse(R"({"tools":[{"name":"ToolSearch"}],"messages":[{"role":"system","content":[{"type":"tool_addition","tool":{"type":"tool_reference","name":"Ghost","definition":{"name":"Ghost"}}},{"type":"tool_addition","tool":{"type":"tool_definition","definition":[]}},{"type":"tool_addition","tool":{"definition":{"name":""}}},{"type":"tool_addition","tool":{"definition":{"name":12}}},{"type":"tool_addition","tool":[]},{"type":"tool_addition","tool":{"type":"tool_reference","name":"tool_search","tool_name":"cpa_tool_search"}},{"type":"tool_removal","tool":{"definition":{"name":"Removed"}}}]},{"role":"developer","content":[{"type":"tool_addition","tool":{"definition":{"name":"DeveloperOnly"}}}]},{"role":"user","content":[{"type":"tool_addition","tool":{"definition":{"name":"UserOnly"}}},{"type":"tool_search_tool_result","content":[]},{"type":"tool_result","content":{}},{"type":"tool_reference","tool_name":12},{"type":"tool_use","name":"ToolSearch"}]}]})", negative)) { CHECK(false); return; }
    for (bool builtin : {false, true}) {
        auto expected = negative;
        const std::string alias = builtin ? "_ToolSearch" : "tool_search";
        expected.find("tools")->as_array()[0].set("name", JsonValue::make_string(alias));
        expected.find("messages")->as_array()[2].find("content")->as_array()[4].set("name", JsonValue::make_string(alias));
        const auto result = rewrite_gpt_compat_request(json_stringify(negative), {}, builtin);
        CHECK_EQ(result.body, json_stringify(expected));
        CHECK(result.error.empty() && result.tool_aliases == GptToolAliases({{alias, "ToolSearch"}}));
    }
}

void test_gpt_tool_mapping_deferred_rpc() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    ZeroConfigFixture f(mapping_providers);
    JsonValue inline_body, search_body;
    if (!json_parse(R"({"messages":[{"role":"system","content":[{"type":"tool_addition","tool":{"type":"tool_definition","definition":{"name":"InlineRun","input_schema":{"type":"object","properties":{"name":{"const":"InlineRun"}}}}}}]},{"role":"assistant","content":[{"type":"tool_use","id":"original-id","name":"InlineRun","input":{"name":"InlineRun"}}]},{"role":"user","content":[{"type":"tool_result","tool_use_id":"original-id","content":[{"type":"tool_reference","name":"InlineRun"}]}]}]})", inline_body) ||
        !json_parse(R"({"tools":[{"name":"InlineRun","defer_loading":true},{"name":"ToolSearch"}],"messages":[{"role":"assistant","content":[{"type":"tool_use","name":"ToolSearch","input":{"query":"select:InlineRun"}}]},{"role":"user","content":[{"type":"tool_result","content":[{"type":"tool_reference","tool_name":"InlineRun"},{"type":"tool_reference","name":"tool_search"}]}]}]})", search_body)) { CHECK(false); return; }
    auto expected_inline = inline_body, expected_search = search_body;
    expected_inline.find("messages")->as_array()[0].find("content")->as_array()[0].find("tool")->find("definition")->set("name", JsonValue::make_string("_InlineRun"));
    expected_inline.find("messages")->as_array()[1].find("content")->as_array()[0].set("name", JsonValue::make_string("_InlineRun"));
    expected_inline.find("messages")->as_array()[2].find("content")->as_array()[0].find("content")->as_array()[0].set("name", JsonValue::make_string("_InlineRun"));
    expected_search.find("tools")->as_array()[0].set("name", JsonValue::make_string("_InlineRun"));
    expected_search.find("tools")->as_array()[1].set("name", JsonValue::make_string("_ToolSearch"));
    expected_search.find("messages")->as_array()[0].find("content")->as_array()[0].set("name", JsonValue::make_string("_ToolSearch"));
    expected_search.find("messages")->as_array()[1].find("content")->as_array()[0].find("content")->as_array()[0].set("tool_name", JsonValue::make_string("_InlineRun"));
    const auto raw = json_stringify(inline_body), expected = json_stringify(expected_inline);
    for (bool dynamic : {false, true}) for (int mode : {0, 1, 2}) {
        const auto id = std::string(dynamic ? "inline-" : "search-") + std::to_string(mode);
        CHECK_EQ(mapping_decoded(mapping_request(f, id, dynamic ? raw : json_stringify(search_body), mode != 0)),
                 dynamic ? expected : json_stringify(expected_search));
        JsonValue wire, target;
        if (!json_parse(mapping_reply({"_InlineRun", "__InlineRun", "_ToolSearch"}), wire)) { CHECK(false); return; }
        for (const char* type : {"server_tool_use", "mcp_tool_use"}) {
            auto block = JsonValue::make_object();
            block.set("type", JsonValue::make_string(type));
            block.set("name", JsonValue::make_string("_InlineRun"));
            wire.find("content")->as_array().push_back(std::move(block));
        }
        target = wire;
        target.find("content")->as_array()[1].set("name", JsonValue::make_string("InlineRun"));
        if (!dynamic) target.find("content")->as_array()[3].set("name", JsonValue::make_string("ToolSearch"));
        CHECK_EQ(mapping_response(f, id, json_stringify(wire), mode != 0), json_stringify(target));
        if (mode == 1) CHECK_EQ(mapping_response(f, id, mapping_start("_InlineRun"), true), mapping_start("InlineRun"));
        if (mode == 2) CHECK_EQ(mapping_response(f, id, mapping_frames({"_InlineRun"}, json_stringify(wire)), true),
                               mapping_frames({"InlineRun"}, json_stringify(target)));
    }
    auto update = [&](bool enabled) {
        auto state = management_call(*f.core, "GET", "/state");
        const auto* revision = state.body.find("ui_revision");
        if (!revision) { CHECK(false); return; }
        auto patch = JsonValue::make_object(), sites = JsonValue::make_array();
        patch.set("ui_revision", *revision);
        sites.as_array().push_back(JsonValue::make_string(public_provider_key(f.catalog.providers.at(1).provider_key)));
        patch.set("gpt_compat_sites", std::move(sites));
        patch.set("gpt_client_compat", JsonValue::make_bool(enabled));
        CHECK_EQ(management_call(*f.core, "PUT", "/gpt-compat", &patch).status, 200);
    };
    update(true);
    auto manual = search_body;
    manual.find("tools")->as_array()[1].set("name", JsonValue::make_string("tool_search"));
    manual.find("messages")->as_array()[0].find("content")->as_array()[0].set("name", JsonValue::make_string("tool_search"));
    CHECK_EQ(mapping_decoded(mapping_request(f, "deferred-manual", json_stringify(search_body), false, 1)), json_stringify(manual));
    CHECK_EQ(mapping_response(f, "deferred-manual", mapping_reply({"_InlineRun", "tool_search"}), false), mapping_reply({"_InlineRun", "ToolSearch"}));
    check_gpt_request_passthrough(mapping_request(f, "deferred-other", raw, false, 2), raw);
    check_gpt_request_passthrough(mapping_request(f, "deferred-source", raw, false, 0, "openai"), raw);
    check_gpt_request_passthrough(mapping_request(f, "deferred-model", raw, false, 0, "claude", "other-model", "other-model"), raw);
    update(false);
    for (size_t site : {size_t(0), size_t(1)}) {
        const auto id = "deferred-off-" + std::to_string(site);
        check_gpt_request_passthrough(mapping_request(f, id, raw, true, site), raw);
        CHECK_EQ(mapping_response(f, id, mapping_start("_InlineRun"), true), mapping_start("_InlineRun"));
    }
    update(true);

    auto other = inline_body, expected_other = expected_inline;
    JsonValue unknown;
    if (!json_parse(R"({"type":"tool_reference","name":"_InlineRun"})", unknown)) { CHECK(false); return; }
    other.find("messages")->as_array()[2].find("content")->as_array().push_back(unknown);
    expected_other.find("messages")->as_array()[0].find("content")->as_array()[0].find("tool")->find("definition")->set("name", JsonValue::make_string("__InlineRun"));
    expected_other.find("messages")->as_array()[1].find("content")->as_array()[0].set("name", JsonValue::make_string("__InlineRun"));
    expected_other.find("messages")->as_array()[2].find("content")->as_array()[0].find("content")->as_array()[0].set("name", JsonValue::make_string("__InlineRun"));
    expected_other.find("messages")->as_array()[2].find("content")->as_array().push_back(unknown);
    const auto other_raw = json_stringify(other), other_expected = json_stringify(expected_other);
    const auto wire = mapping_reply({"_InlineRun", "__InlineRun"});
    const auto restored = mapping_reply({"InlineRun", "__InlineRun"});
    const auto other_restored = mapping_reply({"_InlineRun", "InlineRun"});
    auto event = [&](const char* id, const std::string& text, const char* model = "gpt-6.1-sol") {
        return make_gpt_intercept_event(id, "claude", "route-x", model, f.auth(), text, true);
    };
    for (const char* outcome : {"succeeded", "failed", "canceled"}) {
        mapping_rpc(f, "request.intercept_before", event("inline-A", raw, "route-x"));
        mapping_rpc(f, "request.intercept_before", event("inline-B", other_raw, "route-x"));
        auto a = std::async(std::launch::async, mapping_worker, std::ref(f), "request.intercept_after", event("inline-A", raw));
        auto b = std::async(std::launch::async, mapping_worker, std::ref(f), "request.intercept_after", event("inline-B", other_raw));
        CHECK_EQ(mapping_decoded(a.get().checked()), expected);
        CHECK_EQ(mapping_decoded(b.get().checked()), other_expected);
        auto rb = std::async(std::launch::async, mapping_worker, std::ref(f), "response.intercept_stream_chunk", make_gpt_response_event("inline-B", wire, true));
        auto ra = std::async(std::launch::async, mapping_worker, std::ref(f), "response.intercept_stream_chunk", make_gpt_response_event("inline-A", wire, true));
        CHECK_EQ(mapping_decoded(ra.get().checked()), restored);
        CHECK_EQ(mapping_decoded(rb.get().checked()), other_restored);
        mapping_rpc(f, "request.complete", "{\"RequestID\":\"inline-A\",\"Outcome\":\"" + std::string(outcome) + "\"}");
        CHECK_EQ(mapping_response(f, "inline-A", wire, true), wire);
        CHECK_EQ(mapping_response(f, "inline-unknown", wire, true), wire);
        CHECK_EQ(mapping_response(f, "inline-B", wire, true), other_restored);
    }
    CHECK_EQ(mapping_decoded(mapping_request(f, "inline-A", raw, true)), expected);
    CHECK_EQ(mapping_decoded(mapping_rpc(f, "request.intercept_after", event("inline-A", other_raw))), other_expected);
    CHECK_EQ(mapping_response(f, "inline-A", wire, true), other_restored);

    for (int mode : {0, 1, 2}) {
        const bool stream = mode != 0;
        const auto id = "inline-reload-" + std::to_string(mode);
        auto execute = [&](bool retry) {
            const auto out = retry ? mapping_rpc(f, "request.intercept_after", event(id.c_str(), other_raw)) : mapping_request(f, id, raw, stream);
            CHECK_EQ(mapping_decoded(out), retry ? other_expected : expected);
            JsonValue env;
            if (!json_parse(out, env)) { CHECK(false); return std::string(); }
            const auto* result = env.find("result");
            const auto* body = result && result->is_object() ? result->find("Body") : nullptr;
            if (!body || !body->is_string()) { CHECK(false); return std::string(); }
            return body->as_string();
        };
        auto reload = [&] { mapping_rpc(f, "plugin.reconfigure", mapping_config(f)); };
        auto response = [&](const std::string& proof) {
            JsonValue req;
            if (!json_parse(make_gpt_response_event(id, wire, stream, -1), req)) { CHECK(false); return std::string(); }
            if (!proof.empty()) req.set("RequestBody", JsonValue::make_string(proof));
            if (!stream) return mapping_decoded(mapping_rpc(f, "response.intercept_after", json_stringify(req)));
            req.set("Body", JsonValue::make_null());
            mapping_rpc(f, "response.intercept_stream_chunk", json_stringify(req));
            return mapping_response(f, id, wire, true);
        };
        const auto first = execute(false);
        if (first.empty()) return;
        if (mode == 2) { CHECK_EQ(response(first), restored); reload(); CHECK_EQ(mapping_response(f, id, wire, true), restored); }
        else {
            reload();
            CHECK_EQ(response(""), wire);
            CHECK_EQ(response(base64_encode(raw)), wire);
            CHECK_EQ(response(first), restored);
        }
        CHECK_EQ(response(base64_encode(raw)), wire);
        CHECK_EQ(response(first), restored);
        const auto second = execute(true);
        CHECK(!second.empty() && first != second);
        reload();
        CHECK_EQ(response(first), wire);
        CHECK_EQ(response(second), other_restored);
        mapping_rpc(f, "request.complete", "{\"RequestID\":\"" + id + "\",\"Outcome\":\"succeeded\"}");
        CHECK_EQ(response(second), wire);
    }
    for (const std::string invalid : {u8"{私有标记", R"({"tools":[1]})", R"({"tools":[{"name":"InlineRun"}],"tool_choice":42})"}) {
        CHECK_EQ(mapping_decoded(mapping_request(f, "inline-error", raw, true)), expected);
        const auto logs = mapping_logs(f);
        CHECK_EQ(mapping_decoded(mapping_rpc(f, "request.intercept_after", event("inline-error", invalid))), invalid);
        check_mapping_warning(f, logs, invalid);
        CHECK_EQ(mapping_response(f, "inline-error", wire, true), wire);
    }
    for (int mode : {0, 1, 2}) {
        CHECK_EQ(mapping_decoded(mapping_request(f, "inline-hook", raw, true)), expected);
        bool hit = false;
        {
            MappingHook hook(gpt_commit_hook, [&] {
                hit = true;
                if (mode == 0) throw std::runtime_error(u8"私有标记");
                if (mode == 1) mapping_rpc(f, "request.complete", R"({"RequestID":"inline-hook","Outcome":"succeeded"})");
                else mapping_rpc(f, "plugin.reconfigure", mapping_config(f));
            });
            check_gpt_request_passthrough(mapping_request(f, "inline-hook", raw, true), raw);
        }
        CHECK(hit);
        CHECK_EQ(mapping_response(f, "inline-hook", wire, true), wire);
    }
    CHECK_EQ(mapping_decoded(mapping_request(f, "inline-response-error", raw, true)), expected);
    for (const auto& invalid : MappingNames{R"({"content":42})", "data: " + wire + u8"\n\ndata: {私有标记\n\n"}) {
        const auto logs = mapping_logs(f);
        CHECK_EQ(mapping_response(f, "inline-response-error", invalid, invalid.front() != '{'), invalid);
        check_mapping_warning(f, logs, invalid);
        CHECK_EQ(mapping_response(f, "inline-response-error", wire, true), restored);
    }
    bool hit = false;
    {
        MappingHook hook(gpt_commit_hook, [&] { hit = true; throw std::runtime_error(u8"私有标记"); });
        CHECK_EQ(mapping_response(f, "inline-response-error", wire, true), wire);
    }
    CHECK(hit);
    CHECK_EQ(mapping_response(f, "inline-response-error", wire, true), restored);
}

void test_gpt_compat_nonstream_response_failure_passthrough() {
    using namespace xctf;
    const std::string providers = R"(api-keys:
  codex:
    - name: "星驰API-Test"
      base-url: https://api.xingchiapi.com/v1
      models: [{name: gpt-6.3-astra, alias: gpt-route}, {name: claude-sonnet-4}]
      keys: [{api-key: sk-gpt-compat-test}]
)";
    ZeroConfigFixture fixture(providers);
    const std::string request_body = json_stringify(make_gpt_compat_body());
    std::string out;
    send_gpt_request(fixture, "gpt-nonstream-failure", "claude", "gpt-route", "gpt-6.3-astra",
                     fixture.auth(), request_body, out);
    const std::vector<std::string> bad_responses = {
        R"({"type":"message","content":[{"type":"tool_use","name":"_ToolSearch","debug":"__response_body_secret__"})",
        R"({"type":"message","content":{"type":"tool_use","name":"_ToolSearch","debug":"__response_body_secret__"}})"
    };
    const std::string marker = "__response_body_secret__";
    for (size_t i = 0; i < bad_responses.size(); ++i) {
        const std::string& raw_body = bad_responses[i];
        const size_t logs_before = fixture.host_logs.size();
        CHECK_EQ(fixture.core->handle_call("response.intercept_after",
            make_gpt_response_event("gpt-nonstream-failure", raw_body, false), out), 0);
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("ok") && env.find("ok")->is_bool() && env.find("ok")->as_bool());
        std::string decoded;
        CHECK(gpt_compat_callback_body(out, decoded));
        CHECK_EQ(decoded, raw_body);
        CHECK_EQ(fixture.host_logs.size(), logs_before + 1);
        if (fixture.host_logs.size() > logs_before) {
            const auto& log = fixture.host_logs.back();
            CHECK(log.find("warn") != std::string::npos);
            CHECK(log.find(raw_body) == std::string::npos);
            CHECK(log.find(marker) == std::string::npos);
            CHECK(log.find(base64_encode(raw_body)) == std::string::npos);
        }
    }
}

void test_gpt_compat_settings_persistence_and_failure() {
    using namespace xctf;
    PersistedState defaults;
    CHECK_EQ(defaults.state_version, uint32_t(1));
    const std::string serialized_default = serialize_persisted_state(defaults);
    JsonValue serialized_json;
    CHECK(json_parse(serialized_default, serialized_json));
    CHECK(serialized_json.find("gpt_client_compat") && serialized_json.find("gpt_client_compat")->as_bool());
    CHECK(serialized_json.find("gpt_identity_replacements") &&
          serialized_json.find("gpt_identity_replacements")->as_array().size() == size_t(3));
    JsonValue legacy_json = serialized_json;
    legacy_json.as_object().erase(std::remove_if(legacy_json.as_object().begin(), legacy_json.as_object().end(),
        [](const auto& kv) { return kv.first == "gpt_client_compat" || kv.first == "gpt_identity_replacements" ||
                                   kv.first == "gpt_compat_sites"; }),
        legacy_json.as_object().end());
    CHECK(!legacy_json.find("gpt_compat_sites"));
    PersistedState legacy_loaded;
    bool unsupported = false;
    CHECK(deserialize_persisted_state(json_stringify(legacy_json), legacy_loaded, unsupported));
    CHECK(legacy_loaded.gpt_client_compat);
    CHECK_EQ(legacy_loaded.gpt_identity_replacements.size(), size_t(3));
    CHECK(legacy_loaded.gpt_compat_sites.empty());
    JsonValue legacy_roundtrip;
    CHECK(json_parse(serialize_persisted_state(legacy_loaded), legacy_roundtrip));
    CHECK(legacy_roundtrip.find("gpt_compat_sites") && legacy_roundtrip.find("gpt_compat_sites")->is_array() &&
          legacy_roundtrip.find("gpt_compat_sites")->as_array().empty());
    PersistedState custom_state;
    custom_state.gpt_client_compat = false;
    custom_state.gpt_identity_replacements = {{"custom", ""}};
    PersistedState custom_loaded;
    CHECK(deserialize_persisted_state(serialize_persisted_state(custom_state), custom_loaded, unsupported));
    CHECK_EQ(custom_loaded.state_version, uint32_t(1));
    CHECK(!custom_loaded.gpt_client_compat);
    CHECK_EQ(custom_loaded.gpt_identity_replacements.size(), size_t(1));
    CHECK_EQ(custom_loaded.gpt_identity_replacements[0].replacement, std::string(""));

    const auto* default_manual_sites = serialized_json.find("gpt_compat_sites");
    CHECK(default_manual_sites && default_manual_sites->is_array() && default_manual_sites->as_array().empty());
    const std::string exact_manual_key = R"(["codex","KeyRuo-Test","https://keyruo.test/v1",""])";
    JsonValue one_manual_site = JsonValue::make_object();
    one_manual_site.set("provider_key", JsonValue::make_string(exact_manual_key));
    one_manual_site.set("provider_name", JsonValue::make_string("KeyRuo-Test"));
    one_manual_site.set("base_url", JsonValue::make_string("https://keyruo.test/v1"));
    JsonValue manual_sites = JsonValue::make_array();
    manual_sites.as_array().push_back(one_manual_site);
    JsonValue manual_json = serialized_json;
    manual_json.set("gpt_compat_sites", manual_sites);
    PersistedState manual_loaded;
    CHECK(deserialize_persisted_state(json_stringify(manual_json), manual_loaded, unsupported));
    JsonValue manual_roundtrip;
    CHECK(json_parse(serialize_persisted_state(manual_loaded), manual_roundtrip));
    const auto* roundtrip_sites = manual_roundtrip.find("gpt_compat_sites");
    CHECK(roundtrip_sites && roundtrip_sites->is_array() && roundtrip_sites->as_array().size() == size_t(1));
    if (roundtrip_sites && roundtrip_sites->is_array() && roundtrip_sites->as_array().size() == size_t(1)) {
        const auto& saved_site = roundtrip_sites->as_array()[0];
        CHECK(saved_site.find("provider_key") && saved_site.find("provider_key")->as_string() == exact_manual_key);
        CHECK(saved_site.find("provider_name") && saved_site.find("provider_name")->as_string() == "KeyRuo-Test");
        CHECK(saved_site.find("base_url") && saved_site.find("base_url")->as_string() == "https://keyruo.test/v1");
    }
    auto manual_sites_rejected = [&](JsonValue sites_value) {
        JsonValue candidate = serialized_json;
        candidate.set("gpt_compat_sites", std::move(sites_value));
        PersistedState parsed;
        bool future = false;
        return !deserialize_persisted_state(json_stringify(candidate), parsed, future);
    };
    CHECK(manual_sites_rejected(JsonValue::make_string("not-an-array")));
    JsonValue malformed_site = one_manual_site;
    malformed_site.set("provider_key", JsonValue::make_string("not-a-four-field-key"));
    JsonValue malformed_sites = JsonValue::make_array();
    malformed_sites.as_array().push_back(std::move(malformed_site));
    CHECK(manual_sites_rejected(std::move(malformed_sites)));
    JsonValue duplicate_sites = JsonValue::make_array();
    duplicate_sites.as_array().push_back(one_manual_site);
    duplicate_sites.as_array().push_back(one_manual_site);
    CHECK(manual_sites_rejected(std::move(duplicate_sites)));
    JsonValue non_codex_site = one_manual_site;
    non_codex_site.set("provider_key", JsonValue::make_string(R"(["claude","KeyRuo-Test","https://keyruo.test/v1",""])"));
    JsonValue non_codex_sites = JsonValue::make_array();
    non_codex_sites.as_array().push_back(std::move(non_codex_site));
    CHECK(manual_sites_rejected(std::move(non_codex_sites)));

    const std::string providers = R"(api-keys:
  codex:
    - name: "星驰API-Settings-Test"
      base-url: https://api.xingchiapi.com/v1
      models: [{name: gpt-6.3-astra, alias: gpt-route}, {name: claude-sonnet-4}]
      keys: [{api-key: sk-gpt-settings-test}]
)";
    ZeroConfigFixture fixture(providers);
    const std::string auth_id = fixture.auth();
    auto get_state = [&]() { return management_call(*fixture.core, "GET", "/state").body; };
    auto put_compat = [&](const JsonValue& update) {
        return management_call(*fixture.core, "PUT", "/gpt-compat", &update);
    };
    auto check_empty_replacements = [&]() {
        const JsonValue current = get_state();
        const auto* table = current.find("gpt_identity_replacements");
        CHECK(table && table->is_array());
        if (table && table->is_array()) CHECK(table->as_array().empty());
    };
    auto update_from_state = [&](const JsonValue& state) {
        JsonValue update = JsonValue::make_object();
        update.set("ui_revision", *state.find("ui_revision"));
        return update;
    };
    JsonValue state = get_state();
    CHECK(state.find("gpt_client_compat") && state.find("gpt_client_compat")->as_bool());
    CHECK(state.find("gpt_identity_replacements") &&
          state.find("gpt_identity_replacements")->as_array().size() == size_t(3));

    std::string out;
    const std::string body = json_stringify(make_gpt_compat_body());
    JsonValue update = update_from_state(state);
    update.set("gpt_client_compat", JsonValue::make_bool(false));
    CHECK_EQ(put_compat(update).status, 200);
    send_gpt_request(fixture, "settings-disabled", "claude", "gpt-route", "gpt-6.3-astra", auth_id, body, out);
    check_gpt_request_passthrough(out, body);

    state = get_state();
    update = update_from_state(state);
    update.set("gpt_client_compat", JsonValue::make_bool(true));
    CHECK_EQ(put_compat(update).status, 200);
    send_gpt_request(fixture, "settings-enabled", "claude", "gpt-route", "gpt-6.3-astra", auth_id, body, out);
    std::string decoded;
    CHECK(gpt_compat_callback_body(out, decoded));
    CHECK(decoded.find("_ToolSearch") != std::string::npos);

    JsonValue replacement = JsonValue::make_object();
    replacement.set("original", JsonValue::make_string(
        "You are Claude Code, Anthropic's official CLI for Claude."));
    replacement.set("replacement", JsonValue::make_string("__gpt_compat_custom_probe__"));
    JsonValue replacements = JsonValue::make_array();
    replacements.as_array().push_back(replacement);
    state = get_state();
    update = update_from_state(state);
    update.set("gpt_identity_replacements", replacements);
    CHECK_EQ(put_compat(update).status, 200);
    send_gpt_request(fixture, "settings-custom", "claude", "gpt-route", "gpt-6.3-astra", auth_id, body, out);
    CHECK(gpt_compat_callback_body(out, decoded));
    JsonValue custom_request;
    CHECK(json_parse(decoded, custom_request));
    CHECK(custom_request.find("system") && custom_request.find("system")->is_string());
    if (custom_request.find("system") && custom_request.find("system")->is_string()) {
        CHECK(custom_request.find("system")->as_string().find("__gpt_compat_custom_probe__") != std::string::npos);
        CHECK(custom_request.find("system")->as_string().find(
            "You are Claude Code, Anthropic's official CLI for Claude.") == std::string::npos);
    }
    CHECK(decoded.find("User says You are Claude Code, Anthropic's official CLI for Claude.") != std::string::npos);

    state = get_state();
    update = update_from_state(state);
    JsonValue empty = JsonValue::make_array();
    update.set("gpt_identity_replacements", empty);
    CHECK_EQ(put_compat(update).status, 200);
    PersistedState disk_state;
    std::string state_path, path_error;
    CHECK(resolve_state_file_path("", fixture.dir, state_path, path_error));
    CHECK(load_state_file(state_path, disk_state, path_error) == StateLoadOutcome::Ok);
    CHECK(disk_state.gpt_identity_replacements.empty());

    state = get_state();
    update = update_from_state(state);
    JsonValue invalid = JsonValue::make_array();
    JsonValue empty_original = JsonValue::make_object();
    empty_original.set("original", JsonValue::make_string(""));
    empty_original.set("replacement", JsonValue::make_string("x"));
    invalid.as_array().push_back(std::move(empty_original));
    update.set("gpt_identity_replacements", invalid);
    CHECK_EQ(put_compat(update).status, 400);
    check_empty_replacements();

    state = get_state();
    update = update_from_state(state);
    JsonValue duplicate = JsonValue::make_array();
    duplicate.as_array().push_back(replacement);
    duplicate.as_array().push_back(replacement);
    update.set("gpt_identity_replacements", std::move(duplicate));
    CHECK_EQ(put_compat(update).status, 400);
    check_empty_replacements();

    state = get_state();
    update = update_from_state(state);
    update.set("gpt_client_compat", JsonValue::make_bool(false));
    const std::string backup_path = state_path + ".task2-backup";
    CHECK(MoveFileA(state_path.c_str(), backup_path.c_str()) != 0);
    CHECK(CreateDirectoryA(state_path.c_str(), nullptr) != 0);
    CHECK(put_compat(update).status >= 400);
    const JsonValue state_after_save_failure = get_state();
    const auto* compat_after_save_failure = state_after_save_failure.find("gpt_client_compat");
    CHECK(compat_after_save_failure && compat_after_save_failure->is_bool() && compat_after_save_failure->as_bool());
    CHECK(RemoveDirectoryA(state_path.c_str()) != 0);
    CHECK(MoveFileA(backup_path.c_str(), state_path.c_str()) != 0);

    state = get_state();
    update = update_from_state(state);
    update.set("gpt_client_compat", JsonValue::make_bool(false));
    CHECK_EQ(put_compat(update).status, 200);
    fixture.core->shutdown();
    fixture.core.reset();
    fixture.start();
    state = get_state();
    const auto* compat_after_restart = state.find("gpt_client_compat");
    CHECK(compat_after_restart && compat_after_restart->is_bool() && !compat_after_restart->as_bool());
    const auto* replacements_after_restart = state.find("gpt_identity_replacements");
    CHECK(replacements_after_restart && replacements_after_restart->is_array() &&
          replacements_after_restart->as_array().empty());
    send_gpt_request(fixture, "settings-restart-disabled", "claude", "gpt-route", "gpt-6.3-astra", auth_id, body, out);
    check_gpt_request_passthrough(out, body);

    // Manual-site persistence and strict management API validation.
    const std::string manual_providers = R"(api-keys:
  codex:
    - name: "KeyRuo-Manual-Test"
      base-url: "https://user:secret@keyruo.test/v1?token=hidden#frag"
      prefix: "rk/"
      models: [{name: gpt-6.3-astra, alias: gpt-keyruo}]
      keys: [{api-key: sk-keyruo-manual-test}]
    - name: "OmniAi-Manual-Test"
      base-url: https://omniai.test/v1
      models: [{name: gpt-6.3-astra, alias: gpt-omniai}]
      keys: [{api-key: sk-omniai-manual-test}]
    - name: "Ambiguous-A"
      base-url: https://shared.test/v1
      models: [{name: gpt-6.3-astra}]
      keys: [{api-key: sk-shared-manual-test}]
    - name: "Ambiguous-B"
      base-url: https://shared.test/v1
      models: [{name: gpt-6.3-astra}]
      keys: [{api-key: sk-shared-manual-test}]
    - name: "No-Credential"
      base-url: https://empty.test/v1
      models: [{name: gpt-6.3-astra}]
      keys: []
  openai-compatibility:
    - name: "Legacy-Manual-Test"
      base-url: https://legacy.test/v1
      models: [{name: gpt-6.3-astra}]
      keys: [{api-key: sk-legacy-manual-test}]
)";
    ZeroConfigFixture manual_fixture(manual_providers);
    auto get_manual_state = [&]() { return management_call(*manual_fixture.core, "GET", "/state").body; };
    auto put_manual_update = [&](const JsonValue& change) {
        return management_call(*manual_fixture.core, "PUT", "/gpt-compat", &change);
    };
    auto make_manual_update = [&](const JsonValue& current) {
        JsonValue change = JsonValue::make_object();
        if (const auto* revision = current.find("ui_revision")) change.set("ui_revision", *revision);
        return change;
    };
    auto manual_public_key = [&](std::string_view provider_name) {
        for (const auto& provider : manual_fixture.catalog.providers) {
            if (provider.provider_name == provider_name) return public_provider_key(provider.provider_key);
        }
        return std::string();
    };
    auto manual_provider_row = [](const JsonValue& current, std::string_view name) -> const JsonValue* {
        const auto* providers_value = current.find("providers");
        if (!providers_value || !providers_value->is_array()) return nullptr;
        for (const auto& row : providers_value->as_array()) {
            const auto* provider_name = row.find("provider_name");
            if (provider_name && provider_name->is_string() && provider_name->as_string() == name) return &row;
        }
        return nullptr;
    };
    auto manual_site_array = [](const JsonValue& current) -> const JsonValue* {
        const auto* sites_value = current.find("gpt_compat_sites");
        return sites_value && sites_value->is_array() ? sites_value : nullptr;
    };
    const JsonValue manual_initial = get_manual_state();
    const auto* catalog_ready = manual_initial.find("gpt_compat_catalog_ready");
    CHECK(catalog_ready && catalog_ready->is_bool() && catalog_ready->as_bool());
    const auto* keyruo_row = manual_provider_row(manual_initial, "KeyRuo-Manual-Test");
    const auto* omni_row = manual_provider_row(manual_initial, "OmniAi-Manual-Test");
    const auto* ambiguous_row = manual_provider_row(manual_initial, "Ambiguous-A");
    const auto* empty_row = manual_provider_row(manual_initial, "No-Credential");
    const auto* legacy_row = manual_provider_row(manual_initial, "Legacy-Manual-Test");
    CHECK(keyruo_row && keyruo_row->find("from_api_keys_codex") && keyruo_row->find("from_api_keys_codex")->as_bool());
    CHECK(keyruo_row && keyruo_row->find("gpt_compat_selectable") && keyruo_row->find("gpt_compat_selectable")->as_bool());
    CHECK(omni_row && omni_row->find("gpt_compat_selectable") && omni_row->find("gpt_compat_selectable")->as_bool());
    CHECK(ambiguous_row && ambiguous_row->find("ambiguous") && ambiguous_row->find("ambiguous")->as_bool());
    CHECK(ambiguous_row && ambiguous_row->find("gpt_compat_selectable") && !ambiguous_row->find("gpt_compat_selectable")->as_bool());
    int64_t empty_key_count = -1;
    const auto* empty_key_count_value = empty_row ? empty_row->find("key_count") : nullptr;
    CHECK(empty_key_count_value && empty_key_count_value->as_int64(empty_key_count) && empty_key_count == 0);
    CHECK(empty_row && empty_row->find("gpt_compat_selectable") && !empty_row->find("gpt_compat_selectable")->as_bool());
    CHECK(legacy_row && legacy_row->find("from_api_keys_codex") && !legacy_row->find("from_api_keys_codex")->as_bool());
    CHECK(legacy_row && legacy_row->find("gpt_compat_selectable") && !legacy_row->find("gpt_compat_selectable")->as_bool());
    ZeroConfigFixture legacy_codex_fixture(R"(codex-api-key:
  - name: "Legacy-Codex-Manual-Test"
    base-url: https://legacy-codex.test/v1
    models: [{name: gpt-6.3-astra}]
    keys: [{api-key: sk-legacy-codex-manual-test}]
)");
    const JsonValue legacy_codex_state = management_call(*legacy_codex_fixture.core, "GET", "/state").body;
    const auto* legacy_codex_row = manual_provider_row(legacy_codex_state, "Legacy-Codex-Manual-Test");
    CHECK(legacy_codex_row && legacy_codex_row->find("from_api_keys_codex") && !legacy_codex_row->find("from_api_keys_codex")->as_bool());
    CHECK(legacy_codex_row && legacy_codex_row->find("gpt_compat_selectable") && !legacy_codex_row->find("gpt_compat_selectable")->as_bool());
    const std::string keyruo_public = manual_public_key("KeyRuo-Manual-Test");
    const std::string omniai_public = manual_public_key("OmniAi-Manual-Test");
    const std::string ambiguous_public = manual_public_key("Ambiguous-A");
    const std::string empty_public = manual_public_key("No-Credential");
    const std::string legacy_public = manual_public_key("Legacy-Manual-Test");
    CHECK(!keyruo_public.empty() && !omniai_public.empty() && !ambiguous_public.empty() &&
          !empty_public.empty() && !legacy_public.empty());
    auto site_list_json = [&](const JsonValue& current) {
        const auto* sites_value = manual_site_array(current);
        return sites_value ? json_stringify(*sites_value) : std::string("<missing>");
    };
    auto put_sites = [&](const JsonValue& current, JsonValue sites_value) {
        JsonValue change = make_manual_update(current);
        change.set("gpt_compat_sites", std::move(sites_value));
        return put_manual_update(change);
    };
    JsonValue selected_sites = JsonValue::make_array();
    selected_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    CHECK_EQ(put_sites(manual_initial, selected_sites).status, 200);
    JsonValue manual_saved = get_manual_state();
    const auto* saved_sites = manual_site_array(manual_saved);
    CHECK(saved_sites && saved_sites->as_array().size() == size_t(1));
    if (saved_sites && saved_sites->as_array().size() == size_t(1)) {
        const auto& saved = saved_sites->as_array()[0];
        CHECK(saved.find("provider_key") && saved.find("provider_key")->as_string() == keyruo_public);
        CHECK(saved.find("provider_name") && saved.find("provider_name")->as_string() == "KeyRuo-Manual-Test");
        CHECK(saved.find("base_url") && saved.find("base_url")->as_string() == "https://keyruo.test/v1");
        CHECK(saved.find("status") && saved.find("status")->as_string() == "active");
    }
    CHECK(json_stringify(manual_saved).find("user:secret") == std::string::npos);
    CHECK(json_stringify(manual_saved).find("token=hidden") == std::string::npos);
    std::string manual_state_path;
    CHECK(resolve_state_file_path("", manual_fixture.dir, manual_state_path, path_error));
    PersistedState manual_disk;
    CHECK(load_state_file(manual_state_path, manual_disk, path_error) == StateLoadOutcome::Ok);
    JsonValue manual_disk_json;
    CHECK(json_parse(serialize_persisted_state(manual_disk), manual_disk_json));
    const auto* disk_sites = manual_disk_json.find("gpt_compat_sites");
    CHECK(disk_sites && disk_sites->is_array() && disk_sites->as_array().size() == size_t(1));
    if (disk_sites && disk_sites->is_array() && disk_sites->as_array().size() == size_t(1)) {
        CHECK(disk_sites->as_array()[0].find("provider_key") &&
              disk_sites->as_array()[0].find("provider_key")->as_string() ==
                  manual_fixture.catalog.providers[0].provider_key);
    }
    auto rejected_sites_preserve_old = [&](JsonValue bad_sites) {
        const JsonValue before = get_manual_state();
        const std::string before_sites = site_list_json(before);
        PersistedState disk_before;
        CHECK(load_state_file(manual_state_path, disk_before, path_error) == StateLoadOutcome::Ok);
        JsonValue disk_before_json;
        CHECK(json_parse(serialize_persisted_state(disk_before), disk_before_json));
        const auto* disk_before_sites = disk_before_json.find("gpt_compat_sites");
        const std::string before_disk_sites = disk_before_sites ? json_stringify(*disk_before_sites) : std::string("<missing>");
        JsonValue update_value = make_manual_update(before);
        update_value.set("gpt_compat_sites", std::move(bad_sites));
        CHECK_EQ(put_manual_update(update_value).status, 400);
        const JsonValue after = get_manual_state();
        CHECK_EQ(site_list_json(after), before_sites);
        if (const auto* before_revision = before.find("ui_revision")) {
            CHECK(after.find("ui_revision") && after.find("ui_revision")->as_string() == before_revision->as_string());
        }
        PersistedState disk_after;
        CHECK(load_state_file(manual_state_path, disk_after, path_error) == StateLoadOutcome::Ok);
        JsonValue disk_after_json;
        CHECK(json_parse(serialize_persisted_state(disk_after), disk_after_json));
        const auto* current_disk_sites = disk_after_json.find("gpt_compat_sites");
        CHECK(current_disk_sites && json_stringify(*current_disk_sites) == before_disk_sites);
    };
    JsonValue duplicate_manual_sites = JsonValue::make_array();
    duplicate_manual_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    duplicate_manual_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    rejected_sites_preserve_old(std::move(duplicate_manual_sites));
    JsonValue unknown_manual_sites = JsonValue::make_array();
    unknown_manual_sites.as_array().push_back(JsonValue::make_string("p-not-in-current-catalog"));
    rejected_sites_preserve_old(std::move(unknown_manual_sites));
    for (const auto& rejected_key : {legacy_public, ambiguous_public, empty_public}) {
        JsonValue rejected = JsonValue::make_array();
        rejected.as_array().push_back(JsonValue::make_string(rejected_key));
        rejected_sites_preserve_old(std::move(rejected));
    }
    JsonValue non_string_sites = JsonValue::make_array();
    non_string_sites.as_array().push_back(JsonValue::make_int(7));
    rejected_sites_preserve_old(std::move(non_string_sites));
    JsonValue invalid_combo = make_manual_update(get_manual_state());
    invalid_combo.set("gpt_client_compat", JsonValue::make_bool(false));
    invalid_combo.set("gpt_identity_replacements", JsonValue::make_array());
    JsonValue invalid_combo_sites = JsonValue::make_array();
    invalid_combo_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    invalid_combo_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    invalid_combo.set("gpt_compat_sites", std::move(invalid_combo_sites));
    CHECK_EQ(put_manual_update(invalid_combo).status, 400);
    const JsonValue after_invalid_combo = get_manual_state();
    CHECK(after_invalid_combo.find("gpt_client_compat") && after_invalid_combo.find("gpt_client_compat")->as_bool());
    CHECK(after_invalid_combo.find("gpt_identity_replacements") &&
          after_invalid_combo.find("gpt_identity_replacements")->as_array().size() == size_t(3));
    CHECK_EQ(site_list_json(after_invalid_combo), site_list_json(manual_saved));
    JsonValue clear_manual_sites = JsonValue::make_array();
    CHECK_EQ(put_sites(get_manual_state(), std::move(clear_manual_sites)).status, 200);
    const JsonValue after_clear_manual_sites = get_manual_state();
    CHECK(manual_site_array(after_clear_manual_sites) && manual_site_array(after_clear_manual_sites)->as_array().empty());
    JsonValue restore_manual_sites = JsonValue::make_array();
    restore_manual_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    CHECK_EQ(put_sites(get_manual_state(), std::move(restore_manual_sites)).status, 200);

    // A real replacement failure must preserve the old file and in-memory list.
    HANDLE held_state = CreateFileA(manual_state_path.c_str(), GENERIC_READ,
                                    FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                    FILE_ATTRIBUTE_NORMAL, nullptr);
    CHECK(held_state != INVALID_HANDLE_VALUE);
    if (held_state != INVALID_HANDLE_VALUE) {
        CHECK(load_state_file(manual_state_path, manual_disk, path_error) == StateLoadOutcome::Ok);
        JsonValue locked_before_disk_json;
        CHECK(json_parse(serialize_persisted_state(manual_disk), locked_before_disk_json));
        const auto* locked_before_disk_sites = locked_before_disk_json.find("gpt_compat_sites");
        const std::string locked_before_disk_sites_json = locked_before_disk_sites
            ? json_stringify(*locked_before_disk_sites) : std::string("<missing>");
        PersistedState direct_candidate = manual_disk;
        direct_candidate.gpt_client_compat = false;
        uint64_t direct_observed = manual_disk.disk_version;
        CHECK(save_state_cas(manual_state_path, manual_disk.disk_version, direct_candidate,
                             direct_observed, path_error) == StateWriteOutcome::WriteFailed);
        CHECK(path_error.find("replace_state_failed:") == 0);
        const JsonValue before_failed_put = get_manual_state();
        JsonValue failed_sites = JsonValue::make_array();
        failed_sites.as_array().push_back(JsonValue::make_string(omniai_public));
        JsonValue failed_update = make_manual_update(before_failed_put);
        failed_update.set("gpt_compat_sites", std::move(failed_sites));
        const auto failed_put = put_manual_update(failed_update);
        CHECK_EQ(failed_put.status, 502);
        const JsonValue after_failed_put = get_manual_state();
        CHECK_EQ(site_list_json(after_failed_put), site_list_json(before_failed_put));
        CHECK(after_failed_put.find("gpt_client_compat") && after_failed_put.find("gpt_client_compat")->as_bool());
        PersistedState failed_disk;
        CHECK(load_state_file(manual_state_path, failed_disk, path_error) == StateLoadOutcome::Ok);
        CHECK_EQ(failed_disk.disk_version, manual_disk.disk_version);
        JsonValue failed_disk_json;
        CHECK(json_parse(serialize_persisted_state(failed_disk), failed_disk_json));
        const auto* failed_disk_sites = failed_disk_json.find("gpt_compat_sites");
        CHECK(failed_disk_sites && json_stringify(*failed_disk_sites) == locked_before_disk_sites_json);
        CloseHandle(held_state);
    }

    // A stale page revision is separate from a real disk CAS conflict.
    const JsonValue stale_manual_page = get_manual_state();
    JsonValue changed_sites = JsonValue::make_array();
    changed_sites.as_array().push_back(JsonValue::make_string(omniai_public));
    CHECK_EQ(put_sites(stale_manual_page, changed_sites).status, 200);
    JsonValue stale_sites = JsonValue::make_array();
    stale_sites.as_array().push_back(JsonValue::make_string(keyruo_public));
    JsonValue stale_manual_update = make_manual_update(stale_manual_page);
    stale_manual_update.set("gpt_compat_sites", std::move(stale_sites));
    CHECK_EQ(put_manual_update(stale_manual_update).status, 409);
    const JsonValue after_stale_manual = get_manual_state();
    CHECK(after_stale_manual.find("disk_conflict") && !after_stale_manual.find("disk_conflict")->as_bool());
    JsonValue expected_changed_site = JsonValue::make_object();
    expected_changed_site.set("provider_key", JsonValue::make_string(omniai_public));
    expected_changed_site.set("provider_name", JsonValue::make_string("OmniAi-Manual-Test"));
    expected_changed_site.set("base_url", JsonValue::make_string("https://omniai.test/v1"));
    expected_changed_site.set("status", JsonValue::make_string("active"));
    JsonValue expected_changed_sites = JsonValue::make_array();
    expected_changed_sites.as_array().push_back(std::move(expected_changed_site));
    CHECK_EQ(site_list_json(after_stale_manual), json_stringify(expected_changed_sites));
    JsonValue keyruo_again = JsonValue::make_array();
    keyruo_again.as_array().push_back(JsonValue::make_string(keyruo_public));
    CHECK_EQ(put_sites(get_manual_state(), std::move(keyruo_again)).status, 200);

    CHECK(load_state_file(manual_state_path, manual_disk, path_error) == StateLoadOutcome::Ok);
    FoldRule manual_external_rule; manual_external_rule.id = "manual-external-rule";
    manual_external_rule.provider_key = "external"; manual_external_rule.models = {"gpt-6.3-astra"};
    manual_disk.rules.push_back(manual_external_rule);
    TriggerRecord manual_external_record; manual_external_record.id = "manual-external-record";
    manual_external_record.stable_key = "manual-external";
    manual_disk.records.push_back(manual_external_record);
    uint64_t manual_external_version = 0;
    CHECK(save_state_cas(manual_state_path, manual_disk.disk_version, manual_disk,
                         manual_external_version, path_error) == StateWriteOutcome::Ok);
    const JsonValue before_manual_disk_conflict = get_manual_state();
    JsonValue conflicting_sites = JsonValue::make_array();
    conflicting_sites.as_array().push_back(JsonValue::make_string(omniai_public));
    CHECK_EQ(put_sites(before_manual_disk_conflict, std::move(conflicting_sites)).status, 409);
    const JsonValue after_manual_disk_conflict = get_manual_state();
    CHECK(after_manual_disk_conflict.find("disk_conflict") && after_manual_disk_conflict.find("disk_conflict")->as_bool());
    CHECK_EQ(site_list_json(after_manual_disk_conflict), site_list_json(before_manual_disk_conflict));
    PersistedState after_manual_external_disk;
    CHECK(load_state_file(manual_state_path, after_manual_external_disk, path_error) == StateLoadOutcome::Ok);
    CHECK_EQ(after_manual_external_disk.rules.size(), manual_disk.rules.size());
    CHECK_EQ(after_manual_external_disk.records.size(), manual_disk.records.size());
    CHECK_EQ(serialize_persisted_state(after_manual_external_disk), serialize_persisted_state(manual_disk));

    // A pure manual-list save must not invalidate an already-started fold request.
    const std::string race_providers = R"(api-keys:
  codex:
    - name: "KeyRuo-Race-Test"
      base-url: https://keyruo-race.test/v1
      models: [{name: gpt-6.3-astra, alias: gpt-race}]
      keys: [{api-key: sk-keyruo-race-test}]
    - name: "OmniAi-Race-Test"
      base-url: https://omniai-race.test/v1
      models: [{name: gpt-6.3-astra, alias: gpt-race-other}]
      keys: [{api-key: sk-omniai-race-test}]
)";
    ZeroConfigFixture race_fixture(race_providers, {"gpt-6.3-astra"}, false, false, 95, 40);
    const std::string race_auth = race_fixture.auth();
    const std::string race_id = "manual-list-save-during-fold";
    const std::string race_raw = make_claude_tool_req(95);
    PluginConfig race_cfg;
    const auto expected_race_fold = fold_request_body("claude", race_raw, race_cfg);
    CHECK(expected_race_fold.status == FoldStatus::Folded);
    const auto race_before = make_gpt_intercept_event(race_id, "claude", "gpt-race", "gpt-race",
                                                      race_auth, race_raw, false);
    CHECK_EQ(race_fixture.core->handle_call("request.intercept_before", race_before, out), 0);
    const JsonValue race_state = management_call(*race_fixture.core, "GET", "/state").body;
    JsonValue race_site = JsonValue::make_array();
    race_site.as_array().push_back(JsonValue::make_string(public_provider_key(race_fixture.catalog.providers[1].provider_key)));
    JsonValue race_update = JsonValue::make_object();
    race_update.set("ui_revision", *race_state.find("ui_revision"));
    race_update.set("gpt_compat_sites", std::move(race_site));
    CHECK_EQ(management_call(*race_fixture.core, "PUT", "/gpt-compat", &race_update).status, 200);
    const auto race_after = make_gpt_intercept_event(race_id, "claude", "gpt-race", "gpt-6.3-astra",
                                                     race_auth, race_raw, false);
    CHECK_EQ(race_fixture.core->handle_call("request.intercept_after", race_after, out), 0);
    std::string race_decoded;
    CHECK(gpt_compat_callback_body(out, race_decoded));
    CHECK_EQ(race_decoded, expected_race_fold.body);

    // An external CAS write must survive a stale compatibility-settings revision.
    CHECK(load_state_file(state_path, disk_state, path_error) == StateLoadOutcome::Ok);
    FoldRule rule_a; rule_a.id = "task2-rule-a"; rule_a.provider_key = "task2"; rule_a.models = {"m"};
    FoldRule rule_b = rule_a; rule_b.id = "task2-rule-b";
    disk_state.rules = {rule_a};
    TriggerRecord record_a; record_a.id = "task2-record-a"; record_a.stable_key = "a";
    TriggerRecord record_b = record_a; record_b.id = "task2-record-b"; record_b.stable_key = "b";
    disk_state.records = {record_a};
    uint64_t observed = 0;
    CHECK(save_state_cas(state_path, disk_state.disk_version, disk_state, observed, path_error) == StateWriteOutcome::Ok);
    const uint64_t concurrent_version = disk_state.disk_version;
    disk_state.rules.push_back(rule_b);
    disk_state.records.push_back(record_b);
    CHECK(save_state_cas(state_path, concurrent_version, disk_state, observed, path_error) == StateWriteOutcome::Ok);
    const auto stale_revision = get_state();
    JsonValue stale_update = update_from_state(stale_revision);
    stale_update.set("gpt_client_compat", JsonValue::make_bool(true));
    CHECK_EQ(put_compat(stale_update).status, 409);
    PersistedState after_conflict;
    CHECK(load_state_file(state_path, after_conflict, path_error) == StateLoadOutcome::Ok);
    CHECK_EQ(after_conflict.rules.size(), size_t(2));
    CHECK_EQ(after_conflict.records.size(), size_t(2));
    CHECK_EQ(after_conflict.rules[0].id, std::string("task2-rule-a"));
    CHECK_EQ(after_conflict.rules[1].id, std::string("task2-rule-b"));
    CHECK_EQ(after_conflict.records[0].id, std::string("task2-record-a"));
    CHECK_EQ(after_conflict.records[1].id, std::string("task2-record-b"));
}

void test_zero_config_execution_name_and_enrollment() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    const std::string providers = R"(openai-compatibility:
  - name: hot
    base-url: https://hot.test/v1
    api-key-entries: [{api-key: first}, {api-key: second}]
    models: [{name: m-NEW, alias: new-route}, {name: m-old, alias: old-route}, {name: Canon}]
)";
    {
        ZeroConfigFixture f(providers, {"m-NEW"}, true);
        CHECK(f.request("changed-alias", "old-route", "m-NEW"));
        CHECK(!f.request("unselected", "new-route", "m-old"));
        CHECK(!f.request("other-key", "old-route", "m-NEW", f.auth(1)));
        f.request("scope-enroll", "unknown", "DYNAMIC(high)", f.auth(1)); f.fail("scope-enroll");
        auto state = management_call(*f.core, "GET", "/state").body;
        CHECK_EQ(state.find("rules")->as_array().size(), size_t(1));
        CHECK_EQ(state.find("rules")->as_array()[0].find("models")->as_array().size(), size_t(1));
    }
    for (bool reverse : {false, true}) {
        ProviderCredential c;
        c.routing_models = reverse ? std::vector<OrderedModel>{{"M(high)","literal"},{"M","base"}} :
                                     std::vector<OrderedModel>{{"M","base"},{"M(high)","literal"}};
        RuntimeCredentialMatch match; match.credential = c; match.selected_models = {"m"};
        CHECK(matches_execution_model(match, "base", "m(low)"));
        CHECK(!matches_execution_model(match, "base(high)", "m(high)"));
        match.selected_models = {"m(high)"};
        CHECK(!matches_execution_model(match, "literal", "m"));
        CHECK(!matches_execution_model(match, "literal", "m(high)"));
        match.selected_models.insert("m"); CHECK(matches_execution_model(match, "base(high)", "m(high)"));
        c.prefix = "P"; c.excluded_models = {"blocked*"}; c.routing_models.push_back({"M", "blocked-alias"});
        CHECK(!execution_model_allowed(c, "P/BLOCKED-alias(high)", "M(low)"));
        CHECK(execution_model_allowed(c, "base", "M(low)"));
        c.excluded_models = {"m*"}; CHECK(!execution_model_allowed(c, "base", "M(low)"));
        c.excluded_models.clear();
        std::string stored; bool fallback = true;
        CHECK(resolve_enrollment_model(c, "literal", "m(high)", stored, fallback));
        CHECK_EQ(stored, std::string("M(high)"));
        CHECK(!fallback);
    }
    {
        PersistedState state;
        FoldRule rule; rule.id = "optional"; rule.provider_key = "site";
        rule.models = {"DYNAMIC"}; rule.fallback_models = {"DYNAMIC"}; rule.enabled = true;
        state.rules.push_back(rule);
        PersistedState parsed; bool unsupported = false;
        CHECK(deserialize_persisted_state(serialize_persisted_state(state), parsed, unsupported));
        CHECK(parsed.rules[0].fallback_models == std::vector<std::string>{"DYNAMIC"});
        JsonValue old_rule; CHECK(json_parse(R"({"id":"old","models":["Canon"],"enabled":false})", old_rule));
        FoldRule legacy; CHECK(parse_fold_rule(old_rule, legacy)); CHECK(legacy.fallback_models.empty());
        old_rule.set("fallback_models", [] { auto a=JsonValue::make_array();a.as_array().push_back(JsonValue::make_string("FORGED"));return a;}());
        CHECK(parse_fold_rule(old_rule, legacy));
        CHECK(legacy.fallback_models == std::vector<std::string>{"FORGED"});
    }
    {
        ZeroConfigFixture f(providers);
        CHECK(!f.request("canon", "stale-alias", "CANON(high)")); f.fail("canon");
        CHECK(!f.request("dynamic", "no-directory-alias", "DYNAMIC(high)")); f.fail("dynamic");
        auto state = management_call(*f.core, "GET", "/state").body;
        auto& rules = state.find("rules")->as_array(); CHECK_EQ(rules.size(), size_t(1));
        if (rules.empty()) return;
        CHECK_EQ(rules[0].find("models")->as_array().size(), size_t(2));
        CHECK_EQ(rules[0].find("models")->as_array()[0].as_string(), std::string("Canon"));
        const auto* fallback = rules[0].find("fallback_models"); CHECK(fallback && fallback->is_array());
        if (fallback && !fallback->as_array().empty()) CHECK_EQ(fallback->as_array()[0].as_string(), std::string("DYNAMIC"));
        CHECK(f.request("fallback-hit", "unmapped", "dynamic(low)"));
        f.request("duplicate", "unmapped", "dynamic(high)"); f.fail("duplicate");
        CHECK_EQ(management_call(*f.core,"GET","/state").body.find("rules")->as_array()[0].find("models")->as_array().size(), size_t(2));
        f.core->shutdown(); f.core.reset(); ++f.boot->created_at; f.start();
        CHECK_EQ(management_call(*f.core,"POST","/refresh").status, 200);
        CHECK(f.request("after-restart", "unmapped", "DYNAMIC(low)"));
        state = management_call(*f.core,"GET","/state").body;
        JsonValue rule = state.find("rules")->as_array()[0], update = JsonValue::make_object();
        rule.find("models")->as_array().push_back(JsonValue::make_string("m-old"));
        update.set("ui_revision", *state.find("ui_revision")); update.set("rule",rule);
        auto saved = management_call(*f.core,"PUT","/rules",&update); CHECK_EQ(saved.status,200);
        CHECK(f.request("after-edit", "unmapped", "dynamic(low)"));
        {
            std::lock_guard<std::mutex> lock(f.inputs_mu);
            const auto pos = f.yaml.find("{name: Canon}]");
            CHECK(pos != std::string::npos);
            if (pos == std::string::npos) return;
            f.yaml.insert(pos + sizeof("{name: Canon}") - 1, ", {name: Dynamic}");
            for (auto& row : f.host_models.find("result")->find("credentials")->as_array())
                row.find("models")->as_array().push_back(JsonValue::make_string("Dynamic"));
        }
        CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
        CHECK(f.request("promoted-exact", "Dynamic", "dynamic"));
        CHECK(f.request("promoted-suffix", "Dynamic(low)", "DYNAMIC(low)"));
        f.core->shutdown(); f.core.reset(); ++f.boot->created_at; f.start();
        CHECK(f.request("promoted-restart", "Dynamic", "dynamic"));
        saved = management_call(*f.core, "GET", "/state");
        rule = saved.body.find("rules")->as_array()[0];
        JsonValue selected = JsonValue::make_array(); selected.as_array().push_back(JsonValue::make_string("Canon"));
        rule.set("models",selected); update.set("rule",rule); update.set("ui_revision",*saved.body.find("ui_revision"));
        saved = management_call(*f.core,"PUT","/rules",&update); CHECK_EQ(saved.status,200);
        CHECK(!f.request("after-remove", "unmapped", "dynamic(low)"));
        CHECK(saved.body.find("rules")->as_array()[0].find("fallback_models")->as_array().empty());
        rule.set("models", [] { auto a=JsonValue::make_array();a.as_array().push_back(JsonValue::make_string("FORGED"));return a;}());
        rule.set("fallback_models",*rule.find("models")); update.set("rule",rule); update.set("ui_revision",*saved.body.find("ui_revision"));
        CHECK_EQ(management_call(*f.core,"POST","/rules",&update).status,400);
    }
}

void test_zero_config_duplicate_model_alias_exclusion() {
    for (bool blocked_first : {true, false}) {
        const char* routes = blocked_first ? "{name: M, alias: blocked}, {name: M, alias: good}" :
                                             "{name: M, alias: good}, {name: M, alias: blocked}";
        ZeroConfigFixture f(std::string("claude-api-key:\n"
            "  - api-key: synthetic\n"
            "    base-url: https://aliases.test\n"
            "    excluded-models: [blocked]\n"
            "    models: [") + routes + "]\n", {"M"});
        CHECK(f.request("available-alias", "good", "M"));
        CHECK(!f.request("excluded-alias", "blocked", "M"));
    }
}

void test_hot_refresh_per_credential_readiness() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    const std::string providers = R"(openai-compatibility:
  - name: hot
    base-url: https://hot.test/v1
    api-key-entries: [{api-key: first}, {api-key: removed}]
    models: [{name: M, alias: old-route}]
)";
    ZeroConfigFixture f(providers, {"M"});
    const auto a = f.auth(), removed = f.auth(1);
    CHECK(f.request("warm-a", "old-route", "M", a));
    CHECK(f.request("warm-removed", "old-route", "M", removed));

    ProviderCatalog next;
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        f.yaml.replace(f.yaml.find("api-key: removed"), sizeof("api-key: removed") - 1, "api-key: added");
        f.yaml.replace(f.yaml.find("alias: old-route"), sizeof("alias: old-route") - 1, "alias: new-route");
        CHECK(extract_provider_catalog(f.yaml, next));
    }
    const auto b = next.providers[0].credentials[1].auth_id;
    CHECK(b != a && b != removed);
    CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
    CHECK(f.request("lagging-a", "old-route", "M", a));
    CHECK(!f.request("deleted-key", "old-route", "M", removed));
    CHECK(!f.request("pending-key", "new-route", "M", b));
    CHECK_EQ(management_call(*f.core, "GET", "/state").body.find("directory_status")->as_string(), std::string("ready"));
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        auto& rows = f.host_models.find("result")->find("credentials")->as_array();
        auto row = rows[0];
        row.set("id", JsonValue::make_string(b));
        row.find("models")->as_array()[0] = JsonValue::make_string("new-route");
        rows.push_back(std::move(row));
    }
    CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
    CHECK(f.request("ready-new-key", "new-route", "M", b));
    CHECK(!f.request("still-removed", "old-route", "M", removed));
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        auto& rows = f.host_models.find("result")->find("credentials")->as_array();
        auto duplicate = rows.back();
        rows.push_back(std::move(duplicate));
    }
    CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
    CHECK(f.request("unrelated-to-duplicate", "old-route", "M", a));
    CHECK(!f.request("duplicate-key", "new-route", "M", b));
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        f.host_models.set("ok", JsonValue::make_bool(false));
    }
    CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
    CHECK(!f.request("host-list-failed", "old-route", "M", a));
}

struct RefreshTestGate {
    std::promise<void> entered, release;
    std::future<void> entered_signal = entered.get_future();
    std::shared_future<void> open_signal = release.get_future().share();
    std::atomic<bool> first{true}, timed_out{false};
    void block_once() {
        if (first.exchange(false)) {
            entered.set_value();
            timed_out = open_signal.wait_for(std::chrono::seconds(4)) != std::future_status::ready;
        }
    }
};

void test_gpt_tool_mapping_reconfigure_windows() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    const auto wire = mapping_reply(mapped_names);
    const auto simple = json_stringify(mapping_body());
    auto expected = mapping_body();
    expect_mapping_names(expected, mapped_tools, mapped_names);
    for (int mode : {0, 1, 2, 3}) {
        // 0/3：提交时重配尚未应用；1：重配已应用；2：在重配间隙取得请求快照。
        const bool fold = mode == 3;
        ZeroConfigFixture f(mapping_providers, fold ? MappingNames{"gpt-6.1-sol"} : MappingNames{}, false, false, 95, 40);
        CHECK_EQ(mapping_decoded(mapping_request(f, "warm", simple)), json_stringify(expected));
        const auto raw = fold ? json_stringify(mapping_body(95)) : simple;
        mapping_rpc(f, "request.intercept_before", make_gpt_intercept_event("late", "claude", "route-x", "route-x", f.auth(), raw));
        const auto event = make_gpt_intercept_event("late", "claude", "route-x", "gpt-6.1-sol", f.auth(), raw);
        RefreshTestGate p, r;
        auto publish = [&] {
            MappingHook hook(gpt_commit_hook, [&] { p.block_once(); });
            return mapping_worker(f, "request.intercept_after", event);
        };
        auto reconfigure = [&] {
            MappingHook hook(gpt_lifecycle_hook, [&] { r.block_once(); });
            return mapping_worker(f, "plugin.reconfigure", mapping_config(f));
        };
        auto entered = [](RefreshTestGate& gate) {
            const bool ready = gate.entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready;
            CHECK(ready);
            return ready;
        };
        std::future<MappingRpcResult> pending, reload;
        if (mode == 2) {
            reload = std::async(std::launch::async, reconfigure);
            if (entered(r)) pending = std::async(std::launch::async, publish);
        } else {
            pending = std::async(std::launch::async, publish);
            if (entered(p)) reload = std::async(std::launch::async, reconfigure);
        }
        if (!pending.valid() || !reload.valid() || !entered(mode == 2 ? p : r)) {
            p.release.set_value(); r.release.set_value();
            if (pending.valid()) pending.get().checked();
            if (reload.valid()) reload.get().checked();
            return;
        }
        auto apply = [&] { r.release.set_value(); reload.get().checked(); };
        if (mode == 1 || mode == 2) apply();
        p.release.set_value();
        const auto out = pending.get().checked();
        if (fold) {
            const auto ref = fold_request_body("claude", raw, PluginConfig{});
            CHECK(ref.status == FoldStatus::Folded);
            CHECK(mapping_decoded(out) == ref.body);
        } else check_gpt_request_passthrough(out, raw);
        CHECK_EQ(mapping_response(f, "late", wire, false), wire);
        if (reload.valid()) apply();
        CHECK(!p.timed_out && !r.timed_out);
        CHECK(wait_for_gpt_compat_ready(f, f.auth(), "route-x", "gpt-6.1-sol", simple, 200));
        CHECK_EQ(mapping_decoded(mapping_request(f, "fresh", simple)), json_stringify(expected));
        CHECK_EQ(mapping_response(f, "fresh", wire, false), mapping_reply(original_names));
    }
}

void test_zero_config_manual_refresh_waits_for_reconfigure() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    ZeroConfigFixture f(R"(claude-api-key:
  - api-key: synthetic
    base-url: https://hot.test
    models: [{name: M, alias: route}]
)", {"M"});
    const auto old_read = std::make_shared<RefreshTestGate>();
    const auto latest_read = std::make_shared<RefreshTestGate>();
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        f.before_disk_read = [old_read] { old_read->block_once(); };
    }
    auto refresh = std::async(std::launch::async, [&] { return management_call(*f.core, "POST", "/refresh"); });
    CHECK(old_read->entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        f.before_disk_read = [latest_read] { latest_read->block_once(); };
        const auto pos = f.yaml.find("name: M");
        CHECK(pos != std::string::npos);
        if (pos != std::string::npos) f.yaml.replace(pos, sizeof("name: M") - 1, "name: N");
    }
    std::string out;
    CHECK_EQ(f.core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(f.plugin) + "\"}", out), 0);
    old_read->release.set_value();
    CHECK(latest_read->entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(refresh.wait_for(std::chrono::milliseconds(50)) == std::future_status::timeout);
    CHECK(f.request("old-view-until-publication", "route", "M"));
    latest_read->release.set_value();
    const auto result = refresh.get();
    CHECK_EQ(result.status, 200);
    CHECK_EQ(result.body.find("providers")->as_array()[0].find("models")->as_array()[0].find("name")->as_string(), std::string("N"));
    CHECK(!old_read->timed_out && !latest_read->timed_out);
    CHECK(!f.request("no-stale-fold-after-return", "route", "M"));
}

void test_zero_config_atomic_refresh_and_handover() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    ZeroConfigFixture f(R"(claude-api-key:
  - api-key: synthetic
    base-url: https://hot.test
    models: [{name: M, alias: route}]
)", {"M"});
    std::string out;
    const auto before = f.request_event("across-refresh", "route");
    CHECK_EQ(f.core->handle_call("request.intercept_before", json_stringify(before), out), 0);
    const auto old_epoch = *management_call(*f.core, "GET", "/state").body.find("catalog_epoch");
    const auto disk_gate = std::make_shared<RefreshTestGate>();
    const auto host_gate = std::make_shared<RefreshTestGate>();
    {
        std::lock_guard<std::mutex> lock(f.inputs_mu);
        f.before_disk_read = [disk_gate] { disk_gate->block_once(); };
        f.before_host_models = [host_gate] { host_gate->block_once(); };
    }
    auto refresh = std::async(std::launch::async, [&] { return management_call(*f.core, "POST", "/refresh").status; });
    int folded = 0;
    CHECK(disk_gate->entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    for (int i = 0; i < 8; ++i) folded += f.request("disk-" + std::to_string(i), "route", "M") ? 1 : 0;
    disk_gate->release.set_value();
    CHECK(host_gate->entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    for (int i = 0; i < 8; ++i) folded += f.request("host-" + std::to_string(i), "route", "M") ? 1 : 0;
    host_gate->release.set_value();
    CHECK_EQ(refresh.get(), 200);
    CHECK(!disk_gate->timed_out && !host_gate->timed_out);
    CHECK_EQ(folded, 16);
    CHECK(f.request("across-refresh", "route", "M", "", false));
    JsonValue stale = JsonValue::make_object();
    stale.set("catalog_epoch", old_epoch);
    stale.set("config_yaml", JsonValue::make_string(f.yaml));
    CHECK_EQ(management_call(*f.core, "POST", "/catalog-sync", &stale).status, 409);

    f.core->shutdown(); f.core.reset(); ++f.boot->created_at;
    f.boot->previous_process_marker = std::to_string(f.boot->process_id) + ":" + std::to_string(f.boot->created_at) + ":restart";
    int marker_writes = 0;
    f.boot->save_process_marker = [&](std::string_view) { ++marker_writes; return true; };
    HandoverManager old(f.boot->process_id, f.boot->created_at);
    HandoverPayload payload;
    payload.lineage = "legacy-dirty";
    payload.restart_required = true;
    const std::string state_path = f.dir + "\\xingchi-turn-fold-data\\state.json";
    payload.active_path_hash = state_path_hash(state_path);
    HandoverPendingEntry pending;
    std::string err;
    CHECK(load_state_file(state_path, pending.state, err) == StateLoadOutcome::Ok);
    pending.expected_disk_version = pending.state.disk_version;
    pending.state.trigger_turns = 77;
    pending.state.keep_turns = 22;
    payload.pending_by_path.emplace(payload.active_path_hash, pending);
    CHECK(old.publish(payload, err));
    f.start();
    auto state = management_call(*f.core, "GET", "/state").body;
    CHECK(state.find("handover_unconfirmed")->as_bool());
    CHECK(state.find("write_failed")->as_bool());
    CHECK_EQ(state.find("params")->find("trigger_turns")->as_number_raw(), std::string("77"));
    CHECK_EQ(state.find("params")->find("keep_turns")->as_number_raw(), std::string("22"));
    CHECK_EQ(state.find("directory_status")->as_string(), std::string("handover_unconfirmed"));
    CHECK_EQ(marker_writes, 0);
    f.core->shutdown();
}

template <typename Predicate>
bool await_refresh_test(Predicate ready) {
    constexpr int max_steps = 200;
    for (int i = 0; i < max_steps; ++i) {
        if (ready()) return true;
        Sleep(5);
    }
    CHECK(false);
    return false;
}

void test_zero_config_file_cache_and_single_parse() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(15000);
    std::atomic<int64_t> now{0};
    std::atomic<int> body_reads{0}, unchanged{0}, host_calls{0};
    ZeroConfigFixture f(R"(claude-api-key:
  - api-key: 00123
    base-url: https://cache.test
    models: [{name: 0007, alias: route}]
)", {"0007"}, false, true);
    const auto path = f.boot->config_path;
    const auto write = [](const std::string& target, const std::string& data, uint64_t tick) {
        HANDLE h = CreateFileA(target.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h == INVALID_HANDLE_VALUE) return;
        DWORD count = 0;
        CHECK(WriteFile(h, data.data(), static_cast<DWORD>(data.size()), &count, nullptr));
        CHECK_EQ(static_cast<size_t>(count), data.size());
        const FILETIME ft{static_cast<DWORD>(tick), static_cast<DWORD>(tick >> 32)};
        CHECK(SetFileTime(h, nullptr, nullptr, &ft));
        CloseHandle(h);
    };
    const uint64_t tick = 133000000000000000ULL;
    write(path, f.yaml, tick);
    ConfigFileStamp initial, updated;
    std::string yaml, sha, err;
    CHECK(read_config_file(path, nullptr, initial, yaml, sha, err) == ConfigReadOutcome::Read);
    CHECK_EQ(yaml, f.yaml);
    JsonValue json;
    ScopedJsonZero guard(json);
    ProviderCatalog parsed;
    CHECK(parse_catalog_document(yaml, json, parsed));
    CHECK_EQ(parsed.providers[0].models[0].name, std::string("0007"));
    CHECK_EQ(parsed.providers[0].credentials[0].auth_id, f.auth());
    CHECK(read_config_file(path, &initial, updated, yaml, sha, err) == ConfigReadOutcome::Unchanged);
    CHECK(yaml.empty() && sha.empty());
    auto edited = f.yaml;
    edited.replace(edited.find("0007"), 4, "0008");
    write(path, edited, tick + 1234);
    CHECK(read_config_file(path, &initial, updated, yaml, sha, err) == ConfigReadOutcome::Read);
    CHECK_EQ(yaml, edited);
    CHECK_EQ(updated.last_write_100ns, tick + 1234);
    CHECK_EQ(updated.size, initial.size);
    const auto sibling = path + ".replacement";
    write(sibling, f.yaml, tick + 1234);
    CHECK(MoveFileExA(sibling.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING));
    CHECK(read_config_file(path, &updated, initial, yaml, sha, err) == ConfigReadOutcome::Read);
    CHECK_EQ(yaml, f.yaml);
    CHECK(initial.file_index != updated.file_index);
    CHECK_EQ(initial.last_write_100ns, updated.last_write_100ns);

    f.clock = [&] { return now.load(); };
    f.before_host_models = [&] { ++host_calls; };
    f.boot->read_config_file = [&](const ConfigFileStamp* cached, ConfigFileStamp& stamp, std::string& data,
                                  std::string& digest, std::string& reason) {
        const auto result = read_config_file(path, cached, stamp, data, digest, reason);
        if (result == ConfigReadOutcome::Read) ++body_reads;
        if (result == ConfigReadOutcome::Unchanged) ++unchanged;
        return result;
    };
    f.start();
    CHECK_EQ(body_reads.load(), 1);
    CHECK_EQ(host_calls.load(), 1);
    now = 60;
    await_refresh_test([&] { return host_calls.load() == 2; });
    CHECK_EQ(body_reads.load(), 1);
    CHECK_EQ(unchanged.load(), 1);
    CHECK_EQ(management_call(*f.core, "POST", "/refresh").status, 200);
    CHECK_EQ(body_reads.load(), 2);
    CHECK_EQ(host_calls.load(), 3);
    std::string out;
    CHECK_EQ(f.core->handle_call("plugin.reconfigure", "{\"config_yaml\":\"" + base64_encode(f.plugin) + "\"}", out), 0);
    await_refresh_test([&] { return host_calls.load() == 4; });
    CHECK_EQ(body_reads.load(), 3);
    f.core->shutdown();
    DeleteFileA(path.c_str());
    DeleteFileA(sibling.c_str());
}

void test_zero_config_retry_and_unknown_cooldown() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(18000);
    const std::string providers = R"(claude-api-key:
  - api-key: synthetic
    base-url: https://retry.test
    models: [{name: M, alias: route}]
)";
    {
        std::atomic<int64_t> now{0};
        std::atomic<int> host_calls{0};
        ZeroConfigFixture f(providers, {"M"}, false, true);
        auto& rows = f.host_models.find("result")->find("credentials")->as_array();
        auto ready_row = rows[0]; rows.clear();
        f.clock = [&] { return now.load(); };
        f.before_host_models = [&] { ++host_calls; };
        f.start();
        CHECK_EQ(host_calls.load(), 1);
        CHECK(!f.request("pending-not-unknown", "route", "M"));
        for (int poll = 1; poll <= 5; ++poll) {
            now = 2 * poll - 1;
            Sleep(25);
            CHECK_EQ(host_calls.load(), poll);
            now = 2 * poll;
            if (!await_refresh_test([&] { return host_calls.load() == poll + 1; })) break;
        }
        {
            std::lock_guard<std::mutex> lock(f.inputs_mu);
            rows.push_back(std::move(ready_row));
        }
        now = 69;
        Sleep(35);
        CHECK_EQ(host_calls.load(), 6);
        CHECK(!f.request("still-pending", "route", "M"));
        now = 70;
        CHECK(await_refresh_test([&] { return f.request("after-retry-backoff", "route", "M"); }));
        CHECK_EQ(host_calls.load(), 7);
    }
    {
        std::atomic<int64_t> now{0};
        std::atomic<int> reads{0}, host_calls{0};
        ZeroConfigFixture f(R"(api-keys:
  claude:
    - name: retry
      base-url: https://retry.test
      keys: [{api-key: synthetic}]
      models: [{name: M, alias: route}]
)", {"M"}, false, true);
        f.clock = [&] { return now.load(); };
        f.before_disk_read = [&] { ++reads; };
        f.before_host_models = [&] { ++host_calls; };
        f.start();
        const auto gate = std::make_shared<RefreshTestGate>();
        {
            std::lock_guard<std::mutex> lock(f.inputs_mu);
            f.before_disk_read = [&, gate] { ++reads; gate->block_once(); };
            const auto pos = f.yaml.find("{api-key: synthetic}]");
            CHECK(pos != std::string::npos);
            if (pos == std::string::npos) return;
            f.yaml.insert(pos + sizeof("{api-key: synthetic}") - 1, ", {api-key: added}");
            ProviderCatalog next;
            CHECK(extract_provider_catalog(f.yaml, next));
            CHECK_EQ(next.providers.size(), size_t(1));
            if (next.providers.size() != 1) return;
            CHECK_EQ(next.providers[0].credentials.size(), size_t(2));
            if (next.providers[0].credentials.size() != 2) return;
            auto& host_rows = f.host_models.find("result")->find("credentials")->as_array();
            auto row = host_rows[0]; row.set("id", JsonValue::make_string(next.providers[0].credentials[1].auth_id));
            host_rows.push_back(std::move(row));
        }
        const auto added = f.host_models.find("result")->find("credentials")->as_array()[1].find("id")->as_string();
        CHECK(!f.request("first-unknown", "route", "M", added));
        CHECK(gate->entered_signal.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
        now = 1; CHECK(!f.request("repeat-one", "route", "M", "unknown-one"));
        now = 2; CHECK(!f.request("repeat-two", "route", "M", "unknown-two"));
        CHECK_EQ(reads.load(), 2);
        gate->release.set_value();
        CHECK(await_refresh_test([&] { return f.request("new-key-active", "route", "M", added); }));
        CHECK(!gate->timed_out);
        f.fail("first-unknown");
        CHECK_EQ(management_call(*f.core, "GET", "/state").body.find("records")->as_array()[0].find("kind")->as_string(), std::string("recorded_only"));
        CHECK_EQ(host_calls.load(), 2);
        now = 3; CHECK(!f.request("new-window", "route", "M", "unknown-three"));
        CHECK(await_refresh_test([&] { return host_calls.load() == 3; }));
        CHECK_EQ(reads.load(), 3);
    }
}

void test_turn_scan_parity_and_fallback() {
    using namespace xctf;
    PluginConfig cfg;
    cfg.trigger_turns = INT_MAX; cfg.keep_turns = 1;
    const std::string messages = R"({"messages":[{"role":"assistant","content":{"role":"assistant"}},{"role":"assistant"},{"role":"user"}]})";
    const std::string responses = R"({"input":[{"type":"reasoning"},{"role":"assistant"},{"type":"function_call"},{"type":"custom_tool_call"},{"type":"message","role":"assistant"},{"role":"user"},{"type":"function_call"},{"type":"function_call_output"},{"type":"reasoning"}]})";
    const auto parity = [&](std::string_view format, std::string_view body, int count) {
        const auto full = fold_request_body(format, body, cfg);
        CHECK(full.status == FoldStatus::Unchanged);
        CHECK_EQ(full.total_turns, count);
        const auto below = scan_request_turns(format, body, count + 1);
        CHECK(below.state == TurnScanState::BelowThreshold);
        CHECK_EQ(below.turns, count);
        if (count > 0) {
            const auto exact = scan_request_turns(format, body, count);
            CHECK(exact.state == TurnScanState::AtOrAboveThreshold);
            CHECK_EQ(exact.turns, count);
        }
        if (count > 1) CHECK(scan_request_turns(format, body, count - 1).state == TurnScanState::AtOrAboveThreshold);
    };
    parity("claude", messages, 2); parity("OPENAI", messages, 2);
    parity("openai-response", responses, 3); parity("codex", responses, 3);
    parity("codex", R"({"input":"prompt"})", 0);
    parity("codex", "{}", 0);
    std::string deep = R"({"messages":[{"role":"assistant","content":)";
    deep += std::string(1024, '[') + R"({"role":"assistant"})" + std::string(1024, ']') + "}]}";
    parity("claude", deep, 1);
    for (const auto* value : {R"({"input":[{"role":"assistant"},{"role":"assistant"},{"type":"future_type"}]})",
                              R"({"input":[[{}]]})", R"({"input":[{"type":"reasoning","type":"function_call"}]})",
                              R"({"input":[],"input":[]})", R"({"input":"\uD800"})", R"({"input":[)"}) {
        const auto scan = scan_request_turns("codex", value, 2);
        CHECK(scan.state == TurnScanState::Indeterminate);
        CHECK_EQ(scan.turns, -1);
    }
    CHECK(fold_request_body("codex", R"({"input":[{"role":"assistant"},{"role":"assistant"},{"type":"future_type"}]})", cfg).status == FoldStatus::ParseError);
    CHECK(body_cannot_reach_turn_threshold("e30=", INT_MAX));
}

void test_request_probe_decode_and_tree_counters() {
    using namespace xctf;
    ZeroConfigFixture f(R"(claude-api-key:
  - api-key: probe
    base-url: https://probe.test
    models: [{name: M, alias: route}, {name: N, alias: other}]
)", {"M"});
    std::string out;
    const auto request = [&](const char* id, const char* format, const char* path, const char* model,
                             std::string_view body, int decodes, int trees) {
        auto event = f.request_event(id, model);
        event.set("SourceFormat", JsonValue::make_string(format));
        event.set("Body", JsonValue::make_string(base64_encode(body)));
        event.find("Metadata")->set("request_path", JsonValue::make_string(path));
        const auto raw = json_stringify(event);
        CHECK_EQ(f.core->handle_call("request.intercept_before", raw, out), 0);
        test_body_probe = {};
        CHECK_EQ(f.core->handle_call("request.intercept_after", raw, out), 0);
        CHECK_EQ(test_body_probe.decodes, decodes);
        CHECK_EQ(test_body_probe.trees, trees);
        JsonValue response;
        CHECK(json_parse(out, response));
        return *response.find("result");
    };
    const auto short_chat = make_claude_chat_req(1) + std::string(100, ' ');
    const auto long_chat = make_claude_chat_req(5);
    const auto messages = "/v1/messages";
    CHECK(!request("unknown", "gemini", messages, "N", long_chat, 0, 0).find("Body"));
    CHECK(!request("tiny", "claude", messages, "N", "{}", 0, 0).find("Body"));
    CHECK(!request("low-miss", "claude", messages, "N", short_chat, 1, 0).find("Body"));
    CHECK(!request("low-hit", "claude", messages, "M", short_chat, 1, 0).find("Body"));
    CHECK(!request("invalid", "claude", messages, "M", "{", 1, 1).find("Body"));
    auto folded = request("exact-fold", "claude", messages, "M", long_chat, 1, 1);
    CHECK(folded.find("Body"));
    if (folded.find("Body")) {
        std::string actual;
        CHECK(base64_decode(folded.find("Body")->as_string(), actual));
        PluginConfig cfg; cfg.trigger_turns = 4; cfg.keep_turns = 2;
        CHECK_EQ(actual, fold_request_body("claude", long_chat, cfg).body);
    }
    for (bool enabled : {true, false}) {
        auto state = management_call(*f.core, "GET", "/state").body;
        JsonValue settings = JsonValue::make_object();
        settings.set("ui_revision", *state.find("ui_revision"));
        settings.set("auto_enroll_enabled", JsonValue::make_bool(enabled));
        CHECK_EQ(management_call(*f.core, "PUT", "/settings", &settings).status, 200);
        for (const char* path : {messages, "/v1/messages/count_tokens"}) {
            CHECK(!request("generic-400", "claude", path, "N", long_chat, 1, 1).find("Body"));
            CHECK_EQ(f.core->handle_call("request.complete", R"({"RequestID":"generic-400","Outcome":"failed","StatusCode":400,"Error":"bad request"})", out), 0);
            state = management_call(*f.core, "GET", "/state").body;
            const auto& records = state.find("records")->as_array();
            CHECK(!records.empty());
            if (!records.empty()) {
                CHECK_EQ(records.front().find("kind")->as_string(), std::string("suspected"));
                CHECK_EQ(records.front().find("entry_path")->as_string(), std::string(path));
            }
            CHECK_EQ(state.find("rules")->as_array().size(), size_t(1));
        }
    }
}

void test_hot_refresh_verdict_and_alias_remap_gate() {
    using namespace xctf;
    auto make_cat = [](std::vector<OrderedModel> models) {
        ProviderCatalog c;
        ProviderEntry p;
        p.provider_key = "claude|https://api.hot.example";
        p.provider_type = "claude";
        p.provider_name = "HotSite";
        p.base_url = "https://api.hot.example";
        ProviderCredential cred;
        cred.auth_id = "claude:apikey:hot1";
        cred.routing_models = std::move(models);
        p.credentials.push_back(cred);
        c.providers.push_back(p);
        c.by_key[p.provider_key] = 0;
        c.by_auth_id[cred.auth_id].push_back(0);
        return c;
    };
    auto make_runtime = [](std::vector<std::string> exposed) {
        JsonValue resp = JsonValue::make_object();
        resp.set("ok", JsonValue::make_bool(true));
        JsonValue res = JsonValue::make_object();
        JsonValue creds = JsonValue::make_array();
        JsonValue row = JsonValue::make_object();
        row.set("id", JsonValue::make_string("claude:apikey:hot1"));
        JsonValue ms = JsonValue::make_array();
        for (const auto& m : exposed) ms.as_array().push_back(JsonValue::make_string(m));
        row.set("models", std::move(ms));
        creds.as_array().push_back(std::move(row));
        res.set("credentials", std::move(creds));
        resp.set("result", std::move(res));
        return resp;
    };

    // 1. Unambiguous model addition confirmed by runtime -> AutoRecover
    auto prev = make_cat({{"claude-a", ""}});
    auto next_add = make_cat({{"claude-a", ""}, {"claude-b", ""}});
    CHECK(evaluate_catalog_hot_refresh(prev, next_add, make_runtime({"claude-a", "claude-b"})) ==
          CatalogRefreshVerdict::AutoRecover);

    // 2. Deleted model still present in runtime -> RequireRestart
    auto next_del = make_cat({{"claude-a", ""}});
    CHECK(evaluate_catalog_hot_refresh(next_add, next_del, make_runtime({"claude-a", "claude-b"})) ==
          CatalogRefreshVerdict::RequireRestart);

    // 3. Alias remapping (same exposed name "fast", upstream model changed from m1 -> m2) -> RequireRestart
    auto prev_alias = make_cat({{"m1", "fast"}});
    auto next_alias = make_cat({{"m2", "fast"}});
    CHECK(evaluate_catalog_hot_refresh(prev_alias, next_alias, make_runtime({"fast"})) ==
          CatalogRefreshVerdict::RequireRestart);
}

uint64_t observation_count(const xctf::JsonValue& value, const char* key);
const xctf::JsonValue* observation_session(const xctf::JsonValue& snapshot, const std::string& digest);
void observation_conserved(const xctf::JsonValue& value);

const char* observation_providers = R"(openai-compatibility:
  - name: observation
    base-url: https://observation.test/v1
    api-key-entries: [{api-key: synthetic-observation-A}, {api-key: synthetic-observation-B}]
    models: [{name: M}, {name: N}]
  - name: observation-2
    base-url: https://observation-2.test/v1
    api-key-entries: [{api-key: synthetic-observation-C}]
    models: [{name: M}, {name: N}]
)";
xctf::JsonValue observation_rpc_event(ZeroConfigFixture& f, const std::string& id, const std::string& session = "PRIVATE_SESSION", const std::string& body = R"({"messages":[{"role":"user","content":"PRIVATE_CHAT"}]})") {
    using namespace xctf;
    auto event=f.request_event(id,"M");
    auto headers=JsonValue::make_object();if(!session.empty())headers.set("X-Claude-Code-Session-Id",JsonValue::make_string(session));
    event.set("Headers",std::move(headers));event.set("CallerScope",JsonValue::make_string("OPAQUE_SCOPE"));
    event.set("Body",JsonValue::make_string(base64_encode(body)));return event;
}
std::string observation_rpc(xctf::PluginCore& core, const char* method, const xctf::JsonValue& event) {
    std::string out;CHECK_EQ(core.handle_call(method,xctf::json_stringify(event),out),0);return out;
}
void observation_before(xctf::PluginCore& core, xctf::JsonValue event) {
    auto& fields=event.as_object();fields.erase(std::remove_if(fields.begin(),fields.end(),[](const auto& f){return f.first=="Body";}),fields.end());
    (void)observation_rpc(core,"request.intercept_before",event);
}
void observation_complete(xctf::PluginCore& core, const std::string& id, const char* outcome="succeeded") {
    using namespace xctf;
    auto e=JsonValue::make_object();e.set("RequestID",JsonValue::make_string(id));e.set("Outcome",JsonValue::make_string(outcome));
    e.set("StatusCode",JsonValue::make_int(std::string(outcome)=="succeeded"?200:500));
    (void)observation_rpc(core,"request.complete",e);
}
xctf::JsonValue observation_rpc_state(xctf::PluginCore& core) {
    auto panel=management_call(core,"GET","/state").body;
    const auto* obs=panel.find("session_observation");CHECK(obs&&obs->is_object());
    const auto* available=obs&&obs->is_object()?obs->find("available"):nullptr;
    CHECK(available&&available->is_bool());
    return obs&&obs->is_object()?*obs:xctf::JsonValue::make_object();
}
void test_session_observation_rpc_terminals() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);ZeroConfigFixture f(observation_providers,{"M"},false,false,97,60);
    auto initial=observation_rpc_state(*f.core);if(!initial.find("available"))return;CHECK(initial.find("available")->as_bool());
    auto event=observation_rpc_event(f,"before-cancel");observation_before(*f.core,event);
    observation_complete(*f.core,"before-cancel","canceled");
    auto state=observation_rpc_state(*f.core);const auto* sessions=state.find("sessions"),*u=state.find("unattributed");
    CHECK(sessions&&sessions->is_array()&&sessions->as_array().empty());CHECK(u);if(!u)return;
    CHECK_EQ(observation_count(*u,"canceled"),uint64_t(1));CHECK_EQ(observation_count(*u,"in_flight"),uint64_t(0));
    for(const char* outcome:{"succeeded","failed","canceled","rejected","success"}) {
        auto e=observation_rpc_event(f,outcome);observation_before(*f.core,e);
        CHECK_EQ(observation_rpc(*f.core,"request.intercept_after",e),std::string(R"({"ok":true,"result":{}})"));
        auto response=JsonValue::make_object();response.set("RequestID",JsonValue::make_string(outcome));
        response.set("StatusCode",JsonValue::make_int(200));response.set("Body",JsonValue::make_string(base64_encode("{}")));
        (void)observation_rpc(*f.core,"response.intercept_after",response);
        response.set("ChunkIndex",JsonValue::make_int(0));(void)observation_rpc(*f.core,"response.intercept_stream_chunk",response);
        state=observation_rpc_state(*f.core);sessions=state.find("sessions");CHECK(sessions&&sessions->is_array()&&sessions->as_array().size()==1);if(!sessions||sessions->as_array().empty())return;
        CHECK_EQ(observation_count(sessions->as_array()[0],"in_flight"),uint64_t(1));
        observation_complete(*f.core,outcome,outcome);const auto once=json_stringify(observation_rpc_state(*f.core));
        observation_complete(*f.core,outcome,outcome);CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),once);
    }
    state=observation_rpc_state(*f.core);sessions=state.find("sessions");CHECK(sessions&&sessions->is_array()&&sessions->as_array().size()==1);if(!sessions||sessions->as_array().empty())return;
    const auto& row=sessions->as_array()[0];observation_conserved(row);
    CHECK_EQ(observation_count(row,"started"),uint64_t(5));CHECK_EQ(observation_count(row,"succeeded"),uint64_t(1));
    CHECK_EQ(observation_count(row,"failed"),uint64_t(2));CHECK_EQ(observation_count(row,"rejected"),uint64_t(1));
    CHECK_EQ(observation_count(row,"canceled"),uint64_t(1));CHECK_EQ(observation_count(row,"terminal_unknown"),uint64_t(1));
    for(const auto& c:std::vector<std::pair<const char*,const char*>>{{"openai","/v1/chat/completions"},{"openai-response","/v1/responses"},{"codex","/backend-api/codex/responses"}}) {
        auto e=observation_rpc_event(f,c.first,c.first,c.first==std::string("openai")?R"({"messages":[{"role":"user","content":"x"}]})":R"({"input":"x"})");
        e.set("SourceFormat",JsonValue::make_string(c.first));e.find("Metadata")->set("request_path",JsonValue::make_string(c.second));
        observation_before(*f.core,e);(void)observation_rpc(*f.core,"request.intercept_after",e);observation_complete(*f.core,c.first);
    }
    auto folded=observation_rpc_event(f,"folded","FOLDED",make_claude_tool_req(97));observation_before(*f.core,folded);
    auto output=observation_rpc(*f.core,"request.intercept_after",folded);JsonValue env;CHECK(json_parse(output,env));
    CHECK(env.find("result")&&env.find("result")->find("Body"));observation_complete(*f.core,"folded");
    state=observation_rpc_state(*f.core);sessions=state.find("sessions");CHECK(sessions&&sessions->is_array());if(!sessions||!sessions->is_array())return;
    bool found=false;for(const auto& r:sessions->as_array())if(observation_count(r,"folded_requests")==1){found=true;CHECK_EQ(observation_count(r,"tool_call_count"),uint64_t(97));CHECK_EQ(observation_count(r,"last_folded_turns"),uint64_t(37));}
    CHECK(found);
    auto excluded=observation_rpc_event(f,"excluded");excluded.find("Metadata")->set("request_path",JsonValue::make_string("/v1/messages/count_tokens"));
    const auto same=json_stringify(state);observation_before(*f.core,excluded);(void)observation_rpc(*f.core,"request.intercept_after",excluded);observation_complete(*f.core,"excluded");
    CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),same);
    for(const auto* excluded_id:{"ws","internal"}) {
        auto other=observation_rpc_event(f,excluded_id);
        if(std::string(excluded_id)=="ws")other.find("Headers")->set("Upgrade",JsonValue::make_string("websocket"));
        else other.find("Metadata")->set("source",JsonValue::make_string("plugin_host_model_callback"));
        observation_before(*f.core,other);(void)observation_rpc(*f.core,"request.intercept_after",other);observation_complete(*f.core,excluded_id);
        CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),same);
    }
    auto concurrent=observation_rpc_event(f,"concurrent");observation_before(*f.core,concurrent);(void)observation_rpc(*f.core,"request.intercept_after",concurrent);
    const std::string terminal=R"({"RequestID":"concurrent","Outcome":"succeeded"})";
    auto work=[&]{std::string out;return f.core->handle_call("request.complete",terminal,out);};
    auto a=std::async(std::launch::async,work),b=std::async(std::launch::async,work);CHECK_EQ(a.get(),0);CHECK_EQ(b.get(),0);
    state=observation_rpc_state(*f.core);sessions=state.find("sessions");CHECK(sessions&&sessions->is_array());if(!sessions)return;
    uint64_t successes=0;for(const auto& r:sessions->as_array())successes+=observation_count(r,"succeeded");CHECK_EQ(successes,uint64_t(6));
}
void test_session_observation_rpc_isolation_and_retries() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);ZeroConfigFixture f(observation_providers,{},false,false,97,60);
    auto state=observation_rpc_state(*f.core);if(!state.find("available"))return;CHECK(state.find("available")->as_bool());
    for(const auto& c:std::vector<std::pair<const char*,const char*>>{{"child-A",R"({"metadata":{"agent_id":"child-A"},"messages":[]})"},
        {"child-B",R"({"metadata":{"user_id":"{\"session_id\":\"ROOT\",\"agent_id\":\"child-B\"}"},"messages":[]})"},{"main",R"({"messages":[]})"}}) {
        auto e=observation_rpc_event(f,c.first,"ROOT",c.second);observation_before(*f.core,e);(void)observation_rpc(*f.core,"request.intercept_after",e);
    }
    state=observation_rpc_state(*f.core);auto* rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==3);if(!rows||!rows->is_array())return;
    for(const auto& row:rows->as_array()){CHECK_EQ(observation_count(row,"started"),uint64_t(1));CHECK_EQ(observation_count(row,"in_flight"),uint64_t(1));}
    for(const char* id:{"child-A","child-B","main"})observation_complete(*f.core,id);
    auto e=observation_rpc_event(f,"retry","RETRIES");observation_before(*f.core,e);observation_before(*f.core,e);
    (void)observation_rpc(*f.core,"request.intercept_after",e);(void)observation_rpc(*f.core,"request.intercept_after",e);
    e.find("Metadata")->set("selected_auth_id",JsonValue::make_string(f.auth(1)));
    (void)observation_rpc(*f.core,"request.intercept_after",e);
    e.find("Metadata")->set("selected_auth_id",JsonValue::make_string(f.catalog.providers.back().credentials.front().auth_id));
    (void)observation_rpc(*f.core,"request.intercept_after",e);e.set("Model",JsonValue::make_string("N"));
    (void)observation_rpc(*f.core,"request.intercept_after",e);observation_complete(*f.core,"retry");
    state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==4);if(!rows||!rows->is_array())return;
    if(rows->as_array().empty())return;
    const auto& row=rows->as_array().back();CHECK_EQ(observation_count(row,"started"),uint64_t(1));CHECK_EQ(observation_count(row,"after_auth_observations"),uint64_t(5));
    const auto* groups=row.find("groups"),*u=row.find("route_unattributed");CHECK(groups&&groups->is_array()&&groups->as_array().size()==4);CHECK(u);if(!u)return;
    if(groups && groups->is_array() && groups->as_array().size()==4) {
        const auto& g=groups->as_array();
        const auto field=[&](size_t i,const char* key){const auto* v=g[i].find(key);CHECK(v&&v->is_string());return v?v->as_string():std::string();};
        CHECK_EQ(field(0,"public_provider_key"),field(1,"public_provider_key"));
        CHECK(field(0,"credential_digest")!=field(1,"credential_digest"));
        CHECK(field(1,"public_provider_key")!=field(2,"public_provider_key"));
        CHECK_EQ(field(2,"execution_model"),std::string("M"));CHECK_EQ(field(3,"execution_model"),std::string("N"));
        for(const auto& g_row:g){observation_conserved(g_row);CHECK_EQ(observation_count(g_row,"started"),uint64_t(0));}
    }
    CHECK_EQ(observation_count(*u,"succeeded"),uint64_t(1));
    auto noid=observation_rpc_event(f,"unattributed","");observation_before(*f.core,noid);(void)observation_rpc(*f.core,"request.intercept_after",noid);observation_complete(*f.core,"unattributed");
    auto other=observation_rpc_event(f,"other-caller","ROOT");other.set("CallerScope",JsonValue::make_string("OTHER_SCOPE"));observation_before(*f.core,other);(void)observation_rpc(*f.core,"request.intercept_after",other);observation_complete(*f.core,"other-caller");
    state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==5);u=state.find("unattributed");CHECK(u);if(!u)return;
    CHECK_EQ(observation_count(*u,"succeeded"),uint64_t(1));
    if(!rows||!rows->is_array())return;
    for(const auto& r:rows->as_array()){const auto* retry=r.find("client_retry_count");CHECK(retry&&retry->is_null());observation_conserved(r);}
    auto body_only=observation_rpc_event(f,"body-only","",R"({"conversation_id":"PRIVATE_BODY_ONLY","messages":[]})");
    body_only.find("Metadata")->set("selected_auth_id",JsonValue::make_string("unknown-auth"));
    observation_before(*f.core,body_only);(void)observation_rpc(*f.core,"request.intercept_after",body_only);observation_complete(*f.core,"body-only");
    state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==6);
    if(!rows||!rows->is_array()||rows->as_array().empty())return;
    const auto& unknown=rows->as_array().back();const auto* unknown_route=unknown.find("route_unattributed");
    CHECK(unknown_route&&observation_count(*unknown_route,"succeeded")==1);
    auto missing=observation_rpc_event(f,"", "NO_REQUEST_ID");observation_before(*f.core,missing);
    state=observation_rpc_state(*f.core); const auto* uncorrelated=state.find("uncorrelated_requests_present");CHECK(uncorrelated&&uncorrelated->as_bool());
}
void test_session_observation_rpc_lru_reload_and_context_drop() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);ZeroConfigFixture f(observation_providers,{},false,false,97,60);
    auto state=observation_rpc_state(*f.core);if(!state.find("available"))return;CHECK(state.find("available")->as_bool());
    {
        ZeroConfigFixture rename(R"(api-keys:
  claude:
    - name: original-site
      base-url: https://rename.test
      keys: [{api-key: fixed-synthetic}]
      models: [{name: M}]
)",{"M"},false,false,97,60);
        auto gate=std::make_shared<RefreshTestGate>();ProviderCatalog next;
        {
            std::lock_guard<std::mutex> lock(rename.inputs_mu);
            const auto pos=rename.yaml.find("original-site");CHECK(pos!=std::string::npos);if(pos==std::string::npos)return;
            rename.yaml.replace(pos,sizeof("original-site")-1,"renamed-site");
            CHECK(extract_provider_catalog(rename.yaml,next));
            rename.before_disk_read=[gate]{gate->block_once();};
        }
        CHECK(!next.providers.empty());if(next.providers.empty())return;
        CHECK_EQ(next.providers[0].credentials[0].auth_id,rename.auth());
        CHECK(next.providers[0].provider_key!=rename.catalog.providers[0].provider_key);
        std::string result;CHECK_EQ(rename.core->handle_call("plugin.reconfigure","{\"config_yaml\":\""+base64_encode(rename.plugin)+"\"}",result),0);
        CHECK(gate->entered_signal.wait_for(std::chrono::seconds(2))==std::future_status::ready);
        const auto request=[&](const char* id){auto event=observation_rpc_event(rename,id,"during-reload");observation_before(*rename.core,event);
            (void)observation_rpc(*rename.core,"request.intercept_after",event);observation_complete(*rename.core,id);};
        request("pending-directory");const auto window=observation_rpc_state(*rename.core);gate->release.set_value();
        CHECK_EQ(management_call(*rename.core,"POST","/refresh").status,200);CHECK(!gate->timed_out);
        const auto* pending=window.find("sessions");CHECK(pending&&pending->is_array()&&pending->as_array().size()==1);
        if(pending&&pending->is_array()&&!pending->as_array().empty()) {
            const auto& item=pending->as_array().front();const auto* groups=item.find("groups"),*unassigned=item.find("route_unattributed");
            CHECK(groups&&groups->is_array()&&groups->as_array().empty());CHECK(unassigned&&observation_count(*unassigned,"succeeded")==1);
        }
        request("published-directory");const auto after=observation_rpc_state(*rename.core);const auto* published=after.find("sessions");
        CHECK(published&&published->is_array()&&published->as_array().size()==1);
        if(published&&published->is_array()&&!published->as_array().empty()) {
            const auto& item=published->as_array().front();const auto* groups=item.find("groups");
            CHECK(groups&&groups->is_array()&&groups->as_array().size()==1);
            if(groups&&groups->is_array()&&!groups->as_array().empty()) {
                const auto* key=groups->as_array().front().find("public_provider_key");
                CHECK(key&&key->as_string()==public_provider_key(next.providers[0].provider_key));
            }
        }
    }
    auto first=observation_rpc_event(f,"old","SESSION-1");observation_before(*f.core,first);(void)observation_rpc(*f.core,"request.intercept_after",first);
    state=observation_rpc_state(*f.core);auto* rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==1);if(!rows||rows->as_array().empty())return;
    const auto* d=rows->as_array()[0].find("session_digest");CHECK(d&&d->is_string());if(!d)return;const auto old_digest=d->as_string();
    for(int i=2;i<=51;++i){auto e=observation_rpc_event(f,"lru-"+std::to_string(i),"SESSION-"+std::to_string(i));observation_before(*f.core,e);(void)observation_rpc(*f.core,"request.intercept_after",e);observation_complete(*f.core,"lru-"+std::to_string(i));(void)observation_rpc_state(*f.core);}
    state=observation_rpc_state(*f.core);CHECK(!observation_session(state,old_digest));CHECK_EQ(observation_count(state,"evicted_sessions"),uint64_t(1));
    auto replacement=observation_rpc_event(f,"replacement","SESSION-1");observation_before(*f.core,replacement);(void)observation_rpc(*f.core,"request.intercept_after",replacement);
    const auto before=json_stringify(observation_rpc_state(*f.core));observation_complete(*f.core,"old");CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),before);
    std::string out;CHECK_EQ(f.core->handle_call("plugin.reconfigure","{\"config_yaml\":\""+base64_encode(f.plugin)+"\"}",out),0);
    state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().empty());
    const auto clean=json_stringify(state);observation_before(*f.core,replacement);(void)observation_rpc(*f.core,"request.intercept_after",replacement);observation_complete(*f.core,"replacement");CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),clean);
    CHECK_EQ(management_call(*f.core,"POST","/refresh").status,200);
    auto event=observation_rpc_event(f,"capacity","CAPACITY");
    for(int i=0;i<4097;++i){event.set("RequestID",JsonValue::make_string("capacity-"+std::to_string(i)));observation_before(*f.core,event);(void)observation_rpc(*f.core,"request.intercept_after",event);}
    state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==1);if(!rows||rows->as_array().empty())return;
    CHECK_EQ(observation_count(rows->as_array()[0],"started"),uint64_t(4097));CHECK_EQ(observation_count(rows->as_array()[0],"in_flight"),uint64_t(4096));CHECK_EQ(observation_count(rows->as_array()[0],"terminal_unknown"),uint64_t(1));
    observation_complete(*f.core,"capacity-0");
    CHECK_EQ(f.core->handle_call("plugin.quiesce","{}",out),0);state=observation_rpc_state(*f.core);rows=state.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().empty());
}
void test_session_observation_rpc_fail_open() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);ZeroConfigFixture f(observation_providers,{},false,false,97,60);
    auto state=observation_rpc_state(*f.core);if(!state.find("available"))return;CHECK(state.find("available")->as_bool());
    for(const auto fault:{ObservationTestFault::Identify,ObservationTestFault::Metrics,ObservationTestFault::Prepare,ObservationTestFault::Commit,ObservationTestFault::None}) {
        const std::string id="fault-"+std::to_string(static_cast<int>(fault));auto e=observation_rpc_event(f,id);observation_before(*f.core,e);
        observation_scans=0;
        if(fault==ObservationTestFault::None)observation_publish_hook=[] {throw std::runtime_error("PRIVATE_FAULT");};
        observation_test_fault=fault;const auto out=observation_rpc(*f.core,"request.intercept_after",e);
        CHECK_EQ(out,std::string(R"({"ok":true,"result":{}})"));CHECK(observation_test_fault==ObservationTestFault::None);
        CHECK_EQ(observation_scans,1);CHECK(!observation_publish_hook);observation_test_fault=ObservationTestFault::None;
        observation_complete(*f.core,id);state=observation_rpc_state(*f.core);
        const auto* rows=state.find("sessions");CHECK(rows&&rows->is_array());if(!rows)return;
        for(const auto& row:rows->as_array()){observation_conserved(row);CHECK_EQ(observation_count(row,"in_flight"),uint64_t(0));}
    }
    {
        ZeroConfigFixture folded(observation_providers,{"M"},false,false,97,60);
        const auto send=[&](const char* id,const std::string& body,bool matched) {
            auto event=observation_rpc_event(folded,id,"same",body);
            if(!matched)event.set("Model",JsonValue::make_string("N"));
            observation_before(*folded.core,event);observation_scans=0;
            const auto response=observation_rpc(*folded.core,"request.intercept_after",event);
            CHECK_EQ(observation_scans,1);
            observation_complete(*folded.core,id);return response;
        };
        const auto large=make_claude_tool_req(97);
        const auto normal=send("normal-fold",large,true);
        CHECK(normal.find("\"Body\"")!=std::string::npos);
        observation_publish_hook=[] {throw std::bad_alloc();};
        CHECK_EQ(send("failed-publish",large,true),normal);CHECK(!observation_publish_hook);
        const std::string pass=R"({"ok":true,"result":{}})";
        CHECK_EQ(send("tiny","{}",false),pass);
        CHECK_EQ(send("unmatched",make_claude_chat_req(3),false),pass);
        CHECK_EQ(send("bad","{",true),pass);
        CHECK_EQ(send("no-content",R"({"messages":[{"role":"assistant"}]})",false),pass);
        const auto view=observation_rpc_state(*folded.core);
        const auto* list=view.find("sessions");CHECK(list&&list->is_array()&&!list->as_array().empty());
        if(list&&list->is_array()&&!list->as_array().empty()) {
            const auto& item=list->as_array().back();const auto* count=item.find("message_count");
            CHECK(count&&count->is_null());CHECK(item.find("observation_incomplete")&&item.find("observation_incomplete")->as_bool());
        }
    }
    observation_test_fault=ObservationTestFault::Snapshot;auto failed=management_call(*f.core,"GET","/state");CHECK_EQ(failed.status,200);
    const auto* obs=failed.body.find("session_observation");CHECK(!obs||(obs->find("available")&&!obs->find("available")->as_bool()));
    observation_construct_hook=[] {throw std::bad_alloc();};
    PluginCore unavailable(nullptr, nullptr);std::string out;CHECK_EQ(unavailable.handle_call("plugin.register","{}",out),0);
    state=observation_rpc_state(unavailable);const auto* available=state.find("available");CHECK(available&&available->is_bool()&&!available->as_bool());
    observation_test_fault=ObservationTestFault::None;
    std::lock_guard<std::mutex> lock(f.inputs_mu);for(const auto& log:f.host_logs)CHECK(log.find("PRIVATE_CHAT")==std::string::npos&&log.find("PRIVATE_SESSION")==std::string::npos);
}
void test_session_observation_management_memory_only() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);ZeroConfigFixture f(observation_providers,{},false,false,97,60);
    auto state=observation_rpc_state(*f.core);if(!state.find("available"))return;CHECK(state.find("available")->as_bool());
    auto e=observation_rpc_event(f,"PRIVATE_REQUEST_ID");observation_before(*f.core,e);(void)observation_rpc(*f.core,"request.intercept_after",e);observation_complete(*f.core,"PRIVATE_REQUEST_ID");
    auto panel=management_call(*f.core,"GET","/state").body;const auto revision=json_stringify(*panel.find("ui_revision"));
    const auto snapshot=json_stringify(observation_rpc_state(*f.core));
    for(int i=0;i<4;++i){CHECK_EQ(json_stringify(observation_rpc_state(*f.core)),snapshot);CHECK_EQ(json_stringify(*management_call(*f.core,"GET","/state").body.find("ui_revision")),revision);}
    for(const char* secret:{"PRIVATE_REQUEST_ID","PRIVATE_CHAT","PRIVATE_SESSION","synthetic-observation-A","OPAQUE_SCOPE"})CHECK(snapshot.find(secret)==std::string::npos);
    const std::string path=f.dir+"\\xingchi-turn-fold-data\\state.json";std::string disk,sha,error;CHECK(read_stable_disk_file(path,disk,sha,error));
    CHECK(disk.find("session_observation")==std::string::npos);CHECK(disk.find("session_digest")==std::string::npos);
    auto obs=observation_rpc_state(*f.core);const auto* rows=obs.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().size()==1);if(!rows||rows->as_array().empty())return;
    const auto* digest=rows->as_array()[0].find("session_digest");CHECK(digest&&digest->is_string());if(digest)CHECK(disk.find(digest->as_string())==std::string::npos);
    PersistedState persisted;bool unsupported=false;CHECK(deserialize_persisted_state(disk,persisted,unsupported));
    CHECK(serialize_persisted_state(persisted).find("session_observation")==std::string::npos);
    f.core->shutdown();f.core.reset();++f.boot->created_at;f.start();obs=observation_rpc_state(*f.core);rows=obs.find("sessions");CHECK(rows&&rows->is_array()&&rows->as_array().empty());
    PluginCore legacy(nullptr, nullptr);std::string out;CHECK_EQ(legacy.handle_call("plugin.register","{}",out),0);CHECK(observation_rpc_state(legacy).find("available"));
}

xctf::JsonValue observation_envelope(const std::string& session = "PRIVATE_SESSION", const std::string& scope = "OPAQUE_SCOPE") {
    using namespace xctf;
    JsonValue e = JsonValue::make_object(), h = JsonValue::make_object();
    e.set("CallerScope", JsonValue::make_string(scope));
    if (!session.empty()) h.set("X-Claude-Code-Session-Id", JsonValue::make_string(session));
    e.set("Headers", std::move(h));
    return e;
}
uint64_t observation_count(const xctf::JsonValue& value, const char* key) {
    const auto* field = value.find(key); int64_t n = -1;
    const bool valid = field && field->is_number() && field->as_int64(n) && n >= 0;
    CHECK(valid);
    return valid ? static_cast<uint64_t>(n) : UINT64_MAX;
}
const xctf::JsonValue* observation_session(const xctf::JsonValue& snapshot, const std::string& digest) {
    const auto* a = snapshot.find("sessions");
    CHECK(a && a->is_array()); if (!a || !a->is_array()) return nullptr;
    for (const auto& row : a->as_array()) {
        const auto* d = row.find("session_digest");
        if (d && d->is_string() && d->as_string() == digest) return &row;
    }
    return nullptr;
}
void observation_conserved(const xctf::JsonValue& c) {
    CHECK_EQ(observation_count(c, "started"), observation_count(c, "succeeded") + observation_count(c, "failed") +
        observation_count(c, "canceled") + observation_count(c, "in_flight") + observation_count(c, "terminal_unknown"));
    CHECK(observation_count(c, "rejected") <= observation_count(c, "failed"));
}
void test_observation_identity_and_metrics() {
    using namespace xctf;
    SessionObservationStore s(1), other(1);
    auto e = observation_envelope();
    auto pending = s.identify(e, R"({"metadata":{"agent_id":"fake-before"}})", ObservationBodyVisibility::Unavailable);
    CHECK(pending.state == ObservationIdentityState::PendingEvidence); CHECK(pending.digest.empty());
    const auto identity = [&](const std::string& body) { return s.identify(e, body, ObservationBodyVisibility::Complete); };
    auto main = identity(R"({"messages":[]})");
    CHECK(main.state == ObservationIdentityState::Resolved); CHECK_EQ(main.digest.size(), size_t(64));
    CHECK_EQ(main.digest, identity(R"({"metadata":{"agent_id":"main"}})").digest);
    auto a = identity(R"({"metadata":{"agent_id":"child-A"}})");
    auto b = identity(R"({"metadata":{"user_id":"{\"session_id\":\"PRIVATE_SESSION\",\"agent_id\":\"child-B\"}"}})");
    CHECK(a.state == ObservationIdentityState::Resolved && b.state == ObservationIdentityState::Resolved);
    CHECK(a.digest != b.digest && a.digest != main.digest && b.digest != main.digest);
    CHECK(main.digest != other.identify(e, "{}", ObservationBodyVisibility::Complete).digest);
    CHECK(main.digest != s.identify(observation_envelope("PRIVATE_SESSION", "OTHER_SCOPE"), "{}", ObservationBodyVisibility::Complete).digest);
    for (const char* bad : {"", "{", R"({"session_id":"OTHER"})", R"({"metadata":{"agent_id":"a","subagent_id":"b"}})",
         R"({"metadata":{"agent_id":"a","agent_id":"a"}})", R"({"session_id":null})", R"({"metadata":{"agent_id":"a\n"}})"}) {
        auto x = identity(bad); CHECK(x.state != ObservationIdentityState::Resolved); CHECK(x.digest.empty());
    }
    CHECK(s.identify(e, "{}", ObservationBodyVisibility::Invalid).digest.empty());
    auto missing = observation_envelope("");
    for (const char* body : {"{}", R"({"user_id":"PRIVATE_SESSION","prompt_cache_key":"PRIVATE_SESSION","messages":[]})",
         R"({"metadata":{"user_id":"not-a-session"}})"})
        CHECK(s.identify(missing, body, ObservationBodyVisibility::Complete).digest.empty());
    for (const char* header : {"Session-Id", "Session_id", "X-Session-Id", "X-Conversation-Id", "X-Thread-Id"}) {
        auto h = observation_envelope(""); h.find("Headers")->set(header, JsonValue::make_string("PRIVATE_SESSION"));
        auto id = s.identify(h, "{}", ObservationBodyVisibility::Complete);
        CHECK(id.state == ObservationIdentityState::Resolved); CHECK(id.digest != main.digest);
    }
    auto headers = observation_envelope();
    headers.find("Headers")->as_object().emplace_back("x-claude-code-session-id", JsonValue::make_string("DIFFERENT"));
    CHECK(s.identify(headers, "{}", ObservationBodyVisibility::Complete).state == ObservationIdentityState::Conflict);
    auto badscope = e; auto meta = JsonValue::make_object(); meta.set("caller_scope", JsonValue::make_string("DIFFERENT")); badscope.set("Metadata", meta);
    CHECK(s.identify(badscope, "{}", ObservationBodyVisibility::Complete).digest.empty());
    auto body_only = s.identify(missing, R"({"metadata":{"user_id":"user_session_abcd-123"}})", ObservationBodyVisibility::Complete);
    CHECK(body_only.state == ObservationIdentityState::Resolved);

    struct MetricsCase { const char* format; const char* body; uint64_t m, a, t, r; };
    for (const auto& c : std::vector<MetricsCase>{
        {"claude", R"({"messages":[{"role":"user","content":"PRIVATE_CHAT"},{"role":"assistant","content":[{"type":"tool_use","input":{"type":"tool_use"}}]},{"role":"user","content":[{"type":"tool_result","content":"PRIVATE_RESULT"}]}]})",3,1,1,1},
        {"openai", R"({"messages":[{"role":"assistant","tool_calls":[{"function":{"arguments":"PRIVATE_ARGS"}}]},{"role":"tool","content":"x"},{"role":"assistant","function_call":{"name":"old"}}]})",3,2,2,1},
        {"openai-response", R"({"input":[{"type":"message","role":"user","content":"x"},{"type":"message","role":"assistant","content":[]},{"type":"function_call","arguments":"PRIVATE_ARGS"},{"type":"custom_tool_call_output","output":"x"}]})",2,1,1,1},
        {"codex", R"({"input":"hello"})",1,0,0,0}}) {
        auto m = measure_observation_input(c.format, c.body); CHECK(!m.incomplete);
        CHECK(m.message_count && m.assistant_message_count && m.tool_call_count && m.tool_result_count);
        if (!m.message_count || !m.assistant_message_count || !m.tool_call_count || !m.tool_result_count) continue;
        CHECK_EQ(*m.message_count,c.m); CHECK_EQ(*m.assistant_message_count,c.a); CHECK_EQ(*m.tool_call_count,c.t); CHECK_EQ(*m.tool_result_count,c.r);
    }
    for (const auto& sample : std::vector<std::pair<const char*,const char*>>{
        {"claude", R"({"messages":[{"role":"assistant"}]})"},
        {"openai-response", R"({"input":[{"type":"message","content":"x"}]})"},
        {"codex", R"({"input":[{"type":"message","role":"not-a-role","content":"x"}]})"},
        {"openai", R"({"messages":[{"role":"assistant","content":[{"type":"tool_use"}]}]})"}}) {
        auto m=measure_observation_input(sample.first,sample.second);
        CHECK(m.incomplete && !m.message_count && !m.assistant_message_count && !m.tool_call_count && !m.tool_result_count);
    }
    auto tool_only=measure_observation_input("openai",R"({"messages":[{"role":"assistant","tool_calls":[{"type":"function","function":{"name":"f","arguments":"{}"}}]}]})");
    CHECK(!tool_only.incomplete && tool_only.tool_call_count==1);
    for (const char* bad : {"{", "{}", R"({"messages":[],"messages":[]})", R"({"messages":[{"role":"assistant","content":4}]})"}) {
        auto m = measure_observation_input("claude", bad); CHECK(m.incomplete); CHECK(!m.message_count);
    }
}
void test_observation_store_terminals_and_routes() {
    using namespace xctf;
    SessionObservationStore s(1);
    auto e = observation_envelope();
    auto id = s.identify(e, "{}", ObservationBodyVisibility::Complete);
    auto pending = s.identify(e, "", ObservationBodyVisibility::Unavailable);
    auto route_a = s.route("public-A", "PRIVATE_CREDENTIAL_A", "M(high)");
    auto route_b = s.route("public-A", "PRIVATE_CREDENTIAL_B", "M(high)");
    auto route_c = s.route("public-A", "PRIVATE_CREDENTIAL_A", "M(low)");
    auto m = measure_observation_input("claude", R"({"messages":[{"role":"user","content":"PRIVATE_CHAT"}]})");
    ObservationAttempt attempt{id, route_a, m, ObservationFold::NotFolded, 0};
    auto t = s.begin({1, 10, pending});
    auto snap = s.snapshot();
    const auto* sessions = snap.find("sessions"); CHECK(sessions && sessions->is_array() && sessions->as_array().empty());
    const auto* u = snap.find("unattributed"); CHECK(u); if (!u) return;
    CHECK_EQ(observation_count(*u,"started"), uint64_t(1)); CHECK_EQ(observation_count(*u,"in_flight"), uint64_t(1));
    s.observe_attempt(t, attempt, 20); s.observe_attempt(t, attempt, 21);
    snap = s.snapshot(); u = snap.find("unattributed"); CHECK(u); if (!u) return;
    CHECK_EQ(observation_count(*u,"started"), uint64_t(0));
    auto* row = observation_session(snap,id.digest); CHECK(row); if (!row) return;
    CHECK_EQ(observation_count(*row,"started"),uint64_t(1)); CHECK_EQ(observation_count(*row,"after_auth_observations"),uint64_t(2));
    s.touch(t,22); snap=s.snapshot(); row=observation_session(snap,id.digest); CHECK(row); if(!row)return;
    const auto* active=row->find("groups"); CHECK(active&&active->is_array()&&active->as_array().size()==1);
    if(active&&active->is_array()&&!active->as_array().empty())CHECK_EQ(observation_count(active->as_array().front(),"last_activity_ms"),uint64_t(22));
    auto before_cancel = s.begin({2,22,pending});
    s.finish(before_cancel, ObservationOutcome::Canceled, UpstreamErrorCategory::Unknown, 23);
    s.finish(before_cancel, ObservationOutcome::Canceled, UpstreamErrorCategory::Unknown, 24);
    attempt.route = route_b; s.observe_attempt(t,attempt,25);
    attempt.route = route_c; s.observe_attempt(t,attempt,26);
    s.finish(t,ObservationOutcome::Failed,UpstreamErrorCategory::TurnLimit,30);
    const auto once = json_stringify(s.snapshot());
    s.finish(t,ObservationOutcome::Succeeded,UpstreamErrorCategory::Unknown,100);
    CHECK_EQ(json_stringify(s.snapshot()),once);
    snap = s.snapshot(); row=observation_session(snap,id.digest); CHECK(row); if (!row) return;
    CHECK_EQ(observation_count(*row,"failed"),uint64_t(1)); observation_conserved(*row);
    const auto* groups=row->find("groups"), *unknown=row->find("route_unattributed");
    CHECK(groups && groups->is_array() && groups->as_array().size()==3); CHECK(unknown);
    if (!groups || !groups->is_array() || !unknown) return;
    CHECK_EQ(observation_count(*unknown,"failed"),uint64_t(1));
    for (const auto& group: groups->as_array()) { observation_conserved(group); CHECK_EQ(observation_count(group,"started"),uint64_t(0)); }
    u=snap.find("unattributed"); CHECK(u); if (!u) return;
    CHECK_EQ(observation_count(*u,"canceled"),uint64_t(1)); observation_conserved(*u);
    for (const auto& item : std::vector<std::pair<const char*,ObservationOutcome>>{{"succeeded",ObservationOutcome::Succeeded},{"failed",ObservationOutcome::Failed},
         {"rejected",ObservationOutcome::Rejected},{"canceled",ObservationOutcome::Canceled},{"success",ObservationOutcome::Unknown}}) {
        CHECK(parse_observation_outcome(item.first)==item.second);
        auto token=s.begin({3,40,id}); attempt.route=route_a; s.observe_attempt(token,attempt,41);
        s.finish(token,item.second,UpstreamErrorCategory::Other,42);
    }
    auto conflict=s.begin({4,50,id});
    attempt.identity=s.identify(observation_envelope("OTHER"),"{}",ObservationBodyVisibility::Complete);
    s.observe_attempt(conflict,attempt,51); attempt.identity=id; s.observe_attempt(conflict,attempt,52);
    s.finish(conflict,ObservationOutcome::Succeeded,UpstreamErrorCategory::Unknown,53);
    snap=s.snapshot(); row=observation_session(snap,attempt.identity.digest); CHECK(row); if (!row) return;
    CHECK(!row->find("client_retry_count") || row->find("client_retry_count")->is_null());
    u=snap.find("unattributed"); CHECK(u); if (!u) return; CHECK_EQ(observation_count(*u,"succeeded"),uint64_t(1));
    row=observation_session(snap,id.digest); CHECK(row); if (!row) return; observation_conserved(*row);
    CHECK_EQ(observation_count(*row,"started"),uint64_t(6));
    auto slow=s.begin({5,60,id}); auto fast=s.begin({6,61,id});
    attempt.metrics.message_count=9; attempt.fold=ObservationFold::Folded; attempt.folded_turns=37; s.observe_attempt(fast,attempt,62);
    attempt.metrics.message_count=1; attempt.fold=ObservationFold::NotFolded; s.observe_attempt(slow,attempt,63);
    s.finish(slow,ObservationOutcome::Succeeded,UpstreamErrorCategory::Unknown,64);
    snap=s.snapshot(); row=observation_session(snap,id.digest); CHECK(row); if (!row) return;
    CHECK_EQ(observation_count(*row,"message_count"),uint64_t(9));
}
void test_observation_store_lru_and_epochs() {
    using namespace xctf;
    SessionObservationStore s(0);
    std::vector<ObservationToken> tokens; std::vector<std::string> ids;
    for (int i=1;i<=50;++i) {
        auto id=s.identify(observation_envelope("LRU-"+std::to_string(i)),"{}",ObservationBodyVisibility::Complete);
        ids.push_back(id.digest); tokens.push_back(s.begin({static_cast<uint64_t>(i),i,id}));
    }
    const auto stable=json_stringify(s.snapshot());
    for(int i=0;i<4;++i) CHECK_EQ(json_stringify(s.snapshot()),stable);
    s.touch(tokens[0],-100);
    auto id51=s.identify(observation_envelope("LRU-51"),"{}",ObservationBodyVisibility::Complete);
    auto t51=s.begin({51,51,id51}); auto snap=s.snapshot();
    CHECK(observation_session(snap,ids[0])); CHECK(!observation_session(snap,ids[1]));
    auto reid=s.identify(observation_envelope("LRU-2"),"{}",ObservationBodyVisibility::Complete);
    auto replacement=s.begin({52,500,reid}); const auto before=json_stringify(s.snapshot());
    ObservationAttempt attempt{reid,{}, {},ObservationFold::Unknown,0};
    s.touch(tokens[1],999); s.observe_attempt(tokens[1],attempt,999);
    s.finish(tokens[1],ObservationOutcome::Failed,UpstreamErrorCategory::TurnLimit,999); s.abandon(tokens[1],ObservationLoss::ContextDropped);
    CHECK_EQ(json_stringify(s.snapshot()),before);
    snap=s.snapshot(); CHECK_EQ(observation_count(snap,"evicted_sessions"),uint64_t(2));
    const auto* row=observation_session(snap,reid.digest); CHECK(row); if (!row) return;
    CHECK_EQ(observation_count(*row,"started"),uint64_t(1)); CHECK_EQ(observation_count(*row,"observed_since_ms"),uint64_t(500));
    s.reset(600); const auto reset=json_stringify(s.snapshot());
    s.touch(replacement,700);s.observe_attempt(t51,attempt,700);s.finish(replacement,ObservationOutcome::Succeeded,UpstreamErrorCategory::Unknown,700);
    CHECK_EQ(json_stringify(s.snapshot()),reset);
    // 单独证明查询不续期：没有touch时淘汰第一个。
    SessionObservationStore reads(0); std::string first;
    for(int i=1;i<=51;++i) {
        auto id=reads.identify(observation_envelope("read-"+std::to_string(i)),"{}",ObservationBodyVisibility::Complete);
        if(i==1) first=id.digest;
        auto token=reads.begin({static_cast<uint64_t>(i),i,id});
        reads.finish(token,ObservationOutcome::Succeeded,UpstreamErrorCategory::Unknown,i);
        (void)reads.snapshot();
    }
    CHECK(!observation_session(reads.snapshot(),first));
}
void test_observation_store_loss_privacy_and_faults() {
    using namespace xctf;
    SessionObservationStore s(0);auto e=observation_envelope();
    auto id=s.identify(e,"{}",ObservationBodyVisibility::Complete);
    auto t=s.begin({1,1,id}); auto pending=json_stringify(s.snapshot());
    for(int i=0;i<4;++i) CHECK_EQ(json_stringify(s.snapshot()),pending);
    g_fail_new=true; s.abandon(t,ObservationLoss::ContextDropped); s.abandon(t,ObservationLoss::ContextDropped); g_fail_new=false;
    auto snap=s.snapshot(); const auto* row=observation_session(snap,id.digest);CHECK(row);if(!row)return;
    CHECK_EQ(observation_count(*row,"in_flight"),uint64_t(0));CHECK_EQ(observation_count(*row,"terminal_unknown"),uint64_t(1));observation_conserved(*row);
    auto token=s.begin({2,2,id});
    ObservationAttempt attempt{id,s.route("public","PRIVATE_CREDENTIAL","M"),measure_observation_input("claude",R"({"messages":[{"role":"user","content":"PRIVATE_CHAT"}]})"),ObservationFold::NotFolded,0};
    const auto old=json_stringify(s.snapshot());
    observation_test_fault=ObservationTestFault::Commit;
    bool threw=false;try{s.observe_attempt(token,attempt,3);}catch(const std::bad_alloc&){threw=true;}
    CHECK(threw);CHECK_EQ(json_stringify(s.snapshot()),old);
    observation_test_fault=ObservationTestFault::Identify;
    CHECK(s.identify(e,"{}",ObservationBodyVisibility::Complete).digest.empty());
    observation_test_fault=ObservationTestFault::Metrics;
    CHECK(measure_observation_input("claude",R"({"messages":[]})").incomplete);
    s.observe_attempt(token,attempt,4);s.finish(token,ObservationOutcome::Failed,UpstreamErrorCategory::HistoryRewriteForbidden,5);
    auto bytes=json_stringify(s.snapshot());
    for(const char* secret:{"PRIVATE_SESSION","OPAQUE_SCOPE","PRIVATE_CREDENTIAL","PRIVATE_CHAT","RequestID","nonce","request_history"}) CHECK(bytes.find(secret)==std::string::npos);
    for(int n=0;n<10;++n){
        auto next=s.begin({static_cast<uint64_t>(n+3),6,id});
        g_fail_after_n_allocs=n;try{s.observe_attempt(next,attempt,7);}catch(const std::bad_alloc&){s.abandon(next,ObservationLoss::ObservationFault);}g_fail_after_n_allocs=-1;
        s.abandon(next,ObservationLoss::ContextDropped);
        auto state=s.snapshot();const auto* current=observation_session(state,id.digest);CHECK(current);if(current)observation_conserved(*current);
    }
    observation_test_fault=ObservationTestFault::Guid;s.reset(10);
    snap=s.snapshot();const auto* available=snap.find("available");CHECK(available&&available->is_bool()&&!available->as_bool());
    CHECK(s.identify(e,"{}",ObservationBodyVisibility::Complete).digest.empty());
    s.reset(11);snap=s.snapshot();available=snap.find("available");CHECK(available&&available->as_bool());
    g_fail_new=true;s.reset(12);g_fail_new=false;
}

void test_error_semantic_priority_and_records() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(20000);
    struct Sample { const char* text; bool turn; const char* category; const char* label; };
    const Sample samples[] = {
        {u8"当前会话模型已回复 105 轮，达到上限", true, "turn_limit", ""},
        {"Conversation turn limit has been reached", true, "turn_limit", ""},
        {"maximum turns exceeded", true, "turn_limit", ""},
        {"session_turn_limit_exceeded", false, "ambiguous_turn_limit_code", u8"错误码含义不明，仅记录"},
        {"TURN_LIMIT_EXCEEDED: bad parameter", false, "ambiguous_turn_limit_code", u8"错误码含义不明，仅记录"},
        {u8"session_turn_limit_exceeded: 禁止历史回退", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {u8"当前会话模型已回复 100 轮，达到上限；禁止滑窗", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {"conversation history rewriting is not allowed; turn limit exceeded", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {u8"不允许对话历史截断", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {u8"会话轮数未达到上限", false, "other", ""},
        {"conversation turn limit has not reached maximum", false, "other", ""},
        {"turn limit", false, "other", ""},
        {"reply limit", false, "other", ""},
        {u8"本轮令牌超过上限", false, "other", ""},
        {"daily request limit exceeded", false, "other", ""},
        {"Session token limit exceeded on turn 3", false, "other", ""},
        {"Session turn limit not yet reached", false, "other", ""},
        {"Function return limit exceeded", false, "other", ""},
        {"Session rate limit reached during turn 4", false, "other", ""},
        {"session_turn_limit_exceeded: Session token limit exceeded on turn 3", false, "ambiguous_turn_limit_code", u8"错误码含义不明，仅记录"},
        {"session_turn_limit_exceeded: Session turn limit not yet reached", false, "ambiguous_turn_limit_code", u8"错误码含义不明，仅记录"},
        {u8R"({"error":{"message":"禁止历史改写","code":null}})", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {u8R"({"error":{"message":"禁止历史改写","code":400}})", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {u8R"({"error":{"message":"当前会话模型已回复 100 轮，达到上限","code":400}})", true, "turn_limit", ""},
        {R"({"message":"Session turn limit reached","code":null})", true, "turn_limit", ""},
        {R"({"error":{"code":"session_turn_limit_exceeded","message":"history rewrite is forbidden"}})", false, "history_rewrite_forbidden", u8"禁止历史改写，仅记录"},
        {R"({"message":"bad parameter","data":{"message":"turn limit exceeded"}})", false, "other", ""},
        {R"({"message":"conversation turn limit exceeded"})", true, "turn_limit", ""},
        {R"({"message":"turn limit exceeded","message":"bad parameter"})", false, "unknown", ""},
        {"Example: turn limit exceeded", false, "other", ""},
        {"The error is not a turn limit exceeded error", false, "other", ""},
    };
    for (const auto& s : samples) {
        CHECK_EQ(is_turn_limit_error_text(s.text), s.turn);
        CHECK_EQ(std::string(error_category_name(classify_upstream_error(s.text))), std::string(s.category));
        TerminalRequestEvidence ev;
        ev.outcome = "failed"; ev.status_code = 400; ev.entry_path = "/v1/messages";
        ev.source_format = "claude"; ev.error_message = s.text; ev.after_auth_count = 1;
        ev.auth_id = "claude:apikey:test"; ev.provider_type = "claude";
        ev.provider_key = "site"; ev.resolved_model = "M"; ev.directory_epoch_matches = true;
        ev.observed_turns = 105; ev.entry_trigger_turns = 97;
        std::string label, reason;
        const auto d = evaluate_terminal_auto_enroll(ev, label, reason);
        if (s.turn) CHECK(d == AutoEnrollDecision::AutoEnroll);
        else if (*s.label) { CHECK(d == AutoEnrollDecision::RecordOnly); CHECK_EQ(label, std::string(s.label)); }
        else CHECK(d == AutoEnrollDecision::RecordSuspected);
        ev.outcome = "canceled";
        CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::Ignore);
    }
    const std::string providers = R"(claude-api-key:
  - api-key: synthetic-observation
    base-url: https://classification.test
    models: [{name: M}]
)";
    // 区分总轮数及每轮配额；同一文案带不带共用码均经过真实收录路径。
    for (const auto& sample : std::vector<std::pair<const char*,bool>>{
            {"The session limit of 100 turns has been reached.",true},
            {"Session turn limit exceeded, no further messages allowed.",true},
            {"The conversation has reached the maximum of 100 turns.",true},
            {"Tokens per turn limit exceeded",false},
            {"Session tokens per-turn limit exceeded",false},
            {"Session turn limit has not yet been reached",false}}) {
        for (bool coded : {false,true}) {
            std::string text = sample.first;
            if (coded) text = "session_turn_limit_exceeded: " + text;
            const auto category = sample.second ? UpstreamErrorCategory::TurnLimit :
                (coded ? UpstreamErrorCategory::AmbiguousTurnLimitCode : UpstreamErrorCategory::Other);
            CHECK(classify_upstream_error(text)==category);
            TerminalRequestEvidence ev;
            ev.entry_path="/v1/messages";ev.source_format="claude";ev.outcome="failed";ev.status_code=400;
            ev.error_message=text;ev.after_auth_count=1;ev.provider_type="claude";ev.auth_id="claude:apikey:synthetic";
            ev.provider_key="site";ev.resolved_model="M";ev.directory_epoch_matches=true;
            std::string label,reason;
            const auto decision=evaluate_terminal_auto_enroll(ev,label,reason);
            CHECK(decision==(sample.second ? AutoEnrollDecision::AutoEnroll :
                (coded ? AutoEnrollDecision::RecordOnly : AutoEnrollDecision::Ignore)));
            ZeroConfigFixture fixture(providers,{},false,false,97,60);
            fixture.request("quota-check","M","M");
            auto event=JsonValue::make_object();event.set("RequestID",JsonValue::make_string("quota-check"));
            event.set("StatusCode",JsonValue::make_int(400));event.set("Outcome",JsonValue::make_string("failed"));
            event.set("Error",JsonValue::make_string(text));(void)observation_rpc(*fixture.core,"request.complete",event);
            const auto panel=management_call(*fixture.core,"GET","/state").body;
            const auto* rules=panel.find("rules");CHECK(rules&&rules->is_array()&&rules->as_array().size()==(sample.second?1u:0u));
            if(sample.second&&rules&&rules->is_array()&&!rules->as_array().empty()) {
                const auto* enabled=rules->as_array().front().find("enabled");CHECK(enabled&&enabled->as_bool());
            }
        }
    }
    ZeroConfigFixture f(providers, {}, false, false, 97, 60);
    const auto complete = [&](const std::string& id, const std::string& text) {
        f.request(id, "M", "M");
        JsonValue event = JsonValue::make_object();
        event.set("RequestID", JsonValue::make_string(id));
        event.set("Outcome", JsonValue::make_string("failed"));
        event.set("StatusCode", JsonValue::make_int(400));
        event.set("Error", JsonValue::make_string(text));
        std::string out; CHECK_EQ(f.core->handle_call("request.complete", json_stringify(event), out), 0);
    };
    const auto rules = [&]() { return json_stringify(*management_call(*f.core, "GET", "/state").body.find("rules")); };
    const std::string no_rules = rules();
    complete("rewrite", u8"session_turn_limit_exceeded 禁止历史改写 SECRET_CHAT_ID_AND_KEY");
    CHECK_EQ(rules(), no_rules);
    complete("ambiguous", "session_turn_limit_exceeded SECRET_CHAT_ID_AND_KEY");
    CHECK_EQ(rules(), no_rules);
    auto panel = management_call(*f.core, "GET", "/state").body;
    const auto* records = panel.find("records"); CHECK(records && records->is_array());
    if (!records || !records->is_array()) return;
    CHECK_EQ(records->as_array().size(), size_t(2));
    for (const auto& r : records->as_array()) {
        const auto* category = r.find("error_category"); CHECK(category && category->is_string());
        if (category && category->is_string())
            CHECK(category->as_string() == "history_rewrite_forbidden" || category->as_string() == "ambiguous_turn_limit_code");
    }
    CHECK(json_stringify(panel).find("SECRET_CHAT_ID_AND_KEY") == std::string::npos);
    int negative = 0;
    for (const auto* text : {"Session token limit exceeded on turn 3", "Session turn limit not yet reached", "Function return limit exceeded"}) {
        for (const auto* prefix : {"", "session_turn_limit_exceeded: "}) {
            complete("negative-" + std::to_string(++negative), std::string(prefix) + text);
            CHECK_EQ(rules(), no_rules);
        }
    }
    complete("true-limit", u8"当前会话模型已回复 105 轮，达到上限");
    panel = management_call(*f.core, "GET", "/state").body;
    CHECK_EQ(panel.find("rules")->as_array().size(), size_t(1));
    const std::string enrolled = rules();
    complete("rewrite-existing", u8"禁止历史回退，当前会话模型已回复 105 轮，达到上限");
    CHECK_EQ(rules(), enrolled);
    JsonValue update = JsonValue::make_object(), rule = panel.find("rules")->as_array().front();
    rule.set("enabled", JsonValue::make_bool(false));
    update.set("ui_revision", *management_call(*f.core, "GET", "/state").body.find("ui_revision"));
    update.set("rule", rule); CHECK_EQ(management_call(*f.core, "PUT", "/rules", &update).status, 200);
    const auto disabled = rules();
    complete("disabled-true", u8"当前会话模型已回复 105 轮，达到上限");
    CHECK_EQ(rules(), disabled);
    complete("disabled-rewrite", u8"禁止历史改写");
    CHECK_EQ(rules(), disabled);

    PersistedState old;
    TriggerRecord record; record.kind = "auto_enrolled"; record.status_label = u8"已自动收录并开启折叠";
    record.detail = u8"session_turn_limit_exceeded 禁止历史回退 SECRET_CHAT_ID_AND_KEY";
    record.count = 7; old.records.push_back(record);
    std::string serialized = serialize_persisted_state(old);
    CHECK(serialized.find("SECRET_CHAT_ID_AND_KEY") == std::string::npos);
    JsonValue legacy; CHECK(json_parse(serialized, legacy));
    auto* recs = legacy.find("records"); CHECK(recs && recs->is_array() && recs->as_array().size() == 1);
    if (!recs || !recs->is_array() || recs->as_array().empty()) return;
    recs->as_array()[0].set("error_category", JsonValue::make_string("invalid-category"));
    recs->as_array()[0].set("detail", JsonValue::make_string("SECRET_CHAT_ID_AND_KEY"));
    PersistedState restored; bool unsupported = false;
    CHECK(deserialize_persisted_state(json_stringify(legacy), restored, unsupported));
    CHECK_EQ(restored.records.size(), size_t(1));
    CHECK(serialize_persisted_state(restored).find("SECRET_CHAT_ID_AND_KEY") == std::string::npos);
    CHECK_EQ(restored.records[0].count, uint64_t(7));
    // 缺分类字段的旧文件可用原详情一次迁移；规则、次数和历史动作不变。
    auto& fields = recs->as_array()[0].as_object();
    fields.erase(std::remove_if(fields.begin(), fields.end(), [](const auto& kv) { return kv.first == "error_category"; }), fields.end());
    recs->as_array()[0].set("detail", JsonValue::make_string(u8R"({"error":{"message":"禁止历史回退 SECRET_CHAT_ID_AND_KEY","code":null}})"));
    recs->as_array()[0].set("provider_key",JsonValue::make_string("site"));
    recs->as_array()[0].set("model",JsonValue::make_string("M"));
    recs->as_array()[0].set("entry_path",JsonValue::make_string("/v1/messages"));
    recs->as_array()[0].set("stable_key",JsonValue::make_string("site|M|/v1/messages|auto_enrolled"));
    CHECK(deserialize_persisted_state(json_stringify(legacy), restored, unsupported));
    CHECK_EQ(restored.records[0].kind, std::string("auto_enrolled"));
    CHECK_EQ(restored.records[0].status_label, std::string(u8"历史记录：禁止历史改写；现有规则未变更"));
    CHECK_EQ(restored.records[0].count, uint64_t(7));
    CHECK(serialize_persisted_state(restored).find("SECRET_CHAT_ID_AND_KEY") == std::string::npos);
    recs->as_array()[0].set("detail",JsonValue::make_string(R"({"error":{"code":400,"message":"Session turn limit reached"}})"));
    CHECK(deserialize_persisted_state(json_stringify(legacy), restored, unsupported));
    CHECK(restored.records[0].error_category==UpstreamErrorCategory::TurnLimit);
    TriggerRecord duplicate=restored.records[0];duplicate.stable_key="site|M|/v1/messages|auto_enrolled|turn_limit";
    append_trigger_record(restored.records,duplicate);
    CHECK_EQ(restored.records.size(),size_t(1));CHECK_EQ(restored.records.front().count,uint64_t(8));
}

void test_auto_enroll_positive_paths_and_thresholds() {
    using namespace xctf;
    // 1. Positive entry paths
    CHECK(is_positive_auto_enroll_entry("/v1/messages", "claude"));
    CHECK(is_positive_auto_enroll_entry("/v1/chat/completions", "openai"));
    CHECK(is_positive_auto_enroll_entry("/v1/responses", "openai-response"));
    CHECK(is_positive_auto_enroll_entry("/backend-api/codex/responses", "openai-response"));
    CHECK(is_positive_auto_enroll_entry("/backend-api/codex/responses", "codex"));

    // 2. Turn limit error text matching
    CHECK(is_turn_limit_error_text(u8"当前会话模型已回复 105 轮，达到上限"));
    CHECK(!is_turn_limit_error_text("session_turn_limit_exceeded"));
    CHECK(!is_turn_limit_error_text("invalid_request_error: bad parameter"));

    // 3. Positive auto-enroll for all 7 closed static families & pre-first-chunk stream 400
    const std::pair<const char*, const char*> families[] = {
        {"gemini", "gemini:apikey:g1"},
        {"interactions", "gemini-interactions:apikey:i1"},
        {"claude", "claude:apikey:c1"},
        {"codex", "codex:apikey:x1"},
        {"xai", "xai:apikey:xa1"},
        {"openai-compatibility", "openai-compatibility:oc1"},
        {"vertex", "vertex:apikey:v1"},
    };
    for (const auto& f : families) {
        TerminalRequestEvidence ev;
        ev.entry_path = "/v1/messages";
        ev.source_format = "claude";
        ev.outcome = "failed";
        ev.status_code = 400;
        ev.error_message = u8"当前会话模型已回复 105 轮，达到上限";
        ev.after_auth_count = 1;
        ev.provider_type = f.first;
        ev.auth_id = f.second;
        ev.provider_key = std::string(f.first) + "|https://api.example";
        ev.resolved_model = "m1";
        ev.directory_epoch_matches = true;
        ev.has_emitted_stream_chunk = false;
        ev.observed_turns = 105;
        ev.entry_trigger_turns = 110; // threshold 110, hit at 105 -> still auto-enroll without changing threshold!
        std::string label, reason;
        CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::AutoEnroll);
    }

    // 4. Generic 400 at >= entry_trigger_turns -> RecordSuspected
    {
        TerminalRequestEvidence ev;
        ev.entry_path = "/v1/messages";
        ev.source_format = "claude";
        ev.outcome = "failed";
        ev.status_code = 400;
        ev.error_message = "Bad Request";
        ev.after_auth_count = 1;
        ev.provider_type = "claude";
        ev.auth_id = "claude:apikey:c1";
        ev.provider_key = "claude|https://api.example";
        ev.resolved_model = "m1";
        ev.directory_epoch_matches = true;
        ev.observed_turns = 95;
        ev.entry_trigger_turns = 95;
        std::string label, reason;
        CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordSuspected);
        CHECK(label.find(u8"疑似轮数限制") != std::string::npos);
    }
}

void test_auto_enroll_exclusions_and_races() {
    using namespace xctf;
    // 1. Excluded paths
    for (const auto& p : std::vector<std::pair<const char*, const char*>>{
             {"/v1/messages/count_tokens", "claude"},
             {"/v1/completions", "openai"},
             {"/v1/responses/compact", "openai-response"},
             {"/backend-api/codex/responses/compact", "openai-response"},
             {"", "claude"},
             {"/v1/images/generations", "openai"}}) {
        CHECK(!is_positive_auto_enroll_entry(p.first, p.second));
        TerminalRequestEvidence ev;
        ev.entry_path = p.first;
        ev.source_format = p.second;
        ev.outcome = "failed";
        ev.status_code = 400;
        ev.error_message = u8"当前会话模型已回复 105 轮，达到上限";
        ev.after_auth_count = 1;
        ev.provider_type = "claude";
        ev.auth_id = "claude:apikey:c1";
        ev.provider_key = "claude|https://api.example";
        ev.resolved_model = "m1";
        ev.directory_epoch_matches = true;
        std::string label, reason;
        CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly);
    }

    // 2. WebSocket, post-first-chunk stream error, OAuth/meta, multi-auth retry, canceled, epoch mismatch
    auto make_valid = []() {
        TerminalRequestEvidence ev;
        ev.entry_path = "/v1/responses";
        ev.source_format = "openai-response";
        ev.outcome = "failed";
        ev.status_code = 400;
        ev.error_message = u8"当前会话模型已回复 105 轮，达到上限";
        ev.after_auth_count = 1;
        ev.provider_type = "codex";
        ev.auth_id = "codex:apikey:k1";
        ev.provider_key = "codex|https://api.example";
        ev.resolved_model = "gpt-5";
        ev.directory_epoch_matches = true;
        return ev;
    };
    std::string label, reason;
    { auto ev = make_valid(); ev.has_ws_upgrade_header = true; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.observed_websocket_event = true; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.has_emitted_stream_chunk = true; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.provider_type = "meta"; ev.auth_id = "meta:apikey:m1"; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.auth_id = "fixture.json"; ev.provider_type = "synthetic-oauth"; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.after_auth_count = 2; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.multi_auth_or_model_retry = true; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }
    { auto ev = make_valid(); ev.outcome = "canceled"; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::Ignore); }
    { auto ev = make_valid(); ev.directory_epoch_matches = false; CHECK(evaluate_terminal_auto_enroll(ev, label, reason) == AutoEnrollDecision::RecordOnly); }

    // 3. 50-record rolling eviction & stable_key deduplication
    std::vector<TriggerRecord> recs;
    for (int i = 1; i <= 51; ++i) {
        TriggerRecord r;
        r.id = "rec-" + std::to_string(i);
        r.stable_key = "k-" + std::to_string(i);
        r.created_at_ms = i * 1000;
        append_trigger_record(recs, r);
    }
    CHECK_EQ(recs.size(), 50u);
    CHECK_EQ(recs.front().stable_key, "k-51");
    CHECK_EQ(recs.back().stable_key, "k-2");
    // Dedup increments count and moves to front
    TriggerRecord dup;
    dup.id = "rec-dup";
    dup.stable_key = "k-10";
    dup.created_at_ms = 99000;
    append_trigger_record(recs, dup);
    CHECK_EQ(recs.size(), 50u);
    CHECK_EQ(recs.front().stable_key, "k-10");
    CHECK_EQ(recs.front().count, 2u);

    // 4. RFC3339 UTC parsing for CompletedAt clear boundary
    int64_t t1 = 0, t2 = 0;
    CHECK(parse_rfc3339_utc_ns("2026-12-06T12:00:00.100000000Z", t1));
    CHECK(parse_rfc3339_utc_ns("2026-12-06T12:00:00.200000000Z", t2));
    CHECK(t2 > t1);
}

void test_startup_drift_browser_epoch_and_hot_race() {
    using namespace xctf;
    char tmp_buf[MAX_PATH] = {};
    CHECK(GetTempPathA(MAX_PATH, tmp_buf) > 0);
    std::string dir = std::string(tmp_buf) + "xctf_t4_drift_" + std::to_string(GetCurrentProcessId()) + "_" +
                      std::to_string(GetTickCount64());
    CHECK(CreateDirectoryA(dir.c_str(), nullptr) != 0);

    std::string disk_yaml =
        "claude-api-key:\n"
        "  - api-key: \"sk-t4-1\"\n"
        "    base-url: \"https://api.t4.example\"\n"
        "    models:\n"
        "      - name: \"claude-sonnet-4\"\n"
        "plugins:\n"
        "  configs:\n"
        "    xingchi-turn-fold:\n"
        "      enabled: true\n"
        "      trigger_turns: 95\n"
        "      keep_turns: 40\n";
    ProviderCatalog cat;
    CHECK(extract_provider_catalog(disk_yaml, cat));
    CHECK_EQ(cat.providers.size(), 1u);
    std::string auth_id = cat.providers[0].credentials[0].auth_id;

    auto host_call = [auth_id](std::string_view method, std::string_view, std::string& resp) -> bool {
        if (method == "host.auth.models") {
            resp = R"({"ok":true,"result":{"credentials":[{"id":")" + auth_id + R"(","models":["claude-sonnet-4"]}]}})";
            return true;
        }
        resp = R"({"ok":true,"result":{}})";
        return true;
    };

    auto boot = std::make_shared<HostBootContext>();
    boot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
    boot->created_at = 111111111ULL + GetTickCount64();
    boot->config_dir = dir;
    boot->config_path = dir + "\\config.yaml";
    boot->config_sha256 = sha256_hex(disk_yaml);
    {
        JsonValue cfg_json;
        CHECK(parse_yaml_to_json(disk_yaml, cfg_json));
        boot->plugin_fingerprint = plugin_node_fingerprint(*cfg_json.find("plugins")->find("configs")->find("xingchi-turn-fold"));
    }
    std::string live_yaml = disk_yaml;
    boot->read_disk_config = [&live_yaml](std::string& out_yaml, std::string& out_sha, std::string&) {
        out_yaml = live_yaml;
        out_sha = sha256_hex(live_yaml);
        return true;
    };

    // 1. Startup drift: register receives different plugin node than disk -> pending_browser_sync
    PluginCore core(host_call, nullptr, nullptr, boot);
    std::string out;
    std::string reg_yaml = "enabled: true\ntrigger_turns: 80\nkeep_turns: 30\n";
    std::string reg_req = R"({"schema_version":7,"config_yaml":")" + base64_encode(reg_yaml) + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    auto call_mgmt = [&](const char* method, const char* path, const std::string& body = "") -> JsonValue {
        JsonValue r = JsonValue::make_object();
        r.set("Method", JsonValue::make_string(method));
        r.set("Path", JsonValue::make_string(std::string("/v0/management/plugins/xingchi-turn-fold") + path));
        if (!body.empty()) r.set("Body", JsonValue::make_string(base64_encode(body)));
        std::string env_str;
        CHECK_EQ(core.handle_call("management.handle", json_stringify(r), env_str), 0);
        JsonValue env;
        CHECK(json_parse(env_str, env));
        return *env.find("result");
    };
    auto decode_body = [](const JsonValue& res) -> JsonValue {
        std::string raw;
        CHECK(base64_decode(res.find("Body")->as_string(), raw));
        JsonValue j;
        CHECK(json_parse(raw, j));
        return j;
    };

    JsonValue st1 = decode_body(call_mgmt("GET", "/state"));
    CHECK_EQ(st1.find("directory_status")->as_string(), "pending_browser_sync");
    CHECK(st1.find("needs_browser_catalog_fallback")->as_bool());
    int64_t epoch1 = 0;
    CHECK(st1.find("catalog_epoch")->as_int64(epoch1));

    // Update live_yaml so plugin node matches reg_yaml, trigger refresh to advance epoch
    live_yaml =
        "claude-api-key:\n"
        "  - api-key: \"sk-t4-1\"\n"
        "    base-url: \"https://api.t4.example\"\n"
        "    models:\n"
        "      - name: \"claude-sonnet-4\"\n"
        "plugins:\n"
        "  configs:\n"
        "    xingchi-turn-fold:\n"
        "      enabled: true\n"
        "      trigger_turns: 80\n"
        "      keep_turns: 30\n";
    call_mgmt("POST", "/refresh");

    // Stale catalog-sync with old epoch1 -> 409 rejected!
    JsonValue stale_sync = JsonValue::make_object();
    stale_sync.set("catalog_epoch", JsonValue::make_int(epoch1));
    stale_sync.set("config_yaml", JsonValue::make_string(live_yaml));
    JsonValue sync_res = call_mgmt("POST", "/catalog-sync", json_stringify(stale_sync));
    int64_t sync_code = 0;
    CHECK(sync_res.find("StatusCode")->as_int64(sync_code));
    CHECK_EQ(sync_code, 409);

    // Current epoch -> 200 ready!
    JsonValue st2 = decode_body(call_mgmt("GET", "/state"));
    int64_t epoch2 = 0;
    CHECK(st2.find("catalog_epoch")->as_int64(epoch2));
    CHECK(epoch2 > epoch1);
    JsonValue fresh_sync = JsonValue::make_object();
    fresh_sync.set("catalog_epoch", JsonValue::make_int(epoch2));
    // 管理接口投影旧式文件时会补站点名；已就绪的本地站点标识不能随投影替换。
    auto projected = live_yaml;
    projected.insert(projected.find("    base-url:"), "    name: claude-1\n");
    fresh_sync.set("config_yaml", JsonValue::make_string(projected));
    JsonValue ok_res = call_mgmt("POST", "/catalog-sync", json_stringify(fresh_sync));
    int64_t ok_code = 0;
    CHECK(ok_res.find("StatusCode")->as_int64(ok_code));
    CHECK_EQ(ok_code, 200);
    const auto synced_state = decode_body(ok_res);
    CHECK_EQ(synced_state.find("directory_status")->as_string(), "ready");
    CHECK_EQ(json_stringify(*synced_state.find("providers")), json_stringify(*st2.find("providers")));

    core.shutdown();
    DeleteFileA((dir + "\\xingchi-turn-fold-data\\state.json").c_str());
    RemoveDirectoryA((dir + "\\xingchi-turn-fold-data").c_str());
    RemoveDirectoryA(dir.c_str());
}

void test_write_failure_handover_real_dll_swap() {
    using namespace xctf;
    const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
    const uint64_t created = 777000000ULL + GetTickCount64();

    // 1. HandoverManager: >4 MiB payload (no arbitrary 4 MiB cap!), independent handle ownership, A->B->A
    HandoverManager hm1(pid, created);
    HandoverPayload p1;
    p1.lineage = "lin-test-1";
    p1.ui_counter = 10;
    p1.active_path_hash = "path-hash-a";
    p1.restart_required = true;
    HandoverPendingEntry entry_a;
    entry_a.expected_disk_version = 7;
    entry_a.state.trigger_turns = 88;
    entry_a.state.keep_turns = 33;
    entry_a.state.imported = true;
    entry_a.state.imported_source = "v0.3.0";
    // Add > 4 MiB of rule data to prove zero 4 MiB cap!
    FoldRule big_rule;
    big_rule.id = "r-big";
    big_rule.provider_key = "claude|https://big.example";
    big_rule.enabled = true;
    for (int i = 0; i < 90000; ++i) {
        big_rule.models.push_back("model-large-payload-entry-number-" + std::to_string(i));
    }
    entry_a.state.rules.push_back(std::move(big_rule));
    p1.pending_by_path["path-hash-a"] = std::move(entry_a);

    std::string err;
    CHECK(hm1.publish(p1, err));

    // Advance ui_counter 10 -> 11 -> 12 while expected_disk_version stays 7
    p1.ui_counter = 11;
    CHECK(hm1.publish(p1, err));
    p1.ui_counter = 12;
    CHECK(hm1.publish(p1, err));

    // Second independent instance (simulating overlapping new DLL) takes over
    HandoverManager hm2(pid, created);
    HandoverPayload taken;
    bool found = false;
    CHECK(hm2.open_and_takeover(taken, found, err));
    CHECK(found);
    CHECK_EQ(taken.lineage, "lin-test-1");
    CHECK_EQ(taken.ui_counter, 12u);
    CHECK(taken.restart_required);
    CHECK(taken.pending_by_path.count("path-hash-a") == 1u);
    CHECK_EQ(taken.pending_by_path["path-hash-a"].expected_disk_version, 7u);
    CHECK_EQ(taken.pending_by_path["path-hash-a"].state.rules[0].models.size(), 90000u);

    // Old instance releases its own handles -> new instance MUST STILL hold valid generation!
    hm1.close();
    HandoverManager hm3(pid, created);
    HandoverPayload taken3;
    bool found3 = false;
    CHECK(hm3.open_and_takeover(taken3, found3, err));
    CHECK(found3);
    CHECK_EQ(taken3.ui_counter, 12u);
    hm2.close();
    hm3.close();
}

void test_panel_html_zero_config_and_auth_contract() {
    using namespace xctf;
    PluginCore core(nullptr, nullptr);
    std::string out;
    CHECK_EQ(core.handle_call("management.handle", R"({"Method":"GET","Path":"/v0/resource/plugins/xingchi-turn-fold/open"})", out), 0);
    JsonValue envelope;
    CHECK(json_parse(out, envelope));
    const auto* response = envelope.find("result");
    CHECK(response && response->is_object());
    std::string html;
    CHECK(base64_decode(response->find("Body")->as_string(), html));

    for (const char* label : {
             u8"破除百限", u8"添加生效站点", u8"刷新供应商", u8"清除口令",
             u8"已配置折叠的供应商", u8"修改模型", u8"删除", u8"自动收录",
             u8"修改生效模型", u8"折叠触发设置", u8"触发轮数", u8"保留轮数",
             u8"保存参数", u8"触发自动收录", u8"触发记录（最近 50 条）", u8"清空记录",
             u8"插件版本 v0.10.0", u8"星驰 gpt 模型兼容改写", u8"身份句替换表", u8"原句", u8"替换成",
             u8"手动追加站点", u8"添加手动站点", u8"移除手动站点", u8"保存手动站点", u8"失效",
             u8"添加", u8"恢复默认", u8"保存兼容设置", u8"删除该句",
             u8"确认保存至磁盘", u8"刷新采用磁盘最新状态",
             u8"待选择供应商", u8"待选择模型", u8"供应商已失效", u8"模型已失效"}) {
        check(html.find(label) != std::string::npos, "panel missing required label", __FILE__, __LINE__, label);
    }
    // Zero main-panel private storage reads, zero localStorage/sessionStorage, zero external scripts
    CHECK(html.find("cli-proxy-auth") == std::string::npos);
    CHECK(html.find("enc::v1") == std::string::npos);
    CHECK(html.find("enc::v2") == std::string::npos);
    CHECK(html.find("localStorage") == std::string::npos);
    CHECK(html.find("sessionStorage") == std::string::npos);
    CHECK(html.find("<script src=") == std::string::npos);
    CHECK(html.find("keydown") == std::string::npos);
    CHECK(html.find("management_server_id") == std::string::npos);

    // Pure IndexedDB single readwrite transaction + double-epoch guard + browser fallback + recovery
    CHECK(html.find("xctf-auth-db") != std::string::npos);
    CHECK(html.find("readwrite") != std::string::npos);
    CHECK(html.find("revoke_epoch") != std::string::npos);
    CHECK(html.find("pageAuthEpoch") != std::string::npos);
    CHECK(html.find("oncomplete") != std::string::npos);
    CHECK(html.find("save_memory") != std::string::npos);
    CHECK(html.find("reload_disk") != std::string::npos);
    CHECK(html.find("/v8/management/config.yaml") != std::string::npos);
    CHECK(html.find("/catalog-sync") != std::string::npos);
    CHECK(html.find("ui_revision") != std::string::npos);
    CHECK(html.find("/gpt-compat") != std::string::npos);
    CHECK(html.find("state.gpt_client_compat") != std::string::npos);
    CHECK(html.find("state.gpt_identity_replacements") != std::string::npos);
    CHECK(html.find("state.gpt_compat_sites") != std::string::npos);
    CHECK(html.find("state.gpt_compat_catalog_ready") != std::string::npos);
    CHECK(html.find("gpt_compat_selectable") != std::string::npos);
    CHECK(html.find("prefix") != std::string::npos);
    CHECK(html.find("saveManualSites") != std::string::npos);
    CHECK(html.find("gpt_compat_sites:") != std::string::npos);
    CHECK(html.find("handover_unconfirmed") != std::string::npos);
    CHECK(html.find("save_warning") != std::string::npos);
    CHECK(html.find("gpt-compat-toggle") != std::string::npos);
    CHECK(html.find("gpt-replacements") != std::string::npos);
    CHECK(html.find("setMsg") != std::string::npos);
    CHECK(html.find("__gpt_compat_ui_custom_probe__") == std::string::npos);
}

void test_review_fixes_concurrency_and_invariants() {
    using namespace xctf;
    // 1. Finding #9: Large valid int trigger_turns > 1e9 round-trips without CorruptOrUnsupportedVersion
    {
        PersistedState big;
        big.trigger_turns = 1000000001;
        big.keep_turns = 40;
        big.refresh_interval_seconds = 1000000001;
        big.disk_version = 1;
        std::string raw = serialize_persisted_state(big);
        PersistedState parsed;
        bool unsup = false;
        CHECK(deserialize_persisted_state(raw, parsed, unsup));
        CHECK(!unsup);
        CHECK_EQ(parsed.trigger_turns, 1000000001);
        CHECK_EQ(parsed.refresh_interval_seconds, 1000000001);
    }

    // 2. Findings #1, #3, #4, #6, #7: Consecutive background refreshes + directory pause gate + allowed_auth_ids preserved
    char tmp_buf[MAX_PATH] = {};
    CHECK(GetTempPathA(MAX_PATH, tmp_buf) > 0);
    std::string dir = std::string(tmp_buf) + "xctf_rev_fix_" + std::to_string(GetCurrentProcessId()) + "_" +
                      std::to_string(GetTickCount64());
    CHECK(CreateDirectoryA(dir.c_str(), nullptr) != 0);

    std::string yaml =
        "openai-compatibility:\n"
        "  - name: \"RevSite\"\n"
        "    base-url: \"https://api.rev.example\"\n"
        "    api-key-entries:\n"
        "      - api-key: \"sk-rev-1\"\n"
        "      - api-key: \"sk-rev-2\"\n"
        "    models:\n"
        "      - name: \"claude-sonnet-4\"\n"
        "plugins:\n"
        "  configs:\n"
        "    xingchi-turn-fold:\n"
        "      enabled: true\n"
        "      target_name_prefix: \"\"\n"
        "      refresh_interval_seconds: 1\n";
    ProviderCatalog cat;
    CHECK(extract_provider_catalog(yaml, cat));
    CHECK_EQ(cat.providers.size(), 1u);
    CHECK_EQ(cat.providers[0].credentials.size(), 2u);
    std::string aid1 = cat.providers[0].credentials[0].auth_id;
    std::string aid2 = cat.providers[0].credentials[1].auth_id;
    yaml += "      target_auth_ids: \"" + aid1 + "\"\n";

    std::atomic<int> refresh_reads{0};
    std::atomic<bool> fail_disk_read{false};
    auto host_call = [aid1, aid2](std::string_view method, std::string_view, std::string& resp) -> bool {
        if (method == "host.auth.models") {
            resp = R"({"ok":true,"result":{"credentials":[{"id":")" + aid1 +
                   R"(","models":["claude-sonnet-4"]},{"id":")" + aid2 +
                   R"(","models":["claude-sonnet-4"]}]}})";
            return true;
        }
        resp = R"({"ok":true,"result":{}})";
        return true;
    };

    auto boot = std::make_shared<HostBootContext>();
    boot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
    boot->created_at = 555000000ULL + GetTickCount64();
    boot->config_dir = dir;
    boot->config_path = dir + "\\config.yaml";
    boot->read_disk_config = [&yaml, &refresh_reads, &fail_disk_read](std::string& out_yaml, std::string& out_sha, std::string& out_err) {
        refresh_reads.fetch_add(1);
        if (fail_disk_read.load()) {
            out_err = "missing_config_file";
            return false;
        }
        out_yaml = yaml;
        out_sha = sha256_hex(yaml);
        return true;
    };

    PluginCore core(host_call, nullptr, nullptr, boot);
    std::string out;
    std::string reg_cfg = "enabled: true\ntarget_name_prefix: \"\"\nrefresh_interval_seconds: 1\ntarget_auth_ids: \"" + aid1 + "\"\n";
    std::string reg_req = std::string("{\"schema_version\":7,\"config_yaml\":\"") + base64_encode(reg_cfg) + "\"}";
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    auto call_mgmt = [&](const char* method, const char* path, const std::string& body = "") -> JsonValue {
        JsonValue r = JsonValue::make_object();
        r.set("Method", JsonValue::make_string(method));
        r.set("Path", JsonValue::make_string(std::string("/v0/management/plugins/xingchi-turn-fold") + path));
        if (!body.empty()) r.set("Body", JsonValue::make_string(base64_encode(body)));
        std::string env_str;
        CHECK_EQ(core.handle_call("management.handle", json_stringify(r), env_str), 0);
        JsonValue env;
        CHECK(json_parse(env_str, env));
        return *env.find("result");
    };
    auto decode_body = [](const JsonValue& res) -> JsonValue {
        std::string raw;
        CHECK(base64_decode(res.find("Body")->as_string(), raw));
        JsonValue j;
        CHECK(json_parse(raw, j));
        return j;
    };

    // Wait for >= 2 background refreshes (proves Finding #1 re-lock works across multiple rounds!)
    for (int i = 0; i < 60 && refresh_reads.load() < 3; ++i) Sleep(100);
    CHECK(refresh_reads.load() >= 3);

    // Finding #6: Toggle migrated scoped rule off & back on -> allowed_auth_ids MUST still exclude aid2!
    JsonValue st = decode_body(call_mgmt("GET", "/state"));
    CHECK_EQ(st.find("rules")->as_array().size(), 1u);
    JsonValue rule = st.find("rules")->as_array()[0];
    rule.set("enabled", JsonValue::make_bool(false));
    JsonValue put1 = JsonValue::make_object();
    put1.set("ui_revision", *st.find("ui_revision"));
    put1.set("rule", rule);
    st = decode_body(call_mgmt("PUT", "/rules", json_stringify(put1)));
    rule.set("enabled", JsonValue::make_bool(true));
    JsonValue put2 = JsonValue::make_object();
    put2.set("ui_revision", *st.find("ui_revision"));
    put2.set("rule", rule);
    st = decode_body(call_mgmt("PUT", "/rules", json_stringify(put2)));

    // Verify aid2 is NOT folded after toggle!
    PersistedState disk_after_toggle;
    std::string lerr;
    CHECK(load_state_file(dir + "\\xingchi-turn-fold-data\\state.json", disk_after_toggle, lerr) == StateLoadOutcome::Ok);
    CHECK_EQ(disk_after_toggle.rules.size(), 1u);
    CHECK_EQ(disk_after_toggle.rules[0].allowed_auth_ids.size(), 1u);
    CHECK_EQ(disk_after_toggle.rules[0].allowed_auth_ids[0], aid1);

    // Finding #3: Break config file -> refresh pauses catalog -> saving params MUST NOT restore active_snapshot_!
    fail_disk_read.store(true);
    call_mgmt("POST", "/refresh");
    JsonValue st_paused = decode_body(call_mgmt("GET", "/state"));
    CHECK(st_paused.find("directory_status")->as_string() != "ready");
    JsonValue params_req = JsonValue::make_object();
    params_req.set("ui_revision", *st_paused.find("ui_revision"));
    params_req.set("trigger_turns", JsonValue::make_int(90));
    params_req.set("keep_turns", JsonValue::make_int(35));
    JsonValue st_after_params = decode_body(call_mgmt("PUT", "/params", json_stringify(params_req)));
    CHECK(st_after_params.find("directory_status")->as_string() != "ready");

    core.shutdown();
    DeleteFileA((dir + "\\xingchi-turn-fold-data\\state.json").c_str());
    RemoveDirectoryA((dir + "\\xingchi-turn-fold-data").c_str());
    RemoveDirectoryA(dir.c_str());

    // 3. Item #5a: Real PluginCore -> PluginCore write-failure handover (same PID & created_at)
    {
        std::string hdir = std::string(tmp_buf) + "xctf_core_ho_" + std::to_string(GetCurrentProcessId()) + "_" +
                           std::to_string(GetTickCount64());
        CHECK(CreateDirectoryA(hdir.c_str(), nullptr) != 0);
        std::string blocker = hdir + "\\xingchi-turn-fold-data";
        {
            HANDLE hb = CreateFileA(blocker.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            CHECK(hb != INVALID_HANDLE_VALUE);
            CloseHandle(hb);
        }
        auto hboot = std::make_shared<HostBootContext>();
        hboot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
        hboot->created_at = 888123456ULL + GetTickCount64();
        hboot->config_dir = hdir;
        hboot->config_path = hdir + "\\config.yaml";
        hboot->read_disk_config = [&yaml](std::string& y, std::string& s, std::string&) {
            y = yaml; s = sha256_hex(yaml); return true;
        };

        PluginCore core1(host_call, nullptr, nullptr, hboot);
        std::string o1;
        CHECK_EQ(core1.handle_call("plugin.register", reg_req, o1), 0);
        auto mgmt = [](PluginCore& c, const char* m, const char* p, const std::string& b = "") {
            JsonValue r = JsonValue::make_object();
            r.set("Method", JsonValue::make_string(m));
            r.set("Path", JsonValue::make_string(std::string("/v0/management/plugins/xingchi-turn-fold") + p));
            if (!b.empty()) r.set("Body", JsonValue::make_string(base64_encode(b)));
            std::string es;
            CHECK_EQ(c.handle_call("management.handle", json_stringify(r), es), 0);
            JsonValue env;
            CHECK(json_parse(es, env));
            return *env.find("result");
        };
        JsonValue s1 = decode_body(mgmt(core1, "GET", "/state"));
        CHECK(s1.find("write_failed")->as_bool());
        JsonValue p_req = JsonValue::make_object();
        p_req.set("ui_revision", *s1.find("ui_revision"));
        p_req.set("trigger_turns", JsonValue::make_int(77));
        p_req.set("keep_turns", JsonValue::make_int(22));
        JsonValue s1_after = decode_body(mgmt(core1, "PUT", "/params", json_stringify(p_req)));
        CHECK_EQ(s1_after.find("params")->find("trigger_turns")->as_number_raw(), std::string("77"));

        PluginCore core2(host_call, nullptr, nullptr, hboot);
        std::string o2;
        CHECK_EQ(core2.handle_call("plugin.register", reg_req, o2), 0);
        core1.shutdown();
        JsonValue s2 = decode_body(mgmt(core2, "GET", "/state"));
        CHECK(s2.find("handover_unconfirmed")->as_bool());
        CHECK(s2.find("write_failed")->as_bool());
        CHECK_EQ(s2.find("params")->find("trigger_turns")->as_number_raw(), std::string("77"));

        core2.shutdown();
        DeleteFileA(blocker.c_str());
        RemoveDirectoryA(hdir.c_str());
    }

    // 4. Item #5b: Cross-epoch /catalog-sync interleaving (reconfigure advances epoch while host.auth.models is in-flight -> 409)
    {
        std::string ed = std::string(tmp_buf) + "xctf_epoch_race_" + std::to_string(GetCurrentProcessId()) + "_" +
                         std::to_string(GetTickCount64());
        CHECK(CreateDirectoryA(ed.c_str(), nullptr) != 0);
        std::atomic<bool> block_next_models{false};
        std::atomic<bool> models_entered{false};
        std::atomic<bool> release_models{false};
        auto race_host = [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.models") {
                if (block_next_models.exchange(false)) {
                    models_entered.store(true);
                    for (int i = 0; i < 200 && !release_models.load(); ++i) Sleep(10);
                }
                resp = R"({"ok":true,"result":{"credentials":[{"id":")" + aid1 +
                       R"(","models":["claude-sonnet-4"]},{"id":")" + aid2 +
                       R"(","models":["claude-sonnet-4"]}]}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        };
        auto eboot = std::make_shared<HostBootContext>();
        eboot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
        eboot->created_at = 999123456ULL + GetTickCount64();
        eboot->config_dir = ed;
        eboot->config_path = ed + "\\config.yaml";
        eboot->read_disk_config = [&yaml](std::string& y, std::string& s, std::string&) {
            y = yaml; s = sha256_hex(yaml); return true;
        };
        PluginCore rcore(race_host, nullptr, nullptr, eboot);
        std::string ro;
        CHECK_EQ(rcore.handle_call("plugin.register", reg_req, ro), 0);

        auto rmgmt = [&](const char* m, const char* p, const std::string& b = "") {
            JsonValue r = JsonValue::make_object();
            r.set("Method", JsonValue::make_string(m));
            r.set("Path", JsonValue::make_string(std::string("/v0/management/plugins/xingchi-turn-fold") + p));
            if (!b.empty()) r.set("Body", JsonValue::make_string(base64_encode(b)));
            std::string es;
            CHECK_EQ(rcore.handle_call("management.handle", json_stringify(r), es), 0);
            JsonValue env;
            CHECK(json_parse(es, env));
            return *env.find("result");
        };
        JsonValue st_r = decode_body(rmgmt("GET", "/state"));
        int64_t ep = 0;
        CHECK(st_r.find("catalog_epoch")->as_int64(ep));
        JsonValue sync_body = JsonValue::make_object();
        sync_body.set("catalog_epoch", JsonValue::make_int(ep));
        sync_body.set("config_yaml", JsonValue::make_string(yaml));
        block_next_models.store(true);

        int64_t sync_status = 0;
        std::thread t_sync([&]() {
            JsonValue sr = rmgmt("POST", "/catalog-sync", json_stringify(sync_body));
            sr.find("StatusCode")->as_int64(sync_status);
        });
        for (int i = 0; i < 200 && !models_entered.load(); ++i) Sleep(10);
        CHECK(models_entered.load());
        std::string bad_rec = std::string("{\"schema_version\":7,\"config_yaml\":\"") + base64_encode("trigger_turns: [bad") + "\"}";
        std::string ro2;
        rcore.handle_call("plugin.reconfigure", bad_rec, ro2);
        release_models.store(true);
        t_sync.join();
        CHECK_EQ(sync_status, int64_t(409));

        rcore.shutdown();
        DeleteFileA((ed + "\\xingchi-turn-fold-data\\state.json").c_str());
        RemoveDirectoryA((ed + "\\xingchi-turn-fold-data").c_str());
        RemoveDirectoryA(ed.c_str());
    }

    // 5. Local POST /refresh blocked in host.auth.models while reconfigure advances epoch -> must NOT publish stale catalog
    {
        std::string ld = std::string(tmp_buf) + "xctf_local_race_" + std::to_string(GetCurrentProcessId()) + "_" +
                         std::to_string(GetTickCount64());
        CHECK(CreateDirectoryA(ld.c_str(), nullptr) != 0);
        std::atomic<bool> block_models{false};
        std::atomic<bool> entered{false};
        std::atomic<bool> release{false};
        auto lhost = [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.models") {
                if (block_models.exchange(false)) {
                    entered.store(true);
                    for (int i = 0; i < 200 && !release.load(); ++i) Sleep(10);
                }
                resp = R"({"ok":true,"result":{"credentials":[{"id":")" + aid1 +
                       R"(","models":["claude-sonnet-4"]},{"id":")" + aid2 +
                       R"(","models":["claude-sonnet-4"]}]}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        };
        auto lboot = std::make_shared<HostBootContext>();
        lboot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
        lboot->created_at = 777456123ULL + GetTickCount64();
        lboot->config_dir = ld;
        lboot->config_path = ld + "\\config.yaml";
        lboot->read_disk_config = [&yaml](std::string& y, std::string& s, std::string&) {
            y = yaml; s = sha256_hex(yaml); return true;
        };
        PluginCore lcore(lhost, nullptr, nullptr, lboot);
        std::string lo;
        CHECK_EQ(lcore.handle_call("plugin.register", reg_req, lo), 0);

        auto lmgmt = [&](const char* m, const char* p) {
            JsonValue r = JsonValue::make_object();
            r.set("Method", JsonValue::make_string(m));
            r.set("Path", JsonValue::make_string(std::string("/v0/management/plugins/xingchi-turn-fold") + p));
            std::string es;
            CHECK_EQ(lcore.handle_call("management.handle", json_stringify(r), es), 0);
            JsonValue env;
            CHECK(json_parse(es, env));
            return *env.find("result");
        };
        block_models.store(true);
        std::thread t_ref([&]() { lmgmt("POST", "/refresh"); });
        for (int i = 0; i < 200 && !entered.load(); ++i) Sleep(10);
        CHECK(entered.load());
        std::string bad_rec = std::string("{\"schema_version\":7,\"config_yaml\":\"") + base64_encode("trigger_turns: [bad") + "\"}";
        std::string lo2;
        lcore.handle_call("plugin.reconfigure", bad_rec, lo2);
        release.store(true);
        t_ref.join();
        JsonValue st_after = decode_body(lmgmt("GET", "/state"));
        CHECK(st_after.find("directory_status")->as_string() != "ready");

        lcore.shutdown();
        DeleteFileA((ld + "\\xingchi-turn-fold-data\\state.json").c_str());
        RemoveDirectoryA((ld + "\\xingchi-turn-fold-data").c_str());
        RemoveDirectoryA(ld.c_str());
    }

    // 6. Stale pending handover when disk already committed newer version -> new PluginCore detects disk_conflict and pauses
    {
        std::string sd = std::string(tmp_buf) + "xctf_stale_ho_" + std::to_string(GetCurrentProcessId()) + "_" +
                         std::to_string(GetTickCount64());
        CHECK(CreateDirectoryA(sd.c_str(), nullptr) != 0);
        std::string spath, serr;
        CHECK(resolve_state_file_path("", sd, spath, serr));
        // Publish stale handover with expected_disk_version = 0, while disk already has disk_version = 1
        const uint64_t pid = static_cast<uint64_t>(GetCurrentProcessId());
        const uint64_t created = 666987654ULL + GetTickCount64();
        HandoverManager hm(pid, created);
        HandoverPayload hp;
        hp.lineage = "lin-stale-ho";
        hp.ui_counter = 5;
        hp.active_path_hash = state_path_hash(spath);
        HandoverPendingEntry pe;
        pe.expected_disk_version = 0;
        pe.state.trigger_turns = 55;
        pe.state.keep_turns = 20;
        hp.pending_by_path[hp.active_path_hash] = pe;
        std::string herr;
        CHECK(hm.publish(hp, herr));

        PersistedState newer_disk;
        newer_disk.trigger_turns = 88;
        newer_disk.keep_turns = 30;
        newer_disk.imported = true;
        uint64_t obs = 0;
        std::string werr;
        CHECK(save_state_cas(spath, 0, newer_disk, obs, werr) == StateWriteOutcome::Ok);
        CHECK_EQ(obs, 1u);

        auto sboot = std::make_shared<HostBootContext>();
        sboot->process_id = pid;
        sboot->created_at = created;
        sboot->config_dir = sd;
        sboot->config_path = sd + "\\config.yaml";
        sboot->read_disk_config = [&yaml](std::string& y, std::string& s, std::string&) {
            y = yaml; s = sha256_hex(yaml); return true;
        };
        PluginCore score(host_call, nullptr, nullptr, sboot);
        std::string so;
        CHECK_EQ(score.handle_call("plugin.register", reg_req, so), 0);
        JsonValue r = JsonValue::make_object();
        r.set("Method", JsonValue::make_string("GET"));
        r.set("Path", JsonValue::make_string("/v0/management/plugins/xingchi-turn-fold/state"));
        std::string es;
        CHECK_EQ(score.handle_call("management.handle", json_stringify(r), es), 0);
        JsonValue env;
        CHECK(json_parse(es, env));
        JsonValue st_s = decode_body(*env.find("result"));
        CHECK(st_s.find("disk_conflict")->as_bool());
        CHECK_EQ(st_s.find("observed_disk_version")->as_string(), std::string("1"));
        CHECK(st_s.find("directory_status")->as_string() != "ready");

        score.shutdown();
        hm.close();
        DeleteFileA(spath.c_str());
        RemoveDirectoryA((sd + "\\xingchi-turn-fold-data").c_str());
        RemoveDirectoryA(sd.c_str());
    }

    // 7. Init path cross-epoch interleaving: register reads old config -> valid reconfigure advances epoch -> old init must NOT publish old catalog
    {
        std::string idir = std::string(tmp_buf) + "xctf_init_race_" + std::to_string(GetCurrentProcessId()) + "_" +
                           std::to_string(GetTickCount64());
        CHECK(CreateDirectoryA(idir.c_str(), nullptr) != 0);
        std::atomic<bool> block_first_read{true};
        std::atomic<bool> first_read_done{false};
        std::atomic<bool> release_first_read{false};
        std::string yaml_new =
            "openai-compatibility:\n"
            "  - name: \"NewSiteOnly\"\n"
            "    base-url: \"https://api.newsite.example\"\n"
            "    api-key-entries:\n"
            "      - api-key: \"sk-new-only\"\n"
            "    models:\n"
            "      - name: \"new-model-only\"\n"
            "plugins:\n"
            "  configs:\n"
            "    xingchi-turn-fold:\n"
            "      enabled: true\n"
            "      target_name_prefix: \"\"\n"
            "      refresh_interval_seconds: 1\n"
            "      target_auth_ids: \"" + aid1 + "\"\n";
        ProviderCatalog new_cat;
        CHECK(extract_provider_catalog(yaml_new, new_cat));
        std::string new_aid = new_cat.providers[0].credentials[0].auth_id;

        auto iboot = std::make_shared<HostBootContext>();
        iboot->process_id = static_cast<uint64_t>(GetCurrentProcessId());
        iboot->created_at = 444555666ULL + GetTickCount64();
        iboot->config_dir = idir;
        iboot->config_path = idir + "\\config.yaml";
        iboot->read_disk_config = [&](std::string& y, std::string& s, std::string&) {
            if (block_first_read.exchange(false)) {
                y = yaml; // old YAML with RevSite
                s = sha256_hex(yaml);
                first_read_done.store(true);
                for (int i = 0; i < 200 && !release_first_read.load(); ++i) Sleep(10);
                return true;
            }
            y = yaml_new; // new YAML with NewSiteOnly
            s = sha256_hex(yaml_new);
            return true;
        };
        auto ihost = [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.models") {
                resp = R"({"ok":true,"result":{"credentials":[{"id":")" + aid1 +
                       R"(","models":["claude-sonnet-4"]},{"id":")" + aid2 +
                       R"(","models":["claude-sonnet-4"]},{"id":")" + new_aid +
                       R"(","models":["new-model-only"]}]}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        };
        PluginCore icore(ihost, nullptr, nullptr, iboot);
        std::thread t_reg([&]() {
            std::string o;
            icore.handle_call("plugin.register", reg_req, o);
        });
        for (int i = 0; i < 200 && !first_read_done.load(); ++i) Sleep(10);
        CHECK(first_read_done.load());
        auto get_state = [&]() {
            JsonValue r = JsonValue::make_object();
            r.set("Method", JsonValue::make_string("GET"));
            r.set("Path", JsonValue::make_string("/v0/management/plugins/xingchi-turn-fold/state"));
            std::string es;
            CHECK_EQ(icore.handle_call("management.handle", json_stringify(r), es), 0);
            JsonValue env;
            CHECK(json_parse(es, env));
            return decode_body(*env.find("result"));
        };
        int64_t ep_before = 0;
        CHECK(get_state().find("catalog_epoch")->as_int64(ep_before));
        // 首次注册仍在读盘；后续回调先推进目录代次，再由后台发布新候选。
        std::thread t_rec([&]() {
            std::string o;
            icore.handle_call("plugin.reconfigure", reg_req, o);
        });
        int64_t ep_now = ep_before;
        for (int i = 0; i < 200 && ep_now <= ep_before; ++i) {
            CHECK(get_state().find("catalog_epoch")->as_int64(ep_now));
            if (ep_now <= ep_before) Sleep(5);
        }
        CHECK(ep_now > ep_before);
        release_first_read.store(true);
        t_reg.join();
        t_rec.join();

        JsonValue st_j = get_state();
        constexpr int max_steps = 200;
        for (int step = 0; step < max_steps && st_j.find("directory_status")->as_string() != "ready"; ++step) {
            Sleep(10);
            st_j = get_state();
        }
        CHECK_EQ(st_j.find("directory_status")->as_string(), std::string("ready"));
        std::string prov_text = json_stringify(*st_j.find("providers"));
        CHECK(prov_text.find("NewSiteOnly") != std::string::npos);
        CHECK(prov_text.find("RevSite") == std::string::npos);

        icore.shutdown();
        DeleteFileA((idir + "\\xingchi-turn-fold-data\\state.json").c_str());
        RemoveDirectoryA((idir + "\\xingchi-turn-fold-data").c_str());
        RemoveDirectoryA(idir.c_str());
    }
}

} // namespace

int main(int argc, char* argv[]) {
    struct TestCase { const char* name; void (*run)(); };
#define TEST_CASE(name) {#name, name}
    const TestCase cases[] = {
        TEST_CASE(test_claude_system_developer_fold_and_boundary),
        TEST_CASE(test_claude_boundary_system_110_turns_19_messages),
        TEST_CASE(test_chat_system_developer_boundary_tail),
        TEST_CASE(test_chat_boundary_system_110_turns_19_messages),
        TEST_CASE(test_responses_system_developer_boundary_tail),
        TEST_CASE(test_responses_boundary_system_110_turns_19_messages),
        TEST_CASE(test_sha256_vectors_and_secure_zero),
        TEST_CASE(test_base64_roundtrip_and_invalid),
        TEST_CASE(test_json_order_and_number_preservation),
        TEST_CASE(test_json_utf16_surrogate_and_escapes),
        TEST_CASE(test_json_invalid_and_deep_nesting),
        TEST_CASE(test_config_yaml_parsing),
        TEST_CASE(test_url_host_extraction),
        TEST_CASE(test_loopback_http_stub_reads_fragmented_body),
        TEST_CASE(test_local_http_request_headers_body_and_cancel),
        TEST_CASE(test_local_http_async_no_proxy_and_cancel),
        TEST_CASE(test_persist_etag_conflict_and_protection),
        TEST_CASE(test_persist_disk_vs_runtime_confirmation),
        TEST_CASE(test_management_target_identity),
        TEST_CASE(test_legacy_without_instance_id),
        TEST_CASE(test_migration_commit_before_snapshot),
        TEST_CASE(test_review_same_node_disk_rollback_stays_paused),
        TEST_CASE(test_review_failed_reload_resumes_management_only),
        TEST_CASE(test_review_refresh_must_not_discard_callback),
        TEST_CASE(test_review_excluded_model_status_matches_runtime),
        TEST_CASE(test_review_identity_lock_survives_core_reload),
        TEST_CASE(test_review_identity_lock_handover_inflight),
        TEST_CASE(test_review_scalar_suffix_alias_identity),
        TEST_CASE(test_review_save_candidate_replaced),
        TEST_CASE(test_review_invalid_callback_pauses),
        TEST_CASE(test_review_excluded_unselected_provider),
        TEST_CASE(test_review_instance_failure_pauses_all_entries),
        TEST_CASE(test_review_ambiguous_rule_can_disable),
        TEST_CASE(test_review_recovery_readback_shutdown),
        TEST_CASE(test_review_fill_instance_after_cold_start),
        TEST_CASE(test_panel_html_contract),
        TEST_CASE(test_management_routes_and_redaction),
        TEST_CASE(test_management_crud_and_concurrency),
        TEST_CASE(test_management_pending_repair_and_refresh_lock),
        TEST_CASE(test_runtime_provider_model_dual_match),
        TEST_CASE(test_runtime_snapshot_invalidation),
        TEST_CASE(test_route_context_lifecycle),
        TEST_CASE(test_restart_gate_uses_cpa_process_identity),
        TEST_CASE(test_runtime_host_defaults_and_startup_validation),
        TEST_CASE(test_v2_config_roundtrip_and_migration),
        TEST_CASE(test_model_resolution_is_unique_or_passthrough),
        TEST_CASE(test_provider_catalog_v8_families_and_rotation),
        TEST_CASE(test_provider_catalog_fail_closed),
        TEST_CASE(test_provider_catalog_indented_flow_value),
        TEST_CASE(test_provider_autodetect_golden_and_yaml),
        TEST_CASE(test_fold_turn_thresholds_and_step),
        TEST_CASE(test_fold_cache_prefix_byte_identical),
        TEST_CASE(test_fold_tool_boundary_and_role_alternation),
        TEST_CASE(test_fold_content_fidelity_and_filtering),
        TEST_CASE(test_fold_malformed_inputs),
        TEST_CASE(test_fold_openai_chat_thresholds_and_cache_prefix),
        TEST_CASE(test_fold_openai_chat_boundary_fidelity_and_fallback),
        TEST_CASE(test_fold_openai_responses_thresholds_and_cache_prefix),
        TEST_CASE(test_fold_openai_responses_boundary_fidelity_and_fallback),
        TEST_CASE(test_rpc_register_and_reconfigure),
        TEST_CASE(test_rpc_quiesce_shutdown_and_before_auth),
        TEST_CASE(test_rpc_intercept_after_host_routing_and_cache),
        TEST_CASE(test_rpc_cache_invalidation_generation_interleaving),
        TEST_CASE(test_rpc_selected_auth_id_exact_match),
        TEST_CASE(test_gpt_tool_mapping_deferred_references),
        TEST_CASE(test_gpt_tool_mapping_dynamic_additions),
        TEST_CASE(test_gpt_tool_mapping_deferred_rpc),
        TEST_CASE(test_gpt_tool_mapping_all_names),
        TEST_CASE(test_gpt_tool_mapping_request),
        TEST_CASE(test_gpt_tool_mapping_routes),
        TEST_CASE(test_gpt_tool_mapping_roundtrip),
        TEST_CASE(test_gpt_tool_mapping_isolation),
        TEST_CASE(test_gpt_tool_mapping_reconfigure_singletons),
        TEST_CASE(test_gpt_tool_mapping_failures),
        TEST_CASE(test_gpt_tool_mapping_reconfigure_windows),
        TEST_CASE(test_gpt_compat_request_response_rpc),
        TEST_CASE(test_gpt_compat_nonstream_response_failure_passthrough),
        TEST_CASE(test_gpt_compat_settings_persistence_and_failure),
        TEST_CASE(test_rpc_intercept_after_multi_format_and_error_fallback),
        TEST_CASE(test_rpc_bg_refresh_zero_traffic_and_lifecycle),
        TEST_CASE(test_rpc_bg_refresh_stalled_nonblocking_and_shutdown_cancel),
        TEST_CASE(test_dll_c_abi_end_to_end),
        TEST_CASE(test_dll_concurrent_reconfigure_and_shutdown),
        TEST_CASE(test_zero_config_locator_and_non_file_modes),
        TEST_CASE(test_state_store_cross_instance_cas_and_faults),
        TEST_CASE(test_closed_static_families_and_scoping),
        TEST_CASE(test_v02_v03_state_migration_and_backfill),
        TEST_CASE(test_zero_config_execution_name_and_enrollment),
        TEST_CASE(test_hot_refresh_per_credential_readiness),
        TEST_CASE(test_zero_config_duplicate_model_alias_exclusion),
        TEST_CASE(test_zero_config_manual_refresh_waits_for_reconfigure),
        TEST_CASE(test_zero_config_atomic_refresh_and_handover),
        TEST_CASE(test_zero_config_file_cache_and_single_parse),
        TEST_CASE(test_zero_config_retry_and_unknown_cooldown),
        TEST_CASE(test_turn_scan_parity_and_fallback),
        TEST_CASE(test_request_probe_decode_and_tree_counters),
        TEST_CASE(test_hot_refresh_verdict_and_alias_remap_gate),
        TEST_CASE(test_session_observation_rpc_terminals),
        TEST_CASE(test_session_observation_rpc_isolation_and_retries),
        TEST_CASE(test_session_observation_rpc_lru_reload_and_context_drop),
        TEST_CASE(test_session_observation_rpc_fail_open),
        TEST_CASE(test_session_observation_management_memory_only),
        TEST_CASE(test_observation_identity_and_metrics),
        TEST_CASE(test_observation_store_terminals_and_routes),
        TEST_CASE(test_observation_store_lru_and_epochs),
        TEST_CASE(test_observation_store_loss_privacy_and_faults),
        TEST_CASE(test_error_semantic_priority_and_records),
        TEST_CASE(test_auto_enroll_positive_paths_and_thresholds),
        TEST_CASE(test_auto_enroll_exclusions_and_races),
        TEST_CASE(test_startup_drift_browser_epoch_and_hot_race),
        TEST_CASE(test_write_failure_handover_real_dll_swap),
        TEST_CASE(test_panel_html_zero_config_and_auth_contract),
        TEST_CASE(test_review_fixes_concurrency_and_invariants),
    };
#undef TEST_CASE
    if (argc > 1) {
        if (argc < 3 || std::strcmp(argv[1], "--case") != 0) {
            std::cerr << "Usage: tests.exe --case <name> [name...]\n";
            return 2;
        }
        for (int i = 2; i < argc; ++i) {
            bool found = false;
            for (const auto& test : cases) {
                if (std::strcmp(argv[i], test.name) == 0) {
                    test.run();
                    found = true;
                    break;
                }
            }
            if (!found) {
                std::cerr << "Unknown test case: " << argv[i] << "\n";
                return 2;
            }
        }
    } else {
        for (const auto& test : cases) test.run();
    }

    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "ALL TESTS PASSED.\n";
    return 0;
}
