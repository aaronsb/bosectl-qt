#pragma once

#include <QMetaType>
#include <array>
#include <cstdint>
#include <optional>

// A read carries both values. On Apply an absent field means leave it alone.
struct NcOptions {
    std::optional<std::array<uint8_t, 3>> presets;
    std::optional<bool> remember;
};
Q_DECLARE_METATYPE(NcOptions)
