// math 原生模块的随机数子集：基于 xoshiro256** 与 SplitMix64 播种实现 Random 静态接口与独立 RandomGenerator 实例。
#include <Feather/NativeModule.h>
#include <Feather/ByteBuffer.h>

#include <bit>
#include <cmath>
#include <cstdint>
#include <random>

namespace Feather
{
namespace
{
using T = NativeValueType;
using Word = std::uint64_t;

std::int64_t Integer(double N)
{
    if (!(std::abs(N) <= 9007199254740991.0) || N != std::trunc(N))
        throw std::invalid_argument("expected an exactly representable safe integer");
    return static_cast<std::int64_t>(N);
}

Word Entropy()
{
    std::random_device Source;
    return (Word(Source()) << 32) ^ Word(Source());
}

// xoshiro256** 伪随机数生成器状态，通过 SplitMix64 从 64 位种子展开初始化。
struct Generator
{
    Word State[4];

    explicit Generator(Word Seed)
    {
        Reset(Seed);
    }

    void Reset(Word Seed)
    {
        for (auto& Part : State)
        {
            Word Z = (Seed += 0x9e3779b97f4a7c15ULL);
            Z = (Z ^ (Z >> 30)) * 0xbf58476d1ce4e5b9ULL;
            Z = (Z ^ (Z >> 27)) * 0x94d049bb133111ebULL;
            Part = Z ^ (Z >> 31);
        }
    }

    Word Next()
    {
        Word Result = std::rotl(State[1] * 5, 7) * 9;
        Word Temp = State[1] << 17;
        State[2] ^= State[0];
        State[3] ^= State[1];
        State[1] ^= State[2];
        State[0] ^= State[3];
        State[2] ^= Temp;
        State[3] = std::rotl(State[3], 45);
        return Result;
    }

    double Float()
    {
        return static_cast<double>(Next() >> 11) * 0x1p-53;
    }

    Word Index(Word Count)
    {
        // 拒绝采样：剔除 64 位区间底部不完整的余数周期，消除取模偏差。
        Word Threshold = (Word(0) - Count) % Count;
        Word Sample;
        do
        {
            Sample = Next();
        } while (Sample < Threshold);
        return Sample % Count;
    }
};

ScriptObject& Array(const Value& V)
{
    if (!V.IsScriptObject() || !V.AsScriptObject()->IsArray())
        throw std::invalid_argument("expected an Array");
    return *V.AsScriptObject();
}

struct Random
{
};

NativeModuleGuid RandomModuleId{};

inline bool TrySafeInteger(double N, std::int64_t& Out) noexcept
{
    if (!(std::abs(N) <= 9007199254740991.0) || N != std::trunc(N))
        return false;
    Out = static_cast<std::int64_t>(N);
    return true;
}

inline Generator* StaticGenerator(Vm& Machine) noexcept
{
    try
    {
        auto& State = Machine.ModuleState(RandomModuleId);
        if (!State.has_value())
            State.emplace<Generator>(Entropy());
        return std::any_cast<Generator>(&State);
    }
    catch (...)
    {
        return nullptr;
    }
}

template <bool Static> inline Generator* ResolveGenerator(Vm& Machine, const VmValue* Args, std::size_t Count) noexcept
{
    if constexpr (Static)
        return StaticGenerator(Machine);
    else
        return Count >= 1 ? NativeClass<Generator>::FastGet(Args[0]) : nullptr;
}

template <bool Static> bool RawSeed(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base + 1 || !Args[Base].IsNumber())
        return false;
    std::int64_t Seed = 0;
    if (!TrySafeInteger(Args[Base].AsNumber(), Seed))
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    G->Reset(static_cast<Word>(Seed));
    Out = VmValue::Null();
    return true;
}

template <bool Static> bool RawNextFloat(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base)
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    Out = VmValue::FromNumber(G->Float());
    return true;
}

template <bool Static> bool RawRange(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base + 2 || !Args[Base].IsNumber() || !Args[Base + 1].IsNumber())
        return false;
    double Lo = Args[Base].AsNumber(), Hi = Args[Base + 1].AsNumber();
    if (!std::isfinite(Lo) || !std::isfinite(Hi) || Lo > Hi)
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    if (Lo == Hi)
    {
        Out = VmValue::FromNumber(Lo);
        return true;
    }
    double U = G->Float();
    double Result;
    if (Lo < 0 && Hi > 0)
    {
        volatile double Left = (1 - U) * Lo, Right = U * Hi;
        Result = Left + Right;
    }
    else
    {
        volatile double Step = U * (Hi - Lo);
        Result = Lo + Step;
    }
    Out = VmValue::FromNumber(Result < Hi ? Result : std::nextafter(Hi, Lo));
    return true;
}

