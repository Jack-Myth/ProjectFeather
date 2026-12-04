#pragma once
#include <Feather/Aot.h>
#include "Format.h"

namespace Feather::Aot {
struct ImageLoader {
    static FEATHER_API std::shared_ptr<const NativeImage> Open(
        const FeatherAotHeader* Info, std::shared_ptr<void> Owner);
    static const FeatherAotModule& Descriptor(const NativeImage& Image) { return *Image.Descriptor; }
};
}
