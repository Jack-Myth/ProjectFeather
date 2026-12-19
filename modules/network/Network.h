// network 原生模块公共头文件：声明模块 GUID、资源限额及嵌入式宿主注册类 NetworkLibrary。
#pragma once
#include <Feather/Runtime.h>

namespace Feather
{
inline constexpr NativeModuleGuid NetworkModuleGuid{
    {0x29, 0xb8, 0x63, 0xaa, 0xf7, 0x08, 0x4f, 0xc3, 0xad, 0x57, 0x73, 0x05, 0x10, 0xc8, 0x4d, 0x11}};

struct NetworkLimits
{
    std::size_t MaxSockets = 256;
    std::size_t MaxTransferBytes = 1024 * 1024;
};
// 暴露该可选库即授予脚本网络访问权限（与 stdio 授予文件访问类似）；
// 禁止联网的宿主不应注册或导入此模块。
class NativeRegistry;
void ExportNetwork(NativeRegistry&);
void InitNetwork(Vm&, NetworkLimits Limits);

class NetworkLibrary final
{
public:
    explicit NetworkLibrary(Vm& Machine, NetworkLimits Limits = {});
    ~NetworkLibrary();
    NetworkLibrary(const NetworkLibrary&) = delete;
    NetworkLibrary& operator=(const NetworkLibrary&) = delete;
    Value GetModule() const;

private:
    std::shared_ptr<NativeObject> ModuleObject;
};
} // namespace Feather
