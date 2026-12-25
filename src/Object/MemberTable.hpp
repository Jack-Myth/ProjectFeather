// 实现 ScriptObject 退化为字典模式时使用的开放寻址哈希表（MemberTable），
// 以及统一遍历对象各类存储形态（shape、数组、字典）中 GC 引用的 VisitReferences。
#pragma once
#include "../Vm/Internal.h"
#include <algorithm>
#include <bit>
#include <cmath>

namespace Feather
{
// 采用线性探测且不支持删除：空键（null）直接终止探测链，即使对应槽位值为 null 也不影响探测。
struct ScriptObject::MemberTable
{
    struct Bucket
    {
        VmValue Key;
        VmValue Value;
        std::size_t Hash = 0;
    };

    // 初始桶数来自有界 shape 的字段数，并预留触发退化的那次插入空间。
    explicit MemberTable(std::size_t ShapeFields)
        : Buckets(std::max(std::size_t{8}, std::bit_ceil((ShapeFields + 1) * 2)))
    {
    }

    std::vector<Bucket> Buckets;
    std::size_t Count = 0;
    std::uint64_t Generation = 1;
    // 仅作为模块命名空间发布的对象才会记录只读导出名。
    std::vector<std::string> FixedExports;

    bool Fixed(std::string_view Name) const
    {
        return std::ranges::find(FixedExports, Name) != FixedExports.end();
    }

    template <class Matches> std::size_t Probe(std::size_t Hash, Matches Match) const noexcept
    {
        const auto Mask = Buckets.size() - 1;
        auto I = Hash & Mask;
        while (!Buckets[I].Key.IsNull() && !Match(Buckets[I]))
            I = (I + 1) & Mask;
        return I;
    }

    static bool SameString(const Bucket& B, const VmString& S, std::size_t Hash) noexcept
    {
        if (!B.Key.IsString())
            return false;
        const auto* Stored = B.Key.StringBox();
        return Stored == &S || (B.Hash == Hash && Stored->View() == S.View());
    }

    VmValue* FindString(const VmString& S) noexcept
    {
        const auto Hash = S.EnsureHash();
        auto& B = Buckets[Probe(Hash, [&](const Bucket& B) { return SameString(B, S, Hash); })];
        return B.Key.IsNull() ? nullptr : &B.Value;
    }

    static std::size_t HashOf(const LookupKey& K) noexcept
    {
        if (K.Box)
            return K.Box->EnsureHash();
        if (K.Type == ValueType::String)
            return VmString::ComputeHash(K.Text);
        // 将 IEEE-754 指数与尾数位充分混合到低位，以适配 2 的幂次桶掩码（-0.0 归一为 +0.0）。
        auto Bits = std::bit_cast<std::uint64_t>(K.Number == 0 ? 0.0 : K.Number);
        Bits = (Bits ^ (Bits >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
        Bits = (Bits ^ (Bits >> 27)) * UINT64_C(0x94d049bb133111eb);
        return Bits ^ (Bits >> 31);
    }

    std::size_t Locate(const LookupKey& K, std::size_t Hash) const noexcept
    {
        return Probe(Hash,
                     [&](const Bucket& B)
                     {
                         if (K.Box)
                             return SameString(B, *K.Box, Hash);
                         if (B.Hash != Hash)
                             return false;
                         if (K.Type == ValueType::String)
                             return B.Key.IsString() && B.Key.AsString() == K.Text;
                         return B.Key.IsNumber() && B.Key.AsNumber() == K.Number;
                     });
    }

    void Grow()
    {
        const auto Old = Buckets.size();
        if (Old > Buckets.max_size() / 2)
            throw std::length_error("dictionary capacity");
        std::vector<Bucket> Next(Old * 2);
        const auto Mask = Next.size() - 1;
        for (const auto& B : Buckets)
        {
            if (B.Key.IsNull())
                continue;
            auto I = B.Hash & Mask;
            while (!Next[I].Key.IsNull())
                I = (I + 1) & Mask;
            Next[I] = B;
        }
        Buckets.swap(Next);
        ++Generation;
    }

    // 按 75% 负载因子自动扩容并重哈希，同时递增 Generation 以失效外部缓存。
    template <class MakeKey> void Set(const LookupKey& K, VmValue Value, MakeKey Materialize)
    {
        const auto Hash = HashOf(K);
        auto I = Locate(K, Hash);
        if (!Buckets[I].Key.IsNull())
        {
            Buckets[I].Value = Value;
            return;
        }
        auto Key = Materialize();
        if (Count >= Buckets.size() - Buckets.size() / 4)
        {
            Grow();
            I = Locate(K, Hash);
        }
        Buckets[I] = {Key, Value, Hash};
        ++Count;
        ++Generation;
    }

    template <class F> void ForEach(F Visit) const
    {
        for (const auto& B : Buckets)
            if (!B.Key.IsNull())
                Visit(B.Key, B.Value);
    }
};

// 遍历 ScriptObject 内部所有可被 GC 追踪的 VmValue 引用（支持 shape 布局、数组与字典三种形态）。
template <class Visit> void ScriptObject::VisitReferences(Visit Visitor) const
{
    if (Shape)
    {
        if (Shape->Layout)
        {
            for (auto Offset : Shape->Layout->TracedOffsets)
                Visitor(InlineFields()[Offset / sizeof(VmValue)]);
        }
        else
        {
            for (auto Entry : std::span(Slots(), Shape->FieldSlots.size()))
                Visitor(Entry);
        }
    }
    else if (IsArray())
    {
        for (auto Entry : Elements().BoxedValues())
            Visitor(Entry);
    }
    else
    {
        Members()->ForEach(
            [&](VmValue Key, VmValue Entry)
            {
                Visitor(Key);
                Visitor(Entry);
            });
    }
}
} // namespace Feather
