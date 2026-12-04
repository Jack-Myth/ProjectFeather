#include "Interop.h"
#include <Feather/NativeModule.h>
#include <Feather/Ffi.h>
#include <ffi.h>
#include "../../src/ForeignAbi.hpp"
#include "../../src/Vm/LocalReference.hpp"
#include "../../src/Vm/Internal.h"
#include "../../src/ForeignRuntime.h"
#include <Feather/FileModulePath.hpp>
#include <Feather/ByteBuffer.h>
#include <Feather/Utf8.hpp>
#include <array>
#include <atomic>
#include <thread>
#include <unordered_set>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include <cmath>
#include <cstring>
#include <filesystem>
#include <limits>

namespace {
using namespace Feather;
using namespace Feather::Foreign::Detail;
using Foreign::Kind;
struct Spec {
    Kind Base;
    bool ByRef = false;
    size_t Size = 0;
    std::string CallbackType;
    ffi_type* Abi() const {
        if (ByRef) return &ffi_type_pointer;
        switch (Base) {
        case Kind::Void: return &ffi_type_void;
        case Kind::I8: return &ffi_type_sint8;
        case Kind::U8: return &ffi_type_uint8;
        case Kind::I16: return &ffi_type_sint16;
        case Kind::U16: return &ffi_type_uint16;
        case Kind::I32: return &ffi_type_sint32;
        case Kind::U32: return &ffi_type_uint32;
        case Kind::F32: return &ffi_type_float;
        case Kind::F64: return &ffi_type_double;
        case Kind::Word: return &ffi_type_sint64;
        default: return &ffi_type_pointer;
        }
    }
};
struct Descriptor final : Host {
    Descriptor(NativeObjectType& Type, Spec S) : Host(Type), Signature(S) {}
    Spec Signature;
};
struct Strings final : Host {
    Strings(NativeObjectType& Type, Factory& F) : Host(Type),
        Utf8(F.Make<Descriptor>(Spec{Kind::Utf8})), Utf16(F.Make<Descriptor>(Spec{Kind::Utf16})) {}
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String) {
            if (Key.AsString() == "UTF8") return Utf8;
            if (Key.AsString() == "UTF16") return Utf16;
        }
        return Value::Error("unknown ffi.str member");
    }
    Value Utf8, Utf16;
};
struct Ref final : Host {
    Ref(NativeObjectType& Type, Value Input) : Host(Type), Val(std::move(Input)) {}
    void Assign(const Value& V) {
        Require(V.IsNumeric() || V.GetType() == ValueType::Null || As<Pointer>(V),
                "ffi.Ref expects a number, pointer or null");
        Val = V;
    }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String && Key.AsString() == "Val") return Val;
        return NativeObject::GetMember(Key);
    }
    Value SetMember(const Value& Key, const Value& Input) override {
        if (Key.GetType() != ValueType::String || Key.AsString() != "Val")
            return NativeObject::SetMember(Key, Input);
        try { Assign(Input); return Val; }
        catch (const std::invalid_argument& E) { return Value::Error(E.what()); }
    }
    Value Val;
};

