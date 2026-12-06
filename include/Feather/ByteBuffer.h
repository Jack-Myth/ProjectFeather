#pragma once
#include <Feather/Runtime.h>

namespace Feather {
class ByteBufferView;
struct ByteBufferStorage {
    char* Data;
    std::size_t Size;
    ByteBufferView* Owner;
};
// Fixed-size storage. Its data address stays valid for the lifetime of the buffer.
class FEATHER_API ByteBufferView : public NativeObject {
public:
    explicit ByteBufferView(NativeObjectType& Type) : NativeObject(Type) {}
    virtual const std::string& Data() const = 0;
    virtual std::span<char> WritableBytes() = 0;
    // Validate a fixed-size write and release any overwritten FFI pointer owners.
    std::span<char> WriteRange(std::size_t Offset, std::size_t Length);
    // Foreign pointer fields retain their owners until the bytes are overwritten.
    using RetainedFields = std::unordered_map<std::size_t, Value>;
    std::unique_ptr<RetainedFields> PointerFields;
};
// Shared fixed-size binary buffer used by stdio and optional Native modules.
// The VM must outlive this factory and its buffers.
class FEATHER_API ByteBufferLibrary final {
public:
    explicit ByteBufferLibrary(Vm& Machine);
    static const NativeTypeId& GetTypeId();
    Value Create(std::string Bytes) const;
private:
    NativeObjectType* Type = nullptr;
};
// The returned storage is valid while Input retains the buffer.
FEATHER_API const std::string* ByteBufferData(const Value& Input);
} // namespace Feather
