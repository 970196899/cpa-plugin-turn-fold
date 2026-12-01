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
#include <windows.h>

#include "base64.hpp"
#include "config.hpp"
#include "folder.hpp"
#include "json.hpp"
#include "plugin_core.hpp"

namespace {

std::atomic<bool> g_fail_new{false};
std::atomic<int> g_fail_after_n_allocs{-1};
std::atomic<int> g_alloc_during_test{0};
std::atomic<int> g_live_allocs{0};

} // namespace

void* operator new(std::size_t sz) {
    if (g_fail_new.load(std::memory_order_relaxed)) {
        throw std::bad_alloc();
    }
    int rem = g_fail_after_n_allocs.load(std::memory_order_relaxed);
    if (rem >= 0) {
        if (rem == 0) {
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

    // 6. Delayed tool_result in retained tail referencing folded tool_use_id -> ParseError
    {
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
        CHECK(res.status == FoldStatus::ParseError);
    }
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
    {
        std::string req_delayed_tc = R"({
            "model":"gpt-6.1-sol",
            "messages":[
                {"role":"user","content":"u0"},
                {"role":"assistant","content":null,"tool_calls":[{"id":"c1","type":"function","function":{"name":"f","arguments":"{}"}}]},
                {"role":"assistant","content":"a2"},
                {"role":"tool","tool_call_id":"c1","content":"late_out"}
            ]
        })";
        CHECK(fold_request_body("openai", req_delayed_tc, cfg).status == FoldStatus::ParseError);
    }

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

    // 3. Missing call_id, unknown call_id, out-of-order output after user, delayed output -> ParseError
    {
        std::string req_no_cid = R"({"input":[{"type":"function_call","name":"f","arguments":"{}"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_no_cid, cfg).status == FoldStatus::ParseError);
        std::string req_unk_cid = R"({"input":[{"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},{"type":"function_call_output","call_id":"unknown","output":"x"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_unk_cid, cfg).status == FoldStatus::ParseError);
        std::string req_ooo = R"({"input":[{"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},{"type":"message","role":"user","content":"u1"},{"type":"function_call_output","call_id":"c1","output":"x"},{"type":"message","role":"assistant","content":"a2"}]})";
        CHECK(fold_request_body("openai-response", req_ooo, cfg).status == FoldStatus::ParseError);
        std::string req_delayed = R"({
            "input":[
                {"type":"function_call","call_id":"c1","name":"f","arguments":"{}"},
                {"type":"message","role":"user","content":"u1"},
                {"type":"message","role":"assistant","content":"a2"},
                {"type":"function_call_output","call_id":"c1","output":"late"}
            ]
        })";
        CHECK(fold_request_body("openai-response", req_delayed, cfg).status == FoldStatus::ParseError);
    }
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
    CHECK(meta && meta->find("Version") && !meta->find("Version")->as_string().empty());
    CHECK(meta && meta->find("Author") && !meta->find("Author")->as_string().empty());
    CHECK(meta && meta->find("GitHubRepository") && !meta->find("GitHubRepository")->as_string().empty());
    CHECK(meta && meta->find("ConfigFields") && meta->find("ConfigFields")->as_array().size() == 4);
    const JsonValue* caps = res->find("capabilities");
    CHECK(caps && caps->find("request_interceptor") && caps->find("request_interceptor")->as_bool());
    CHECK(caps && caps->find("request_interceptor_omit_body_before") &&
          caps->find("request_interceptor_omit_body_before")->as_bool());

    // Populate cache once
    std::string ir = make_intercept_req_json("claude", "xc", make_claude_chat_req(5));
    CHECK_EQ(core.handle_call("request.intercept_after", ir, out), 0);
    CHECK_EQ(auth_calls, 1);

    // plugin.reconfigure must return full registration object, apply new thresholds, and clear cache
    std::string new_yaml_b64 = base64_encode("trigger_turns: 4\nkeep_turns: 2\n");
    std::string rec_req = std::string(R"({"schema_version":7,"config_yaml":")") + new_yaml_b64 + "\"}";
    CHECK_EQ(core.handle_call("plugin.reconfigure", rec_req, out), 0);
    JsonValue rec_env;
    CHECK(json_parse(out, rec_env));
    CHECK(rec_env.find("result")->find("capabilities")->find("request_interceptor")->as_bool());

    // Now 5 turns folds (because trigger=4, keep=2) AND cache was cleared (auth_calls becomes 2)
    CHECK_EQ(core.handle_call("request.intercept_after", ir, out), 0);
    CHECK_EQ(auth_calls, 2);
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
    int64_t now = 5000;
    int xc_calls = 0;
    int fail_calls = 0;
    int log_calls = 0;
    bool fail_auth = false;

    PluginCore core(
        [&](std::string_view method, std::string_view req, std::string& resp) -> bool {
            if (method == "host.log") {
                ++log_calls;
                resp = R"({"ok":true,"result":{}})";
                return true;
            }
            if (method == "host.auth.get_runtime") {
                JsonValue j;
                json_parse(req, j);
                std::string idx = j.find("auth_index")->as_string();
                if (idx == "auth-other") {
                    resp = R"({"ok":true,"result":{"auth":{"auth_index":"auth-other","base_url":"https://api.anthropic.com"}}})";
                    return true;
                }
                if (idx == "auth-xc-codex") {
                    ++xc_calls;
                    resp = R"({"ok":true,"result":{"auth":{"auth_index":"auth-xc-codex","base_url":"https://api.xingchiapi.com/v1"}}})";
                    return true;
                }
                if (idx == "auth-fail") {
                    ++fail_calls;
                    if (fail_auth) return false;
                    resp = R"({"ok":true,"result":{"auth":{"auth_index":"auth-fail","base_url":"https://api.xingchiapi.com"}}})";
                    return true;
                }
            }
            return false;
        },
        [&]() { return now; });

    std::string out;
    // Non-xingchi 200 turns -> untouched {}
    std::string other_req = make_intercept_req_json("claude", "auth-other", make_claude_tool_req(200));
    CHECK_EQ(core.handle_call("request.intercept_after", other_req, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));

    // Xingchi 100 turns -> folded to 45 turns
    std::string xc_req = make_intercept_req_json("claude", "auth-xc-codex", make_claude_tool_req(100));
    CHECK_EQ(core.handle_call("request.intercept_after", xc_req, out), 0);
    CHECK_EQ(xc_calls, 1);
    JsonValue env;
    CHECK(json_parse(out, env));
    const JsonValue* b64 = env.find("result")->find("Body");
    CHECK(b64 != nullptr && b64->is_string());
    std::string decoded;
    CHECK(base64_decode(b64->as_string(), decoded));
    CHECK_EQ(count_claude_assistant_turns(decoded), 45);

    // Within 30s TTL -> cache hit (xc_calls still 1)
    now += 29;
    CHECK_EQ(core.handle_call("request.intercept_after", xc_req, out), 0);
    CHECK_EQ(xc_calls, 1);

    // Past 30s TTL -> re-queries host (xc_calls becomes 2)
    now += 2;
    CHECK_EQ(core.handle_call("request.intercept_after", xc_req, out), 0);
    CHECK_EQ(xc_calls, 2);

    // Host lookup failure -> logs warn, returns {}, does NOT cache failure
    fail_auth = true;
    std::string fail_req = make_intercept_req_json("claude", "auth-fail", make_claude_tool_req(100));
    CHECK_EQ(core.handle_call("request.intercept_after", fail_req, out), 0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(fail_calls, 1);
    CHECK(log_calls >= 1);

    // Next call retries host lookup (not cached) and succeeds
    fail_auth = false;
    CHECK_EQ(core.handle_call("request.intercept_after", fail_req, out), 0);
    CHECK_EQ(fail_calls, 2);
    JsonValue env2;
    CHECK(json_parse(out, env2));
    CHECK(env2.find("result")->find("Body") != nullptr);
}