std::u16string Utf16(const std::string& Text) {
    ValidateUtf8(Text);
    std::u16string Result;
    Result.reserve(Text.size());
    for (size_t I = 0; I < Text.size();) {
        uint32_t C = static_cast<unsigned char>(Text[I++]);
        if (C >= 0x80) {
            unsigned Count = C < 0xE0 ? 1 : C < 0xF0 ? 2 : 3;
            C &= 0x7Fu >> (Count + 1);
            while (Count--) C = (C << 6) | (static_cast<unsigned char>(Text[I++]) & 0x3Fu);
        }
        if (C < 0x10000) Result.push_back(static_cast<char16_t>(C));
        else {
            C -= 0x10000;
            Result.push_back(static_cast<char16_t>(0xD800 + (C >> 10)));
            Result.push_back(static_cast<char16_t>(0xDC00 + (C & 0x3FF)));
        }
    }
    return Result;
}
const std::string& TextOf(const Value& V) {
    Require(V.GetType() == ValueType::String, "FFI expected a string");
    const auto& S = V.AsString();
    Require(S.find('\0') == std::string::npos, "embedded NUL in FFI string");
    return S;
}
// Libffi invokes this entry synchronously. Exceptions must never cross the native ABI.
class Callback final : public Pointer {
public:
    bool IsCallback() const override { return true; }
    const std::string Signature;
    Callback(NativeObjectType& T, Factory& F, Value Function, const std::string& Abi)
        : Pointer(T, nullptr, {}), Signature(Abi), Objects(F), Thread(std::this_thread::get_id()), Target(std::move(Function)) {
        SetGcVisibleMember("target", Target);
        auto Typespec = Foreign::CallbackAbi(Abi);
        Result.Base = Foreign::Lookup(Typespec.Result)->Base;
        for (std::string_view P : Typespec.Parameters) {
            bool Ref = P.starts_with("byref ");
            if (Ref) P.remove_prefix(6);
            Params.push_back(Spec{Foreign::Lookup(P)->Base, Ref});
            Types.push_back(Params.back().Abi());
        }
        Require(ffi_prep_cif(&Cif, FFI_DEFAULT_ABI, static_cast<unsigned>(Types.size()),
                             Result.Abi(), Types.data()) == FFI_OK, "invalid callback signature");
        Closure.reset(static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &Address)));
        Require(Closure && ffi_prep_closure_loc(Closure.get(), &Cif, Enter, this, Address) == FFI_OK,
                "cannot prepare native callback");
    }
    Value GetMember(const Value& Key) override {
        if (Key.GetType() == ValueType::String && Key.AsString() == "LastError") {
            if (WrongThread.exchange(false))
                return Value::FromObject(std::make_shared<ErrorObject>("callback called from another thread"));
            auto Last = std::exchange(Failure, Value{});
            return Last.IsError() ? Value::FromObject(Last.AsNativeObject()) : Last;
        }
        return NativeObject::GetMember(Key);
    }
