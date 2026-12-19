#pragma once
// 提供面向内存缓冲区的轻量级二进制序列化/反序列化归档器，用于字节码与跨线程消息编解码。
#include <Feather/Export.h>

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace Feather
{

// 双向内存二进制归档器：默认构造为写入模式（写入自有缓冲区），传入 byte span 则为只读加载模式（借用调用方缓冲区）。
class FEATHER_API BinaryArchive final
{
public:
    BinaryArchive() = default;

    explicit BinaryArchive(std::span<const std::uint8_t> Bytes) : Input(Bytes), Saving(false)
    {
    }

    bool IsSaving() const noexcept
    {
        return Saving;
    }

    bool IsLoading() const noexcept
    {
        return !Saving;
    }

    bool IsInMemory() const noexcept
    {
        return true;
    }

    std::size_t Remaining() const noexcept
    {
        return Input.size() - Position;
    }

    void Access(std::uint8_t& Data);
    void Access(std::uint32_t& Data);
    void Access(std::uint64_t& Data);
    void Access(bool& Data);
    void Access(double& Data);
    // 以长度前缀读写字节串；调用方需自行执行文本编码校验（如 UTF-8）。
    void Access(std::string& Data);
    void WriteBytes(std::string_view Data);
    // 结束写入并移出序列化结果缓冲区。
    std::vector<std::uint8_t> Finish() &&;

private:
    template <class UInt> void AccessInteger(UInt& Data);
    std::span<const std::uint8_t> Read(std::size_t Count);

    std::span<const std::uint8_t> Input;
    std::vector<std::uint8_t> Output;
    std::size_t Position = 0;
    bool Saving = true;
};

} // namespace Feather
