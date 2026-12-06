#include "folder.hpp"

#include <algorithm>
#include <limits>
#include <unordered_set>
#include <vector>

#include "json.hpp"

namespace xctf {

namespace {

std::string to_lower_ascii(std::string_view s) {
    std::string out(s);
    for (char& c : out) {
        if (c >= 'A' && c <= 'Z') {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }
    return out;
}

const std::string* get_str(const JsonValue& obj, std::string_view key) {
    const JsonValue* v = obj.find(key);
    if (v && v->is_string()) {
        return &v->as_string();
    }
    return nullptr;
}

std::string get_str_or_empty(const JsonValue& obj, std::string_view key) {
    const std::string* s = get_str(obj, key);
    return s ? *s : std::string();
}

void append_line(std::string& out, std::string_view line) {
    if (!out.empty() && out.back() != '\n') {
        out.push_back('\n');
    }
    out.append(line.data(), line.size());
    out.push_back('\n');
}

std::string fold_header(int f) {
    return std::string(u8"[以下为已折叠的早期对话历史（前 ") + std::to_string(f) +
           std::string(u8" 轮），按时间顺序原文保留，未做摘要或截断]\n");
}

std::string fold_footer(int f) {
    return std::string(u8"[以上为已折叠的早期对话历史（前 ") + std::to_string(f) +
           std::string(u8" 轮），以下继续当前对话]");
}

bool is_thinking_block_type(std::string_view t) {
    return t == "thinking" || t == "redacted_thinking" || t == "reasoning";
}

bool is_image_block_type(std::string_view t) {
    return t == "image" || t == "image_url" || t == "input_image";
}

// Render arbitrary content (string, array of content blocks, or other JSON) for folded transcript.
// Thinking/reasoning blocks are dropped; ONLY image blocks become "[图片已省略]";
// text/input_text/output_text blocks output verbatim text; all other blocks (including document/file/input_file)
// output their full compact original JSON so no field (such as context/title/source) is ever lost.
std::string render_content_blocks(const JsonValue& content, bool claude_mode);

std::string render_claude_tool_result(const JsonValue& block) {
    std::string id = get_str_or_empty(block, "tool_use_id");
    const JsonValue* is_err_v = block.find("is_error");
    bool is_err = is_err_v && is_err_v->is_bool() && is_err_v->as_bool();
    std::string rendered = std::string(u8"[工具结果 tool_use_id=") + id + "]";
    if (is_err) {
        rendered += std::string(u8" [错误]");
    }
    const JsonValue* content = block.find("content");
    std::string body = content ? render_content_blocks(*content, false) : std::string();
    if (!body.empty()) {
        rendered += "\n" + body;
    }
    return rendered;
}

std::string render_content_blocks(const JsonValue& content, bool claude_mode) {
    if (content.is_null()) {
        return {};
    }
    if (content.is_string()) {
        return content.as_string();
    }
    if (!content.is_array()) {
        return json_stringify(content);
    }
    std::string out;
    bool first = true;
    auto push_part = [&](std::string_view part) {
        if (!first) {
            out.push_back('\n');
        }
        first = false;
        out.append(part.data(), part.size());
    };
    for (const auto& blk : content.as_array()) {
        if (blk.is_string()) {
            push_part(blk.as_string());
            continue;
        }
        if (!blk.is_object()) {
            push_part(json_stringify(blk));
            continue;
        }
        std::string t = get_str_or_empty(blk, "type");
        if (is_thinking_block_type(t)) {
            continue;
        }
        if (is_image_block_type(t)) {
            push_part(u8"[图片已省略]");
            continue;
        }
        if (t == "text" || t == "input_text" || t == "output_text") {
            const std::string* txt = get_str(blk, "text");
            if (txt) {
                push_part(*txt);
            } else {
                push_part(json_stringify(blk));
            }
            continue;
        }
        if (claude_mode && t == "tool_use") {
            std::string name = get_str_or_empty(blk, "name");
            std::string id = get_str_or_empty(blk, "id");
            const JsonValue* inp = blk.find("input");
            std::string inp_json = inp ? json_stringify(*inp) : std::string("{}");
            std::string line = std::string(u8"[工具调用 name=") + name + " id=" + id + "]\n" + inp_json;
            push_part(line);
            continue;
        }
        if (claude_mode && t == "tool_result") {
            push_part(render_claude_tool_result(blk));
            continue;
        }
        // Any other block (document, file, input_file, refusal, etc.): preserve full compact original JSON
        push_part(json_stringify(blk));
    }
    return out;
}

int compute_fold_turns(int total_turns, const PluginConfig& cfg) {
    if (total_turns < cfg.trigger_turns) {
        return 0;
    }
    int step = cfg.trigger_turns - cfg.keep_turns;
    if (step <= 0) {
        return 0;
    }
    return ((total_turns - cfg.keep_turns) / step) * step;
}

// ============================================================================
// 4.2 Claude Messages (SourceFormat == "claude")
// ============================================================================
FoldResult fold_claude_messages(JsonValue& root, const PluginConfig& cfg) {
    FoldResult res;
    JsonValue* msgs_val = root.find("messages");
    if (!msgs_val || !msgs_val->is_array()) {
        res.status = FoldStatus::ParseError;
        res.error = "claude request missing messages array";
        return res;
    }
    auto& msgs = msgs_val->as_array();

    std::vector<size_t> assistant_indices;
    for (size_t i = 0; i < msgs.size(); ++i) {
        if (!msgs[i].is_object()) {
            res.status = FoldStatus::ParseError;
            res.error = "claude message item is not an object";
            return res;
        }
        const std::string* role = get_str(msgs[i], "role");
        if (!role) {
            res.status = FoldStatus::ParseError;
            res.error = "claude message missing string role";
            return res;
        }
        if (*role == "assistant") {
            assistant_indices.push_back(i);
        }
    }

    int N = static_cast<int>(assistant_indices.size());
    res.total_turns = N;
    int F = compute_fold_turns(N, cfg);
    if (F <= 0) {
        res.status = FoldStatus::Unchanged;
        return res;
    }

    size_t k = assistant_indices[static_cast<size_t>(F - 1)];
    size_t next_assistant_idx = (static_cast<size_t>(F) < assistant_indices.size())
                                    ? assistant_indices[static_cast<size_t>(F)]
                                    : msgs.size();

    // Collect all tool_use.id in messages[0..k]
    std::unordered_set<std::string> folded_tool_ids;
    for (size_t i = 0; i <= k; ++i) {
        if (get_str_or_empty(msgs[i], "role") == "assistant") {
            const JsonValue* content = msgs[i].find("content");
            if (content && content->is_array()) {
                for (const auto& blk : content->as_array()) {
                    if (blk.is_object() && get_str_or_empty(blk, "type") == "tool_use") {
                        const std::string* id = get_str(blk, "id");
                        if (id && !id->empty()) {
                            folded_tool_ids.insert(*id);
                        }
                    }
                }
            }
        }
    }

    // Scan entire boundary interval messages[k+1 .. next_assistant_idx-1]
    std::vector<JsonValue> boundary_folded_tool_results;
    std::vector<JsonValue> boundary_remaining_blocks;
    for (size_t i = k + 1; i < next_assistant_idx; ++i) {
        const auto& m = msgs[i];
        std::string role = get_str_or_empty(m, "role");
        const bool system_message = role == "system" || role == "developer";
        if (role != "user" && !system_message) {
            res.status = FoldStatus::ParseError;
            res.error = "unexpected role in claude fold boundary";
            return res;
        }
        // 边界提示沿用用户消息的字段校验，不丢弃未知消息级字段。
        for (const auto& kv : m.as_object()) {
            if (kv.first != "role" && kv.first != "content") {
                res.status = FoldStatus::ParseError;
                res.error = "claude boundary user message has extra message-level field: " + kv.first;
                return res;
            }
        }
        const JsonValue* content = m.find("content");
        if (!content) {
            res.status = FoldStatus::ParseError;
            res.error = "claude boundary message missing content";
            return res;
        }
        if (system_message) {
            if (!content->is_string() && !content->is_array()) {
                res.status = FoldStatus::ParseError;
                res.error = "claude boundary system message has unsupported content type";
                return res;
            }
            if (content->is_array()) {
                for (const auto& block : content->as_array()) {
                    if (!block.is_object()) continue;
                    const std::string type = get_str_or_empty(block, "type");
                    if (type == "tool_result" || type == "tool_use" || type == "tool_call") {
                        res.status = FoldStatus::ParseError;
                        res.error = "claude boundary system message contains a tool block";
                        return res;
                    }
                }
            }
            JsonValue text_block = JsonValue::make_object();
            text_block.set("type", JsonValue::make_string("text"));
            text_block.set("text", JsonValue::make_string(std::string(u8"[系统]\n") + render_content_blocks(*content, true)));
            boundary_remaining_blocks.push_back(std::move(text_block));
            continue;
        }
        if (content->is_string()) {
            JsonValue tb = JsonValue::make_object();
            tb.set("type", JsonValue::make_string("text"));
            tb.set("text", JsonValue::make_string(content->as_string()));
            boundary_remaining_blocks.push_back(std::move(tb));
        } else if (content->is_array()) {
            for (const auto& blk : content->as_array()) {
                if (blk.is_object() && get_str_or_empty(blk, "type") == "tool_result") {
                    const std::string* tid = get_str(blk, "tool_use_id");
                    if (!tid || tid->empty() || folded_tool_ids.find(*tid) == folded_tool_ids.end()) {
                        res.status = FoldStatus::ParseError;
                        res.error = "claude boundary tool_result references unknown tool_use_id";
                        return res;
                    }
                    boundary_folded_tool_results.push_back(blk);
                } else {
                    boundary_remaining_blocks.push_back(blk);
                }
            }
        } else {
            res.status = FoldStatus::ParseError;
            res.error = "claude boundary user message has unsupported content type";
            return res;
        }
    }

    // Textualize delayed tool results in the retained tail while preserving each block slot.
    for (size_t i = next_assistant_idx; i < msgs.size(); ++i) {
        JsonValue* content = msgs[i].find("content");
        if (content && content->is_array()) {
            for (auto& blk : content->as_array()) {
                if (blk.is_object() && get_str_or_empty(blk, "type") == "tool_result") {
                    const std::string* tid = get_str(blk, "tool_use_id");
                    if (!tid || tid->empty()) {
                        res.status = FoldStatus::ParseError;
                        res.error = "claude retained tool_result requires a nonempty string tool_use_id";
                        return res;
                    }
                    if (folded_tool_ids.find(*tid) != folded_tool_ids.end()) {
                        JsonValue text_block = JsonValue::make_object();
                        text_block.set("type", JsonValue::make_string("text"));
                        text_block.set("text", JsonValue::make_string(render_claude_tool_result(blk)));
                        blk = std::move(text_block);
                    }
                }
            }
        }
    }

    // Render deterministic transcript for messages[0..k] + boundary_folded_tool_results
    std::string transcript = fold_header(F);
    int turn_no = 0;
    for (size_t i = 0; i <= k; ++i) {
        std::string role = get_str_or_empty(msgs[i], "role");
        const JsonValue* content = msgs[i].find("content");
        if (role == "assistant") {
            ++turn_no;
            append_line(transcript, std::string(u8"--- 第 ") + std::to_string(turn_no) + std::string(u8" 轮 ---"));
            if (content) {
                std::string rendered = render_content_blocks(*content, true);
                if (!rendered.empty()) {
                    append_line(transcript, std::string(u8"[助手]\n") + rendered);
                }
            }
        } else {
            if (content) {
                std::string rendered = render_content_blocks(*content, true);
                if (!rendered.empty()) {
                    const bool system_message = role == "system" || role == "developer";
                    append_line(transcript, std::string(system_message ? u8"[系统]\n" : u8"[用户]\n") + rendered);
                }
            }
        }
    }
    if (!boundary_folded_tool_results.empty()) {
        JsonValue arr = JsonValue::make_array();
        arr.as_array() = std::move(boundary_folded_tool_results);
        std::string rendered = render_content_blocks(arr, true);
        if (!rendered.empty()) {
            append_line(transcript, std::string(u8"[用户]\n") + rendered);
        }
    }
    transcript += fold_footer(F);

    // Build new_messages
    JsonValue new_msgs = JsonValue::make_array();
    {
        JsonValue folded_user = JsonValue::make_object();
        folded_user.set("role", JsonValue::make_string("user"));
        JsonValue ucontent = JsonValue::make_array();
        JsonValue fblk = JsonValue::make_object();
        fblk.set("type", JsonValue::make_string("text"));
        fblk.set("text", JsonValue::make_string(std::move(transcript)));
        ucontent.as_array().push_back(std::move(fblk));
        for (auto& rb : boundary_remaining_blocks) {
            ucontent.as_array().push_back(std::move(rb));
        }
        folded_user.set("content", std::move(ucontent));
        new_msgs.as_array().push_back(std::move(folded_user));
    }
    for (size_t i = next_assistant_idx; i < msgs.size(); ++i) {
        new_msgs.as_array().push_back(std::move(msgs[i]));
    }
    *msgs_val = std::move(new_msgs);

    res.status = FoldStatus::Folded;
    res.folded_turns = F;
    res.body = json_stringify(root);
    return res;
}

// ============================================================================
// 4.3 OpenAI Chat Completions / Compatible (SourceFormat == "openai")
// ============================================================================
std::string render_chat_tool_result(const JsonValue& msg) {
    std::string id = get_str_or_empty(msg, "tool_call_id");
    const JsonValue* content = msg.find("content");
    std::string body = content ? render_content_blocks(*content, false) : std::string();
    return std::string(u8"[工具结果 tool_call_id=") + id + "]\n" + body;
}

FoldResult fold_openai_chat(JsonValue& root, const PluginConfig& cfg) {
    FoldResult res;
    JsonValue* msgs_val = root.find("messages");
    if (!msgs_val || !msgs_val->is_array()) {
        res.status = FoldStatus::ParseError;
        res.error = "openai chat request missing messages array";
        return res;
    }
    auto& msgs = msgs_val->as_array();

    for (const auto& m : msgs) {
        if (!m.is_object() || !get_str(m, "role")) {
            res.status = FoldStatus::ParseError;
            res.error = "openai chat message missing object/role";
            return res;
        }
    }

    // Leading system / developer messages stay untouched at front
    size_t prefix_end = 0;
    while (prefix_end < msgs.size()) {
        std::string r = get_str_or_empty(msgs[prefix_end], "role");
        if (r == "system" || r == "developer") {
            ++prefix_end;
        } else {
            break;
        }
    }

    std::vector<size_t> assistant_indices;
    for (size_t i = prefix_end; i < msgs.size(); ++i) {
        if (get_str_or_empty(msgs[i], "role") == "assistant") {
            assistant_indices.push_back(i);
        }
    }

    int N = static_cast<int>(assistant_indices.size());
    res.total_turns = N;
    int F = compute_fold_turns(N, cfg);
    if (F <= 0) {
        res.status = FoldStatus::Unchanged;
        return res;
    }

    size_t k = assistant_indices[static_cast<size_t>(F - 1)];
    size_t next_assistant_idx = (static_cast<size_t>(F) < assistant_indices.size())
                                    ? assistant_indices[static_cast<size_t>(F)]
                                    : msgs.size();

    // Traverse folded range [prefix_end .. k]: collect tool_calls[].id and track legacy function_call strictly
    std::unordered_set<std::string> folded_tool_ids;
    std::string pending_legacy_fn;
    for (size_t i = prefix_end; i <= k; ++i) {
        std::string role = get_str_or_empty(msgs[i], "role");
        if (role == "assistant") {
            if (!pending_legacy_fn.empty()) {
                res.status = FoldStatus::ParseError;
                res.error = "unclosed legacy function_call before next assistant in openai chat";
                return res;
            }
            const JsonValue* tcs = msgs[i].find("tool_calls");
            if (tcs && tcs->is_array()) {
                for (const auto& tc : tcs->as_array()) {
                    if (tc.is_object()) {
                        const std::string* id = get_str(tc, "id");
                        if (!id || id->empty()) {
                            res.status = FoldStatus::ParseError;
                            res.error = "openai chat tool_call missing id";
                            return res;
                        }
                        folded_tool_ids.insert(*id);
                    }
                }
            }
            const JsonValue* lfc = msgs[i].find("function_call");
            if (lfc && !lfc->is_null()) {
                if (!lfc->is_object()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat legacy function_call is not an object";
                    return res;
                }
                const std::string* fn_name = get_str(*lfc, "name");
                if (!fn_name || fn_name->empty()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat legacy function_call missing name";
                    return res;
                }
                pending_legacy_fn = *fn_name;
            }
        } else if (role == "function") {
            const std::string* fn_name = get_str(msgs[i], "name");
            if (pending_legacy_fn.empty() || !fn_name || *fn_name != pending_legacy_fn) {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat legacy function message mismatch in folded range";
                return res;
            }
            pending_legacy_fn.clear();
        }
    }

    // Scan boundary [k+1 .. next_assistant_idx-1]
    size_t fold_end = k + 1;
    size_t retain_start = next_assistant_idx;
    bool seen_user = false;
    for (size_t i = k + 1; i < next_assistant_idx; ++i) {
        std::string role = get_str_or_empty(msgs[i], "role");
        if (!seen_user) {
            if (role == "tool") {
                const std::string* tcid = get_str(msgs[i], "tool_call_id");
                if (!tcid || tcid->empty() || folded_tool_ids.find(*tcid) == folded_tool_ids.end()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat boundary tool message references unknown tool_call_id";
                    return res;
                }
                fold_end = i + 1;
            } else if (role == "function") {
                const std::string* fn_name = get_str(msgs[i], "name");
                if (pending_legacy_fn.empty() || !fn_name || *fn_name != pending_legacy_fn) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat boundary legacy function mismatch";
                    return res;
                }
                pending_legacy_fn.clear();
                fold_end = i + 1;
            } else if (role == "user" || role == "system" || role == "developer") {
                if (!pending_legacy_fn.empty()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat unclosed legacy function_call before boundary user";
                    return res;
                }
                seen_user = true;
                retain_start = i;
            } else {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat unexpected role in fold boundary: " + role;
                return res;
            }
        } else {
            if (role != "user" && role != "system" && role != "developer") {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat unexpected message after boundary text: " + role;
                return res;
            }
        }
    }
    if (!pending_legacy_fn.empty()) {
        res.status = FoldStatus::ParseError;
        res.error = "openai chat unclosed legacy function_call at fold boundary";
        return res;
    }

    // 原位转换迟到的工具结果，旧式 function 仍按原规则配对。
    std::string pending_retained_legacy_fn;
    for (size_t i = retain_start; i < msgs.size(); ++i) {
        std::string role = get_str_or_empty(msgs[i], "role");
        if (role == "tool") {
            const std::string* tcid = get_str(msgs[i], "tool_call_id");
            if (!tcid || tcid->empty()) {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat retained tool message requires a nonempty string tool_call_id";
                return res;
            }
            const JsonValue* content = msgs[i].find("content");
            if (!content || (!content->is_string() && !content->is_array())) {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat retained tool message requires string or array content";
                return res;
            }
            if (folded_tool_ids.find(*tcid) != folded_tool_ids.end()) {
                JsonValue user = JsonValue::make_object();
                user.set("role", JsonValue::make_string("user"));
                user.set("content", JsonValue::make_string(render_chat_tool_result(msgs[i])));
                msgs[i] = std::move(user);
            }
        } else if (role == "assistant") {
            if (!pending_retained_legacy_fn.empty()) {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat unclosed legacy function_call in retained tail";
                return res;
            }
            const JsonValue* lfc = msgs[i].find("function_call");
            if (lfc && !lfc->is_null()) {
                if (!lfc->is_object()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat retained legacy function_call is not an object";
                    return res;
                }
                const std::string* fn_name = get_str(*lfc, "name");
                if (!fn_name || fn_name->empty()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai chat retained legacy function_call missing name";
                    return res;
                }
                pending_retained_legacy_fn = *fn_name;
            }
        } else if (role == "function") {
            const std::string* fn_name = get_str(msgs[i], "name");
            if (pending_retained_legacy_fn.empty() || !fn_name || *fn_name != pending_retained_legacy_fn) {
                res.status = FoldStatus::ParseError;
                res.error = "openai chat retained tail contains unmatched legacy function message";
                return res;
            }
            pending_retained_legacy_fn.clear();
        }
    }

    // Render deterministic transcript for msgs[prefix_end .. fold_end-1]
    std::string transcript = fold_header(F);
    int turn_no = 0;
    for (size_t i = prefix_end; i < fold_end; ++i) {
        const auto& m = msgs[i];
        std::string role = get_str_or_empty(m, "role");
        const JsonValue* content = m.find("content");
        if (role == "assistant") {
            ++turn_no;
            append_line(transcript, std::string(u8"--- 第 ") + std::to_string(turn_no) + std::string(u8" 轮 ---"));
            // reasoning_content / reasoning fields are deliberately dropped
            if (content && !content->is_null()) {
                std::string rendered = render_content_blocks(*content, false);
                if (!rendered.empty()) {
                    append_line(transcript, std::string(u8"[助手]\n") + rendered);
                }
            }
            const JsonValue* tcs = m.find("tool_calls");
            if (tcs && tcs->is_array()) {
                for (const auto& tc : tcs->as_array()) {
                    if (!tc.is_object()) continue;
                    std::string id = get_str_or_empty(tc, "id");
                    std::string name;
                    std::string args;
                    if (const JsonValue* fn = tc.find("function"); fn && fn->is_object()) {
                        name = get_str_or_empty(*fn, "name");
                        if (const JsonValue* av = fn->find("arguments")) {
                            args = av->is_string() ? av->as_string() : json_stringify(*av);
                        }
                    } else {
                        name = get_str_or_empty(tc, "name");
                        args = json_stringify(tc);
                    }
                    append_line(transcript, std::string(u8"[工具调用 name=") + name + " id=" + id + "]\n" + args);
                }
            }
            if (const JsonValue* lfc = m.find("function_call"); lfc && lfc->is_object()) {
                std::string name = get_str_or_empty(*lfc, "name");
                std::string args;
                if (const JsonValue* av = lfc->find("arguments")) {
                    args = av->is_string() ? av->as_string() : json_stringify(*av);
                }
                append_line(transcript, std::string(u8"[工具调用 name=") + name + "]\n" + args);
            }
        } else if (role == "tool") {
            append_line(transcript, render_chat_tool_result(m));
        } else if (role == "function") {
            std::string name = get_str_or_empty(m, "name");
            std::string body = content ? render_content_blocks(*content, false) : std::string();
            append_line(transcript, std::string(u8"[工具结果 name=") + name + "]\n" + body);
        } else if (role == "system" || role == "developer") {
            std::string body = content ? render_content_blocks(*content, false) : std::string();
            if (!body.empty()) {
                append_line(transcript, std::string(u8"[系统]\n") + body);
            }
        } else {
            std::string body = content ? render_content_blocks(*content, false) : std::string();
            if (!body.empty()) {
                append_line(transcript, std::string(u8"[用户]\n") + body);
            }
        }
    }
    transcript += fold_footer(F);

    // 输出：前置 system/developer 消息、独立折叠消息、按原顺序保留的尾部消息。
    JsonValue new_msgs = JsonValue::make_array();
    for (size_t i = 0; i < prefix_end; ++i) {
        new_msgs.as_array().push_back(std::move(msgs[i]));
    }
    {
        JsonValue folded_user = JsonValue::make_object();
        folded_user.set("role", JsonValue::make_string("user"));
        folded_user.set("content", JsonValue::make_string(std::move(transcript)));
        new_msgs.as_array().push_back(std::move(folded_user));
    }
    for (size_t i = retain_start; i < msgs.size(); ++i) {
        new_msgs.as_array().push_back(std::move(msgs[i]));
    }
    *msgs_val = std::move(new_msgs);

    res.status = FoldStatus::Folded;
    res.folded_turns = F;
    res.body = json_stringify(root);
    return res;
}

// ============================================================================
// 4.4 OpenAI Responses / Codex (SourceFormat == "openai-response" | "codex")
// ============================================================================
enum class RespItemKind {
    Unsupported,
    SystemMsg,
    UserMsg,
    AssistantMsg,
    Reasoning,
    ToolCall,
    ToolOutput
};

RespItemKind classify_responses_fields(std::string_view t, std::string_view role) {
    if (t.empty() || t == "message") {
        if (role == "system" || role == "developer") return RespItemKind::SystemMsg;
        if (role == "user") return RespItemKind::UserMsg;
        if (role == "assistant") return RespItemKind::AssistantMsg;
        return RespItemKind::Unsupported;
    }
    if (t == "reasoning") {
        return RespItemKind::Reasoning;
    }
    if (t == "function_call" || t == "custom_tool_call") {
        return RespItemKind::ToolCall;
    }
    if (t == "function_call_output" || t == "custom_tool_call_output") {
        return RespItemKind::ToolOutput;
    }
    return RespItemKind::Unsupported;
}

RespItemKind classify_responses_item(const JsonValue& item) {
    if (!item.is_object()) return RespItemKind::Unsupported;
    const auto* type = get_str(item, "type");
    const auto* role = get_str(item, "role");
    return classify_responses_fields(type ? std::string_view(*type) : std::string_view{},
                                     role ? std::string_view(*role) : std::string_view{});
}

std::string render_responses_tool_output(const JsonValue& item) {
    std::string id = get_str_or_empty(item, "call_id");
    const JsonValue* output = item.find("output");
    std::string body = output ? render_content_blocks(*output, false) : std::string();
    return std::string(u8"[工具结果 call_id=") + id + "]\n" + body;
}

JsonValue make_responses_user_text(std::string text) {
    JsonValue user = JsonValue::make_object();
    user.set("type", JsonValue::make_string("message"));
    user.set("role", JsonValue::make_string("user"));
    JsonValue content = JsonValue::make_array();
    JsonValue block = JsonValue::make_object();
    block.set("type", JsonValue::make_string("input_text"));
    block.set("text", JsonValue::make_string(std::move(text)));
    content.as_array().push_back(std::move(block));
    user.set("content", std::move(content));
    return user;
}

FoldResult fold_openai_responses(JsonValue& root, const PluginConfig& cfg) {
    FoldResult res;
    JsonValue* inp_val = root.find("input");
    if (!inp_val || inp_val->is_string()) {
        res.status = FoldStatus::Unchanged;
        return res;
    }
    if (!inp_val->is_array()) {
        res.status = FoldStatus::ParseError;
        res.error = "openai responses input is neither string nor array";
        return res;
    }
    auto& inp = inp_val->as_array();

    // Whitelist scan over entire input array before any rewrite
    std::vector<RespItemKind> kinds;
    kinds.reserve(inp.size());
    for (size_t i = 0; i < inp.size(); ++i) {
        RespItemKind kind = classify_responses_item(inp[i]);
        if (kind == RespItemKind::Unsupported) {
            res.status = FoldStatus::ParseError;
            res.error = "openai responses input contains unsupported item type";
            return res;
        }
        kinds.push_back(kind);
    }

    // Leading system / developer messages stay untouched
    size_t prefix_end = 0;
    while (prefix_end < inp.size() && kinds[prefix_end] == RespItemKind::SystemMsg) {
        ++prefix_end;
    }

    // Precise turn segmentation (NEVER merge adjacent assistant messages into 1 turn)
    struct TurnSpan {
        size_t start;
        size_t end; // inclusive
    };
    std::vector<TurnSpan> turns;
    size_t idx = prefix_end;
    while (idx < inp.size()) {
        // Optional leading reasoning items before a model turn
        size_t r_start = idx;
        while (idx < inp.size() && kinds[idx] == RespItemKind::Reasoning) {
            ++idx;
        }
        if (idx >= inp.size()) {
            break; // Trailing lone reasoning does not count as a turn
        }
        if (kinds[idx] == RespItemKind::AssistantMsg) {
            size_t t_start = r_start;
            size_t t_end = idx;
            ++idx;
            // Following parallel tool calls belong to this assistant turn, stopping before another assistant msg
            while (idx < inp.size() && kinds[idx] == RespItemKind::ToolCall) {
                t_end = idx;
                ++idx;
            }
            turns.push_back({t_start, t_end});
        } else if (kinds[idx] == RespItemKind::ToolCall) {
            size_t t_start = r_start;
            size_t t_end = idx;
            ++idx;
            while (idx < inp.size() && kinds[idx] == RespItemKind::ToolCall) {
                t_end = idx;
                ++idx;
            }
            turns.push_back({t_start, t_end});
        } else {
            // User / System / ToolOutput: advance past it
            ++idx;
        }
    }

    int N = static_cast<int>(turns.size());
    res.total_turns = N;
    int F = compute_fold_turns(N, cfg);
    if (F <= 0) {
        res.status = FoldStatus::Unchanged;
        return res;
    }

    size_t k = turns[static_cast<size_t>(F - 1)].end;
    size_t next_turn_idx = (static_cast<size_t>(F) < turns.size())
                               ? turns[static_cast<size_t>(F)].start
                               : inp.size();

    // Collect call_id from all ToolCall items in input[prefix_end .. k]
    std::unordered_set<std::string> folded_call_ids;
    for (size_t i = prefix_end; i <= k; ++i) {
        if (kinds[i] == RespItemKind::ToolCall) {
            const std::string* cid = get_str(inp[i], "call_id");
            if (!cid || cid->empty()) {
                res.status = FoldStatus::ParseError;
                res.error = "openai responses tool call missing call_id";
                return res;
            }
            folded_call_ids.insert(*cid);
        }
    }

    // Scan boundary input[k+1 .. next_turn_idx-1]
    size_t fold_end = k + 1;
    size_t retain_start = next_turn_idx;
    bool seen_user = false;
    for (size_t i = k + 1; i < next_turn_idx; ++i) {
        if (!seen_user) {
            if (kinds[i] == RespItemKind::ToolOutput) {
                const std::string* cid = get_str(inp[i], "call_id");
                if (!cid || cid->empty() || folded_call_ids.find(*cid) == folded_call_ids.end()) {
                    res.status = FoldStatus::ParseError;
                    res.error = "openai responses boundary tool output references unknown call_id";
                    return res;
                }
                fold_end = i + 1;
            } else if (kinds[i] == RespItemKind::UserMsg || kinds[i] == RespItemKind::SystemMsg) {
                seen_user = true;
                retain_start = i;
            } else if (kinds[i] == RespItemKind::Reasoning) {
                // Orphan reasoning between turns: drop into fold_end if before user
                fold_end = i + 1;
            } else {
                res.status = FoldStatus::ParseError;
                res.error = "openai responses unexpected item in fold boundary";
                return res;
            }
        } else {
            if (kinds[i] != RespItemKind::UserMsg && kinds[i] != RespItemKind::SystemMsg) {
                res.status = FoldStatus::ParseError;
                res.error = "openai responses unexpected item after boundary text";
                return res;
            }
        }
    }

    // 引用已折叠调用的结果改为文本，保持输入顺序。
    for (size_t i = retain_start; i < inp.size(); ++i) {
        if (kinds[i] == RespItemKind::ToolOutput) {
            const std::string* cid = get_str(inp[i], "call_id");
            if (!cid || cid->empty()) {
                res.status = FoldStatus::ParseError;
                res.error = "openai responses retained tool output requires a nonempty string call_id";
                return res;
            }
            const JsonValue* output = inp[i].find("output");
            if (!output || (!output->is_string() && !output->is_array())) {
                res.status = FoldStatus::ParseError;
                res.error = "openai responses retained tool output requires string or array output";
                return res;
            }
            if (folded_call_ids.find(*cid) != folded_call_ids.end()) {
                inp[i] = make_responses_user_text(render_responses_tool_output(inp[i]));
            }
        }
    }

    // Build turn start lookup for deterministic turn headers
    std::vector<int> turn_start_num(fold_end, 0);
    for (int t = 0; t < F; ++t) {
        size_t s = turns[static_cast<size_t>(t)].start;
        if (s < fold_end) {
            turn_start_num[s] = t + 1;
        }
    }

    // Render deterministic transcript for input[prefix_end .. fold_end-1]
    std::string transcript = fold_header(F);
    for (size_t i = prefix_end; i < fold_end; ++i) {
        if (turn_start_num[i] > 0) {
            append_line(transcript,
                        std::string(u8"--- 第 ") + std::to_string(turn_start_num[i]) + std::string(u8" 轮 ---"));
        }
        const auto& it = inp[i];
        switch (kinds[i]) {
            case RespItemKind::Reasoning:
                // Deliberately dropped
                break;
            case RespItemKind::AssistantMsg: {
                const JsonValue* content = it.find("content");
                if (content && !content->is_null()) {
                    std::string body = render_content_blocks(*content, false);
                    if (!body.empty()) {
                        append_line(transcript, std::string(u8"[助手]\n") + body);
                    }
                }
                break;
            }
            case RespItemKind::ToolCall: {
                std::string name = get_str_or_empty(it, "name");
                std::string cid = get_str_or_empty(it, "call_id");
                std::string payload;
                if (const JsonValue* av = it.find("arguments")) {
                    payload = av->is_string() ? av->as_string() : json_stringify(*av);
                } else if (const JsonValue* iv = it.find("input")) {
                    payload = iv->is_string() ? iv->as_string() : json_stringify(*iv);
                }
                append_line(transcript,
                            std::string(u8"[工具调用 name=") + name + " call_id=" + cid + "]\n" + payload);
                break;
            }
            case RespItemKind::ToolOutput:
                append_line(transcript, render_responses_tool_output(it));
                break;
            case RespItemKind::UserMsg: {
                const JsonValue* content = it.find("content");
                if (content && !content->is_null()) {
                    std::string body = render_content_blocks(*content, false);
                    if (!body.empty()) {
                        append_line(transcript, std::string(u8"[用户]\n") + body);
                    }
                }
                break;
            }
            case RespItemKind::SystemMsg: {
                const JsonValue* content = it.find("content");
                if (content && !content->is_null()) {
                    std::string body = render_content_blocks(*content, false);
                    if (!body.empty()) {
                        append_line(transcript, std::string(u8"[系统]\n") + body);
                    }
                }
                break;
            }
            case RespItemKind::Unsupported:
                break;
        }
    }
    transcript += fold_footer(F);

    JsonValue new_inp = JsonValue::make_array();
    for (size_t i = 0; i < prefix_end; ++i) {
        new_inp.as_array().push_back(std::move(inp[i]));
    }
    new_inp.as_array().push_back(make_responses_user_text(std::move(transcript)));
    for (size_t i = retain_start; i < inp.size(); ++i) {
        new_inp.as_array().push_back(std::move(inp[i]));
    }
    *inp_val = std::move(new_inp);

    res.status = FoldStatus::Folded;
    res.folded_turns = F;
    res.body = json_stringify(root);
    return res;
}

} // namespace

#ifdef XCTF_TESTING
thread_local BodyProbe test_body_probe;
#endif

bool supports_fold_source(std::string_view source_format) {
    const auto fmt = to_lower_ascii(source_format);
    return fmt == "claude" || fmt == "openai" || fmt == "openai-response" || fmt == "codex";
}

bool body_cannot_reach_turn_threshold(std::string_view body, int trigger_turns) noexcept {
    // 每个可独立计轮的条目至少占用 {"role":"assistant"} 的 20 字节。
    return trigger_turns > 0 && body.size() % 4 == 0 &&
        (body.size() / 4 * 3) / 20 < static_cast<size_t>(trigger_turns);
}

TurnScanResult scan_request_turns(std::string_view source_format, std::string_view body, int trigger_turns) {
    const auto fmt = to_lower_ascii(source_format);
    const bool responses = fmt == "openai-response" || fmt == "codex";
    if (!responses && fmt != "claude" && fmt != "openai") return {};
    using K = JsonTokenKind;
    enum class Field { Other, Role, Type };
    const auto decode = [](std::string_view token, std::string& scratch) -> std::string_view {
        const auto value = token.substr(1, token.size() - 2);
        // 更长的转义串不可能等于用于计轮的任何字面量。
        if (value.size() > 6 * std::string_view("custom_tool_call_output").size()) return "?";
        if (value.find('\\') == std::string_view::npos) return value;
        return decode_json_string_token(token, scratch) ? std::string_view(scratch) : std::string_view("?");
    };
    size_t depth = 0;
    int turns = 0;
    bool have_list = false, list_value = false, in_list = false, joined_tools = false;
    bool have_role = false, have_type = false, string_role = false;
    Field field = Field::Other;
    std::string key_buffer, role_buffer, type_buffer;
    std::string_view role, type;
    const auto visit = [&](K kind, std::string_view value) {
        if (kind == K::Key) {
            if (depth == 1) {
                list_value = decode(value, key_buffer) == (responses ? "input" : "messages");
                if (list_value) {
                    if (have_list) return false;
                    have_list = true;
                }
            } else if (in_list && depth == 3) {
                const auto name = decode(value, key_buffer);
                if (name == "role") {
                    if (have_role) return false;
                    have_role = true;
                    field = Field::Role;
                } else if (responses && name == "type") {
                    if (have_type) return false;
                    have_type = true;
                    field = Field::Type;
                } else field = Field::Other;
            }
            return true;
        }
        if (kind == K::ArrayEnd || kind == K::ObjectEnd) {
            if (in_list && depth == 3) {
                if (!responses && !string_role) return false;
                const auto item = responses ? classify_responses_fields(type, role) :
                    (role == "assistant" ? RespItemKind::AssistantMsg : RespItemKind::UserMsg);
                if (item == RespItemKind::Unsupported) return false;
                if (item == RespItemKind::AssistantMsg || (item == RespItemKind::ToolCall && !joined_tools)) {
                    if (turns == (std::numeric_limits<int>::max)()) return false;
                    ++turns;
                }
                joined_tools = item == RespItemKind::AssistantMsg || item == RespItemKind::ToolCall;
            } else if (in_list && depth == 2) in_list = false;
            --depth;
            return true;
        }
        if (depth == 0 && kind != K::ObjectStart) return false;
        if (depth == 1 && list_value) {
            list_value = false;
            if (kind == K::ArrayStart) in_list = true;
            else if (!responses || kind != K::String) return false;
        } else if (in_list && depth == 2) {
            if (kind != K::ObjectStart) return false;
            have_role = have_type = string_role = false;
            field = Field::Other;
            role = type = {};
        } else if (in_list && depth == 3) {
            if (kind == K::String && field == Field::Role) {
                string_role = true;
                role = decode(value, role_buffer);
            } else if (kind == K::String && field == Field::Type) type = decode(value, type_buffer);
            field = Field::Other;
        }
        if (kind == K::ArrayStart || kind == K::ObjectStart) ++depth;
        return true;
    };
    if (!walk_json_tokens(body, visit) || (!responses && !have_list)) return {};
    return {turns < trigger_turns ? TurnScanState::BelowThreshold : TurnScanState::AtOrAboveThreshold, turns};
}

FoldResult fold_request_body(std::string_view source_format,
                             std::string_view raw_body,
                             const PluginConfig& cfg) {
    FoldResult res;
    std::string fmt = to_lower_ascii(source_format);
    if (fmt != "claude" && fmt != "openai" && fmt != "openai-response" && fmt != "codex") {
        res.status = FoldStatus::Unchanged;
        return res;
    }

    JsonValue root;
    std::string parse_err;
#ifdef XCTF_TESTING
    ++test_body_probe.trees;
#endif
    if (!json_parse(raw_body, root, &parse_err)) {
        res.status = FoldStatus::ParseError;
        res.error = "json parse failed: " + parse_err;
        return res;
    }
    if (!root.is_object()) {
        res.status = FoldStatus::ParseError;
        res.error = "request root must be a JSON object";
        return res;
    }

    if (fmt == "claude") {
        return fold_claude_messages(root, cfg);
    }
    if (fmt == "openai") {
        return fold_openai_chat(root, cfg);
    }
    return fold_openai_responses(root, cfg);
}

} // namespace xctf
