// 实现跨函数借用的局部变量引用（LocalReference），通过弱生命周期守卫与槽位索引安全读写栈帧寄存器。
#pragma once
#include "VmValue.hpp"

namespace Feather
{
// 栈帧寄存器数组可能因扩容发生重定位，因此始终保存容器指针与槽位下标，在访问时动态解析。
class LocalReference final : public NativeObject
{
public:
    LocalReference(std::weak_ptr<bool> Lifetime, std::span<Value> Values, std::size_t Slot)
        : Lifetime(std::move(Lifetime)), Host(Values.data()), Slot(Slot)
    {
    }

    LocalReference(std::weak_ptr<bool> Lifetime, Vm& Owner, std::vector<VmValue>& Values, std::size_t Slot,
                   const TypeDescriptor* Contract = nullptr)
        : Lifetime(std::move(Lifetime)), Owner(&Owner), Registers(&Values), Slot(Slot), Contract(Contract)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    static LocalReference* Resolve(const Value& V)
    {
        return V.GetType() == ValueType::Object ? Live(V.AsObject()) : nullptr;
    }

    static LocalReference* Resolve(VmValue V)
    {
        return V.IsNativeObject() ? Live(V.AsNativeObject()) : nullptr;
    }

    static Value Read(const Value& V)
    {
        if (auto* Ref = Resolve(V))
            return Ref->Get();
        return V;
    }

    Value Get() const
    {
        return Host ? Host[Slot] : Vm::ExportValue((*Registers)[Slot]);
    }

    void Set(const Value& V)
    {
        if (Contract && !Owner->Accepts(*Contract, V))
            throw std::invalid_argument("expected " + Contract->Text());
        if (Host)
            Host[Slot] = V;
        else
            (*Registers)[Slot] = Owner->ImportValue(V);
    }

    bool In(const Vm& Machine) const
    {
        return Owner == &Machine;
    }

    // 针对基础类型契约的快速写入路径，命中时可避免导出为 Value 再调用 Accepts 的开销。
    bool TryStoreScalar(VmValue V) const
    {
        if (!Contract || Contract->Kind != TypeKind::Primitive)
            return false;
        auto& Type = Contract->Name;
        if (!(V.IsNumber() && Type == "number") && !(V.IsBool() && Type == "bool") && !(V.IsByte() && Type == "byte") &&
            !(V.IsString() && Type == "string"))
            return false;
        (*Registers)[Slot] = V;
        return true;
    }

    VmValue Load(Vm& Machine) const
    {
        CheckOwner(Machine);
        return Host ? Machine.ImportValue(Host[Slot]) : (*Registers)[Slot];
    }

    VmValue Store(Vm& Machine, VmValue V)
    {
        CheckOwner(Machine);
        if (Contract && !Machine.Accepts(*Contract, Vm::ExportValue(V)))
            return Machine.ImportValue(Value::Error("expected " + Contract->Text()));
        if (Host)
            Host[Slot] = Vm::ExportValue(V);
        else
            (*Registers)[Slot] = V;
        return V;
    }

    using CellId = std::pair<std::uintptr_t, std::size_t>;

    // 返回底层存储地址与槽位构成的唯一标识，用于识别指向同一局部变量的别名引用。
    CellId Identity() const
    {
        auto Storage = Host ? static_cast<const void*>(Host) : static_cast<const void*>(Registers);
        return {reinterpret_cast<std::uintptr_t>(Storage), Slot};
    }

private:
    void CheckOwner(const Vm& Machine) const
    {
        if (Owner && Owner != &Machine)
            throw std::invalid_argument("local reference belongs to another VM");
    }

    static LocalReference* Live(Object* O)
    {
        auto* Ref = dynamic_cast<LocalReference*>(O);
        return Ref && !Ref->Lifetime.expired() ? Ref : nullptr;
    }

    std::weak_ptr<bool> Lifetime;
    Vm* Owner = nullptr;
    Value* Host = nullptr;
    std::vector<VmValue>* Registers = nullptr;
    std::size_t Slot;
    const TypeDescriptor* Contract = nullptr;
};

FEATHER_API Value ReadLocalReference(const Value& V);
} // namespace Feather
