package io.kamifg.app

import android.content.Context
import android.content.res.Configuration
import android.hardware.display.DisplayManager
import android.view.Display

/** システム言語が日本語の場合は日本語、それ以外は英語で表示する。 */
object I18n {
    fun isJa(c: Configuration): Boolean = !c.locales.isEmpty && c.locales[0].language == "ja"

    @Volatile var ja: Boolean = true
        private set

    fun update(c: Context) { ja = isJa(c.resources.configuration) }

    val gpuOnlyRuntime get() = tr("GPU 専用（非 Qualcomm SoC）", "GPU only (non-Qualcomm SoC)")
    val gpuOnlyModels get() = tr("対象外 (GPU)", "N/A (GPU)")
}

fun tr(ja: String, en: String): String = if (I18n.ja) ja else en

/** パネルの表示モードとシームレスに切り替えられる周波数をまとめる。 */
object RefreshRates {
    fun label(hz: Int): String = when (hz) {
        -1 -> tr("自動 (Galaxy ARR / LTPO 温存)", "Auto (preserve Galaxy ARR / LTPO)")
        0 -> tr("システム任せ", "System default")
        else -> tr("パネル固定 ($hz Hz)", "Lock panel ($hz Hz)")
    }

    fun read(c: Context): List<Int> {
        val dm = c.getSystemService(DisplayManager::class.java)
        val d: Display = dm.getDisplay(Display.DEFAULT_DISPLAY) ?: return listOf(60, 90, 120)
        val current = d.mode
        val rates = d.supportedModes.filter {
            it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight
        }.flatMap { m -> listOf(m.refreshRate) + m.alternativeRefreshRates.toList() }
            .map { Math.round(it) }.filter { it >= 30 }.toSortedSet()
        return if (rates.isEmpty()) listOf(60, 90, 120) else rates.toList()
    }

    fun max(c: Context): Int = read(c).maxOrNull() ?: 120
}
