import com.android.build.api.variant.HostTestBuilder

plugins {
    id("com.android.application")
    id("org.jetbrains.kotlin.plugin.compose")
}

val irohEnabled = providers.gradleProperty("n2tIroh").orNull != "false"

android {
    namespace = "org.n2t.android"
    compileSdk {
        version = release(37) {
            minorApiLevel = 2
        }
    }
    ndkVersion = "28.2.13676358"
    buildFeatures {
        buildConfig = true
        compose = true
    }

    defaultConfig {
        applicationId = "org.n2t.android"
        manifestPlaceholders["appLabel"] = "n2t"
        minSdk = 28
        targetSdk = 36
        versionCode = providers.gradleProperty("n2tVersionCode").getOrElse("1")
            .toIntOrNull()?.takeIf { it in 1..2_100_000_000 }
            ?: throw GradleException("n2tVersionCode must be an integer in 1..2100000000")
        versionName = "0.1-alpha"
        testInstrumentationRunner = "androidx.test.runner.AndroidJUnitRunner"
        val header = rootProject.file("../protocol/n2t_proto.h").readText()
        val protocol = listOf("MAJOR", "MINOR").joinToString(".") {
            Regex("#define N2T_VERSION_$it ([0-9]+)").find(header)!!.groupValues[1]
        }
        buildConfigField("String", "NATIVE_PROTOCOL", "\"$protocol\"")
        buildConfigField("boolean", "IROH_ENABLED", irohEnabled.toString())
        ndk {
            abiFilters += "arm64-v8a"
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
            version = "3.22.1"
        }
    }

    buildTypes {
        debug {
            isMinifyEnabled = false
            if (providers.gradleProperty("n2tQa").orNull == "true") {
                applicationIdSuffix = ".qa"
                manifestPlaceholders["appLabel"] = "n2t QA"
            }
        }
    }
}

androidComponents {
    beforeVariants(selector().withBuildType("release")) {
        it.hostTests.getValue(HostTestBuilder.UNIT_TEST_TYPE).enable = true
    }
}

if (irohEnabled) {
    for (buildType in listOf("debug", "release")) {
        android.sourceSets.getByName(buildType).manifest.srcFile("src/iroh/AndroidManifest.xml")
    }
    val target = "aarch64-linux-android"
    val targetDir = layout.buildDirectory.dir("iroh/target")
    val jniLibs = layout.buildDirectory.dir("generated/iroh/jniLibs")
    val ndk = androidComponents.sdkComponents.ndkDirectory
    val buildIroh = tasks.register<Exec>("buildIroh") {
        val bin = ndk.get().dir("toolchains/llvm/prebuilt/linux-x86_64/bin")
        val clang = bin.file("${target}28-clang").asFile.absolutePath
        environment("CC_aarch64_linux_android", clang)
        environment("CXX_aarch64_linux_android", "$clang++")
        environment("AR_aarch64_linux_android", bin.file("llvm-ar").asFile.absolutePath)
        environment("CARGO_TARGET_AARCH64_LINUX_ANDROID_LINKER", clang)
        environment("CARGO_TARGET_AARCH64_LINUX_ANDROID_RUSTFLAGS", "-C link-arg=-Wl,-z,max-page-size=16384")
        workingDir(rootProject.file("../iroh"))
        commandLine("cargo", "build", "--locked", "--release", "--package", "n2t-iroh-android",
            "--target", target, "--target-dir", targetDir.get().asFile)
    }
    val stageIroh = tasks.register<Sync>("stageIroh") {
        dependsOn(buildIroh)
        from(targetDir.map { it.file("$target/release/libn2t_iroh.so") }) { into("arm64-v8a") }
        into(jniLibs)
    }
    android.sourceSets.getByName("main").jniLibs.directories.add(jniLibs.get().asFile.absolutePath)
    tasks.named("preBuild") { dependsOn(stageIroh) }
}

dependencies {
    val composeBom = platform("androidx.compose:compose-bom:2026.12.00")
    implementation(composeBom)
    implementation("androidx.activity:activity-compose:1.10.1")
    implementation("androidx.compose.ui:ui")
    implementation("androidx.compose.foundation:foundation")
    implementation("androidx.compose.animation:animation")
    implementation("androidx.compose.material3:material3")
    implementation("androidx.compose.material:material-icons-extended")
    implementation("androidx.core:core:1.20.0")
    implementation("com.github.mwiede:jsch:2.28.10")
    implementation("com.journeyapps:zxing-android-embedded:4.3.0")
    implementation("org.bouncycastle:bcprov-jdk18on:1.87")
    testImplementation("junit:junit:4.13.2")
    testImplementation("org.json:json:20261213")
    androidTestImplementation(composeBom)
    androidTestImplementation("androidx.test:runner:1.7.0")
    androidTestImplementation("androidx.test.ext:junit:1.3.0")
    androidTestImplementation("androidx.compose.ui:ui-test-junit4")
    debugImplementation("androidx.compose.ui:ui-test-manifest")
}