private:
    static void Enter(ffi_cif*, void* Out, void** Raw, void* Self) noexcept {
        auto& C = *static_cast<Callback*>(Self);
        Scalar Return;
        if (std::this_thread::get_id() != C.Thread) C.WrongThread = true;
        else try {
            std::vector<Value> Arguments;
            std::vector<Value> Slots;
            struct Cell { Kind Base; size_t Slot; Scalar Output; };
            std::map<void*, Cell> Cells;
            std::shared_ptr<bool> Lifetime;
            for (size_t I = 0; I < C.Params.size(); ++I) {
                auto& P = C.Params[I];
                void* Source = P.ByRef ? *static_cast<void**>(Raw[I]) : Raw[I];
                Require(Source != nullptr, "null callback reference");
                Scalar S;
                std::memcpy(S.Data, Source, Spec{P.Base}.Abi()->size);
                auto Input = ReadScalar(S, P.Base, C.Objects, {});
                if (P.Base == Kind::U8) Input = Value::Number(S.Get<uint8_t>());
                if (P.ByRef) {
                    auto [It, Inserted] = Cells.try_emplace(Source, Cell{P.Base, Slots.size(), {}});
                    Require(It->second.Base == P.Base, "conflicting callback reference types");
                    if (Inserted) Slots.push_back(std::move(Input));
                    if (!Lifetime) Lifetime = std::make_shared<bool>(true);
                    Input = Value::FromObject(std::make_shared<LocalReference>(Lifetime, Slots, It->second.Slot));
                }
                Arguments.push_back(std::move(Input));
            }
            auto V = C.Objects.GetVm().Call(C.Target, std::move(Arguments));
            if (V.IsError()) C.Failure = V;
            else {
                for (auto& [Addr, Cell] : Cells) WriteScalar(Cell.Output, Cell.Base, Slots[Cell.Slot]);
                if (C.Result.Base != Kind::Void) WriteScalar(Return, C.Result.Base, V);
                for (auto& [Addr, Cell] : Cells)
                    std::memcpy(Addr, Cell.Output.Data, Spec{Cell.Base}.Abi()->size);
            }
        } catch (const std::exception& E) {
            try { C.Failure = Value::Error(E.what()); } catch (...) {}
        } catch (...) {}
        if (C.Result.Base != Kind::Void) {
            auto Width = C.Result.Abi()->size;
            // Integral returns narrower than ffi_arg use a full signed/unsigned word.
            switch (C.Result.Base) {
            case Kind::I8: Return.Put(ffi_sarg(Return.Get<int8_t>())); break;
            case Kind::I16: Return.Put(ffi_sarg(Return.Get<int16_t>())); break;
            case Kind::I32: Return.Put(ffi_sarg(Return.Get<int32_t>())); break;
            default: break;
            }
            if (C.Result.Base != Kind::F32) Width = sizeof(ffi_arg);
            std::memcpy(Out, Return.Data, Width);
        }
    }
    Factory& Objects;
    std::thread::id Thread;
    std::atomic<bool> WrongThread{false};
    Value Target, Failure;
    Spec Result{Kind::Void};
    std::vector<Spec> Params;
    std::vector<ffi_type*> Types;
    ffi_cif Cif{};
    std::unique_ptr<ffi_closure, decltype(&ffi_closure_free)> Closure{nullptr, ffi_closure_free};
};
struct Slot {
    Scalar Argument, Pointee;
    std::u16string WideText;
    std::vector<uint8_t> Bytes;
};
class Bound final : public Host {
public:
    Bound(NativeObjectType& Type, Factory& F, const std::vector<Value>& Args)
        : Host(Type), Objects(F) {
        Require(Args.size() >= 3, "ffi.Bind expects library, symbol and return type");
        const auto Path = FileModulePath::FromUtf8(TextOf(Args[0]));
        Name = TextOf(Args[1]);
        Require(!Path.empty() && !Name.empty(), "empty FFI library or symbol name");
        for (size_t I = 2; I < Args.size(); ++I) {
            auto* D = As<Descriptor>(Args[I]);
            Require(D, "ffi.Bind expected an FFI type descriptor");
            auto S = D->Signature;
            if (I == 2) {
                Require(!S.ByRef && S.Base != Kind::Utf8 && S.Base != Kind::Utf16 &&
                        S.Base != Kind::Buffer, "unsupported FFI return type");
                Result = S;
            } else {
                Require(S.Base != Kind::Void, "void parameter in FFI signature");
                Params.push_back(S);
                Types.push_back(S.Abi());
                NeedsAuxiliary |= !S.CallbackType.empty() || S.ByRef || S.Base == Kind::Buffer ||
                                  S.Base == Kind::Utf8 || S.Base == Kind::Utf16;
            }
        }
        Require(ffi_prep_cif(&Cif, FFI_DEFAULT_ABI, static_cast<unsigned>(Types.size()),
                             Result.Abi(), Types.data()) == FFI_OK, "invalid FFI signature");
        auto File = Path.has_parent_path() ? std::filesystem::absolute(Path) : Path;
#ifdef _WIN32
        DWORD Flags = LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
        if (File.is_absolute()) Flags |= LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR;
        HMODULE H = LoadLibraryExW(File.c_str(), nullptr, Flags);
        if (!H) throw std::runtime_error("cannot load " + Args[0].AsString() +
                                         " (Windows error " + std::to_string(GetLastError()) + ")");
        Library = {H, [](void* P) { FreeLibrary(static_cast<HMODULE>(P)); }};
        Entry = reinterpret_cast<void*>(GetProcAddress(H, Name.c_str()));
#else
        void* H = dlopen(File.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!H) throw std::runtime_error("cannot load " + Args[0].AsString() + ": " + dlerror());
        Library = {H, dlclose};
        Entry = dlsym(H, Name.c_str());
#endif
        if (!Entry) throw std::runtime_error("missing export " + Name + " in " + Args[0].AsString());
    }
    bool IsCallable() const override { return true; }
    Value Call(const std::vector<Value>& Args) override {
        try { return Invoke(Args); }
        catch (const std::exception& E) { return Value::Error(Name + ": " + E.what()); }
    }
private:
    Value Invoke(const std::vector<Value>& Args) {
        Require(Args.size() == Params.size(), "wrong argument count");
        constexpr size_t InlineArgs = 8;
        if (!NeedsAuxiliary && !Args.empty() && Args.size() <= InlineArgs) {
            // Invocation-local: a native callback may reenter this same Bound.
            std::array<Scalar, InlineArgs> Slots;
            std::array<void*, InlineArgs> Addresses;
            for (size_t I = 0; I < Args.size(); ++I) {
                if (Args[I].IsError()) return Args[I];
                WriteScalar(Slots[I], Params[I].Base, Args[I]);
                Addresses[I] = Slots[I].Data;
            }
            Scalar Output;
            ffi_call(&Cif, FFI_FN(Entry), Output.Data, Addresses.data());
            return ReadScalar(Output, Result.Base, Objects, Library);
        }
        std::vector<Slot> Slots(Args.size());
        std::vector<void*> Addresses(Args.size());
        std::map<LocalReference::CellId, size_t> Refs;
        std::unordered_map<ScriptObject*, size_t> Buffers;
        for (size_t I = 0; I < Args.size(); ++I) {
            auto& Slot = Slots[I];
            auto S = Params[I];
            const auto& V = Args[I];
            if (V.IsError()) return V;
            Addresses[I] = Slot.Argument.Data;
            if (!S.CallbackType.empty()) {
                auto Entry = Foreign::CallbackAddress(Objects.GetVm(), V, S.CallbackType);
                if (Entry.IsError()) return Entry;
                Slot.Argument.Put(As<Pointer>(Entry)->Address);
            } else if (S.ByRef) {
                auto* R = As<Ref>(V);
                auto* Local = LocalReference::Resolve(V);
                Require(R || Local, "ByRef parameter requires a reference");
                auto Cell = R ? LocalReference::CellId{reinterpret_cast<std::uintptr_t>(R), 0} : Local->Identity();
                auto [It, Fresh] = Refs.emplace(Cell, I);
                Require(Params[It->second].Base == S.Base, "aliased Ref has conflicting types");
                if (Fresh) WriteScalar(Slot.Pointee, S.Base, R ? R->Val : Local->Get());
                Slot.Argument.Put(&Slots[It->second].Pointee.Data[0]);
            } else if (S.Base == Kind::Buffer) {
                Require(V.IsScriptObject() && V.AsScriptObject()->IsArray(), "Param requires a byte array");
                auto* Array = V.AsScriptObject();
                Require(Array->GetArrayLength() == S.Size, "wrong Param byte count");
                auto [It, Fresh] = Buffers.emplace(Array, I);
                if (Fresh) {
                    Slot.Bytes.reserve(S.Size);
                    for (size_t J = 0; J < S.Size; ++J) {
                        auto Element = Array->GetArrayElement(J);
                        Require(Element.GetType() == ValueType::Byte, "Param array contains a non-byte");
                        Slot.Bytes.push_back(Element.AsByte());
                    }
                }
                Slot.Argument.Put(Slots[It->second].Bytes.data());
            } else if (S.Base == Kind::Utf8 || S.Base == Kind::Utf16) {
                if (V.GetType() == ValueType::Null) Slot.Argument.Put(static_cast<void*>(nullptr));
                else if (S.Base == Kind::Utf8) Slot.Argument.Put(TextOf(V).c_str());
                else {
                    Slot.WideText = Utf16(TextOf(V));
                    Slot.Argument.Put(Slot.WideText.c_str());
                }
            } else WriteScalar(Slot.Argument, S.Base, V);
        }
        Scalar Output;
        ffi_call(&Cif, FFI_FN(Entry), Output.Data, Addresses.data());
        for (auto [_, Index] : Refs) {
            auto* R = As<Ref>(Args[Index]);
            auto* Local = LocalReference::Resolve(Args[Index]);
            auto Previous = R ? R->Val : Local->Get();
            const auto& Data = Slots[Index].Pointee;
            if (Params[Index].Base == Kind::Ptr && As<Pointer>(Previous) &&
                As<Pointer>(Previous)->Address == Data.Get<void*>()) continue;
            auto Updated = ReadScalar(Data, Params[Index].Base, Objects, Library);
            if (R) R->Assign(Updated);
            else Local->Set(Updated);
        }
        for (auto [Array, Index] : Buffers) {
            const auto& Bytes = Slots[Index].Bytes;
            for (size_t J = 0; J < Bytes.size(); ++J)
                Array->SetRaw(Value::Number(static_cast<double>(J)), Value::Byte(Bytes[J]));
        }
        return ReadScalar(Output, Result.Base, Objects, Library);
    }
    Factory& Objects;
    std::string Name;
    std::shared_ptr<void> Library;
    void* Entry{};
    Spec Result{Kind::Void};
    bool NeedsAuxiliary = false;
    std::vector<Spec> Params;
    std::vector<ffi_type*> Types;
    ffi_cif Cif{};
};

}
namespace Feather::Foreign::Detail {
Factory& GetFactory(Vm& Machine) {
    if (auto* Type = Machine.FindNativeObjectType({ModuleId, "ForeignObject"}))
        return dynamic_cast<Factory&>(*Type);
    return Machine.CreateNativeObjectType<Factory>();
}
void AddDynamicBindings(NativeModuleBuilder& Module, Factory& F) {
    for (auto [Name, K] : Scalars) {
        Module.AddValue(std::string(Name) + "ByVal", F.Make<Descriptor>(Spec{K}));
        Module.AddValue(std::string(Name) + "ByRef", F.Make<Descriptor>(Spec{K, true}));
    }
    Module.AddValue("Void", F.Make<Descriptor>(Spec{Kind::Void}));
    Module.AddValue("Str", F.Make<Strings>(F));
    Module.AddFunction("Bind", [&F](const auto& Args) {
        for (const auto& Arg : Args) if (Arg.IsError()) return Arg;
        return F.Make<Bound>(F, Args);
    });
    Module.AddFunction("Ref", [&F](const auto& Args) {
        Require(Args.size() == 1, "ffi.Ref expects one initial value");
        auto Result = F.Make<Ref>(Args[0]);
        As<Ref>(Result)->Assign(Args[0]);
        return Result;
    });
    Module.AddFunction("Param", [&F](const auto& Args) {
        Require(Args.size() == 1 && Args[0].IsNumeric(), "ffi.Param expects a byte count");
        auto Size = Integer<uint32_t>(Args[0].AsNumber());
        Require(Size > 0, "ffi.Param requires a positive byte count");
        return F.Make<Descriptor>(Spec{Kind::Buffer, false, Size});
    });
}
}
namespace Feather::Foreign {
using namespace Detail;
Value Utilities(Vm& Machine) {
    NativeModuleBuilder Module(Machine, ModuleId, "ffi");
    auto& F = GetFactory(Machine);
    AddInteropUtilities(Module, F);
    AddDynamicBindings(Module, F);
    return Module.Build();
}
bool MatchesCallback(const Value& Input, std::string_view Signature) {
    auto* Entry = As<Callback>(Input);
    return Entry && Entry->Signature == Signature;
}
Value CallbackAddress(Vm& Machine, const Value& Input, std::string_view Signature) {
    if (Input.IsError() || MatchesCallback(Input, Signature)) return Input;
    auto* Function = Input.GetType() == ValueType::Object ? FunctionObject::FromObject(Input.AsObject()) : nullptr;
    if (!Function) return Value::Error("expected a Feather function matching " + std::string(Signature));
    try {
        auto& F = GetFactory(Machine);
        auto Key = std::string(Signature);
        if (auto Group = F.Callbacks.find(Function); Group != F.Callbacks.end())
            if (auto It = Group->second.find(Key); It != Group->second.end()) return It->second.Get();
        if (!Function->GetOwner()->Accepts(CallbackScript(Key), Input))
            return Value::Error("callback function signature mismatch: " + Key);
        auto Entry = F.Make<Callback>(F, Input, Key);
        F.Callbacks[Function].emplace(std::move(Key), Machine.AddToRoot(Entry));
        return Entry;
    } catch (const std::exception& E) { return Value::Error(E.what()); }
}
bool IsPointer(const Value& Input) { return Input.GetType() == ValueType::Null || As<Pointer>(Input); }

Value Bind(Vm& Machine, const std::string& Signature) {
    auto& F = GetFactory(Machine);
    using Cache = std::unordered_map<std::string, Value>;
    auto& State = Machine.ModuleState(ModuleId);
    if (!State.has_value()) State.emplace<Cache>();
    auto& Bindings = std::any_cast<Cache&>(State);
    if (auto It = Bindings.find(Signature); It != Bindings.end()) return It->second;
    try {
        std::vector<Value> Args;
        size_t Start = 0;
        while (Start <= Signature.size()) {
            auto End = Signature.find('\0', Start);
            auto Part = std::string_view(Signature).substr(Start, End - Start);
            if (Args.size() < 2) Args.push_back(Value::String(std::string(Part)));
            else if (IsCallback(Part)) {
                Require(Args.size() > 2, "unsupported callback return type");
                CallbackAbi(Part);
                Args.push_back(F.Make<Descriptor>(Spec{Kind::Ptr, false, 0, std::string(Part)}));
            } else {
                bool ByRef = Part.starts_with("byref ");
                if (ByRef) Part.remove_prefix(6);
                auto* Type = Lookup(Part);
                Require(Type && !(ByRef && Type->Script == "string"), "invalid foreign ABI type");
                Args.push_back(F.Make<Descriptor>(Spec{Type->Base, ByRef}));
            }
            if (End == std::string::npos) break;
            Start = End + 1;
        }
        auto Function = F.Make<Bound>(F, Args);
        Bindings.emplace(Signature, Function);
        return Function;
    } catch (const std::exception& E) { return Value::Error(E.what()); }
}
}
