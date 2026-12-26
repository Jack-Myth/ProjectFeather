// 汇总运行时对象（ScriptObject、VmString、ByteBuffer、VmNativeBox、TypeGuard 等）的字段字节偏移，
// 并生成布局指纹供 JIT / AOT 本地代码在绑定入口前校验 ABI 一致性。
#pragma once
#include "../Vm/Internal.h"
#include <Feather/ByteBuffer.h>

namespace Feather
{
static_assert(sizeof(void*) != 8 || sizeof(ScriptObject) <= 56);
static_assert(sizeof(void*) != 8 || sizeof(VmNativeBox) <= 80);

// 仅限当前运行时构建使用的底层结构体偏移表，不向生成代码暴露任何 STL 内部布局。
struct NativeObjectLayout
{
    static const ObjectShape* ShapeOf(const ScriptObject& Object)
    {
        return Object.Shape;
    }

    static constexpr int Shape = offsetof(ScriptObject, Shape);
    static constexpr int Locations = offsetof(ObjectShape, Locations);
    static constexpr int MethodKey = offsetof(ObjectShape, MethodKey);
    static constexpr int ShapeVTable = offsetof(ObjectShape, VTable);
    static constexpr int ShapeVTableSize = offsetof(ObjectShape, VTableSize);
    static constexpr int ShapeInterfaces = offsetof(ObjectShape, Interfaces);
    static constexpr int ShapeInterfaceCount = offsetof(ObjectShape, InterfaceCount);
    static constexpr int ITableInterface = offsetof(Vm::InterfaceTableEntry, Interface);
    static constexpr int ITableMethods = offsetof(Vm::InterfaceTableEntry, Methods);
    static constexpr int ITableStride = sizeof(Vm::InterfaceTableEntry);
    static constexpr int InlineFields = sizeof(ScriptObject);
    static constexpr int ExternalCapacity = offsetof(ScriptObject, ExternalCapacity);
    static constexpr int OwnerVm = offsetof(ScriptObject, Owner);
    static constexpr int AllocationId = offsetof(ScriptObject, AllocationId);
    static constexpr int Age = offsetof(ScriptObject, Age);
    static constexpr int State = offsetof(ScriptObject, State);
    static constexpr int InstanceType = offsetof(ScriptObject, InstanceType);
    static constexpr int ElementMask = offsetof(ScriptObject, ElementMask);
    static constexpr int StoreMask = sizeof(ScriptObject) + offsetof(ScriptObject::ArrayStorage, StoreMask);
    using Storage = ScriptObject::ArrayStorage;
    static constexpr int Data = sizeof(ScriptObject) + offsetof(Storage, Data);
    static constexpr int Count = sizeof(ScriptObject) + offsetof(Storage, Size);
    static constexpr int Capacity = sizeof(ScriptObject) + offsetof(Storage, Capacity);
    static constexpr int Kind = sizeof(ScriptObject) + offsetof(Storage, Kind);
    static constexpr int ArrayInline = sizeof(ScriptObject) + offsetof(Storage, Inline);
    static constexpr int ArrayAllocBytes =
        static_cast<int>((sizeof(ScriptObject) + sizeof(Storage) + 7u) & ~std::size_t(7));
    static constexpr int RememberedNext = offsetof(ScriptObject, RememberedNext);
    static constexpr int RememberedHead = offsetof(Vm, RememberedHead);
    static constexpr int VmVptr = offsetof(Vm, ScriptObjectVptr);
    static constexpr int VmNurseryCursor = offsetof(Vm, Nursery) + offsetof(Vm::NurseryAllocator, Cursor);
    static constexpr int VmNurseryFastLimit = offsetof(Vm, Nursery) + offsetof(Vm::NurseryAllocator, FastLimit);
    static constexpr int VmNurseryAllocated = offsetof(Vm, Nursery) + offsetof(Vm::NurseryAllocator, AllocatedObjects);
    static constexpr int VmTotalAllocated = offsetof(Vm, TotalAllocatedScriptObjects);
    static constexpr int StringHash = offsetof(VmString, Hash);
    static constexpr int StringLength = offsetof(VmString, Length);
    static constexpr int StringNul = offsetof(VmString, Nul);
    static constexpr int StringData = offsetof(VmString, Data);
    static constexpr int BufferData = offsetof(ByteBufferStorage, Data);
    static constexpr int BufferSize = offsetof(ByteBufferStorage, Size);
    static constexpr int NativeMemory = offsetof(VmNativeBox, Buffer);
    static constexpr int NativeMemoryKind = offsetof(VmNativeBox, Memory);
    static constexpr int CallableSites = offsetof(VmNativeBox, CallableSites);
    static constexpr int Captures = offsetof(VmNativeBox, Captures);
    static constexpr int FastNative = offsetof(VmNativeBox, FastNative);
    static constexpr int VerifiedSignature = offsetof(VmNativeBox, VerifiedSignature);
    static constexpr int ClosureEnvironment = offsetof(VmNativeBox, ClosureEnvironment);

    static constexpr int ScalarFirst = offsetof(Codegen::TypeGuard, Scalars) + offsetof(Codegen::BoxedTypeRange, First);
    static constexpr int ScalarLimit = offsetof(Codegen::TypeGuard, Scalars) + offsetof(Codegen::BoxedTypeRange, Limit);
    static constexpr int GuardParamOwner = offsetof(Codegen::TypeGuard, ParamOwner);
    static constexpr int TypeChildData = offsetof(TypeDescriptor, ChildData);
    static constexpr int TypeChildCount = offsetof(TypeDescriptor, ChildCount);

    // FNC（AOT 产物）会内嵌上述字段偏移，绑定任何入口前必须通过该 FNV-1a 指纹校验布局一致。
    static constexpr uint64_t Fingerprint()
    {
        using Guard = Codegen::TypeGuard;
        uint64_t Hash = 14695981039346656037ull;
        for (int Offset : {Shape,
                           Locations,
                           MethodKey,
                           ShapeVTable,
                           ShapeVTableSize,
                           ShapeInterfaces,
                           ShapeInterfaceCount,
                           ITableInterface,
                           ITableMethods,
                           ITableStride,
                           ExternalCapacity,
                           InlineFields,
                           OwnerVm,
                           AllocationId,
                           Age,
                           State,
                           InstanceType,
                           ElementMask,
                           StoreMask,
                           Data,
                           Count,
                           Capacity,
                           Kind,
                           ArrayInline,
                           ArrayAllocBytes,
                           RememberedNext,
                           RememberedHead,
                           VmVptr,
                           VmNurseryCursor,
                           VmNurseryFastLimit,
                           VmNurseryAllocated,
                           VmTotalAllocated,
                           StringHash,
                           StringLength,
                           StringNul,
                           StringData,
                           BufferData,
                           BufferSize,
                           NativeMemory,
                           NativeMemoryKind,
                           CallableSites,
                           Captures,
                           FastNative,
                           VerifiedSignature,
                           ClosureEnvironment,
                           ScalarFirst,
                           ScalarLimit,
                           GuardParamOwner,
                           TypeChildData,
                           TypeChildCount,
                           int(sizeof(Guard)),
                           int(offsetof(Guard, Environment)),
                           int(offsetof(Guard, Expected)),
                           int(offsetof(Guard, AcceptedInstance))})
            Hash = (Hash ^ Offset) * 1099511628211ull;
        return Hash;
    }
};
} // namespace Feather
