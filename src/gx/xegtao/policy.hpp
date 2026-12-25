#pragma once

#include <cstdint>
#include <cstring>

namespace mp6::xegtao {

enum class Quality { Low = 0, Medium = 1, High = 2, Ultra = 3 };

// The PC build uses XeGTAO without a launch-time environment override. Android
// remains opt-in until its physical-device quality and cost gates are met.
#if defined(_WIN32) && !defined(__ANDROID__)
inline constexpr bool default_enabled = true;
#else
inline constexpr bool default_enabled = false;
#endif

inline bool requested(const char *overrideValue) {
    if (overrideValue && std::strcmp(overrideValue, "0") == 0) return false;
    if (overrideValue && std::strcmp(overrideValue, "1") == 0) return true;
    return default_enabled;
}

// Runtime policy. The reference path is High with two spatial denoise passes,
// at full resolution with R32 depth.
struct Policy {
    Quality quality = Quality::High;
    uint32_t denoisePasses = 2;
};

struct ParsedPolicy {
    Policy policy{};
    bool invalidQuality = false;
    bool invalidDenoise = false;
};

constexpr bool valid_policy(const Policy &policy) {
    return (policy.quality == Quality::Low || policy.quality == Quality::Medium ||
            policy.quality == Quality::High || policy.quality == Quality::Ultra) &&
           (policy.denoisePasses >= 1 && policy.denoisePasses <= 3);
}

// Parse supplied values without reading process state. Missing values preserve
// the reference policy; an invalid value falls back independently to its default.
inline ParsedPolicy parse_policy(const char *quality, const char *denoise) {
    ParsedPolicy result;
    if (quality) {
        if (std::strcmp(quality, "low") == 0) result.policy.quality = Quality::Low;
        else if (std::strcmp(quality, "medium") == 0) result.policy.quality = Quality::Medium;
        else if (std::strcmp(quality, "ultra") == 0) result.policy.quality = Quality::Ultra;
        else if (std::strcmp(quality, "high") != 0) result.invalidQuality = true;
    }
    if (denoise) {
        if (std::strcmp(denoise, "1") == 0) result.policy.denoisePasses = 1;
        else if (std::strcmp(denoise, "3") == 0) result.policy.denoisePasses = 3;
        else if (std::strcmp(denoise, "2") != 0) result.invalidDenoise = true;
    }
    return result;
}

constexpr const char *quality_name(Quality quality) {
    switch (quality) {
    case Quality::Low: return "Low";
    case Quality::Medium: return "Medium";
    case Quality::High: return "High";
    case Quality::Ultra: return "Ultra";
    }
    return "High";
}

constexpr const char *main_entry_point(Quality quality) {
    switch (quality) {
    case Quality::Low: return "CSGTAOLow";
    case Quality::Medium: return "CSGTAOMedium";
    case Quality::High: return "CSGTAOHigh";
    case Quality::Ultra: return "CSGTAOUltra";
    }
    return "CSGTAOHigh";
}

// The main stage writes texture zero. Every denoise stage swaps input/output;
// its last stage must still run for the upstream final visibility scaling.
constexpr uint32_t final_ao_index(const Policy &policy) {
    return policy.denoisePasses % 2;
}

} // namespace mp6::xegtao
