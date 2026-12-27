// 实现可变字节缓冲区（ByteBuffer）的宿主对象包装、成员方法分发及 VM 内置类型注册。
#include <Feather/ByteBuffer.h>

#include "BufferMembers.h"
#include "BuiltinMethod.h"
#include <algorithm>
#include <cstring>
#include <cmath>
#include <utility>

namespace Feather
{
// 获取可写字节区间，并在写入覆盖已记录的 FFI 指针字段时将其从追踪表中移除以防悬垂/损坏引用。
std::span<char> ByteBufferView::WriteRange(size_t Offset, size_t Length)
{
    auto Bytes = WritableBytes();
    if (Offset > Bytes.size() || Length > Bytes.size() - Offset)
        throw std::out_of_range("ByteBuffer write out of bounds");
    if (Length && PointerFields)
    {
        std::erase_if(*PointerFields, [&](const auto& Field)
                      { return Field.first < Offset + Length && Offset < Field.first + sizeof(void*); });
        if (PointerFields->empty())
            PointerFields.reset();
    }
    return Bytes.subspan(Offset, Length);
}

namespace BufferDetail
{
using BufferMembers::Op;
// 既有 VM 消息归档协议依赖此固定 GUID 与名称 "ByteBuffer"，不可随意变更。
constexpr NativeModuleGuid Guid{
    {0x2d, 0x33, 0xd7, 0x69, 0x4a, 0x83, 0x46, 0xc0, 0xb5, 0x87, 0x65, 0x72, 0x47, 0x4f, 0x1f, 0xd2}};
constexpr char MethodName[] = "ByteBuffer.Method";

// 校验数值是否为 [0, Limit] 范围内的有限非负整数。
bool Integer(const Value& Input, std::uint64_t& Result, std::uint64_t Limit)
{
    if (!Input.IsNumeric())
        return false;
    double Number = Input.AsNumber();
    if (!std::isfinite(Number) || Number < 0 || Number > static_cast<double>(Limit) || std::trunc(Number) != Number)
        return false;
    Result = static_cast<std::uint64_t>(Number);
    return true;
}

class BufferMethodType;

class ByteBuffer final : public ByteBufferView, public std::enable_shared_from_this<ByteBuffer>
{
public:
    ByteBuffer(NativeObjectType& Type, std::string Input, BufferMethodType* InputMethodType)
        : ByteBufferView(Type), Bytes(std::move(Input)), MethodType(InputMethodType),
          Storage{Bytes.data(), Bytes.size(), this}
    {
        if (!Bytes.empty())
            Type.GetVm().AdjustExternalMemory(static_cast<std::int64_t>(Bytes.size()));
    }

    ~ByteBuffer() override
    {
        if (!Bytes.empty() && GetNativeObjectType())
            GetNativeObjectType()->GetVm().AdjustExternalMemory(-static_cast<std::int64_t>(Bytes.size()));
    }

    ObjectType GetObjectType() const override
    {
        return ObjectType::Host;
    }

    const std::string& Data() const
    {
        return Bytes;
    }

    std::span<char> WritableBytes() override
    {
        return {Bytes.data(), Bytes.size()};
    }

    Value GetMember(const Value& Key) override;

private:
    std::string Bytes;
    BufferMethodType* MethodType = nullptr;

public:
    const ByteBufferStorage Storage;
};

class BufferMethod final : public TypedNativeCallable
{
public:
    BufferMethod(NativeObjectType& Type, std::shared_ptr<ByteBuffer> Owner, const BufferMembers::Method& Member)
        : TypedNativeCallable(Type), Owner(std::move(Owner)), Member(Member)
    {
    }

    bool Matches(const TypeDescriptor& T) const override
    {
        return MatchesBuiltin(Member, T);
    }

    Value Call(std::span<const Value> A) override
    {
        return BufferMembers::Invoke(*Owner, Member, A);
    }

private:
    std::shared_ptr<ByteBuffer> Owner;
    const BufferMembers::Method& Member;
};

class BufferMethodType final : public NativeObjectType
{
public:
    explicit BufferMethodType(Vm& Machine) : NativeObjectType(Machine, Guid, MethodName)
    {
    }

    std::shared_ptr<BufferMethod> Create(std::shared_ptr<ByteBuffer> Owner, const BufferMembers::Method& Member)
    {
        return CreateObject<BufferMethod>(std::move(Owner), Member);
    }
};

class ByteBufferType final : public NativeObjectType
{
public:
    ByteBufferType(Vm& Machine, BufferMethodType& MethodType)
        : NativeObjectType(Machine, Guid, ByteBufferLibrary::GetTypeId().Name), MethodType(MethodType)
    {
    }

