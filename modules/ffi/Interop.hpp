#pragma once
#include <Feather/NativeModule.hpp>
#include "../../src/ForeignAbi.hpp"
#include <cmath>
#include <cstring>
#include <limits>

namespace Feather::Foreign::Detail {
constexpr NativeModuleGuid ModuleId{{0xb1,0x02,0x76,0x90,0x49,0x22,0x42,0xcd,
                              0xbd,0x43,0x93,0x47,0x74,0x9d,0xf1,0x60}};

inline void Require(bool Condition, const char* Message) {
    if (!Condition) throw std::invalid_argument(Message);
}

class Host : public NativeObject {
public:
    explicit Host(NativeObjectType& Type) : NativeObject(Type) {}
    ObjectType GetObjectType() const override { return ObjectType::Host; }
};

class Factory final : public NativeObjectType {
public:
    Factory(Vm& Machine) : NativeObjectType(Machine, ModuleId, "ForeignObject") {}
    std::unordered_map<Object*, std::unordered_map<std::string, RootHandle>> Callbacks;
    template<class T, class... Args> Value Make(Args&&... Input) {
        return Value::FromObject(CreateObject<T>(std::forward<Args>(Input)...));
    }
};

template<class T> T* As(const Value& V) {
    return V.GetType() == ValueType::Object ? dynamic_cast<T*>(V.AsObject()) : nullptr;
}

struct Pointer : Host {
    Pointer(NativeObjectType& Type, void* Address, std::shared_ptr<void> Library)
        : Host(Type), Address(Address), Library(std::move(Library)) {}
    virtual bool IsCallback() const { return false; }
    Value Owner;
    void* Address;
    std::shared_ptr<void> Library;
};
// The Windows x64 ABI uses little-endian, word-sized storage for narrow integer results.
struct alignas(8) Scalar {
    unsigned char Data[8]{};
    template<class T> void Put(T V) { std::memcpy(Data, &V, sizeof V); }
    template<class T> T Get() const { T V; std::memcpy(&V, Data, sizeof V); return V; }
};
template<class T> T Integer(double N) {
    Require(std::trunc(N) == N && N >= std::numeric_limits<T>::lowest() &&
            N <= std::numeric_limits<T>::max(), "FFI integer outside declared range");
    return static_cast<T>(N);
}
inline void* PointerAddress(const Value& V) {
    auto* P = As<Pointer>(V);
    Require(P || V.GetType() == ValueType::Null, "FFI expected a pointer or null");
    return P ? P->Address : nullptr;
}
inline void WriteScalar(Scalar& S, Kind K, const Value& V) {
    if (K == Kind::Ptr) {
        S.Put(PointerAddress(V));
        return;
    }
    Require(V.IsNumeric(), "FFI expected a number");
    double N = V.AsNumber();
    switch (K) {
    case Kind::I8: S.Put(Integer<int8_t>(N)); break;
    case Kind::U8: S.Put(Integer<uint8_t>(N)); break;
    case Kind::I16: S.Put(Integer<int16_t>(N)); break;
    case Kind::U16: S.Put(Integer<uint16_t>(N)); break;
    case Kind::I32: S.Put(Integer<int32_t>(N)); break;
    case Kind::U32: S.Put(Integer<uint32_t>(N)); break;
    case Kind::Word:
        Require(std::trunc(N) == N && std::abs(N) <= 9007199254740991.0, "IntPtr outside safe integer range");
        S.Put(static_cast<intptr_t>(N)); break;
    case Kind::F32:
        Require(!std::isfinite(N) || std::abs(N) <= std::numeric_limits<float>::max(), "Float32 overflow");
        S.Put(static_cast<float>(N)); break;
    case Kind::F64: S.Put(N); break;
    default: throw std::logic_error("invalid FFI scalar");
    }
}
inline Value ReadScalar(const Scalar& S, Kind K, Factory& F, const std::shared_ptr<void>& Library) {
    switch (K) {
    case Kind::Void: return {};
    case Kind::I8: return Value::Number(S.Get<int8_t>());
    case Kind::U8: return Value::Byte(S.Get<uint8_t>());
    case Kind::I16: return Value::Number(S.Get<int16_t>());
    case Kind::U16: return Value::Number(S.Get<uint16_t>());
    case Kind::I32: return Value::Number(S.Get<int32_t>());
    case Kind::U32: return Value::Number(S.Get<uint32_t>());
    case Kind::F32: return Value::Number(S.Get<float>());
    case Kind::Word: {
        auto N = S.Get<intptr_t>();
        Require(N >= -9007199254740991LL && N <= 9007199254740991LL, "IntPtr outside safe integer range");
        return Value::Number(static_cast<double>(N));
    }
    case Kind::F64: return Value::Number(S.Get<double>());
    case Kind::Ptr: {
        auto P = S.Get<void*>();
        return P ? F.Make<Pointer>(P, Library) : Value{};
    }
    default: throw std::logic_error("invalid FFI return type");
    }
}

inline constexpr std::pair<const char*, Kind> Scalars[] = {
        {"Int8",Kind::I8}, {"UInt8",Kind::U8}, {"Int16",Kind::I16}, {"UInt16",Kind::U16},
        {"Int32",Kind::I32}, {"UInt32",Kind::U32}, {"Float32",Kind::F32},
        {"Float64",Kind::F64}, {"Pointer",Kind::Ptr}, {"IntPtr",Kind::Word}
    };
Factory& GetFactory(Vm& Machine);
void AddInteropUtilities(NativeModuleBuilder& Module, Factory& F);
}
