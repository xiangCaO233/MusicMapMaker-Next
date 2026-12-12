#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>

namespace MMM::Network::Collaboration
{
/// @brief 使用与协作资源相同的 SHA-256 算法消化分隔明确的前缀和二进制正文。
/// @warning 受限数据仍可能包含大图片，必须在文件线程计算。
[[nodiscard]] std::string collaborationDigest(
    std::string_view prefix, std::span<const std::uint8_t> bytes);
}  // namespace MMM::Network::Collaboration
