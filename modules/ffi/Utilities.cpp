#include "Interop.hpp"
#include <Feather/ByteBuffer.hpp>
#include <unordered_set>

namespace Feather::Foreign::Detail {
namespace {
size_t FieldWidth(Kind K) {
    switch (K) {
    case Kind::I8: case Kind::U8: return 1;
    case Kind::I16: case Kind::U16: return 2;
    case Kind::I32: case Kind::U32: case Kind::F32: return 4;
    case Kind::F64: return 8;
    case Kind::Word: case Kind::Ptr: return sizeof(void*);
    default: throw std::logic_error("invalid struct field type");
    }
}
bool CanHold(const ByteBufferView& Destination, const Pointer& P) {
    std::vector<const ByteBufferView*> Pending;
    std::unordered_set<const ByteBufferView*> Seen;
    if (auto* M = As<ByteBufferView>(P.Owner)) Pending.push_back(M);
    while (!Pending.empty()) {
        auto* M = Pending.back();
        Pending.pop_back();
        if (M == &Destination) return false;
        if (!M->PointerFields || !Seen.insert(M).second) continue;
        for (const auto& [_, V] : *M->PointerFields)
            if (auto* Next = As<ByteBufferView>(As<Pointer>(V)->Owner)) Pending.push_back(Next);
    }
    return true;
}

Value Field(Factory& F, Kind K, bool Write, const std::vector<Value>& A) {
    Require(A.size() == (Write ? 3 : 2) && A[1].IsNumeric(), "invalid Struct arguments");
    auto* M = As<ByteBufferView>(A[0]);
    Require(M, "Struct expects a ByteBuffer");
    const auto& Bytes = M->Data();
    const auto Offset = Integer<uint32_t>(A[1].AsNumber());
    size_t Width = FieldWidth(K);
    Require(Offset <= Bytes.size() && Width <= Bytes.size()-Offset, "Struct field out of bounds");
    Scalar S;
    if (!Write) {
        std::memcpy(S.Data, Bytes.data()+Offset, Width);
        if (M->PointerFields && K == Kind::Ptr) {
            auto It = M->PointerFields->find(Offset);
            if (It != M->PointerFields->end() && As<Pointer>(It->second)->Address == S.Get<void*>())
                return It->second;
        }
        return ReadScalar(S, K, F, {});
    }
    WriteScalar(S, K, A[2]);
    if (K == Kind::Ptr && As<Pointer>(A[2])) {
        Require(CanHold(*M, *As<Pointer>(A[2])), "cyclic buffer pointer ownership");
        if (!M->PointerFields) M->PointerFields = std::make_unique<ByteBufferView::RetainedFields>();
        M->PointerFields->insert_or_assign(Offset, A[2]);
    }
    if (M->PointerFields) std::erase_if(*M->PointerFields, [&](const auto& Entry) {
        if (Entry.first == Offset && K == Kind::Ptr && As<Pointer>(A[2])) return false;
        return Entry.first < size_t(Offset)+Width && Offset < Entry.first+sizeof(void*);
    });
    if (M->PointerFields && M->PointerFields->empty()) M->PointerFields.reset();
    std::memcpy(M->WritableBytes().data()+Offset, S.Data, Width);
    return {};
}

}
void AddInteropUtilities(NativeModuleBuilder& Module, Factory& F) {
    Module.AddFunction("Ptr", [&F](const auto& A) {
        Require(A.size() == 1 || A.size() == 2, "Ptr expects a ByteBuffer and optional byte offset, or a callback");
        if (auto* P = As<Pointer>(A[0]); P && P->IsCallback()) {
            Require(A.size() == 1, "Ptr does not accept an offset for a callback");
            return A[0];
        }
        auto* Buffer = As<ByteBufferView>(A[0]);
        Require(Buffer, "Ptr expects a ByteBuffer or callback");
        size_t Offset = 0;
        if (A.size() == 2) {
            Require(A[1].IsNumeric(), "Ptr expects an integer byte offset");
            double N = A[1].AsNumber();
            Require(std::trunc(N) == N && N >= 0 && N <= Buffer->Data().size(), "Ptr byte offset outside buffer range");
            Offset = static_cast<size_t>(N);
        }
        auto V = F.Make<Pointer>(Buffer->WritableBytes().data() + Offset, std::shared_ptr<void>{});
        auto* P = As<Pointer>(V);
        P->Owner = A[0];
        return V;
    });
    Module.AddFunction("SamePtr", [](const auto& A) {
        Require(A.size() == 2, "SamePtr expects two pointers or nulls");
        return Value::Bool(PointerAddress(A[0]) == PointerAddress(A[1]));
    });
    auto StructId = ModuleId;
    StructId.Bytes.back() ^= 1;
    NativeModuleBuilder Struct(F.GetVm(), StructId, "ffi.Struct");
    for (auto [Name, K] : Scalars) {
        for (bool Write : {false, true})
            Struct.AddFunction(std::string(Write ? "Set" : "Get") + Name, [&F, K, Write](const auto& A) {
                return Field(F, K, Write, A);
            });
    }
    Module.AddValue("Struct", Struct.Build());
}
}
