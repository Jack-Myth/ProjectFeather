// FFI 运行时实现：基于 libffi（及可选 JIT 回调桩）完成动态库加载、外部函数调用与原生回调封装。
#include "Interop.h"
#include <Feather/NativeModule.h>
#include <ffi.h>
#include "../../src/ForeignAbi.hpp"
#include "../../src/Vm/LocalReference.hpp"
#include "../../src/Vm/Internal.h"
#include "../../src/ForeignRuntime.h"
#if FEATHER_ENABLE_JIT
#include "../../src/Codegen/CodegenHooks.h"
#include "../../src/Codegen/RuntimeBridge.h"
#endif
#include <Feather/FileModulePath.hpp>
#include <Feather/Utf8.hpp>
#include <array>
#include <atomic>
#include <thread>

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

namespace Feather::Foreign::Detail
{
using Spec = Foreign::Parameter;

// 将 Feather 外部 ABI 类型映射为对应的 libffi 类型描述符。
ffi_type* Abi(Kind Base, bool ByRef = false)
{
    if (ByRef)
        return &ffi_type_pointer;
    switch (Base)
    {
    case Kind::Void:
        return &ffi_type_void;
    case Kind::I8:
        return &ffi_type_sint8;
    case Kind::U8:
        return &ffi_type_uint8;
    case Kind::I16:
        return &ffi_type_sint16;
    case Kind::U16:
        return &ffi_type_uint16;
    case Kind::I32:
        return &ffi_type_sint32;
    case Kind::U32:
        return &ffi_type_uint32;
    case Kind::F32:
        return &ffi_type_float;
    case Kind::F64:
        return &ffi_type_double;
    case Kind::Word:
        return &ffi_type_sint64;
    default:
        return &ffi_type_pointer;
    }
}

std::u16string Utf16(const std::string& Text)
{
    ValidateUtf8(Text);
    std::u16string Result;
    Result.reserve(Text.size());
    for (size_t I = 0; I < Text.size();)
    {
        uint32_t C = static_cast<unsigned char>(Text[I++]);
        if (C >= 0x80)
        {
            unsigned Count = C < 0xE0 ? 1 : C < 0xF0 ? 2 : 3;
            C &= 0x7Fu >> (Count + 1);
            while (Count--)
                C = (C << 6) | (static_cast<unsigned char>(Text[I++]) & 0x3Fu);
        }
        if (C < 0x10000)
            Result.push_back(static_cast<char16_t>(C));
        else
        {
            C -= 0x10000;
            Result.push_back(static_cast<char16_t>(0xD800 + (C >> 10)));
            Result.push_back(static_cast<char16_t>(0xDC00 + (C & 0x3FF)));
        }
    }
    return Result;
}

// 小规模调用参数栈内联存储（<=8 项免堆分配），超出时自动溢出到堆数组。
template <class T> class CallStorage
{
public:
    explicit CallStorage(size_t Size)
    {
        if (Size > Inline.size())
            Overflow = std::make_unique<T[]>(Size);
    }

    T* data()
    {
        return Overflow ? Overflow.get() : Inline.data();
    }

    T& operator[](size_t I)
    {
        return data()[I];
    }

private:
    std::array<T, 8> Inline;
    std::unique_ptr<T[]> Overflow;
};

// 封装暴露给原生代码的回调函数指针（优先使用 JIT 桩，否则回退到 libffi closure）。
// 原生 ABI 同步调用入口，严禁让 C++ 异常跨越原生边界传播。
class Callback final : public Pointer
{
public:
    const std::string Signature;

