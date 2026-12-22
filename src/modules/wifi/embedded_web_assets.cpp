#include "embedded_web_assets.h"
#include "embedded_web_assets.generated.h"

#include <cstring>

namespace EmbeddedWebAssets {

const char* fingerprint() {
    return kBundleFingerprint;
}

const Asset* find(const char* path) {
    if (!path) {
        return nullptr;
    }
    for (size_t i = 0; i < sizeof(kAssets) / sizeof(kAssets[0]); ++i) {
        if (std::strcmp(path, kAssets[i].path) == 0) {
            return &kAssets[i];
        }
    }
    return nullptr;
}

} // namespace EmbeddedWebAssets
