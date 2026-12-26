import java.util.Properties

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

val signingPath = providers.environmentVariable("KAMIFG_SIGNING_PROPERTIES").orNull?.takeIf { it.isNotBlank() }
val signingFile = signingPath?.let { rootProject.file("../").resolve(it) }
    ?: rootProject.file("../.signing/signing.properties")

android {
    namespace = "io.kamifg.app"
    compileSdk = 37

    defaultConfig {
        applicationId = "io.kamifg.app"
        minSdk = 31
        targetSdk = 36
        versionCode = 36
        versionName = "1.8.0-galaxy.2"
    }

    // 署名設定のない開発環境では未署名とし、明示した設定の不備はエラーにする。
    val releaseSigning = if (signingFile.exists() || signingPath != null) {
        check(signingFile.isFile && signingFile.canRead()) { "リリース署名設定を読み込めません" }
        val properties = Properties().apply { signingFile.reader().use { load(it) } }
        fun required(name: String) = properties.getProperty(name)?.takeIf { it.isNotBlank() }
            ?: error("リリース署名設定に $name がありません")

        signingConfigs.create("release") {
            storeFile = signingFile.parentFile.resolve(required("storeFile"))
            storePassword = required("storePassword")
            keyAlias = required("keyAlias")
            keyPassword = required("keyPassword")
            enableV2Signing = true
            enableV3Signing = true
        }
    } else null

    buildTypes {
        release {
            isDebuggable = false
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(getDefaultProguardFile("proguard-android-optimize.txt"))
            signingConfig = releaseSigning
        }
    }

    buildFeatures {
        compose = true
    }
}

dependencies {
    testImplementation("junit:junit:4.13.2")
    implementation(platform("androidx.compose:compose-bom:2026.11.01"))
    implementation("androidx.activity:activity-compose:1.12.4")
    implementation("androidx.lifecycle:lifecycle-runtime-compose:2.10.0")
    implementation("androidx.compose.material3:material3")
}
