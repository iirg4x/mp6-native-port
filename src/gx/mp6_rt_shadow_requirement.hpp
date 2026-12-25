#pragma once

#include <array>
#include <bit>
#include <cstdint>

#include "mp6_raytracing.h"

namespace mp6::rt {

class ShadowRequirements {
public:
    bool require(int camera, uint8_t required) noexcept {
        if (camera < 0 || camera >= 16) return false;
        m_requirements[camera] |= required;
        m_cameras |= std::uint32_t{1} << camera;
        return true;
    }

    // The camera's lighting ran for its current depth epoch: receivers drawn
    // after it cannot be ray traced in this frame.
    bool lit(int camera) const noexcept {
        return camera >= 0 && camera < 16 && (m_lit >> camera & 1u);
    }

    void epoch_begin(int camera) noexcept {
        if (camera >= 0 && camera < 16) m_lit &= ~(std::uint32_t{1} << camera);
    }

    uint8_t take(int camera) noexcept {
        if (camera < 0 || camera >= 16) return 0;
        m_lit |= std::uint32_t{1} << camera;
        const auto required = m_requirements[camera];
        m_requirements[camera] = 0;
        m_cameras &= ~(std::uint32_t{1} << camera);
        return required;
    }

    int pending_camera() const noexcept {
        return m_cameras ? std::countr_zero(m_cameras) : -1;
    }

    bool reject() noexcept {
        if (m_rejected) return false;
        m_rejected = true;
        return true;
    }

private:
    std::array<uint8_t, 16> m_requirements{};
    std::uint32_t m_cameras = 0;
    std::uint32_t m_lit = 0;
    bool m_rejected = false;
};

constexpr bool shadow_replacement_complete(int required, bool lighting, bool authoredProjector) noexcept {
    return !required || (lighting && (!(required & MP6_RT_STOCK_SHADOW_PROJECTOR) || authoredProjector));
}

} // namespace mp6::rt
