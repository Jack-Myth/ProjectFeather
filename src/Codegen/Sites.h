// 定义 JIT / AOT 本地代码与 VM 共享的内联缓存（IC/PIC）槽位、类型守卫（TypeGuard）及模块级 SiteView 视图，
// 用于支撑字段访问、方法分发、外部调用与运行时常量/全局变量的快速定位。
#pragma once
#include "BoxedType.hpp"
#include <array>
#include <cstddef>

namespace Feather
{
struct ObjectShape;
struct TypeDescriptor;
struct TypeBindings;
class Module;
class Vm;

namespace Jit
{
struct NativeFunction;
}

namespace Codegen
{
// 本地代码按最近命中优先（MRU）顺序探测 VM 持有的多态内联缓存（PIC）。
inline constexpr unsigned PicEntries = 4;

// 字段访问的形状内联缓存槽，记录匹配的 ObjectShape、字段偏移及写回类型契约。
struct ShapeSite
{
    const ObjectShape* Shape = nullptr;
    uint32_t Index = UINT32_MAX; // 命名字段访问对应的字节偏移。
    // 可空类字段通过 AcceptedTypes 允许 null，通过 AcceptedInstance 校验脚本对象类型。
    uint8_t AcceptedTypes = 0;
    StorageKind FieldKind = StorageKind::Boxed;
    const TypeDescriptor* AcceptedInstance = nullptr; // 已校验的稳定字段值类型。
};

// 方法缓存单条表项，将接收者标识映射到目标可调用值。
struct MethodEntry
{
    // 脚本对象 Shape、原生类指针，或 VM 共享的数组方法键。
    const void* Receiver = nullptr;
    VmValue Target;
};

// 定长多态方法内联缓存（PIC）。
struct MethodSite
{
    std::array<MethodEntry, PicEntries> Entries{};
};

// 冻结 VM 模块中每个类型表达式对应一项；Expected 与下方的正例缓存共同描述该表达式的单次类型替换。
struct TypeGuard
{
    const TypeDescriptor* Expected = nullptr;
    const TypeDescriptor* AcceptedInstance = nullptr;
    BoxedTypeRange Scalars{};
    const TypeDescriptor* Environment = nullptr;
    const ObjectShape* InstanceShape = nullptr;
    const TypeDescriptor* ArrayApplication = nullptr; // Array<Expected>，首次分配时延迟填充。
    const TypeDescriptor* ParamOwner = nullptr;       // 开放 Array<T> 守卫对应的泛型声明类，供无抖动结构化校验。
    uint16_t Id = 0;
    bool Open = false;
    Vm* Machine = nullptr;
    const Module* Owner = nullptr;
    TypeBindings* Bindings = nullptr;
};

// FFI 外部函数调用站点缓存。
struct ForeignSite
{
    void* Entry = nullptr;
    void* Binding = nullptr;
    uint32_t* Depth = nullptr;
};

// 模块导出符号的命名空间与可调用对象缓存。
struct ExportSite
{
    VmValue Namespace, Callable;
    void* FastEntry = nullptr; // 导入期预绑定的不可变标量原生函数入口（未命中/动态路径为 nullptr）。
};

// 封闭类 NewInstance 的预热分配站点缓存，供 AOT 快路径直接从块式新生代线性分配并初始化字段默认值。
struct AllocationSite
{
    const TypeDescriptor* Type = nullptr;
    ObjectShape* Shape = nullptr;
    const VmValue* Defaults = nullptr;
    uint32_t DefaultBytes = 0;
    uint32_t AllocBytes = 0; // 对齐后的对象分配字节数；不可走块式快路径（含默认数组或超大对象）时为 0。
};

// 传递给 JIT / AOT 编译函数的只读站点聚合视图，集中提供常量、导入、全局、IC 缓存与直调入口。
struct SiteView
{
    const VmValue* Constants = nullptr;
    const VmValue* Imports = nullptr;
    const ExportSite* ExportSites = nullptr;
    uint32_t* NativeDepth = nullptr;
    const ForeignSite* Foreign = nullptr;
    const SiteView* const* Functions = nullptr; // 当前模块内 VM 本地的 AOT 函数绑定表。
    const void* CallableEntry = nullptr;        // 作用域限定于 Functions 的 fastcc 装箱适配器。
    uint32_t ParameterCount = 0;
    bool MayCollect = false;
    bool SimpleArity = false;
    bool CheckReturn = false;
    VmValue* const* Globals = nullptr;
    const ShapeSite* Shapes = nullptr;
    const MethodSite* Methods = nullptr;
    const TypeDescriptor* const* MethodInterfaces = nullptr;
    TypeGuard* Types = nullptr;
    const void* ArrayReceiver = nullptr;
    const VmValue* StringDefaults = nullptr;
    void* Machine = nullptr;
    const AllocationSite* Allocations = nullptr;
    const Jit::NativeFunction* Native = nullptr; // JIT 编译完成该目标后发布。
};

static_assert(offsetof(MethodEntry, Receiver) == 0 && offsetof(MethodEntry, Target) == 8);
static_assert(offsetof(MethodSite, Entries) == 0 && sizeof(MethodSite) == 16 * PicEntries);
static_assert(std::is_standard_layout_v<AllocationSite>);
static_assert(std::is_standard_layout_v<TypeGuard>);
static_assert(std::is_standard_layout_v<SiteView>);
} // namespace Codegen
} // namespace Feather