void test_rpc_cache_invalidation_generation_interleaving() {
    using namespace xctf;
    std::promise<void> in_host_call;
    std::promise<void> release_host_call;
    auto in_host_fut = in_host_call.get_future();
    auto release_fut = release_host_call.get_future().share();
    std::atomic<int> call_num{0};

    PluginCore core(
        [&](std::string_view method, std::string_view, std::string& resp) -> bool {
            if (method == "host.auth.get_runtime") {
                int n = call_num.fetch_add(1);
                if (n == 0) {
                    // First in-flight call pauses while reconfigure invalidates the cache
                    in_host_call.set_value();
                    release_fut.wait();
                    resp = R"({"ok":true,"result":{"auth":{"auth_index":"auth-race","base_url":"https://api.xingchiapi.com/v1"}}})";
                    return true;
                }
                // After reconfigure, credential now points to a non-xingchi host
                resp = R"({"ok":true,"result":{"auth":{"auth_index":"auth-race","base_url":"https://api.anthropic.com"}}})";
                return true;
            }
            resp = R"({"ok":true,"result":{}})";
            return true;
        },
        nullptr);

    std::string req = make_intercept_req_json("claude", "auth-race", make_claude_tool_req(100));
    std::string out_a;
    std::thread t_a([&]() {
        core.handle_call("request.intercept_after", req, out_a);
    });

    // Wait until thread A is inside host.auth.get_runtime (outside mutex)
    in_host_fut.wait();

    // Thread B reconfigures & clears cache (increments cache_gen_)
    std::string out_rec;
    CHECK_EQ(core.handle_call("plugin.reconfigure", R"({"schema_version":7,"config_yaml":null})", out_rec), 0);

    // Let thread A finish and attempt to write stale URL back into cache
    release_host_call.set_value();
    t_a.join();

    // Subsequent request MUST NOT see the stale xingchi host from thread A; it must re-query and see anthropic (pass-through)
    std::string out_c;
    CHECK_EQ(core.handle_call("request.intercept_after", req, out_c), 0);
    CHECK_EQ(call_num.load(), 2);
    CHECK_EQ(out_c, std::string(R"({"ok":true,"result":{}})"));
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
    // OpenAI Chat / Responses / Codex on xingchi -> folded
    for (const char* fmt : {"openai", "openai-response", "codex"}) {
        std::string raw = (std::string(fmt) == "openai")
                              ? make_openai_chat_tool_req(100)
                              : make_openai_responses_tool_req(100);
        CHECK_EQ(core.handle_call("request.intercept_after", make_intercept_req_json(fmt, "xc", raw), out), 0);
        JsonValue env;
        CHECK(json_parse(out, env));
        CHECK(env.find("result")->find("Body") != nullptr);

        // Non-xingchi 200 turns -> untouched {}
        std::string raw200 = (std::string(fmt) == "openai")
                                 ? make_openai_chat_tool_req(200)
                                 : make_openai_responses_tool_req(200);
        CHECK_EQ(core.handle_call("request.intercept_after", make_intercept_req_json(fmt, "other", raw200), out), 0);
        CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    }

    // Unrecognized format (gemini) -> untouched {} and NO error log
    int logs_before = log_calls;
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("gemini", "xc", R"({"contents":[]})"), out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK_EQ(log_calls, logs_before);

    // Corrupted Base64 -> warn log with host_callback_id + untouched {}
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "xc", "!!!bad_b64!!!", true), out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK(log_calls > logs_before);
    CHECK(last_log.find("cb-123") != std::string::npos);

    // Malformed JSON body -> warn log + untouched {}
    int logs_before2 = log_calls;
    CHECK_EQ(core.handle_call("request.intercept_after",
                              make_intercept_req_json("claude", "xc", "{not valid json"), out),
             0);
    CHECK_EQ(out, std::string(R"({"ok":true,"result":{}})"));
    CHECK(log_calls > logs_before2);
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
        return p.substr(0, slash + 1) + "xingchi-turn-fold-v0.1.1.dll";
    }
    return "build\\xingchi-turn-fold-v0.1.1.dll";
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
    // register
    std::string r = call_dll(plugin_api, "plugin.register", R"({"schema_version":7,"config_yaml":null})", rc);
    CHECK_EQ(rc, 0);
    CHECK(r.find("xingchi-turn-fold") != std::string::npos);

    // intercept_before
    r = call_dll(plugin_api, "request.intercept_before", R"({"RequestID":"1"})", rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    // intercept_after: xingchi 200 turns -> folded
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-xc", make_claude_tool_req(200)), rc);
    CHECK_EQ(rc, 0);
    JsonValue env;
    CHECK(json_parse(r, env));
    CHECK(env.find("result")->find("Body") != nullptr);

    // intercept_after: non-xingchi 200 turns -> untouched
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-other", make_claude_tool_req(200)), rc);
    CHECK_EQ(rc, 0);
    CHECK_EQ(r, std::string(R"({"ok":true,"result":{}})"));

    // intercept_after: malformed JSON -> fail-open + warn log
    int logs_before = st.log_count.load();
    r = call_dll(plugin_api, "request.intercept_after",
                 make_intercept_req_json("claude", "auth-xc", "{broken"), rc);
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
    call_dll(plugin_api, "plugin.register", R"({"schema_version":7,"config_yaml":null})", rc);
    CHECK_EQ(rc, 0);

    std::string xc_req = make_intercept_req_json("claude", "auth-xc", make_claude_tool_req(100));
    std::string other_req = make_intercept_req_json("claude", "auth-other", make_claude_tool_req(100));
    std::string rec1 = std::string(R"({"schema_version":7,"config_yaml":")") +
                       base64_encode("trigger_turns: 95\nkeep_turns: 40\n") + "\"}";
    std::string rec2 = std::string(R"({"schema_version":7,"config_yaml":")") +
                       base64_encode("trigger_turns: 80\nkeep_turns: 30\n") + "\"}";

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

} // namespace

int main() {
    test_base64_roundtrip_and_invalid();
    test_json_order_and_number_preservation();
    test_json_utf16_surrogate_and_escapes();
    test_json_invalid_and_deep_nesting();
    test_config_yaml_parsing();
    test_url_host_extraction();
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
    test_dll_c_abi_end_to_end();
    test_dll_concurrent_reconfigure_and_shutdown();

    if (g_failures > 0) {
        std::cerr << "FAILED: " << g_failures << " assertion(s) failed.\n";
        return 1;
    }
    std::cout << "ALL TESTS PASSED.\n";
    return 0;
}
