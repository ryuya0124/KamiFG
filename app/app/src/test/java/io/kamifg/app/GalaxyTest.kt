package io.kamifg.app

import org.junit.Assert.*
import org.junit.Test

class GalaxyTest {
    @Test fun presetOverridesManualLock() {
        val initial = Conf(enabled = false, refreshHz = 90, engine = Conf.Engine.GPU, interp = false,
            mode = Conf.Mode.MULTIPLIER, targetFps = 60, quality = Conf.Quality.PERFORMANCE,
            npuPerf = Conf.NpuPerf.BURST, hudProtect = false, sceneCut = false,
            frameRateVote = false, displayTiming = false, hdr = true)
        val preset = PRESETS.first()
        assertEquals("Galaxy LTPO 120（ARR 省電力）", preset.ja)
        assertEquals(Conf(enabled = false, hdr = true), preset.apply(initial, 144))
    }

    @Test fun m08PresetOverridesPanelLockAndPreservesUnrelatedOptions() {
        val initial = Conf(enabled = false, refreshHz = 144, engine = Conf.Engine.NPU, interp = false,
            mode = Conf.Mode.AUTO, targetFps = 60, quality = Conf.Quality.PERFORMANCE,
            npuPerf = Conf.NpuPerf.BURST, hudProtect = false, sceneCut = false,
            frameRateVote = false, displayTiming = false, hdr = true)
        assertEquals("galaxy120", PRESETS.first().id)
        val preset = PRESETS[1]
        assertEquals("m08_gpu120", preset.id)
        assertEquals("arrows M08 / GPU 120（省電力）", preset.ja)
        assertEquals("arrows M08 / GPU 120 (power saving)", preset.en)
        val expected = Conf(enabled = false, hdr = true, engine = Conf.Engine.GPU, npuPerf = Conf.NpuPerf.BURST)
        assertEquals(expected, preset.apply(initial, 144))
        assertEquals(expected, Conf.parse(preset.apply(initial, 144).serialize("設定")))
    }

    @Test fun gpuOnlyStatusRequiresNonQualcommSocAndMissingNode() {
        val m08 = mapOf("manufacturer" to "Mediatek", "model" to "MT6897", "board" to "mt6897",
            "fastrpc" to "absent", "models" to "0")
        val status = Status.galaxyStatus(m08).toMap()
        assertEquals("GPU 専用（非 Qualcomm SoC）", status["NPU ランタイム"])
        assertEquals("対象外 (GPU)", status["NPU モデル"])
        assertEquals(status, Status.galaxyStatus(m08 - "manufacturer").toMap())
        for (manufacturer in listOf("QTI", "QCOM", "Qualcomm", "", "unknown")) {
            val values = mapOf("manufacturer" to manufacturer, "model" to "SM8850", "fastrpc" to "absent")
            assertTrue(Status.galaxyStatus(values).toMap().getValue("NPU ランタイム").startsWith("未展開"))
        }
        val present = m08 + mapOf("fastrpc" to "crw-rw-rw-", "runtime" to "1", "models" to "2")
        val installed = Status.galaxyStatus(present).toMap()
        assertEquals("/data/adb/kamifg/runtime", installed["NPU ランタイム"])
        assertEquals("2", installed["NPU モデル"])
    }

    @Test fun refreshSettingsRoundTrip() {
        for (hz in listOf(-1, 0, 60, 90, 120)) {
            val c = Conf(refreshHz = hz, panelMaxHz = 120)
            assertEquals(c, Conf.parse(c.serialize("設定")))
        }
        assertEquals(-1, Conf.parse("target_fps=90").refreshHz)
        assertEquals(0, Conf.parse("panel_max_hz=999").panelMaxHz)
    }

    @Test fun galaxyUpdateOrder() {
        assertTrue(Updater.newer("v1.8.0-galaxy.1", "1.7.0"))
        assertTrue(Updater.newer("v1.8.0-galaxy.10", "1.8.0-galaxy.2"))
        assertFalse(Updater.newer("v1.8.0-galaxy.1", "1.8.0-galaxy.1"))
    }
}
