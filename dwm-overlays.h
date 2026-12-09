#pragma once

#include <cstddef>
#include <limits>

namespace dwmOverlays {

enum class State { Unavailable, Native, Composited };

struct FixedEdit {
    DWORD offset;
    const Byte* bytes;
    size_t size;
};

struct Edit {
    DWORD offset;
    std::vector<Byte> bytes;
};

struct Plan {
    DWORD imageSize{}, textRva{}, textSize{}, functionRva{};
    Digest nativeHash{}, compositedHash{};
    std::vector<Edit> edits;
    explicit operator bool() const noexcept { return !edits.empty(); }
};

#include "dwm-overlays-legacy.h"
#include "dwm-overlay-fingerprints.h"
#include "dwm-overlay-plan.h"

inline State inspect(HANDLE process, Module module, const Sha256& sha, const Plan& plan) {
    if (!plan || !module.address || module.size < plan.imageSize) return State::Unavailable;
    std::vector<Byte> text(plan.textSize);
    if (!readMemory(process, module.address + plan.textRva, text.data(), text.size()))
        return State::Unavailable;
    const auto digest = sha(text);
    if (digest == plan.nativeHash) return State::Native;
    if (digest == plan.compositedHash) return State::Composited;
    return State::Unavailable;
}

} // namespace dwmOverlays