    Callback(NativeObjectType& T, Factory& F, Value Callable, const std::string& Descriptor)
        : Pointer(T, nullptr, {}), Signature(Descriptor), Objects(F), Thread(std::this_thread::get_id()),
          Target(std::move(Callable)), Function(FunctionObject::FromObject(Target.AsObject())->Runtime)
    {
        SetGcVisibleMember("target", Target);
        auto Typespec = Foreign::CallbackAbi(Descriptor);
        Result.Base = Foreign::Lookup(Typespec.Result)->Base;
        for (std::string_view P : Typespec.Parameters)
        {
            bool Ref = P.starts_with("byref ");
            if (Ref)
                P.remove_prefix(6);
            Params.push_back(Spec{Foreign::Lookup(P)->Base, Ref});
            Types.push_back(Abi(Params.back().Base, Ref));
        }
#if FEATHER_ENABLE_JIT
        bool UseStub = F.GetVm().GetJitMode() != JitMode::Off;
#if FEATHER_ENABLE_AOT
        UseStub |= Function.AotEntry != nullptr;
#endif
        if (UseStub)
        {
            if (!F.CallbackCode)
            {
                if (auto Create = Codegen::GetCodegenHooks().CreateCallbackArena)
                    F.CallbackCode = Create();
            }
            for (unsigned J = 0; J < Params.size(); ++J)
                if (Params[J].Base == Kind::Ptr || Params[J].Base == Kind::Word)
                    CheckedInputs.push_back(J);
#ifdef _WIN32
            if (!Function.Body->CaptureCount && Params.size() == Function.Body->ParameterCount)
            {
                RuntimeBridge::BindCallback(F.GetVm(), Function, Direct);
                Direct.OwnerThreadId = GetCurrentThreadId();
            }
#endif
            Stub = F.CallbackCode ? F.CallbackCode->Compile(Params, Result.Base, this, Direct, EnterScalars) : nullptr;
            if (Stub)
            {
                Address = Stub.get();
                return;
            }
        }
#endif
        Require(ffi_prep_cif(&Cif, FFI_DEFAULT_ABI, static_cast<unsigned>(Types.size()), Abi(Result.Base),
                             Types.data()) == FFI_OK,
                "invalid callback signature");
        Closure.reset(static_cast<ffi_closure*>(ffi_closure_alloc(sizeof(ffi_closure), &Address)));
        Require(Closure && ffi_prep_closure_loc(Closure.get(), &Cif, Enter, this, Address) == FFI_OK,
                "cannot prepare native callback");
    }

    Value GetMember(const Value& Key) override
    {
        if (Key.GetType() == ValueType::String && Key.AsString() == "LastError")
        {
            if (WrongThread.exchange(false))
                return Value::FromObject(std::make_shared<ErrorObject>("callback called from another thread"));
#if FEATHER_ENABLE_JIT
            Direct.PendingError = false;
#endif
            auto Last = std::exchange(Failure, Value{});
            return Last.IsError() ? Value::FromObject(Last.AsNativeObject()) : Last;
        }
        return NativeObject::GetMember(Key);
    }

private:
    Value Invoke(std::span<const VmValue> Args)
    {
        // 已保存的回调可能同步重入同一闭包，重入时需使用独立的 ExecutionState。
        std::optional<ExecutionState> Nested;
        auto& Active = Busy ? Nested.emplace() : State;

        struct Restore
        {
            bool& Slot;
            bool Previous;

            ~Restore()
            {
                Slot = Previous;
            }
        } Guard{Busy, std::exchange(Busy, true)};

        return Objects.GetVm().CallVmValues(Active, Function, Args);
    }

    bool OnOwnerThread() noexcept
    {
        if (std::this_thread::get_id() == Thread)
            return true;
        WrongThread.store(true, std::memory_order_relaxed);
        return false;
    }

    void RecordFailure(const std::exception& E) noexcept
    {
        try
        {
            Failure = Value::Error(E.what());
        }
        catch (...)
        {
        }
    }
#if FEATHER_ENABLE_JIT
    static uint64_t EnterScalars(void* Self, VmValue* Args) noexcept
    {
        auto& C = *static_cast<Callback*>(Self);
        if (!C.OnOwnerThread())
            return 0;
        try
        {
            for (auto J : C.CheckedInputs)
            {
                Scalar Raw;
                Raw.Put(Args[J].Bits);
                Args[J] = C.Objects.GetVm().ImportValue(ReadScalar(Raw, C.Params[J].Base, C.Objects, {}));
            }
            auto V = C.Invoke({Args, C.Params.size()});
            if (V.IsError())
                C.Failure = std::move(V);
            else if (C.Result.Base != Kind::Void)
            {
                Scalar Return;
                WriteScalar(Return, C.Result.Base, V);
                return Return.Get<uint64_t>();
            }
        }
        catch (const std::exception& E)
        {
            C.RecordFailure(E);
        }
        catch (...)
        {
        }
        C.Direct.PendingError = C.Failure.IsError();
        return 0;
    }

