#pragma once
#include "../Vm/Internal.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace Feather {
// No deletion: a null key terminates a linear probe, even when a stored value is null.
struct ScriptObject::MemberTable {
    struct Bucket {
        VmValue Key;
        VmValue Value;
        std::size_t Hash = 0;
    };
    // The initial count comes from a bounded shape. Leave room for its triggering insertion.
    explicit MemberTable(std::size_t ShapeFields)
        : Buckets(std::max(std::size_t{8}, std::bit_ceil((ShapeFields + 1) * 2))) {}
    // Only objects published as module namespaces have fixed exports.
    std::vector<std::string> FixedExports;
    bool Fixed(std::string_view Name) const {
        return std::ranges::find(FixedExports, Name) != FixedExports.end();
    }
    std::vector<Bucket> Buckets;
    std::size_t Count = 0;
    std::uint64_t Generation = 1;

    template<class Matches>
    std::size_t Probe(std::size_t Hash, Matches Match) const noexcept {
        const auto Mask = Buckets.size() - 1;
        auto I = Hash & Mask;
        while (!Buckets[I].Key.IsNull() && !Match(Buckets[I])) I = (I + 1) & Mask;
        return I;
    }
    static bool SameString(const Bucket& B, const VmString& S) noexcept {
        if (!B.Key.IsString()) return false;
        const auto* Stored = B.Key.StringBox();
        return Stored == &S || (B.Hash == S.Hash && *Stored->Text == *S.Text);
    }
    VmValue* FindString(const VmString& S) noexcept {
        auto& B = Buckets[Probe(S.Hash, [&](const Bucket& B) { return SameString(B, S); })];
        return B.Key.IsNull() ? nullptr : &B.Value;
    }
    static std::size_t HashOf(const LookupKey& K) noexcept {
        if (K.Box) return K.Box->Hash;
        if (K.Type == ValueType::String) return std::hash<std::string_view>{}(K.Text);
        // Mix the exponent and mantissa into the low bits used by the power-of-two mask.
        auto Bits = std::bit_cast<std::uint64_t>(K.Number == 0 ? 0.0 : K.Number);
        Bits = (Bits ^ (Bits >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        Bits = (Bits ^ (Bits >> 27)) * UINT64_C(0x94d049bb133111eb);
        return Bits ^ (Bits >> 31);
    }
    std::size_t Locate(const LookupKey& K, std::size_t Hash) const noexcept {
        return Probe(Hash, [&](const Bucket& B) {
            if (K.Box) return SameString(B, *K.Box);
            if (B.Hash != Hash) return false;
            if (K.Type == ValueType::String) return B.Key.IsString() && B.Key.AsString() == K.Text;
            return B.Key.IsNumber() && B.Key.AsNumber() == K.Number;
        });
    }
    void Grow() {
        const auto Old = Buckets.size();
        if (Old > Buckets.max_size() / 2) throw std::length_error("dictionary capacity");
        std::vector<Bucket> Next(Old * 2);
        const auto Mask = Next.size() - 1;
        for (const auto& B : Buckets) {
            if (B.Key.IsNull()) continue;
            auto I = B.Hash & Mask;
            while (!Next[I].Key.IsNull()) I = (I + 1) & Mask;
            Next[I] = B;
        }
        Buckets.swap(Next);
        ++Generation;
    }
    template<class MakeKey>
    void Set(const LookupKey& K, VmValue Value, MakeKey Materialize) {
        const auto Hash = HashOf(K);
        auto I = Locate(K, Hash);
        if (!Buckets[I].Key.IsNull()) {
            Buckets[I].Value = Value;
            return;
        }
        auto Key = Materialize();
        if (Count >= Buckets.size() - Buckets.size() / 4) {
            Grow();
            I = Locate(K, Hash);
        }
        Buckets[I] = {Key, Value, Hash};
        ++Count;
        ++Generation;
    }
    template<class F> void ForEach(F Visit) const {
        for (const auto& B : Buckets)
            if (!B.Key.IsNull()) Visit(B.Key, B.Value);
    }
};
template<class Visit> void ScriptObject::VisitReferences(Visit Visitor) const {
    if (Shape) {
        if (Shape->Layout) {
            for (auto Offset : Shape->Layout->TracedOffsets) Visitor(InlineFields()[Offset / sizeof(VmValue)]);
        } else {
            for (auto Entry : std::span(Slots(), Shape->FieldSlots.size())) Visitor(Entry);
        }
    } else if (IsArray()) {
        for (auto Entry : Elements().BoxedValues()) Visitor(Entry);
    } else {
        Members()->ForEach([&](VmValue Key, VmValue Entry) { Visitor(Key); Visitor(Entry); });
    }
}
} // namespace Feather
