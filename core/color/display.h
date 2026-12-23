// SPDX-FileCopyrightText: 2026 SECURE CODE METADYNAMICS SL
// SPDX-License-Identifier: MIT
// The finished page (sRGB) to a display's colour space.
#pragma once
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace leyenda {

class DisplayTransform {
public:
    // From an RGB display profile (ICC bytes). Null and 'err' set when it cannot be used.
    static std::shared_ptr<const DisplayTransform> create(const uint8_t* icc, size_t size, std::string& err);
    ~DisplayTransform();
    DisplayTransform(const DisplayTransform&) = delete;
    DisplayTransform& operator=(const DisplayTransform&) = delete;

    // Opaque RGBA pixels (bytes R, G, B, A) in place; rows of 'stride' pixels; up to 'threads' threads for
    // large bitmaps. Thread-safe.
    void apply(uint32_t* px, int w, int h, int stride, int threads = 1) const;
    // Pixels of any opacity, premultiplied or straight.
    void applyAny(uint32_t* px, int w, int h, int stride, bool premultiplied) const;
    const std::string& name() const { return name_; }
    uint64_t hash() const { return hash_; }  // of the profile's bytes
    bool identity() const { return identity_; }

    static constexpr int kGrid = 33;

private:
    DisplayTransform() = default;
    void rows(uint32_t* px, int w, int h, int stride) const;
    bool buildTables(const uint8_t* icc, size_t size);
    std::unique_ptr<float[]> lut_;  // kGrid^3 RGB entries: the display's linear light, 0..65535 (beyond: out of gamut)
    std::unique_ptr<uint8_t[]> enc_;   // per channel, 65536 entries: linear light -> the display's 8-bit value
    uint16_t idx_[256] = {}, frac_[256] = {};  // a channel's cell and position in it (0..256)
    std::string name_;
    uint64_t hash_ = 0;
    bool identity_ = false;
};

}  // namespace leyenda