    Jit::CallbackDirect Direct;
    std::shared_ptr<void> Stub;
    std::vector<unsigned> CheckedInputs;
#endif
    static void Enter(ffi_cif*, void* Out, void** Raw, void* Self) noexcept
    {
        auto& C = *static_cast<Callback*>(Self);
        Scalar Return;
        if (C.OnOwnerThread())
            try
            {
                const size_t Count = C.Params.size();
                CallStorage<VmValue> Arguments(Count);
                CallStorage<Value> Slots(Count);

                struct Cell
                {
                    void* Address;
                    Kind Base;
                    Scalar Output;
                };

                CallStorage<Cell> Cells(Count);
                size_t Used = 0;
                std::shared_ptr<bool> Lifetime;
                for (size_t I = 0; I < C.Params.size(); ++I)
                {
                    auto& P = C.Params[I];
                    void* Source = P.ByRef ? *static_cast<void**>(Raw[I]) : Raw[I];
                    Require(Source != nullptr, "null callback reference");
                    Scalar S;
                    std::memcpy(S.Data, Source, Abi(P.Base)->size);
                    auto Input = ReadScalar(S, P.Base, C.Objects, {});
                    if (P.Base == Kind::U8)
                        Input = Value::Number(S.Get<uint8_t>());
                    if (P.ByRef)
                    {
                        size_t J = 0;
                        while (J < Used && Cells[J].Address != Source)
                            ++J;
                        if (J == Used)
                        {
                            Cells[Used++] = {Source, P.Base, {}};
                            Slots[J] = std::move(Input);
                        }
                        Require(Cells[J].Base == P.Base, "conflicting callback reference types");
                        if (!Lifetime)
                            Lifetime = std::make_shared<bool>(true);
                        Input = Value::FromObject(
                            std::make_shared<LocalReference>(Lifetime, std::span(Slots.data(), Used), J));
                    }
                    Arguments[I] = C.Objects.GetVm().ImportValue(Input);
                }
                auto V = C.Invoke({Arguments.data(), Count});
                if (V.IsError())
                    C.Failure = V;
                else
                {
                    for (size_t J = 0; J < Used; ++J)
                        WriteScalar(Cells[J].Output, Cells[J].Base, Slots[J]);
                    if (C.Result.Base != Kind::Void)
                        WriteScalar(Return, C.Result.Base, V);
                    for (size_t J = 0; J < Used; ++J)
                        std::memcpy(Cells[J].Address, Cells[J].Output.Data, Abi(Cells[J].Base)->size);
                }
            }
            catch (const std::exception& E)
            {
                C.RecordFailure(E);
            }
            catch (...)
            {
            }
        if (C.Result.Base != Kind::Void)
        {
            auto Width = Abi(C.Result.Base)->size;
            // 窄于 ffi_arg 的整型返回值需按 libffi 约定扩展为完整的有符号/无符号机器字。
            switch (C.Result.Base)
            {
            case Kind::I8:
                Return.Put(ffi_sarg(Return.Get<int8_t>()));
                break;
            case Kind::I16:
                Return.Put(ffi_sarg(Return.Get<int16_t>()));
                break;
            case Kind::I32:
                Return.Put(ffi_sarg(Return.Get<int32_t>()));
                break;
            default:
                break;
            }
            if (C.Result.Base != Kind::F32)
                Width = sizeof(ffi_arg);
            std::memcpy(Out, Return.Data, Width);
        }
    }