template <bool Static> bool RawInt(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base + 2 || !Args[Base].IsNumber() || !Args[Base + 1].IsNumber())
        return false;
    std::int64_t Lo = 0, Hi = 0;
    if (!TrySafeInteger(Args[Base].AsNumber(), Lo) || !TrySafeInteger(Args[Base + 1].AsNumber(), Hi) || Lo > Hi)
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    Out = VmValue::FromNumber(static_cast<double>(Lo + static_cast<std::int64_t>(G->Index(Word(Hi - Lo) + 1))));
    return true;
}

template <bool Static> bool RawBool(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base && Count != Base + 1)
        return false;
    double P = 0.5;
    if (Count == Base + 1)
    {
        if (!Args[Base].IsNumber())
            return false;
        P = Args[Base].AsNumber();
        if (!(P >= 0 && P <= 1))
            return false;
    }
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    Out = VmValue::FromBool(G->Float() < P);
    return true;
}

template <bool Static> bool RawChoice(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base + 1 || !Args[Base].IsScriptObject())
        return false;
    auto* Items = Args[Base].AsScriptObject();
    if (!Items->IsArray() || Items->GetArrayLength() == 0)
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    Out = Items->GetArrayVmValue(static_cast<std::size_t>(G->Index(Items->GetArrayLength())));
    return true;
}

template <bool Static> bool RawShuffle(Vm& Machine, const VmValue* Args, std::size_t Count, VmValue& Out) noexcept
{
    constexpr std::size_t Base = Static ? 0 : 1;
    if (Count != Base + 1 || !Args[Base].IsScriptObject())
        return false;
    auto* Items = Args[Base].AsScriptObject();
    if (!Items->IsArray())
        return false;
    auto* G = ResolveGenerator<Static>(Machine, Args, Count);
    if (!G)
        return false;
    for (auto N = Items->GetArrayLength(); N > 1; --N)
    {
        auto J = static_cast<std::size_t>(G->Index(N));
        if (J != N - 1)
            Items->SwapArrayElements(J, N - 1);
    }
    Out = Args[Base];
    return true;
}
} // namespace

