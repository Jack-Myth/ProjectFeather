// FFI 内部公共定义：声明 ForeignObject 工厂、原生指针包装类及标量封送（Scalar）读写辅助函数。
#pragma once
#include <Feather/NativeModule.h>
#include "../../src/ForeignAbi.hpp"
#if FEATHER_ENABLE_JIT
#include "../../src/Jit/Callback.h"
#endif
#include <cmath>
#include <cstring>
#include <limits>

namespace Feather::Foreign::Detail
{
constexpr NativeModuleGuid ModuleId{
    {0xb1, 0x02, 0x76, 0x90, 0x49, 0x22, 0x42, 0xcd, 0xbd, 0x43, 0x93, 0x47, 0x74, 0x9d, 0xf1, 0x60}};

inline void Require(bool Condition, const char* Message)
{
    if (!Condition)
        throw std::invalid_argument(Message);
}

class Host : public NativeObject
{
public:
    explicit Host(NativeObjectType& Type) : NativeObject(Type)
    {
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }
};

// FFI 宿主对象工厂，管理外部对象分配、JIT 回调代码区及已根化的回调缓存。
class Factory final : public NativeObjectType
{
public:
    Factory(Vm& Machine) : NativeObjectType(Machine, ModuleId, "ForeignObject")
    {
    }
#if FEATHER_ENABLE_JIT
    std::shared_ptr<Jit::CallbackArena> CallbackCode;
#endif
    std::unordered_map<Object*, std::unordered_map<std::string, RootHandle>> Callbacks;

    template <class T, class... Args> Value Make(Args&&... Input)
    {
        return Value::FromObject(CreateObject<T>(std::forward<Args>(Input)...));
    }
};

template <class T> T* As(const Value& V)
{
    return V.GetType() == ValueType::Object ? dynamic_cast<T*>(V.AsObject()) : nullptr;
}

// 包装原生内存地址的脚本对象，可选持有来源对象（Owner）或所属动态库句柄以维持生命周期。
struct Pointer : Host
{
    Pointer(NativeObjectType& Type, void* Address, std::shared_ptr<void> Library)
        : Host(Type), Address(Address), Library(std::move(Library))
    {
    }

    Value Owner;
    void* Address;
    std::shared_ptr<void> Library;
};

// Windows x64 ABI 对窄整型返回值使用小端、字宽对齐的存储布局。
struct alignas(8) Scalar
{
    unsigned char Data[8]{};

    template <class T> void Put(T V)
    {
        std::memcpy(Data, &V, sizeof V);
    }

    template <class T> T Get() const
    {
        T V;
        std::memcpy(&V, Data, sizeof V);
        return V;
    }
};

template <class T> T Integer(double N)
{
    Require(std::trunc(N) == N && N >= std::numeric_limits<T>::lowest() && N <= std::numeric_limits<T>::max(),
            "FFI integer outside declared range");
    return static_cast<T>(N);
}

inline void* PointerAddress(const Value& V)
{
    auto* P = As<Pointer>(V);
    Require(P || V.GetType() == ValueType::Null, "FFI expected a pointer or null");
    return P ? P->Address : nullptr;
}

inline void WriteNumber(Scalar&, Kind, double);

// 按 FFI 类型将脚本 Value 封送写入 8 字节 Scalar 槽位。
inline void WriteScalar(Scalar& S, Kind K, const Value& V)
{
    if (K == Kind::Ptr)
    {
        S.Put(PointerAddress(V));
        return;
    }
    Require(V.IsNumeric(), "FFI expected a number");
    WriteNumber(S, K, V.AsNumber());
}

inline void WriteNumber(Scalar& S, Kind K, double N)
{
    switch (K)
    {
    case Kind::I8:
        S.Put(Integer<int8_t>(N));
        break;
    case Kind::U8:
        S.Put(Integer<uint8_t>(N));
        break;
    case Kind::I16:
        S.Put(Integer<int16_t>(N));
        break;
    case Kind::U16:
        S.Put(Integer<uint16_t>(N));
        break;
    case Kind::I32:
        S.Put(Integer<int32_t>(N));
        break;
    case Kind::U32:
        S.Put(Integer<uint32_t>(N));
        break;
    case Kind::Word:
        Require(std::trunc(N) == N && std::abs(N) <= 9007199254740991.0, "IntPtr outside safe integer range");
        S.Put(static_cast<intptr_t>(N));
        break;
    case Kind::F32:
        Require(!std::isfinite(N) || std::abs(N) <= std::numeric_limits<float>::max(), "Float32 overflow");
        S.Put(static_cast<float>(N));
        break;
    case Kind::F64:
        S.Put(N);
        break;
    default:
        throw std::logic_error("invalid FFI scalar");
    }
}

// 按 FFI 类型从 8 字节 Scalar 槽位反封送为脚本 Value。
inline Value ReadScalar(const Scalar& S, Kind K, Factory& F, const std::shared_ptr<void>& Library)
{
    switch (K)
    {
    case Kind::Void:
        return {};
    case Kind::I8:
        return Value::Number(S.Get<int8_t>());
    case Kind::U8:
        return Value::Byte(S.Get<uint8_t>());
    case Kind::I16:
        return Value::Number(S.Get<int16_t>());
    case Kind::U16:
        return Value::Number(S.Get<uint16_t>());
    case Kind::I32:
        return Value::Number(S.Get<int32_t>());
    case Kind::U32:
        return Value::Number(S.Get<uint32_t>());
    case Kind::F32:
        return Value::Number(S.Get<float>());
    case Kind::Word:
    {
        auto N = S.Get<intptr_t>();
        Require(N >= -9007199254740991LL && N <= 9007199254740991LL, "IntPtr outside safe integer range");
        return Value::Number(static_cast<double>(N));
    }
    case Kind::F64:
        return Value::Number(S.Get<double>());
    case Kind::Ptr:
    {
        auto P = S.Get<void*>();
        return P ? F.Make<Pointer>(P, Library) : Value{};
    }
    default:
        throw std::logic_error("invalid FFI return type");
    }
}

Factory& GetFactory(Vm& Machine);
} // namespace Feather::Foreign::Detail