    Factory& Objects;
    const std::thread::id Thread;
    std::atomic<bool> WrongThread{false};
    Value Target, Failure;
    const FunctionRuntime& Function;
    ExecutionState State;
    bool Busy = false;
    Spec Result{Kind::Void};
    std::vector<Spec> Params;
    std::vector<ffi_type*> Types;
    ffi_cif Cif{};
    std::unique_ptr<ffi_closure, decltype(&ffi_closure_free)> Closure{nullptr, ffi_closure_free};
};

struct Slot
{
    Scalar Argument, Pointee;
    LocalReference* Ref = nullptr;
    LocalReference::CellId Cell{};
};

// 单个已解析的外部函数绑定：持有动态库句柄、符号地址与 libffi 调用接口（ffi_cif）。
class Bound
{
public:
    Bound(Factory& F, Foreign::Signature Signature)
        : Objects(F), Name(std::move(Signature.Symbol)), Result{Signature.Result}, Params(std::move(Signature.Params))
    {
        auto& LibraryName = Signature.Library;
        auto Path = FileModulePath::FromUtf8(LibraryName);
        Require(!Path.empty() && !Name.empty(), "empty FFI library or symbol name");
        Require(!Result.ByRef && Result.Base != Kind::Utf8 && Result.Base != Kind::Utf16,
                "unsupported FFI return type");
        for (const auto& S : Params)
        {
            HasWide |= S.Base == Kind::Utf16;
            Types.push_back(Abi(S.Base, S.ByRef));
        }
        Require(ffi_prep_cif(&Cif, FFI_DEFAULT_ABI, static_cast<unsigned>(Types.size()), Abi(Result.Base),
                             Types.data()) == FFI_OK,
                "invalid FFI signature");
        auto File = Path.has_parent_path() ? std::filesystem::absolute(Path) : Path;
#ifdef _WIN32
        DWORD Flags = LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
        if (File.is_absolute())
            Flags |= LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR;
        HMODULE H = LoadLibraryExW(File.c_str(), nullptr, Flags);
        if (!H)
            throw std::runtime_error("cannot load " + LibraryName + " (Windows error " +
                                     std::to_string(GetLastError()) + ")");
        Library = {H, [](void* P) { FreeLibrary(static_cast<HMODULE>(P)); }};
        Entry = reinterpret_cast<void*>(GetProcAddress(H, Name.c_str()));
#else
        void* H = dlopen(File.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!H)
            throw std::runtime_error("cannot load " + LibraryName + ": " + dlerror());
        Library = {H, dlclose};
        Entry = dlsym(H, Name.c_str());
#endif
        if (!Entry)
            throw std::runtime_error("missing export " + Name + " in " + LibraryName);
    }