    std::shared_ptr<ByteBuffer> Create(std::string Bytes)
    {
        return CreateObject<ByteBuffer>(std::move(Bytes), &MethodType);
    }

private:
    BufferMethodType& MethodType;
};

Value ByteBuffer::GetMember(const Value& Key)
{
    if (Key.GetType() != ValueType::String)
        return Value::Error("member name must be a string");
    if (Key.AsString() == "Length")
        return Value::Number(static_cast<double>(Bytes.size()));
    if (auto* Member = BufferMembers::Find(Key.AsString()))
        return Value::FromObject(MethodType->Create(shared_from_this(), *Member));
    return Value::Error("unknown ByteBuffer member");
}

} // namespace BufferDetail

const ByteBufferStorage* BufferMembers::Storage(NativeObject* Object)
{
    auto* Buffer = dynamic_cast<BufferDetail::ByteBuffer*>(Object);
    return Buffer ? &Buffer->Storage : nullptr;
}

// 执行 ByteBuffer 内置方法（ToString/Get/Set/Fill/CopyFrom/Slice）；长度参数为 -1 或省略时表示延伸至末尾。
Value BufferMembers::Invoke(ByteBufferView& Owner, const Method& Member, std::span<const Value> A)
{
    if (A.size() < Member.Required || A.size() > Member.Count)
        return Value::Error("wrong ByteBuffer argument count");
    const auto& Bytes = Owner.Data();
    auto Index = [&](size_t Arg, size_t Limit) -> size_t
    {
        if (Arg >= A.size())
            return 0;
        uint64_t Result;
        if (!BufferDetail::Integer(A[Arg], Result, Limit))
            throw std::invalid_argument("ByteBuffer integer out of range");
        return static_cast<size_t>(Result);
    };
    auto Length = [&](size_t Arg, size_t Available)
    {
        if (Arg >= A.size() || (A[Arg].IsNumeric() && A[Arg].AsNumber() == -1))
            return Available;
        return Index(Arg, Available);
    };
    try
    {
        size_t Offset = 0;
        switch (Member.Operation)
        {
        case Op::ToString:
            return Value::String(Bytes);
        case Op::Get:
        case Op::Set:
        {
            Offset = Index(0, Bytes.size());
            if (Offset == Bytes.size())
                return Value::Error("ByteBuffer index out of bounds");
            if (Member.Operation == Op::Get)
                return Value::Byte(static_cast<unsigned char>(Bytes[Offset]));
            auto Byte = static_cast<char>(Index(1, 255));
            Owner.WriteRange(Offset, 1)[0] = Byte;
            return {};
        }
        case Op::Slice:
            Offset = Index(0, Bytes.size());
            return ByteBufferLibrary(Owner.GetNativeObjectType()->GetVm())
                .Create(Bytes.substr(Offset, Length(1, Bytes.size() - Offset)));
        case Op::Fill:
        {
            auto Byte = static_cast<char>(Index(0, 255));
            Offset = Index(1, Bytes.size());
            std::ranges::fill(Owner.WriteRange(Offset, Length(2, Bytes.size() - Offset)), Byte);
            return {};
        }
        case Op::CopyFrom:
        {
            auto Source = ByteBufferData(A[0]);
            if (!Source)
                return Value::Error("CopyFrom expects a ByteBuffer");
            Offset = Index(1, Bytes.size());
            size_t Start = Index(2, Source->size());
            auto Count = Length(3, Source->size() - Start);
            auto Dest = Owner.WriteRange(Offset, Count);
            if (Count)
                std::memmove(Dest.data(), Source->data() + Start, Count);
            return {};
        }
        }
        return Value::Error("unknown ByteBuffer operation");
    }
    catch (const std::exception& E)
    {
        return Value::Error(E.what());
    }
}

const NativeTypeId& ByteBufferLibrary::GetTypeId()
{
    static const NativeTypeId Id{BufferDetail::Guid, "ByteBuffer"};
    return Id;
}

// 在 VM 中懒注册并缓存 ByteBuffer 及其绑定方法的 NativeObjectType。
ByteBufferLibrary::ByteBufferLibrary(Vm& Machine)
{
    if (Machine.BuiltinBufferType)
    {
        Type = Machine.BuiltinBufferType;
        return;
    }
    auto* Methods = Machine.FindNativeObjectType({BufferDetail::Guid, BufferDetail::MethodName});
    if (!Methods)
        Methods = &Machine.CreateNativeObjectType<BufferDetail::BufferMethodType>();
    auto* TypedMethods = dynamic_cast<BufferDetail::BufferMethodType*>(Methods);
    if (!TypedMethods)
        throw std::invalid_argument("ByteBuffer method type collision");
    Type = Machine.FindNativeObjectType(GetTypeId());
    if (!Type)
        Type = &Machine.CreateNativeObjectType<BufferDetail::ByteBufferType>(*TypedMethods);
    if (!dynamic_cast<BufferDetail::ByteBufferType*>(Type))
        throw std::invalid_argument("ByteBuffer type collision");
    Machine.BuiltinBufferType = Type;
}

Value ByteBufferLibrary::Create(std::string Bytes) const
{
    return Value::FromObject(static_cast<BufferDetail::ByteBufferType*>(Type)->Create(std::move(Bytes)));
}

const std::string* ByteBufferData(const Value& Input)
{
    if (Input.GetType() != ValueType::Object || Input.IsScriptObject())
        return nullptr;
    auto* Buffer = dynamic_cast<ByteBufferView*>(Input.AsObject());
    return Buffer ? &Buffer->Data() : nullptr;
}
} // namespace Feather
