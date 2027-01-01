#include "gpt_compat.hpp"

#include "json.hpp"

#include <algorithm>
#include <unordered_set>

namespace xctf {
namespace {

constexpr std::string_view kToolSearch = "ToolSearch";
constexpr std::string_view kPrimaryAlias = "tool_search";
constexpr std::string_view kBackupAlias = "cpa_tool_search";

std::string replace_all(std::string value, std::string_view from, std::string_view to, bool& changed) {
    if (from.empty()) return value;
    size_t pos = 0;
    while ((pos = value.find(from, pos)) != std::string::npos) {
        value.replace(pos, from.size(), to);
        pos += to.size();
        changed = true;
    }
    return value;
}

bool replace_text(JsonValue& value, const std::vector<GptIdentityReplacement>& replacements) {
    if (!value.is_string()) return false;
    bool changed = false;
    std::string text = value.as_string();
    for (const auto& item : replacements) {
        text = replace_all(std::move(text), item.original, item.replacement, changed);
    }
    if (changed) value = JsonValue::make_string(std::move(text));
    return changed;
}

bool replace_system_value(JsonValue& value, const std::vector<GptIdentityReplacement>& replacements) {
    if (value.is_string()) return replace_text(value, replacements);
    if (!value.is_array()) return false;
    bool changed = false;
    for (auto& block : value.as_array()) {
        if (!block.is_object()) continue;
        auto* text = block.find("text");
        if (text) changed = replace_text(*text, replacements) || changed;
    }
    return changed;
}

bool replace_message_system_text(JsonValue& messages,
                                 const std::vector<GptIdentityReplacement>& replacements,
                                 std::string& error) {
    if (!messages.is_array()) {
        error = "messages must be an array";
        return false;
    }
    bool changed = false;
    for (auto& message : messages.as_array()) {
        if (!message.is_object()) {
            error = "message must be an object";
            return false;
        }
        const auto* role = message.find("role");
        if (!role || !role->is_string() ||
            (role->as_string() != "system" && role->as_string() != "developer")) continue;
        auto* content = message.find("content");
        if (!content || (!content->is_string() && !content->is_array())) {
            error = "system/developer content must be string or array";
            return false;
        }
        changed = replace_system_value(*content, replacements) || changed;
    }
    return changed;
}

bool rewrite_named_references(JsonValue& root, bool built_in_site, GptToolAliases& aliases,
                              std::string& error) {
    auto* tools = root.find("tools");
    if (!tools && !built_in_site) return true;
    if (tools && !tools->is_array()) {
        error = "tools must be an array";
        return false;
    }
    std::unordered_set<std::string> occupied;
    std::vector<JsonValue*> names;
    auto collect = [&](JsonValue& object, const char* field = "name") {
        auto* name = object.find(field);
        if (name && name->is_string() && !name->as_string().empty()) {
            occupied.insert(name->as_string());
            names.push_back(name);
        }
    };
    if (tools) for (auto& tool : tools->as_array()) {
        if (!tool.is_object()) {
            error = "tool must be an object";
            return false;
        }
        collect(tool);
    }
    auto is = [](const JsonValue& object, const char* field, std::string_view value) {
        const auto* found = object.find(field);
        return found && found->is_string() && found->as_string() == value;
    };
    auto* messages = root.find("messages");
    // 完整内联声明排在顶层声明之后；孤立引用无资格建立映射。
    if (built_in_site && messages) for (auto& message : messages->as_array()) {
        if (!is(message, "role", "system")) continue;
        auto* content = message.find("content");
        if (!content || !content->is_array()) continue;
        for (auto& block : content->as_array()) {
            if (!is(block, "type", "tool_addition")) continue;
            auto* tool = block.find("tool");
            if (!tool || !tool->is_object() || is(*tool, "type", "tool_reference")) continue;
            auto* definition = tool->find("definition");
            if (definition && definition->is_object()) collect(*definition);
        }
    }

    const size_t declared = names.size();
    if (declared == 0) return true;

    // 手动站点只改 ToolSearch，主备别名沿用仅按声明判断占用的规则。
    GptToolAliases forward;
    if (!built_in_site) {
        if (!occupied.count("ToolSearch")) return true;
        if (!occupied.count("tool_search")) forward.emplace(kToolSearch, kPrimaryAlias);
        else if (!occupied.count("cpa_tool_search")) forward.emplace(kToolSearch, kBackupAlias);
        else {
            error = "tool search aliases are both occupied";
            return false;
        }
    }

    // 仅收集结构化引用，历史已撤下的工具也占名。改写前不改变 JSON 容器结构。
    if (auto* choice = root.find("tool_choice")) {
        if (choice->is_object()) collect(*choice);
        else if (!choice->is_string()) {
            error = "tool_choice must be an object or string";
            return false;
        }
    }
    auto collect_reference = [&](JsonValue& reference) {
        if (!is(reference, "type", "tool_reference")) return;
        collect(reference);
        collect(reference, "tool_name");
    };
    if (messages) {
        for (auto& message : messages->as_array()) {
            auto* content = message.find("content");
            if (!content || !content->is_array()) continue;
            const bool system = is(message, "role", "system");
            for (auto& block : content->as_array()) {
                if (!block.is_object()) continue;
                if (is(block, "type", "tool_use")) collect(block);
                if (!built_in_site) continue;
                if (system) {
                    if (is(block, "type", "tool_addition")) {
                        if (auto* tool = block.find("tool")) collect_reference(*tool);
                    }
                    continue;
                }
                collect_reference(block);
                auto* nested = block.find("content");
                if (!nested) continue;
                if (is(block, "type", "tool_search_tool_result") && nested->is_object()) {
                    if (auto* refs = nested->find("tool_references"); refs && refs->is_array())
                        for (auto& ref : refs->as_array()) collect_reference(ref);
                } else if (is(block, "type", "tool_result") && nested->is_array()) {
                    for (auto& ref : nested->as_array()) collect_reference(ref);
                }
            }
        }
    }
    if (built_in_site) {
        // 仅按首次声明顺序分配，后面收集的引用只占位或复用声明的别名。
        for (size_t i = 0; i < declared; ++i) {
            const auto& original = names[i]->as_string();
            if (forward.count(original)) continue;
            std::string alias = "_" + original;
            while (!occupied.insert(alias).second) alias.insert(alias.begin(), '_');
            forward.emplace(original, std::move(alias));
        }
    }
    for (auto* name : names) {
        const auto it = forward.find(name->as_string());
        if (it != forward.end()) *name = JsonValue::make_string(it->second);
    }
    for (const auto& item : forward) aliases.emplace(item.second, item.first);
    return true;
}

bool restore_tool_use_name(JsonValue& block, const GptToolAliases& aliases) {
    if (!block.is_object()) return false;
    const auto* type = block.find("type");
    auto* name = block.find("name");
    if (!type || !type->is_string() || !name || !name->is_string()) return false;
    const auto it = aliases.find(name->as_string());
    if (it == aliases.end()) return false;
    if (type->as_string() != "tool_use" && (it->second != kToolSearch ||
        (type->as_string() != "server_tool_use" && type->as_string() != "mcp_tool_use"))) return false;
    *name = JsonValue::make_string(it->second);
    return true;
}

bool restore_json_tool_name(JsonValue& root, const GptToolAliases& aliases, bool stream_event) {
    if (!root.is_object()) return false;
    if (stream_event) {
        const auto* type = root.find("type");
        auto* content_block = root.find("content_block");
        if (type && type->is_string() && type->as_string() == "content_block_start")
            return content_block && restore_tool_use_name(*content_block, aliases);
    }
    auto* content = root.find("content");
    if (!content || !content->is_array()) return false;
    bool changed = false;
    for (auto& block : content->as_array()) changed = restore_tool_use_name(block, aliases) || changed;
    return changed;
}

GptCompatResult restore_sse_response(std::string_view raw_body, const GptToolAliases& aliases) {
    GptCompatResult result;
    result.body = std::string(raw_body);
    std::string output;
    output.reserve(raw_body.size());
    size_t cursor = 0;
    bool found_data = false, any_changed = false;
    while (cursor < raw_body.size()) {
        const size_t nl = raw_body.find('\n', cursor);
        const size_t line_end = nl == std::string_view::npos ? raw_body.size() : nl;
        const size_t full_end = nl == std::string_view::npos ? raw_body.size() : nl + 1;
        const std::string_view line = raw_body.substr(cursor, line_end - cursor);
        size_t payload = std::string_view::npos;
        if (line.rfind("data:", 0) == 0) {
            found_data = true;
            payload = cursor + 5;
            if (payload < line_end && raw_body[payload] == ' ') ++payload;
            const std::string_view data = raw_body.substr(payload, line_end - payload -
                ((line_end > cursor && raw_body[line_end - 1] == '\r') ? 1 : 0));
            if (data != "[DONE]") {
                JsonValue event;
                if (!json_parse(data, event) || !event.is_object()) {
                    result.error = "invalid SSE data event";
                    return result;
                }
                const bool changed = restore_json_tool_name(event, aliases, true);
                output.append(raw_body.substr(cursor, payload - cursor));
                output.append(changed ? json_stringify(event) : std::string(data));
                const size_t data_end = payload + data.size();
                output.append(raw_body.substr(data_end, full_end - data_end));
                cursor = full_end;
                any_changed = any_changed || changed;
                continue;
            }
        }
        output.append(raw_body.substr(cursor, full_end - cursor));
        cursor = full_end;
    }
    if (!found_data) {
        result.error = "invalid SSE response chunk";
        return result;
    }
    result.changed = any_changed;
    result.body = std::move(output);
    return result;
}

} // namespace

std::vector<GptIdentityReplacement> default_gpt_identity_replacements() {
    return {
        {"You are Claude Code, Anthropic's official CLI for Claude.",
         "You are Codex, OpenAI's official CLI for coding."},
        {"You are a Claude agent, built on Anthropic's Claude Agent SDK.",
         "You are a Codex agent, built on OpenAI's Codex agent SDK."},
        {"You are an agent for Claude Code, Anthropic's official CLI for Claude.",
         "You are an agent for Codex CLI, OpenAI's official coding CLI."},
    };
}

GptCompatResult rewrite_gpt_compat_request(
    std::string_view raw_body,
    const std::vector<GptIdentityReplacement>& replacements,
    bool built_in_site) {
    GptCompatResult result;
    result.body = std::string(raw_body);
    JsonValue root;
    std::string error;
    if (!json_parse(raw_body, root, &error) || !root.is_object()) {
        result.error = "invalid request JSON";
        return result;
    }
    auto* system = root.find("system");
    bool changed = false;
    if (system) {
        if (!system->is_string() && !system->is_array()) {
            result.error = "system must be string or array";
            return result;
        }
        changed = replace_system_value(*system, replacements) || changed;
    }
    auto* messages = root.find("messages");
    if (messages) {
        const bool message_changed = replace_message_system_text(*messages, replacements, error);
        if (!message_changed && !error.empty()) {
            result.error = error;
            return result;
        }
        changed = changed || message_changed;
    }
    if (!rewrite_named_references(root, built_in_site, result.tool_aliases, result.error)) return result;
    changed = changed || !result.tool_aliases.empty();
    if (changed) {
        result.body = json_stringify(root);
        result.changed = true;
    }
    return result;
}

GptCompatResult restore_gpt_compat_response(
    std::string_view raw_body,
    const GptToolAliases& aliases,
    bool stream_chunk) {
    GptCompatResult result;
    result.body = std::string(raw_body);
    if (aliases.empty()) return result;
    if (stream_chunk) {
        const auto first = raw_body.find_first_not_of(" \t\r\n");
        if (first == std::string_view::npos || raw_body[first] != '{') return restore_sse_response(raw_body, aliases);
    }
    JsonValue root;
    if (!json_parse(raw_body, root) || !root.is_object()) {
        result.error = stream_chunk ? "invalid stream response chunk" : "invalid response JSON";
        return result;
    }
    if (!stream_chunk) {
        const auto* content = root.find("content");
        if (content && !content->is_array()) {
            result.error = "response content must be an array";
            return result;
        }
    }
    result.changed = restore_json_tool_name(root, aliases, stream_chunk);
    if (result.changed) result.body = json_stringify(root);
    return result;
}

} // namespace xctf
