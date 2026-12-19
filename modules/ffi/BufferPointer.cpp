// FFI ByteBuffer 指针互操作：提供缓冲区取址、指针读写及防环的所有权保活追踪。
#include "Interop.h"
#include <Feather/Ffi.h>
#include <Feather/ByteBuffer.h>
#include <unordered_set>

namespace Feather::Foreign
{
using namespace Detail;

namespace
{
// 沿 PointerFields 追踪缓冲区持有链，防止向 Destination 写入导致循环保活引用。
bool CanHold(const ByteBufferView& Destination, const Pointer& P)
{
    std::vector<const ByteBufferView*> Pending;
    std::unordered_set<const ByteBufferView*> Seen;
    if (auto* M = As<ByteBufferView>(P.Owner))
        Pending.push_back(M);
    while (!Pending.empty())
    {
        auto* M = Pending.back();
        Pending.pop_back();
        if (M == &Destination)
            return false;
        if (!M->PointerFields || !Seen.insert(M).second)
            continue;
        for (const auto& [_, V] : *M->PointerFields)
            if (auto* Next = As<ByteBufferView>(As<Pointer>(V)->Owner))
                Pending.push_back(Next);
    }
    return true;
}

size_t CheckedOffset(const ByteBufferView& Buffer, double Offset, size_t Width)
{
    auto Size = Buffer.Data().size();
    Require(Width <= Size && Offset >= 0 && Offset <= Size - Width && std::trunc(Offset) == Offset,
            "buffer pointer offset out of bounds");
    return static_cast<size_t>(Offset);
}

ByteBufferView& Storage(const Value& V)
{
    auto* Buffer = As<ByteBufferView>(V);
    Require(Buffer, "expected ByteBuffer");
    return *Buffer;
}
} // namespace

// 获取 ByteBuffer 指定偏移处的原生指针，并让返回的 Pointer 持有 Buffer 防止悬空。
Value BufferPointer(Vm& Machine, const Value& Buffer, double Offset)
{
    auto& B = Storage(Buffer);
    auto Address = B.WritableBytes().data() + CheckedOffset(B, Offset, 0);
    auto V = GetFactory(Machine).Make<Pointer>(Address, std::shared_ptr<void>{});
    As<Pointer>(V)->Owner = Buffer;
    return V;
}

bool SamePointer(const Value& Left, const Value& Right)
{
    return PointerAddress(Left) == PointerAddress(Right);
}

// 从 ByteBuffer 读取原生指针；若该槽位有匹配的保活指针记录，则优先复用以保留原所有权。
Value ReadPointer(Vm& Machine, const Value& Buffer, double Offset)
{
    auto& B = Storage(Buffer);
    auto Index = CheckedOffset(B, Offset, sizeof(void*));
    void* Address;
    std::memcpy(&Address, B.Data().data() + Index, sizeof Address);
    if (B.PointerFields)
    {
        auto It = B.PointerFields->find(Index);
        if (It != B.PointerFields->end() && PointerAddress(It->second) == Address)
            return It->second;
    }
    return Address ? GetFactory(Machine).Make<Pointer>(Address, std::shared_ptr<void>{}) : Value{};
}

// 向 ByteBuffer 写入原生指针，并在写入非空 Pointer 时更新保活槽位、清除被覆盖的重叠槽位。
void WritePointer(const Value& Buffer, double Offset, const Value& Target)
{
    auto& B = Storage(Buffer);
    auto Index = CheckedOffset(B, Offset, sizeof(void*));
    auto Address = PointerAddress(Target);
    if (auto* P = As<Pointer>(Target))
    {
        Require(CanHold(B, *P), "cyclic buffer pointer ownership");
        if (!B.PointerFields)
            B.PointerFields = std::make_unique<ByteBufferView::RetainedFields>();
        B.PointerFields->insert_or_assign(Index, Target);
        std::erase_if(*B.PointerFields,
                      [&](const auto& Entry)
                      {
                          return Entry.first != Index && Entry.first < Index + sizeof Address &&
                                 Index < Entry.first + sizeof Address;
                      });
        std::memcpy(B.WritableBytes().data() + Index, &Address, sizeof Address);
    }
    else
        std::memcpy(B.WriteRange(Index, sizeof Address).data(), &Address, sizeof Address);
}
} // namespace Feather::Foreign
