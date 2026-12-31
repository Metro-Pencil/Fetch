/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.android")
}

android {
    namespace = "com.roomlogger.app"
    compileSdk = 34

    defaultConfig {
        applicationId = "com.roomlogger.app"
        minSdk = 24
        targetSdk = 34
        versionCode = 40002
        versionName = "4.0.2"
    }

    signingConfigs {
        create("release") {
            val envKsPath = System.getenv("ANDROID_KEYSTORE_PATH")
            val ksFile = if (!envKsPath.isNullOrBlank()) file(envKsPath) else file("roomlogger-release.jks")
            storeFile = ksFile
            storePassword = System.getenv("ANDROID_KEYSTORE_PASSWORD").takeIf { !it.isNullOrBlank() } ?: "roomlogger-release-key"
            keyAlias = System.getenv("ANDROID_KEY_ALIAS").takeIf { !it.isNullOrBlank() } ?: "roomlogger"
            keyPassword = System.getenv("ANDROID_KEY_PASSWORD").takeIf { !it.isNullOrBlank() } ?: "roomlogger-release-key"
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
        }
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName("release")
            proguardFiles(
                getDefaultProguardFile("proguard-android-optimize.txt"),
                "proguard-rules.pro"
            )
        }
    }

    compileOptions {
        sourceCompatibility = JavaVersion.VERSION_17
        targetCompatibility = JavaVersion.VERSION_17
    }

    kotlinOptions {
        jvmTarget = "17"
    }
}

dependencies {
    implementation("androidx.core:core-ktx:1.13.1")
    implementation("androidx.appcompat:appcompat:1.7.0")
    implementation("androidx.activity:activity-ktx:1.9.1")
}