// 注册 Random（使用 VM 级模块状态）与 RandomGenerator（独立实例）的随机数生成方法。
void ExportRandom(NativeRegistry& Module)
{
    RandomModuleId = Module.Declaration().Id;
    auto Static = Module.Class<Random>("Random");
    auto Instances = Module.Class<Generator>("RandomGenerator");
    auto Key = Instances.Key;
    Static.StaticMethod(
        "Create", {Key.Id, {{"seed", T::Dynamic, Value{}}}},
        [Key](NativeCallFrame& F)
        {
            const auto& Seed = F.ArgumentOrDefault(0);
            if (!Seed.IsNumeric() && Seed.GetType() != ValueType::Null)
                return Value::Error("expected an integer seed");
            return Key.In(F.Machine()).New(Seed.IsNumeric() ? Word(Integer(Seed.AsNumber())) : Entropy());
        });

    NativeSignature SeedSignature{T::Void, {{"seed", T::Number}}};
    Static.StaticMethod(
        "Seed", NativeBinding(SeedSignature,
                              [Id = Module.Declaration().Id](NativeCallFrame& F)
                              {
                                  auto Seed = Word(Integer(F.Argument(0).AsNumber()));
                                  F.Machine().ModuleState(Id).emplace<Generator>(Seed);
                                  return Value{};
                              },
                              NativeCallMode::Replayable, &RawSeed<true>));
    Instances.Method(
        "Seed", SeedSignature,
        [Key](NativeCallFrame& F)
        {
            Key.In(F.Machine()).Get(F.Receiver()).Reset(Word(Integer(F.Argument(0).AsNumber())));
            return Value{};
        },
        NativeCallMode::Replayable, &RawSeed<false>);
    auto Bind = [&](const char* Name, NativeSignature Sig, Value (*Fn)(Generator&, NativeCallFrame&),
                    RawNativeEntry StaticRaw = nullptr, RawNativeEntry InstanceRaw = nullptr)
    {
        Static.StaticMethod(Name, NativeBinding(Sig,
                                                [Id = Module.Declaration().Id, Fn](NativeCallFrame& F)
                                                {
                                                    auto& State = F.Machine().ModuleState(Id);
                                                    if (!State.has_value())
                                                        State.emplace<Generator>(Entropy());
                                                    return Fn(std::any_cast<Generator&>(State), F);
                                                },
                                                StaticRaw ? NativeCallMode::Replayable : NativeCallMode::Framed,
                                                StaticRaw));
        Instances.Method(Name, Sig,
                         [Key, Fn](NativeCallFrame& F) { return Fn(Key.In(F.Machine()).Get(F.Receiver()), F); },
                         InstanceRaw ? NativeCallMode::Replayable : NativeCallMode::Framed, InstanceRaw);
    };
    Bind("NextFloat", {T::Number, {}}, [](Generator& G, NativeCallFrame&) { return Value::Number(G.Float()); },
         &RawNextFloat<true>, &RawNextFloat<false>);
    Bind("Range", {T::Number, {{"min", T::Number}, {"max", T::Number}}},
         [](Generator& G, NativeCallFrame& F)
         {
             double Lo = F.Argument(0).AsNumber(), Hi = F.Argument(1).AsNumber();
             if (!std::isfinite(Lo) || !std::isfinite(Hi) || Lo > Hi)
                 return Value::Error("invalid Range bounds");
             if (Lo == Hi)
                 return Value::Number(Lo);
             double U = G.Float();
             // 在支持 FMA（融合乘加）的平台上强制先对乘积舍入再相加，保证结果严格落在 [min, max) 内。
             double Result;
             if (Lo < 0 && Hi > 0)
             {
                 volatile double Left = (1 - U) * Lo, Right = U * Hi;
                 Result = Left + Right;
             }
             else
             {
                 volatile double Step = U * (Hi - Lo);
                 Result = Lo + Step;
             }
             return Value::Number(Result < Hi ? Result : std::nextafter(Hi, Lo));
         },
         &RawRange<true>, &RawRange<false>);
    Bind("Int", {T::Number, {{"min", T::Number}, {"max", T::Number}}},
         [](Generator& G, NativeCallFrame& F)
         {
             auto Lo = Integer(F.Argument(0).AsNumber()), Hi = Integer(F.Argument(1).AsNumber());
             if (Lo > Hi)
                 return Value::Error("invalid Int bounds");
             return Value::Number(static_cast<double>(Lo + static_cast<std::int64_t>(G.Index(Word(Hi - Lo) + 1))));
         },
         &RawInt<true>, &RawInt<false>);
    Bind("Bool", {T::Bool, {{"probability", T::Number, Value::Number(0.5)}}},
         [](Generator& G, NativeCallFrame& F)
         {
             double P = F.ArgumentOrDefault(0).AsNumber();
             if (!(P >= 0 && P <= 1))
                 return Value::Error("expected probability in [0,1]");
             return Value::Bool(G.Float() < P);
         },
         &RawBool<true>, &RawBool<false>);
    Bind("Choice", {T::Dynamic, {{"items", T::Array}}},
         [](Generator& G, NativeCallFrame& F)
         {
             auto& Items = Array(F.Argument(0));
             if (!Items.GetArrayLength())
                 return Value::Error("Choice requires a non-empty Array");
             return Items.GetArrayElement(static_cast<std::size_t>(G.Index(Items.GetArrayLength())));
         },
         &RawChoice<true>, &RawChoice<false>);
    Bind("Shuffle", {T::Array, {{"items", T::Array}}},
         [](Generator& G, NativeCallFrame& F)
         {
             auto& Items = Array(F.Argument(0));
             for (auto N = Items.GetArrayLength(); N > 1; --N)
             {
                 auto J = static_cast<std::size_t>(G.Index(N));
                 if (J != N - 1)
                     Items.SwapArrayElements(J, N - 1);
             }
             return F.Argument(0);
         },
         &RawShuffle<true>, &RawShuffle<false>);
    Bind("Bytes", {T::Buffer, {{"length", T::Number}}},
         [](Generator& G, NativeCallFrame& F)
         {
             auto N = Integer(F.Argument(0).AsNumber());
             if (N < 0 || Word(N) > std::string{}.max_size())
                 return Value::Error("invalid byte length");
             std::string Bytes(static_cast<std::size_t>(N), '\0');
             Word Bits = 0;
             for (std::size_t I = 0; I < Bytes.size(); ++I)
             {
                 if (I % 8 == 0)
                     Bits = G.Next();
                 Bytes[I] = static_cast<char>(Bits & 255);
                 Bits >>= 8;
             }
             return ByteBufferLibrary(F.Machine()).Create(std::move(Bytes));
         });
}
} // namespace Feather
