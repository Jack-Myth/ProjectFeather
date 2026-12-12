#pragma once
#include "VmValue.hpp"

namespace Feather {
// Frame registers may relocate. Always resolve the index at the time of access.
class LocalReference final : public NativeObject {
public:
    LocalReference(std::weak_ptr<bool> Lifetime, std::span<Value> Values, std::size_t Slot)
        : Lifetime(std::move(Lifetime)), Host(Values.data()), Slot(Slot) {}
    LocalReference(std::weak_ptr<bool> Lifetime, Vm& Owner, std::vector<VmValue>& Values, std::size_t Slot,
                   const TypeDescriptor* Contract = nullptr)
        : Lifetime(std::move(Lifetime)), Owner(&Owner), Registers(&Values), Slot(Slot), Contract(Contract) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    static LocalReference* Resolve(const Value& V) {
        return V.GetType() == ValueType::Object ? Live(V.AsObject()) : nullptr;
    }
    static LocalReference* Resolve(VmValue V) {
        return V.IsNativeObject() ? Live(V.AsNativeObject()) : nullptr;
    }
    static Value Read(const Value& V) {
        if (auto* Ref = Resolve(V)) return Ref->Get();
        return V;
    }
    Value Get() const { return Host ? Host[Slot] : Vm::ExportValue((*Registers)[Slot]); }
    void Set(const Value& V) {
        if (Contract && !Owner->Accepts(*Contract, V)) throw std::invalid_argument("expected " + Contract->Text());
        if (Host) Host[Slot] = V;
        else (*Registers)[Slot] = Owner->ImportValue(V);
    }
    bool In(const Vm& Machine) const { return Owner == &Machine; }
    bool TryStoreScalar(VmValue V) const {
        if (!Contract || Contract->Kind != TypeKind::Primitive) return false;
        auto& Type = Contract->Name;
        if (!(V.IsNumber() && Type == "number") && !(V.IsBool() && Type == "bool") &&
            !(V.IsByte() && Type == "byte") && !(V.IsString() && Type == "string")) return false;
        (*Registers)[Slot] = V;
        return true;
    }
    VmValue Load(Vm& Machine) const {
        CheckOwner(Machine);
        return Host ? Machine.ImportValue(Host[Slot]) : (*Registers)[Slot];
    }
    VmValue Store(Vm& Machine, VmValue V) {
        CheckOwner(Machine);
        if (Contract && !Machine.Accepts(*Contract, Vm::ExportValue(V)))
            return Machine.ImportValue(Value::Error("expected " + Contract->Text()));
        if (Host) Host[Slot] = Vm::ExportValue(V);
        else (*Registers)[Slot] = V;
        return V;
    }
    using CellId = std::pair<std::uintptr_t, std::size_t>;
    CellId Identity() const {
        auto Storage = Host ? static_cast<const void*>(Host) : static_cast<const void*>(Registers);
        return {reinterpret_cast<std::uintptr_t>(Storage), Slot};
    }
private:
    void CheckOwner(const Vm& Machine) const {
        if (Owner && Owner != &Machine) throw std::invalid_argument("local reference belongs to another VM");
    }
    static LocalReference* Live(Object* O) {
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
}