    VmValue Invoke(std::span<VmValue> Args, bool LocalCells, VmValue& ResultSlot)
    {
        auto& Machine = Objects.GetVm();
        try
        {
            Require(Args.size() == Params.size(), "wrong argument count");
            CallStorage<Slot> Slots(Args.size());
            CallStorage<void*> Addresses(Args.size());
            std::optional<CallStorage<std::u16string>> Wide;
            if (HasWide)
                Wide.emplace(Args.size());
            for (size_t I = 0; I < Params.size(); ++I)
            {
                auto& Slot = Slots[I];
                auto& P = Params[I];
                auto V = Args[I];
                if (V.IsRaised())
                    return V;
                Addresses[I] = Slot.Argument.Data;
                if (!P.CallbackType.empty())
                {
                    auto Callback = Foreign::CallbackAddress(Machine, Vm::ExportValue(V), P.CallbackType);
                    if (Callback.IsError())
                        return Machine.ImportValue(Callback);
                    Slot.Argument.Put(As<Pointer>(Callback)->Address);
                }
                else if (P.ByRef)
                {
                    size_t Owner = I;
                    if (!LocalCells)
                    {
                        Slot.Ref = LocalReference::Resolve(V);
                        Require(Slot.Ref, "ByRef parameter requires a reference");
                        Slot.Cell = Slot.Ref->Identity();
                        for (size_t J = 0; J < I; ++J)
                        {
                            if (Slots[J].Ref && Slots[J].Cell == Slot.Cell)
                            {
                                Owner = J;
                                break;
                            }
                        }
                        Require(Params[Owner].Base == P.Base, "aliased Ref has conflicting types");
                        if (Owner == I)
                            V = Slot.Ref->Load(Machine);
                        else
                            Slot.Ref = nullptr;
                    }
                    if (Owner == I)
                        Write(Slot.Pointee, P.Base, V);
                    Slot.Argument.Put(Slots[Owner].Pointee.Data);
                }
                else if (P.Base == Kind::Utf8 || P.Base == Kind::Utf16)
                {
                    if (V.IsNull())
                        Slot.Argument.Put(static_cast<void*>(nullptr));
                    else
                    {
                        Require(V.IsString(), "FFI expected a string");
                        Require(!V.StringBox()->HasNul(), "embedded NUL in FFI string");
                        if (P.Base == Kind::Utf8)
                            Slot.Argument.Put(V.StringBox()->Data);
                        else
                        {
                            auto& Text = (*Wide)[I];
                            Text = Utf16(std::string(V.AsString()));
                            Slot.Argument.Put(Text.c_str());
                        }
                    }
                }
                else
                    Write(Slot.Argument, P.Base, V);
            }
            Scalar Output;
            ffi_call(&Cif, FFI_FN(Entry), Output.Data, Addresses.data());
            for (size_t I = 0; I < Args.size(); ++I)
            {
                if (!Params[I].ByRef || (!LocalCells && !Slots[I].Ref))
                    continue;
                const auto& Data = Slots[I].Pointee;
                if (LocalCells)
                {
                    Args[I] = BoxResult(unsigned(I + 1), Data, Args[I]);
                    continue;
                }
                if (Params[I].Base == Kind::Ptr)
                {
                    auto Previous = Slots[I].Ref->Get();
                    if (auto* P = As<Pointer>(Previous); P && P->Address == Data.Get<void*>())
                        continue;
                }
                auto Updated = ReadScalar(Data, Params[I].Base, Objects, Library);
                Slots[I].Ref->Set(Updated);
            }
            ResultSlot = BoxResult(0, Output);
            return {};
        }
        catch (const std::exception& E)
        {
            return Machine.ImportValue(Value::Error(Name + ": " + E.what()));
        }
    }

    VmValue BoxResult(unsigned Position, const Scalar& Data, VmValue Previous = {})
    {
        auto K = Position ? Params[Position - 1].Base : Result.Base;
#ifdef FEATHER_TYPE_CONTRACTS
        // ReadScalar 会将 C uint8 还原为 Feather byte，而声明返回类型的 FFI 契约要求为 number。
        if (!Position && K == Kind::U8)
            return Objects.GetVm().ImportValue(Value::Error("expected return type number"));
#endif
        if (K == Kind::Ptr && Previous.IsNativeObject())
        {
            auto Slot = Previous.NativeBox()->GetForeignAddress();
            if (Slot && *Slot == Data.Get<void*>())
                return Previous;
        }
        try
        {
            return Objects.GetVm().ImportValue(ReadScalar(Data, K, Objects, Library));
        }
        catch (const std::exception& E)
        {
            return Objects.GetVm().ImportValue(Value::Error(Name + ": " + E.what()));
        }
    }

    void* Entry{};

private:
    static void Write(Scalar& S, Kind K, VmValue V)
    {
        if (K == Kind::Ptr)
        {
            auto Slot = Foreign::PointerSlot(V);
            Require(Slot, "FFI expected a pointer or null");
            std::memcpy(S.Data, Slot, sizeof(void*));
            return;
        }
        Require(V.IsNumber(), "FFI expected a number");
        WriteNumber(S, K, V.AsNumber());
    }

    Factory& Objects;
    std::string Name;
    bool HasWide = false;
    std::shared_ptr<void> Library;
    Spec Result{Kind::Void};
    std::vector<Spec> Params;
    std::vector<ffi_type*> Types;
    ffi_cif Cif{};
};

} // namespace Feather::Foreign::Detail

