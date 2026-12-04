#include <atomic>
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
#include "plugin_core.hpp"
#include "provider_autodetect.hpp"
#include "sha256.hpp"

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
    CHECK(meta && meta->find("Name") && !meta->find("Name")->as_string().empty());
    const JsonValue* version = meta ? meta->find("Version") : nullptr;
    CHECK(version && version->is_string());
    if (version && version->is_string()) CHECK_EQ(version->as_string(), std::string("0.2.3"));
    CHECK(meta && meta->find("Author") && !meta->find("Author")->as_string().empty());
    CHECK(meta && meta->find("GitHubRepository") && !meta->find("GitHubRepository")->as_string().empty());
    CHECK(meta && meta->find("ConfigFields") && meta->find("ConfigFields")->as_array().size() == 8);
    const JsonValue* caps = res->find("capabilities");
    CHECK(caps && caps->find("request_interceptor") && caps->find("request_interceptor")->as_bool());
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

void test_rpc_cache_invalidation_generation_interleaving() {
    using namespace xctf;
    ScopedTestWatchdog watchdog(10000);
    // Verify stale in-flight background refresh cannot overwrite newer generation after reconfigure
    std::promise<void> in_http_call;
    std::promise<void> release_http_call;
    auto in_http_fut = in_http_call.get_future();
    auto release_fut = release_http_call.get_future().share();
    std::atomic<int> call_num{0};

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
        [&](std::string_view, std::string_view, std::shared_ptr<HttpCancelState>) -> LocalHttpResult {
            int n = call_num.fetch_add(1);
            LocalHttpResult r;
            r.ok = true;
            r.status_code = 200;
            if (n == 0) {
                in_http_call.set_value();
                release_fut.wait();
                r.body = stale_yaml; // stale generation tries to return xingchi provider
            } else {
                r.body = fresh_yaml; // new generation has NO xingchi provider
            }
            return r;
        });

    std::string cfg_b64 = base64_encode("management_url: \"http://127.0.0.1:8317\"\nmanagement_key: \"tok\"\n");
    std::string reg_req = std::string(R"({"schema_version":7,"config_yaml":")") + cfg_b64 + "\"}";
    std::string out;
    CHECK_EQ(core.handle_call("plugin.register", reg_req, out), 0);

    in_http_fut.wait();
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
        return p.substr(0, slash + 1) + "xingchi-turn-fold-v0.2.3.dll";
    }
    return "build\\xingchi-turn-fold-v0.2.3.dll";
}

