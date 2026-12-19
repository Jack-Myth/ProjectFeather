// stdio 原生模块公共头文件：声明模块 GUID、注册函数及嵌入式宿主使用的 StdIoLibrary 包装类。
#pragma once

#include <Feather/Runtime.h>

#include <iosfwd>
#include <memory>

namespace Feather
{

inline constexpr NativeModuleGuid StdIoModuleGuid{
    {0x2d, 0x33, 0xd7, 0x69, 0x4a, 0x83, 0x46, 0xc0, 0xb5, 0x87, 0x65, 0x72, 0x47, 0x4f, 0x1f, 0xd2}};

class NativeRegistry;
void ExportStdIo(NativeRegistry&);
void InitStdIo(Vm&, std::istream&, std::ostream&);

// 可选标准 I/O 库，VM 核心不自动创建或持有这些对象；
// 传入的输入/输出流生命周期必须长于本库及所有使用该模块的 VM。
class StdIoLibrary final
{
public:
    StdIoLibrary(Vm& Machine, std::istream& Input, std::ostream& Output);
    ~StdIoLibrary();
    StdIoLibrary(const StdIoLibrary&) = delete;
    StdIoLibrary& operator=(const StdIoLibrary&) = delete;

    // 返回包含 Console、IO 与 Paths 成员的只读模块对象。
    Value GetModule() const;

private:
    Value ModuleObject;
};

} // namespace Feather