namespace Feather::Foreign::Detail
{
Factory& GetFactory(Vm& Machine)
{
    if (auto* Type = Machine.FindNativeObjectType({ModuleId, "ForeignObject"}))
        return dynamic_cast<Factory&>(*Type);
    return Machine.CreateNativeObjectType<Factory>();
}
} // namespace Feather::Foreign::Detail

namespace Feather::Foreign
{
using namespace Detail;

bool MatchesCallback(const Value& Input, std::string_view Signature)
{
    auto* Entry = As<Callback>(Input);
    return Entry && Entry->Signature == Signature;
}

// 获取或创建 Feather 函数对应的原生回调指针，并按 (函数对象, 签名) 缓存在 VM 根集中。
Value CallbackAddress(Vm& Machine, const Value& Input, std::string_view Signature)
{
    if (Input.IsError() || MatchesCallback(Input, Signature))
        return Input;
    auto* Function = Input.GetType() == ValueType::Object ? FunctionObject::FromObject(Input.AsObject()) : nullptr;
    if (!Function)
        return Value::Error("expected a Feather function matching " + std::string(Signature));
    try
    {
        auto& F = GetFactory(Machine);
        auto Key = std::string(Signature);
        if (auto Group = F.Callbacks.find(Function); Group != F.Callbacks.end())
            if (auto It = Group->second.find(Key); It != Group->second.end())
                return It->second.Get();
        if (!Function->GetOwner()->Accepts(CallbackScript(Key), Input))
            return Value::Error("callback function signature mismatch: " + Key);
        auto Entry = F.Make<Callback>(F, Input, Key);
        F.Callbacks[Function].emplace(std::move(Key), Machine.AddToRoot(Entry));
        return Entry;
    }
    catch (const std::exception& E)
    {
        return Value::Error(E.what());
    }
}

bool IsPointer(const Value& Input)
{
    return Input.GetType() == ValueType::Null || As<Pointer>(Input);
}

const void* PointerSlot(VmValue V) noexcept
{
    static void* const Null = nullptr;
    if (V.IsNull())
        return &Null;
    if (V.IsNativeObject())
        if (auto Slot = V.NativeBox()->GetForeignAddress())
            return Slot;
    auto* P = V.IsNativeObject() ? dynamic_cast<Pointer*>(V.AsNativeObject()) : nullptr;
    if (P)
        V.NativeBox()->BindForeignAddress(&P->Address);
    return P ? &P->Address : nullptr;
}

uint64_t BoxResult(void* Binding, uint32_t Position, uint64_t Bits, uint64_t Previous)
{
    Scalar Data;
    Data.Put(Bits);
    return static_cast<Bound*>(Binding)->BoxResult(Position, Data, VmValue{Previous}).Bits;
}

// FFI 调用主入口：按签名惰性加载并缓存 Bound 绑定，随后封送参数并执行原生调用。
VmValue Invoke(Vm& Machine, Codegen::ForeignSite& Site, const std::string& Signature, std::span<VmValue> Args,
               bool LocalCells, VmValue& ResultSlot)
{
    if (!Site.Binding)
    {
        try
        {
            using Cache = std::unordered_map<std::string, std::shared_ptr<Bound>>;
            auto& State = Machine.ModuleState(ModuleId);
            if (!State.has_value())
                State.emplace<Cache>();
            auto& Slot = std::any_cast<Cache&>(State)[Signature];
            if (!Slot)
                Slot = std::make_shared<Bound>(GetFactory(Machine), ParseSignature(Signature));
            Site.Binding = Slot.get();
            Site.Entry = Slot->Entry;
        }
        catch (const std::exception& E)
        {
            return Machine.ImportValue(Value::Error(E.what()));
        }
    }
    return static_cast<Bound*>(Site.Binding)->Invoke(Args, LocalCells, ResultSlot);
}
} // namespace Feather::Foreign
