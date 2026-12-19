#pragma once
// 定义已编译程序（CompiledProgram）及其字节码（.fbc）与可选调试符号（.fbs）的序列化接口。

#include <Feather/Runtime.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace Feather
{

// 封装编译产出的模块字节码、入口初始化器、导出表及顶层函数索引。
struct FEATHER_API CompiledProgram
{
    std::shared_ptr<Module> Program;
    std::uint32_t Initializer = 0;
    std::unordered_map<std::string, std::uint32_t> Functions;
    std::vector<std::string> Exports;
    bool UsesQuickOperators = false;
#if FEATHER_ENABLE_COMPILER
    // 仅在解析原生声明单元时填充，执行字节码时不需要。
    bool NativeDeclaration = false;
    std::unordered_map<std::string, std::string> NativeValueTypes;
#endif

    // 在宿主注册完原生全局变量后绑定顶层函数并执行顶层语句；重复调用会重复触发顶层副作用。
    Value Initialize(Vm& Machine) const;
    // 以指定模块 ID 将当前程序载入 VM 的模块表（不立即执行顶层初始化）。
    void LoadInto(Vm& Machine, std::string Id) const;
    // 执行已载入模块的顶层初始化器并返回其结果或错误。
    Value InitializeModule(Vm& Machine, std::string_view Id) const;
    bool HasDebugSymbols() const;
};

// 将已编译程序序列化为 .fbc 字节码；SourceBytes 仅作缓存元数据，省略时保持规范的模块与符号标识。
FEATHER_API std::vector<std::uint8_t> SerializeProgram(const CompiledProgram& Input,
                                                       std::size_t MaxBytes = 64 * 1024 * 1024,
                                                       std::optional<std::uint64_t> SourceBytes = std::nullopt);
// 反序列化 .fbc 字节码；若指定 ExpectedSourceBytes 且与记录不符则拒绝加载。
FEATHER_API CompiledProgram DeserializeProgram(std::span<const std::uint8_t> Bytes,
                                               std::size_t MaxBytes = 64 * 1024 * 1024,
                                               std::optional<std::uint64_t> ExpectedSourceBytes = std::nullopt);

// 可选的伴生调试符号文件（.fbs）接口，不影响字节码格式与 VM 语义。
// 需在构造 VM 之前调用 AttachSymbols；损坏或不匹配的符号会被拒绝且不会修改 Input。
FEATHER_API std::vector<std::uint8_t> SerializeSymbols(const CompiledProgram& Input,
                                                       std::size_t MaxBytes = 64 * 1024 * 1024);
FEATHER_API void AttachSymbols(CompiledProgram& Input, std::span<const std::uint8_t> Bytes,
                               std::size_t MaxBytes = 64 * 1024 * 1024);

} // namespace Feather
