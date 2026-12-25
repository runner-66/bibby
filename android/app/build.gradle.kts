/*
 * SPDX-License-Identifier: MIT
 *
 * Copyright (c) 2026 runner-66
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */

plugins {
    id("com.android.application")
}

// The commit the app was built from, for the bench log. "dirty" when the tree had changes.
val gitHash: String = providers.exec {
    commandLine("git", "describe", "--always", "--dirty")
    isIgnoreExitValue = true
}.standardOutput.asText.map { it.trim().ifEmpty { "unknown" } }.getOrElse("unknown")

android {
    namespace = "app.bibby.bench"
    compileSdk = 37
    // The NDK CI installs and the one the library is tested with
    ndkVersion = "30.0.16248370"

    defaultConfig {
        applicationId = "app.bibby.bench"
        minSdk = 26
        targetSdk = 37
        // A release build passes the tag's version and the workflow's run number (.github/workflows/release.yml)
        versionCode = providers.gradleProperty("bibbyVersionCode").orNull?.toInt() ?: 1
        versionName = providers.gradleProperty("bibbyVersionName").orNull ?: "0.1"
        buildConfigField("String", "GIT", "\"$gitHash\"")
        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a", "x86_64", "x86")
        }
        // Test builds can carry an older engine tree as the "before" variant: -PbibbyBefore=<root of that tree>
        providers.gradleProperty("bibbyBefore").orNull?.let { root ->
            externalNativeBuild { cmake { arguments += "-DBIBBY_BEFORE_ROOT=$root" } }
        }
    }

    buildFeatures {
        buildConfig = true
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }

    // A keystore given in the environment signs release builds (the release workflow takes it from the
    // repository's secrets), so every published APK has the same signature and installs over the last one.
    val keystore = providers.environmentVariable("BIBBY_KEYSTORE").orNull
    signingConfigs {
        if (keystore != null) {
            create("release") {
                storeFile = file(keystore)
                storePassword = providers.environmentVariable("BIBBY_KEYSTORE_PASSWORD").orNull
                keyAlias = providers.environmentVariable("BIBBY_KEY_ALIAS").orNull
                keyPassword = providers.environmentVariable("BIBBY_KEY_PASSWORD").orNull
            }
        }
    }

    buildTypes {
        // The native code is built optimised in both, see src/main/cpp/CMakeLists.txt. Release is the one to
        // take numbers from. Without a keystore it is signed with the debug key, so it installs anyway.
        release {
            isMinifyEnabled = false
            signingConfig = signingConfigs.getByName(if (keystore != null) "release" else "debug")
        }
    }
}
