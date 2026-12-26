#pragma once

#include <algorithm>
#include <cmath>
#include <cstring>
#include <strings.h>

#include "config.h"

// 端末メーカーとは区別し、SoC の製造元・型番・ボード名のいずれかで判定する。
inline bool fg_is_non_qcom_soc(const char *manufacturer, const char *model, const char *board) {
    auto starts_with = [](const char *value, const char *prefix) {
        return strncasecmp(value, prefix, std::strlen(prefix)) == 0;
    };
    if (strcasecmp(manufacturer, "mtk") == 0) return true;
    for (const char *name : {"mediatek", "samsung", "google", "hisilicon", "unisoc",
                             "spreadtrum", "rockchip", "amlogic"})
        if (starts_with(manufacturer, name)) return true;
    for (const char *value : {model, board}) {
        if ((starts_with(value, "mt") || starts_with(value, "gs")) &&
            value[2] >= '0' && value[2] <= '9') return true;
        for (const char *prefix : {"exynos", "s5e", "tensor", "kirin"})
            if (starts_with(value, prefix)) return true;
    }
    return false;
}

inline int fg_htp_generation(const char *model, const char *board) {
    if (std::strstr(model, "SM8850")) return 81;
    if (std::strstr(model, "SM8750")) return 79;
    if (std::strstr(model, "SM8650")) return 75;
    if (std::strstr(model, "SM8550")) return 73;
    if (!std::strcmp(board, "canoe")) return 81;
    if (!std::strcmp(board, "sun")) return 79;
    if (!std::strcmp(board, "pineapple")) return 75;
    if (!std::strcmp(board, "kalama")) return 73;
    return 0;
}

// 瞬間的な LTPO の周波数で上限を決めると、60 Hz から昇格できない。
inline int fg_desired_rate(const FgConfig &cfg, double src, int panel_max) {
    if (cfg.mode == FG_MODE_AUTO) return panel_max;
    if (cfg.mode == FG_MODE_MULTIPLIER)
        return std::clamp((int)std::lround(src * cfg.multiplier), 0, panel_max);
    return std::min(cfg.target_fps, panel_max);
}

inline bool fg_power_saving(bool generating, int static_run) {
    return !generating || static_run >= 12;
}

inline int fg_npu_profile(int requested, int thermal, bool saving) {
    return saving || thermal >= 2 ? FG_NPU_EFFICIENT : requested;
}

// アプリが既に確保した余裕分を二重加算しない。上限 0 は Vulkan の「制限なし」。
inline uint32_t fg_image_count(uint32_t requested, uint32_t minimum, uint32_t maximum, int extra) {
    const uint64_t desired = (uint64_t)minimum + std::clamp(extra, 0, 4);
    const uint32_t limit = maximum ? maximum : UINT32_MAX;
    return (uint32_t)std::min<uint64_t>(limit, std::max<uint64_t>(requested, desired));
}
