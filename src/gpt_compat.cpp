#include "gpt_compat.hpp"

#include "json.hpp"

#include <algorithm>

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

bool inspect_tools(JsonValue& root, std::string& alias, bool& has_tool_search, std::string& error) {
    const auto* tools = root.find("tools");
    if (tools && !tools->is_array()) {
        error = "tools must be an array";
        return false;
    }
    bool occupied_primary = false;
    bool occupied_backup = false;
    if (tools) {
        for (const auto& tool : tools->as_array()) {
            if (!tool.is_object()) {
                error = "tool must be an object";
                return false;
            }
            const auto* name = tool.find("name");
            if (!name || !name->is_string()) continue;
            if (name->as_string() == kToolSearch) has_tool_search = true;
            if (name->as_string() == kPrimaryAlias) occupied_primary = true;
            if (name->as_string() == kBackupAlias) occupied_backup = true;
        }
    }
    if (!has_tool_search) return true;
    if (!occupied_primary) alias = std::string(kPrimaryAlias);
    else if (!occupied_backup) alias = std::string(kBackupAlias);
    else {
        error = "tool search aliases are both occupied";
        return false;
    }
    return true;
}

bool rewrite_named_references(JsonValue& root, std::string_view alias, std::string& error) {
    auto* choice = root.find("tool_choice");
    if (choice) {
        if (choice->is_object()) {
            auto* name = choice->find("name");
            if (name && name->is_string() && name->as_string() == kToolSearch)
                *name = JsonValue::make_string(std::string(alias));
        } else if (!choice->is_string()) {
            error = "tool_choice must be an object or string";
            return false;
        }
    }
    auto* tools = root.find("tools");
    if (tools) {
        for (auto& tool : tools->as_array()) {
            auto* name = tool.find("name");
            if (name && name->is_string() && name->as_string() == kToolSearch)
                tool.set("name", JsonValue::make_string(std::string(alias)));
        }
    }
    auto* messages = root.find("messages");
    if (messages && messages->is_array()) {
        for (auto& message : messages->as_array()) {
            if (!message.is_object()) continue;
            auto* content = message.find("content");
            if (!content || !content->is_array()) continue;
            for (auto& block : content->as_array()) {
                if (!block.is_object()) continue;
                const auto* type = block.find("type");
                auto* name = block.find("name");
                if (type && type->is_string() && type->as_string() == "tool_use" &&
                    name && name->is_string() && name->as_string() == kToolSearch)
                    block.set("name", JsonValue::make_string(std::string(alias)));
            }
        }
    }
    return true;
}

bool restore_tool_use_name(JsonValue& block, std::string_view alias) {
    if (!block.is_object()) return false;
    const auto* type = block.find("type");
    auto* name = block.find("name");
    if (!type || !type->is_string() || !name || !name->is_string() || name->as_string() != alias) return false;
    if (type->as_string() != "tool_use" && type->as_string() != "server_tool_use" &&
        type->as_string() != "mcp_tool_use") return false;
    *name = JsonValue::make_string(std::string(kToolSearch));
    return true;
}

bool restore_json_tool_name(JsonValue& root, std::string_view alias, bool stream_event) {
    if (!root.is_object()) return false;
    if (stream_event) {
        const auto* type = root.find("type");
        auto* content_block = root.find("content_block");
        if (type && type->is_string() && type->as_string() == "content_block_start")
            return content_block && restore_tool_use_name(*content_block, alias);
    }
    auto* content = root.find("content");
    if (!content || !content->is_array()) return false;
    bool changed = false;
    for (auto& block : content->as_array()) changed = restore_tool_use_name(block, alias) || changed;
    return changed;
}

GptCompatResult restore_sse_response(std::string_view raw_body, std::string_view alias) {
    GptCompatResult result;
    result.body = std::string(raw_body);
    std::string output;
    output.reserve(raw_body.size());
    size_t cursor = 0;
    bool found_data = false;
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
                const bool changed = restore_json_tool_name(event, alias, true);
                output.append(raw_body.substr(cursor, payload - cursor));
                output.append(changed ? json_stringify(event) : std::string(data));
                const size_t data_end = payload + data.size();
                output.append(raw_body.substr(data_end, full_end - data_end));
                cursor = full_end;
                result.changed = result.changed || changed;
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
    const std::vector<GptIdentityReplacement>& replacements) {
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
    bool has_tool_search = false;
    if (!inspect_tools(root, result.tool_alias, has_tool_search, error)) {
        result.error = error;
        result.tool_alias.clear();
        return result;
    }
    if (has_tool_search) {
        if (!rewrite_named_references(root, result.tool_alias, error)) {
            result.error = error;
            result.tool_alias.clear();
            return result;
        }
        changed = true;
    }
    if (changed) {
        result.body = json_stringify(root);
        result.changed = true;
    }
    return result;
}

GptCompatResult restore_gpt_compat_response(
    std::string_view raw_body,
    std::string_view tool_alias,
    bool stream_chunk) {
    GptCompatResult result;
    result.body = std::string(raw_body);
    if (tool_alias.empty()) return result;
    if (stream_chunk && raw_body.find("data:") != std::string_view::npos) {
        return restore_sse_response(raw_body, tool_alias);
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
    result.changed = restore_json_tool_name(root, tool_alias, stream_chunk);
    if (result.changed) result.body = json_stringify(root);
    return result;
}

} // namespace xctf
