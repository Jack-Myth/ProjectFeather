#include <Feather/Export.h>
#include <cstdint>
#include <cstring>
#include <thread>

#define EXPORT extern "C" FEATHER_NATIVE_EXPORT

EXPORT double Mixed(int8_t A, float B, int16_t C, double D, uint32_t E)
{
    return A + B + C + D + E;
}

EXPORT double ScalarWidths(int8_t A, uint8_t B, int16_t C, uint16_t D, int32_t E, uint32_t F, intptr_t G)
{
    return double(A) + B + C + D + E + F + double(G);
}

EXPORT int32_t Utf8Size(const char* Text)
{
    return Text ? int32_t(std::strlen(Text)) : -1;
}

EXPORT intptr_t WordResult(int32_t Valid)
{
    return Valid ? 7 : INTPTR_MAX;
}

EXPORT void WordCell(intptr_t* Cell, int32_t Valid)
{
    *Cell = Valid ? 123 : INTPTR_MAX;
}

EXPORT void KeepAddress(void** Cell)
{
    (void)Cell;
}

EXPORT int32_t InvokeMixed(double (*Callback)(double, int16_t, float, uint8_t, int32_t))
{
    return Callback(1.5, -7, 2.25f, 234, 5) == 235.75;
}

EXPORT int32_t Update(uint32_t* A, uint32_t* B)
{
    *A += 3;
    return A == B ? static_cast<int32_t>(*B) : -1;
}

EXPORT void Fill(uint8_t* A, uint8_t* B)
{
    A[0] = 123;
    B[1] = A == B ? 255 : 0;
}

EXPORT int Strings(const char* A, const char16_t* B)
{
    return std::strcmp(A, "\xe9\x9b\xaa\xf0\x9f\x98\x80") == 0 && B[0] == 0x96ea && B[1] == 0xd83d && B[2] == 0xde00 &&
           B[3] == 0;
}

EXPORT int32_t InvokeCallback(int32_t (*Callback)(int32_t), int32_t Worker)
{
    int32_t Result = 0;
    if (Worker)
    {
        std::thread Thread([&] { Result = Callback(4); });
        Thread.join();
    }
    else
        Result = Callback(4);
    return Result;
}

EXPORT int32_t SumNine(int32_t A, int32_t B, int32_t C, int32_t D, int32_t E, int32_t F, int32_t G, int32_t H,
                       int32_t I)
{
    return A + B + C + D + E + F + G + H + I;
}

EXPORT int32_t InvokeNested(int32_t (*Callback)(int32_t), int32_t Depth)
{
    return Depth == 0 ? 50 : Callback(Depth - 1) + Depth;
}

static int32_t (*SavedCallback)(int32_t);

EXPORT void SaveCallback(int32_t (*Callback)(int32_t))
{
    SavedCallback = Callback;
}

EXPORT int32_t RunSaved()
{
    return SavedCallback(7);
}

EXPORT float InvokeFloat(float (*Callback)(float))
{
    return Callback(2.5f);
}

EXPORT int32_t InvokeReference(int32_t (*Callback)(int32_t*, int32_t*))
{
    int32_t N = 10;
    auto Result = Callback(&N, &N);
    return N == Result ? N : -1;
}

EXPORT void StoreAddress(void** Destination, void* Address)
{
    *Destination = Address;
}

EXPORT void AddBytes(uint8_t* Data, uint32_t Length, uint8_t Delta)
{
    for (uint32_t I = 0; I < Length; ++I)
        Data[I] += Delta;
}

EXPORT int32_t ReadAfterCallback(const uint8_t* Data, int32_t (*Callback)(int32_t))
{
    const auto Result = Callback(Data[0]);
    return Result + Data[0] + Data[1];
}

EXPORT int32_t Utf16Len(const char16_t* Text)
{
    int32_t Length = 0;
    while (Text && Text[Length] != 0)
        ++Length;
    return Length;
}

EXPORT int32_t Enumerate(int32_t (*Callback)(void*, uint32_t, intptr_t), uint32_t Flags, intptr_t Data, void* Reserved)
{
    return Callback(Reserved, Flags, Data) == 0 ? 1 : 0;
}

EXPORT uint32_t CurrentProcessId()
{
    return 4242;
}

static int FakeProcessHandle = 1;

EXPORT void* CurrentProcess()
{
    return &FakeProcessHandle;
}

EXPORT int32_t ExitCode(void* Handle, uint32_t* Code)
{
    if (Handle != &FakeProcessHandle || !Code)
        return 0;
    *Code = 259;
    return 1;
}
