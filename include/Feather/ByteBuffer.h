#pragma once
// 定义脚本与原生模块共享的定长二进制缓冲区对象视图及其工厂接口。
#include <Feather/Runtime.h>

namespace Feather
{
class ByteBufferView;

// 供 VM 与 JIT 快速路径直接访问的底层缓冲区内存描述符。
struct ByteBufferStorage
{
    char* Data;
    std::size_t Size;
    ByteBufferView* Owner;
};

// 定长二进制存储视图；其底层数据地址在缓冲区生命周期内保持稳定不变。
class FEATHER_API ByteBufferView : public NativeObject
{
public:
    explicit ByteBufferView(NativeObjectType& Type) : NativeObject(Type)
    {
    }

    virtual const std::string& Data() const = 0;
    virtual std::span<char> WritableBytes() = 0;
    // 校验定长写入范围，并释放该区间内被覆写的 FFI 指针所引用的目标对象。
    std::span<char> WriteRange(std::size_t Offset, std::size_t Length);
    // 写入缓冲区的外部指针字段会按偏移持有目标对象，直至对应字节被覆写。
    using RetainedFields = std::unordered_map<std::size_t, Value>;
    std::unique_ptr<RetainedFields> PointerFields;
};

// 供 stdio 与可选原生模块复用的定长二进制缓冲区工厂；所属 VM 的生命周期必须长于本工厂及其创建的缓冲区。
class FEATHER_API ByteBufferLibrary final
{
public:
    explicit ByteBufferLibrary(Vm& Machine);
    static const NativeTypeId& GetTypeId();
    Value Create(std::string Bytes) const;

private:
    NativeObjectType* Type = nullptr;
};

// 返回缓冲区只读数据指针；若 Input 不是字节缓冲区则返回 nullptr，返回指针在 Input 持有缓冲区期间有效。
FEATHER_API const std::string* ByteBufferData(const Value& Input);
} // namespace Feather
