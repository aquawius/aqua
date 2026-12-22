import java.util.Properties

plugins {
    alias(libs.plugins.android.application)
    alias(libs.plugins.kotlin.compose)
}

// App 版本号单一来源：仓库根 CMakeLists.txt 的 AQUA_VERSION 字面量。
// CMake 侧不再生成 AQUA_ANDROID_VERSION / AQUA_ANDROID_VERSION_CODE 变量；
// Gradle 在这里直接读版本字面量并按同一算法派生 versionName / versionCode。
// rootProject = aqua_android；其上两级（aqua_android/../..）是仓库根。
val rootCmakeText = rootProject.projectDir.parentFile.parentFile
    .resolve("CMakeLists.txt").readText()
val aquaAndroidVersion: String =
    Regex("""set\(AQUA_VERSION\s+"(\d+\.\d+\.\d+)"\)""")
        .find(rootCmakeText)
        ?.groupValues?.get(1)
        ?: error("AQUA_VERSION literal not found in root CMakeLists.txt")
// versionCode：major*1_000_000 + minor*1_000 + patch（与根 CMake 派生算法一致；
// CMake 侧是 math(EXPR) 非字面量，正则不可读，故此处同规则重算，单一源仍是版本号）。
val aquaAndroidVersionCode: Int =
    aquaAndroidVersion.split('.').let { parts ->
        require(parts.size == 3) {
            "AQUA_ANDROID_VERSION '$aquaAndroidVersion' is not major.minor.patch"
        }
        val (maj, min, pat) = parts.map { it.toIntOrNull() ?: error("non-numeric '$it'") }
        require(min < 1000 && pat < 1000) { "minor/patch must be < 1000" }
        maj * 1_000_000 + min * 1_000 + pat
    }

// Release 签名：从 aqua_android/keystore.properties 读取（该文件不入 git）。
// 无该文件时回退到 debug 签名，保证 assembleRelease 在开发机上仍可用。
val keystoreProperties = Properties().apply {
    val f = rootProject.file("keystore.properties")
    if (f.exists()) f.inputStream().use { load(it) }
}
val hasReleaseKeystore = keystoreProperties.isNotEmpty()
// 半配置（文件存在但缺键）必须在**配置期显式失败**：否则下面的 `as String`
// 会在 null 上抛 ClassCastException，报错完全不可读；更糟的是这种文件会被当成
// "有正式签名"走进 release 分支（签名配置里全是 null）。
if (hasReleaseKeystore) {
    val required = listOf("storeFile", "storePassword", "keyAlias", "keyPassword")
    val missing = required.filter { keystoreProperties.getProperty(it).isNullOrBlank() }
    if (missing.isNotEmpty()) {
        error(
            "keystore.properties 缺少必需项: ${missing.joinToString()}；" +
                "需要 storeFile/storePassword/keyAlias/keyPassword 四项。删除该文件可回退 debug 签名。",
        )
    }
    val storeFile = rootProject.file(keystoreProperties.getProperty("storeFile"))
    if (!storeFile.isFile) {
        error("keystore.properties 的 storeFile 不存在: ${storeFile.absolutePath}")
    }
}

android {
    namespace = "com.aquawius.aqua"
    buildToolsVersion = "37.0.0"

    compileSdk {
        version = release(37) {
            minorApiLevel = 2
        }
    }

    defaultConfig {
        applicationId = "com.aquawius.aqua"
        // AAudio 在 API 26/27 有已知断流问题，业界事实标准 28 起可用。
        minSdk = 28
        targetSdk = 37
        versionCode = aquaAndroidVersionCode
        versionName = aquaAndroidVersion
        // libaqua 当前只有 arm64-v8a 产物；Compose 的 graphics-path 会为四个 ABI
        // 各带一个约 10 KB 的 .so。这里统一裁到 arm64，避免 APK 里出现永远
        // 不会被加载的 armeabi-v7a/x86/x86_64 副本。
        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    signingConfigs {
        if (hasReleaseKeystore) {
            create("release") {
                // 四项在上面的配置期校验里已确认非空且 storeFile 存在。
                storeFile = rootProject.file(keystoreProperties.getProperty("storeFile"))
                storePassword = keystoreProperties.getProperty("storePassword")
                keyAlias = keystoreProperties.getProperty("keyAlias")
                keyPassword = keystoreProperties.getProperty("keyPassword")
            }
        }
    }

    buildTypes {
        release {
            // R8 开启：裁剪未使用的 Compose/AndroidX/Kotlin 代码以显著减小 APK。
            // JNI 动态注册的类在 proguard-rules.pro 中 keep（FindClass 全名查找不受混淆影响）。
            isMinifyEnabled = true
            isShrinkResources = true
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro",
            )
            signingConfig = if (hasReleaseKeystore) {
                signingConfigs.getByName("release")
            } else {
                signingConfigs.getByName("debug") // 无正式签名时回退 debug，产物仍可安装
            }
        }
    }
    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_11
        targetCompatibility = JavaVersion.VERSION_11
    }
    buildFeatures {
        compose = true
    }
}

dependencies {
    implementation(platform(libs.androidx.compose.bom))
    implementation(libs.androidx.activity.compose)
    implementation(libs.androidx.compose.material.icons.core)
    implementation(libs.androidx.compose.material.icons.extended)
    implementation(libs.androidx.media)
    implementation(libs.androidx.compose.material3)
    implementation(libs.androidx.compose.ui)
    implementation(libs.androidx.compose.ui.graphics)
    implementation(libs.androidx.compose.ui.tooling.preview)
    implementation(libs.androidx.core.ktx)
    implementation(libs.androidx.lifecycle.runtime.ktx)
    implementation(libs.androidx.lifecycle.runtime.compose)
    debugImplementation(libs.androidx.compose.ui.tooling)
    testImplementation(libs.junit)
}
