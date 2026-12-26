#include <cassert>
#include "galaxy.h"

int main() {
    assert(fg_is_non_qcom_soc("Mediatek", "MT6897", "mt6897"));
    for (const char *name : {"MeDiAtEk", "MTK", "Samsung", "Google", "HiSilicon", "UNISOC",
                             "Spreadtrum", "Rockchip", "Amlogic"})
        assert(fg_is_non_qcom_soc(name, "", ""));
    for (const char *value : {"mt6897", "MT6897", "Exynos 2600", "s5e9945", "GS101", "Tensor G5", "Kirin9000"}) {
        assert(fg_is_non_qcom_soc("", value, ""));
        assert(fg_is_non_qcom_soc("", "", value));
    }
    assert(!fg_is_non_qcom_soc("QTI", "SM8850-AC", "canoe"));
    assert(!fg_is_non_qcom_soc("Qualcomm", "SM8750", "sun"));
    assert(!fg_is_non_qcom_soc("", "mt", "gsx"));
    assert(!fg_is_non_qcom_soc("", "", ""));

    assert(fg_htp_generation("SM8850-AC", "sun") == 81);
    assert(fg_htp_generation("SM8750", "") == 79);
    assert(fg_htp_generation("SM8650", "") == 75);
    assert(fg_htp_generation("SM8550", "") == 73);
    assert(fg_htp_generation("", "canoe") == 81);
    assert(fg_htp_generation("", "sun") == 79);
    assert(fg_htp_generation("", "pineapple") == 75);
    assert(fg_htp_generation("", "kalama") == 73);
    assert(fg_htp_generation("", "") == 0);

    FgConfig cfg;
    fg_config_defaults(&cfg);
    assert(cfg.refresh_hz == -1);
    assert(fg_desired_rate(cfg, 60, 120) == 120);
    cfg.mode = FG_MODE_AUTO;
    assert(fg_desired_rate(cfg, 60, 144) == 144);
    cfg.mode = FG_MODE_MULTIPLIER;
    assert(fg_desired_rate(cfg, 45.1, 120) == 90);
    assert(fg_desired_rate(cfg, 75, 120) == 120);

    assert(fg_power_saving(false, 0));
    assert(fg_power_saving(true, 12));
    assert(!fg_power_saving(true, 0));
    for (int requested : {FG_NPU_EFFICIENT, FG_NPU_BALANCED, FG_NPU_BURST}) {
        assert(fg_npu_profile(requested, 1, false) == requested);
        assert(fg_npu_profile(requested, 2, false) == FG_NPU_EFFICIENT);
        assert(fg_npu_profile(requested, 3, false) == FG_NPU_EFFICIENT);
        assert(fg_npu_profile(requested, 0, true) == FG_NPU_EFFICIENT);
        assert(fg_npu_profile(requested, 0, false) == requested);
    }

    assert(fg_image_count(3, 2, 0, 3) == 5);
    assert(fg_image_count(5, 2, 0, 3) == 5);
    assert(fg_image_count(7, 2, 4, 3) == 4);
    assert(fg_image_count(2, 2, 2, 4) == 2);
    assert(fg_image_count(UINT32_MAX, UINT32_MAX, 0, 4) == UINT32_MAX);
    for (uint32_t max = 2; max < 12; ++max)
        for (uint32_t requested = 1; requested <= 16; ++requested)
            for (int extra = -3; extra <= 6; ++extra) {
                uint32_t count = fg_image_count(requested, 2, max, extra);
                assert(count >= 2 && count <= max && count >= std::min(max, requested));
            }
}
