#pragma once
// 提供 AOT 编译产出的原生动态库镜像（.fnc）加载、静态多模块包打开与 VM 绑定接口。

#include <Feather/Program.h>
#include <filesystem>
#include <string>
#include <utility>
#include <vector>

struct FeatherAotHeader;
struct FeatherAotModule;

namespace Feather::Aot
{
struct ImageLoader;
struct NativeBundle;

// 表示已加载的 AOT 原生镜像；VM 会在已绑定函数的生命周期内持有底层原生库。
struct NativeImage final
{
    CompiledProgram Program;
    // 从指定路径加载 AOT 镜像并解析内嵌的编译程序元数据。
    FEATHER_API static std::shared_ptr<const NativeImage> Load(const std::filesystem::path& Path);
    // 将 AOT 原生函数入口绑定到目标 VM；需在构造根 VM 或调用 Program.LoadInto(vm, id) 之后执行。
    FEATHER_API void Bind(Vm& Machine, const std::string& Id = {}) const;

private:
    friend struct ImageLoader;
    friend struct NativeBundle;

    NativeImage(CompiledProgram Program, std::shared_ptr<const FeatherAotModule> Descriptor)
        : Program(std::move(Program)), Descriptor(std::move(Descriptor))
    {
    }

    std::shared_ptr<const FeatherAotModule> Descriptor;
};

// 表示静态链接进独立可执行文件的多模块 AOT 原生镜像包。
struct NativeBundle final
{
    std::shared_ptr<const NativeImage> Entry;
    std::vector<std::pair<std::string, std::shared_ptr<const NativeImage>>> Modules;

    // 从静态链接进可执行文件的 FeatherAotHeader 打开多模块原生镜像包。
    FEATHER_API static NativeBundle OpenStatic(const FeatherAotHeader* Info);
};
} // namespace Feather::Aot
