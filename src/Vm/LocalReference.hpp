#pragma once

#include <Feather/Runtime.hpp>

namespace Feather {
// A live frame keeps its slot indices across value stack reallocations.
class LocalReference final : public NativeObject {
public:
    LocalReference(std::weak_ptr<bool> Lifetime, std::vector<Value>& Values, std::size_t Slot)
        : Lifetime(std::move(Lifetime)), Values(&Values), Slot(Slot) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    static Value* Resolve(const Value& Input) {
        if (Input.GetType() != ValueType::Object) return nullptr;
        auto* Ref = dynamic_cast<LocalReference*>(Input.AsObject());
        return Ref && !Ref->Lifetime.expired() ? &(*Ref->Values)[Ref->Slot] : nullptr;
    }
    static const Value& Read(const Value& V) {
        if (auto* Slot = Resolve(V)) return *Slot;
        return V;
    }
private:
    std::weak_ptr<bool> Lifetime;
    std::vector<Value>* Values;
    std::size_t Slot;
};
}