void test_dll_c_abi_end_to_end() {
    using namespace xctf;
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

    MockHostState st;
    g_mock_host_state = &st;
    test_cliproxy_host_api host_api{1, &st, mock_host_call, mock_host_free};
    test_cliproxy_plugin_api plugin_api{};
    CHECK_EQ(init_fn(&host_api, &plugin_api), 0);
    CHECK_EQ(plugin_api.abi_version, uint32_t(1));
    CHECK(plugin_api.call != nullptr && plugin_api.free_buffer != nullptr && plugin_api.shutdown != nullptr);

    int rc = -1;
    // register with target_auth_ids
    std::string dll_cfg = base64_encode("target_auth_ids: \"codex:apikey:dll_xc_0001\"\n");
    std::string r = call_dll(plugin_api, "plugin.register",
                             std::string(R"({"schema_version":7,"config_yaml":")") + dll_cfg + "\"}", rc);
    CHECK_EQ(rc, 0);
    CHECK(r.find("xingchi-turn-fold") != std::string::npos);
    JsonValue registration;
    const auto* registered = json_parse(r, registration) ? registration.find("result") : nullptr;
    const auto* metadata = registered ? registered->find("metadata") : nullptr;
    const auto* version = metadata ? metadata->find("Version") : nullptr;
    CHECK(version && version->is_string());
    if (version && version->is_string()) CHECK_EQ(version->as_string(), std::string("0.2.3"));

    // intercept_before
    r = call_dll(plugin_api, "request.intercept_before", R"({"RequestID":"1"})", rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    // intercept_after: xingchi 200 turns -> folded
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-xc", make_claude_tool_req(200), false,
                                         "codex:apikey:dll_xc_0001"),
                 rc);
    CHECK_EQ(rc, 0);
    JsonValue env;
    CHECK(json_parse(r, env));
    CHECK(env.find("result")->find("Body") != nullptr);

    // intercept_after: non-xingchi 200 turns -> untouched
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-other", make_claude_tool_req(200), false,
                                         "codex:apikey:dll_other_0001"),
                 rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    // intercept_after: malformed JSON -> fail-open + warn log (also exercises host.log buffer alloc/free)
    int logs_before = st.log_count.load();
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-xc", "{broken", false,
                                         "codex:apikey:dll_xc_0001"),
                 rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));
    CHECK(st.log_count.load() > logs_before);

    // intercept_after: host callback fails AFTER allocating buffer & malformed host JSON -> must free host buffer and pass through
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-fail-with-buf", make_claude_tool_req(100)), rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-malformed-resp", make_claude_tool_req(100)), rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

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

    MockHostState st;
    g_mock_host_state = &st;
    test_cliproxy_host_api host_api{1, &st, mock_host_call, mock_host_free};
    test_cliproxy_plugin_api plugin_api{};
    CHECK_EQ(init_fn(&host_api, &plugin_api), 0);

    int rc = -1;
    std::string rec1 = std::string(R"({"schema_version":7,"config_yaml":")") +
                       base64_encode("target_auth_ids: \"codex:apikey:dll_xc_0001\"\ntrigger_turns: 95\nkeep_turns: 40\n") + "\"}";
    std::string rec2 = std::string(R"({"schema_version":7,"config_yaml":")") +
                       base64_encode("target_auth_ids: \"codex:apikey:dll_xc_0001\"\ntrigger_turns: 80\nkeep_turns: 30\n") + "\"}";
    call_dll(plugin_api, "plugin.register", rec1, rc);
    CHECK_EQ(rc, 0);

    std::string xc_req = make_intercept_req_json("claude", "auth-xc", make_claude_tool_req(100), false,
                                                 "codex:apikey:dll_xc_0001");
    std::string other_req = make_intercept_req_json("claude", "auth-other", make_claude_tool_req(100), false,
                                                    "codex:apikey:dll_other_0001");

    std::atomic<int> bad_responses{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 50; ++i) {
                int lrc = -1;
                const bool is_xc = ((i + t) % 2 == 0);
                const std::string& payload = is_xc ? xc_req : other_req;
                std::string out = call_dll(plugin_api, "request.intercept_after", payload, lrc);
                JsonValue j;
                if (lrc != 0 || !json_parse(out, j) || !j.find("ok") || !j.find("ok")->as_bool()) {
                    bad_responses.fetch_add(1);
                    continue;
                }
                const JsonValue* res = j.find("result");
                if (!res || !res->is_object()) {
                    bad_responses.fetch_add(1);
                    continue;
                }
                const JsonValue* b64 = res->find("Body");
                if (is_xc) {
                    // Must be folded according to one of the two complete config snapshots:
                    // (95, 40) -> F=55, remaining=45; (80, 30) -> F=50, remaining=50.
                    std::string decoded;
                    if (!b64 || !b64->is_string() || !base64_decode(b64->as_string(), decoded)) {
                        bad_responses.fetch_add(1);
                        continue;
                    }
                    int rem = count_claude_assistant_turns(decoded);
                    if (rem != 45 && rem != 50) {
                        bad_responses.fetch_add(1);
                    }
                } else {
                    // Non-xingchi must NEVER have Body
                    if (b64 != nullptr) {
                        bad_responses.fetch_add(1);
                    }
                }
            }
        });
    }
    std::thread reconf_thread([&]() {
        for (int i = 0; i < 20; ++i) {
            int lrc = -1;
            std::string out = call_dll(plugin_api, "plugin.reconfigure", (i % 2 == 0) ? rec1 : rec2, lrc);
            JsonValue j;
            if (lrc != 0 || !json_parse(out, j) || !j.find("ok") || !j.find("ok")->as_bool()) {
                bad_responses.fetch_add(1);
            }
        }
    });

    for (auto& w : workers) w.join();
    reconf_thread.join();

    CHECK_EQ(bad_responses.load(), 0);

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
                if (select(0, &crfds, nullptr, nullptr, &rtv) <= 0) break;
                int n = recv(c, buf, sizeof(buf), 0);
                if (n <= 0) break;
                req.append(buf, static_cast<size_t>(n));
                if (req.find("\r\n\r\n") != std::string::npos) break;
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
        [&](std::string_view, std::string_view, std::shared_ptr<HttpCancelState>) -> LocalHttpResult {
            http_calls.fetch_add(1);
            int cur_mode = 0;
            {
                std::lock_guard<std::mutex> lk(mock_mu);
                cur_mode = mode;
            }
            LocalHttpResult r;
            if (cur_mode == 0) {
                r.ok = false;
                r.error_code = "conn_refused";
                return r;
            }
            if (cur_mode == 1) {
                r.ok = true;
                r.status_code = 200;
                r.body = yaml_v1;
                return r;
            }
            if (cur_mode == 2) {
                r.ok = true;
                r.status_code = 200;
                r.body = yaml_v2;
                return r;
            }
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
    std::string cfg_b64 = base64_encode(
        "management_url: \"http://127.0.0.1:8317\"\n"
        "management_key: \"SECRET_MGMT_KEY_999\"\n"
        "target_name_prefix: \"星驰API\"\n"
        "target_auth_ids: \"manual:apikey:111111111111\"\n"
        "refresh_interval_seconds: 60\n");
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
    LoopbackHttpStub healthy_stub(
        [&](SOCKET c, const std::string&) {
            healthy_hits.fetch_add(1);
            std::string resp = "HTTP/1.1 200 OK\r\nContent-Length: " + std::to_string(healthy_yaml.size()) +
                               "\r\nConnection: close\r\n\r\n" + healthy_yaml;
            send(c, resp.data(), static_cast<int>(resp.size()), 0);
        },
        4, 6000);

    PluginCore core(
        [](std::string_view, std::string_view, std::string& resp) {
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr); // Uses real async winhttp_local_get!

    std::string cfg_stalled = base64_encode(
        "management_url: \"" + stalled_stub.url("") + "\"\nmanagement_key: \"tok\"\n");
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
    std::string cfg_healthy = base64_encode(
        "management_url: \"" + healthy_stub.url("") + "\"\nmanagement_key: \"tok\"\n");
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
        std::string cfg_stall2 = base64_encode(
            "management_url: \"" + body_stall_stub.url("") + "\"\nmanagement_key: \"tok\"\n");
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

} // namespace

int main(int argc, char* argv[]) {
    if (argc > 1) {
        CHECK(argc >= 3 && std::strcmp(argv[1], "--case") == 0);
        for (int i = 2; i < argc; ++i) {
            if (std::strcmp(argv[i], "test_claude_system_developer_fold_and_boundary") == 0) test_claude_system_developer_fold_and_boundary();
            else if (std::strcmp(argv[i], "test_claude_boundary_system_110_turns_19_messages") == 0) test_claude_boundary_system_110_turns_19_messages();
            else if (std::strcmp(argv[i], "test_chat_system_developer_boundary_tail") == 0) test_chat_system_developer_boundary_tail();
            else if (std::strcmp(argv[i], "test_chat_boundary_system_110_turns_19_messages") == 0) test_chat_boundary_system_110_turns_19_messages();
            else if (std::strcmp(argv[i], "test_responses_system_developer_boundary_tail") == 0) test_responses_system_developer_boundary_tail();
            else if (std::strcmp(argv[i], "test_responses_boundary_system_110_turns_19_messages") == 0) test_responses_boundary_system_110_turns_19_messages();
            else if (std::strcmp(argv[i], "test_rpc_register_and_reconfigure") == 0) test_rpc_register_and_reconfigure();
            else CHECK(false);
        }
    } else {
    test_claude_system_developer_fold_and_boundary();
    test_claude_boundary_system_110_turns_19_messages();
    test_chat_system_developer_boundary_tail();
    test_chat_boundary_system_110_turns_19_messages();
    test_responses_system_developer_boundary_tail();
    test_responses_boundary_system_110_turns_19_messages();
    test_sha256_vectors_and_secure_zero();
    test_base64_roundtrip_and_invalid();
    test_json_order_and_number_preservation();
    test_json_utf16_surrogate_and_escapes();
    test_json_invalid_and_deep_nesting();
    test_config_yaml_parsing();
    test_url_host_extraction();
    test_local_http_async_no_proxy_and_cancel();
    test_provider_autodetect_golden_and_yaml();
    test_fold_turn_thresholds_and_step();
    test_fold_cache_prefix_byte_identical();
    test_fold_tool_boundary_and_role_alternation();
    test_fold_content_fidelity_and_filtering();
    test_fold_malformed_inputs();
    test_fold_openai_chat_thresholds_and_cache_prefix();
    test_fold_openai_chat_boundary_fidelity_and_fallback();
    test_fold_openai_responses_thresholds_and_cache_prefix();
    test_fold_openai_responses_boundary_fidelity_and_fallback();
    test_rpc_register_and_reconfigure();
    test_rpc_quiesce_shutdown_and_before_auth();
    test_rpc_intercept_after_host_routing_and_cache();
    test_rpc_cache_invalidation_generation_interleaving();
    test_rpc_selected_auth_id_exact_match();
    test_rpc_intercept_after_multi_format_and_error_fallback();
    test_rpc_bg_refresh_zero_traffic_and_lifecycle();
    test_rpc_bg_refresh_stalled_nonblocking_and_shutdown_cancel();
    test_dll_c_abi_end_to_end();
    test_dll_concurrent_reconfigure_and_shutdown();
    }

    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "ALL TESTS PASSED.\n";
    return 0;
}
