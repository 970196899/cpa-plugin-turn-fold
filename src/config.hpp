#pragma once

#include <string>
#include <string_view>
#include <vector>

namespace xctf {

struct PluginConfig {
    std::string target_host = "api.xingchiapi.com";
    std::vector<std::string> target_auth_ids;
    int trigger_turns = 95;
    int keep_turns = 40;
};

PluginConfig parse_plugin_config_yaml(std::string_view yaml_text,
                                      std::vector<std::string>* warnings = nullptr);

std::string extract_url_host(std::string_view url);
bool host_matches(std::string_view base_url, std::string_view target_host);

} // namespace xctf
