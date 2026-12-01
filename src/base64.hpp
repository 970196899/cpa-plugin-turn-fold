#pragma once

#include <string>
#include <string_view>

namespace xctf {

std::string base64_encode(std::string_view input);
bool base64_decode(std::string_view input, std::string& out);

} // namespace xctf
