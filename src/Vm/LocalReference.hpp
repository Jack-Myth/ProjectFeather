#pragma once

#include <Feather/Runtime.hpp>

namespace Feather {
// Local storage is sized once at frame entry. Moving a frame preserves its vector's elements.
class LocalReference final : public NativeObject {
public:
    LocalReference(std::weak_ptr<bool> Lifetime, Value& Slot) : Lifetime(std::move(Lifetime)), Slot(&Slot) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
    static Value* Resolve(const Value& Input) {
        if (Input.GetType() != ValueType::Object) return nullptr;
        auto* Ref = dynamic_cast<LocalReference*>(Input.AsObject());
        return Ref && !Ref->Lifetime.expired() ? Ref->Slot : nullptr;
    }
    static const Value& Read(const Value& V) {
        if (auto* Slot = Resolve(V)) return *Slot;
        return V;
    }
private:
    std::weak_ptr<bool> Lifetime;
    Value* Slot;
};
}
