#pragma once
// 提供严格的 UTF-8 字节序列校验与 Unicode 码点编码辅助函数。

#include <cstddef>
#include <cstdint>
#include <string>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace Feather
{
// 校验输入是否为合法 UTF-8（拒绝过长编码与代理项）；若非法则返回首个错误字节偏移，否则返回空。
inline std::optional<std::size_t> InvalidUtf8(std::string_view Input)
{
    for (std::size_t I = 0; I < Input.size();)
    {
        auto Lead = static_cast<unsigned char>(Input[I]);
        if (Lead < 0x80)
        {
            ++I;
            continue;
        }
        std::size_t Width = Lead >= 0xC2 && Lead <= 0xDF   ? 2
                            : Lead >= 0xE0 && Lead <= 0xEF ? 3
                            : Lead >= 0xF0 && Lead <= 0xF4 ? 4
                                                           : 0;
        if (Width == 0 || I + Width > Input.size())
            return I;
        for (std::size_t J = 1; J < Width; ++J)
        {
            auto Byte = static_cast<unsigned char>(Input[I + J]);
            if (Byte < 0x80 || Byte > 0xBF)
                return I + J;
        }
        auto Second = static_cast<unsigned char>(Input[I + 1]);
        if ((Lead == 0xE0 && Second < 0xA0) || (Lead == 0xED && Second > 0x9F) || (Lead == 0xF0 && Second < 0x90) ||
            (Lead == 0xF4 && Second > 0x8F))
            return I;
        I += Width;
    }
    return std::nullopt;
}

// 将单个 Unicode 码点按 UTF-8 编码追加到目标字符串末尾。
inline void AppendUtf8(std::string& Output, std::uint32_t Point)
{
    if (Point <= 0x7f)
        Output.push_back(static_cast<char>(Point));
    else if (Point <= 0x7ff)
    {
        Output.push_back(static_cast<char>(0xc0 | (Point >> 6)));
        Output.push_back(static_cast<char>(0x80 | (Point & 0x3f)));
    }
    else if (Point <= 0xffff)
    {
        Output.push_back(static_cast<char>(0xe0 | (Point >> 12)));
        Output.push_back(static_cast<char>(0x80 | ((Point >> 6) & 0x3f)));
        Output.push_back(static_cast<char>(0x80 | (Point & 0x3f)));
    }
    else
    {
        Output.push_back(static_cast<char>(0xf0 | (Point >> 18)));
        Output.push_back(static_cast<char>(0x80 | ((Point >> 12) & 0x3f)));
        Output.push_back(static_cast<char>(0x80 | ((Point >> 6) & 0x3f)));
        Output.push_back(static_cast<char>(0x80 | (Point & 0x3f)));
    }
}

// 校验 UTF-8 合法性，非法时抛出 std::invalid_argument。
inline void ValidateUtf8(std::string_view Input)
{
    if (InvalidUtf8(Input))
        throw std::invalid_argument("invalid UTF-8 string");
}
} // namespace Feather
