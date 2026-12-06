#include <Feather/Export.h>
#include <cstdint>

#define EXPORT extern "C" FEATHER_NATIVE_EXPORT

EXPORT double MixStep(double acc, int32_t i, float scale, uint32_t mask) {
    return acc + (static_cast<uint32_t>(i) & mask) * scale;
}

EXPORT uint32_t TransformAndHash(uint8_t* data, uint32_t len, uint32_t seed) {
    uint32_t hash = seed;
    for (uint32_t i = 0; i < len; ++i) {
        data[i] = static_cast<uint8_t>(data[i] + i + (seed >> 8));
        hash = (hash ^ data[i]) * 16777619u;
    }
    return hash;
}

EXPORT int32_t AccumulateRecord(const char* tag, uint32_t* count, double* total) {
    uint32_t sum = 0;
    for (auto p = reinterpret_cast<const unsigned char*>(tag); *p; ++p) sum += *p;
    ++*count;
    *total += sum * 0.25;
    return static_cast<int32_t>(sum);
}

EXPORT int32_t RunCallbackLoop(int32_t (*cb)(int32_t, int32_t), int32_t count, int32_t seed) {
    for (int32_t i = 0; i < count; ++i) seed = cb(seed, i);
    return seed;
}
