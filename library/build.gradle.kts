plugins {
    id("com.android.library")
    id("com.vanniktech.maven.publish")
}

android {
    namespace = "io.github.sagernet.libghostty"

    defaultConfig {
        consumerProguardFiles("consumer-rules.pro")
        ndk {
            abiFilters += listOf("arm64-v8a", "armeabi-v7a", "x86", "x86_64")
        }
        externalNativeBuild {
            cmake {
                arguments += "-DGHOSTTY_VT_DIR=${layout.buildDirectory.dir("ghostty-vt").get().asFile.absolutePath}"
            }
        }
    }

    externalNativeBuild {
        cmake {
            path = file("src/main/cpp/CMakeLists.txt")
        }
    }
}

dependencies {
    api("org.jetbrains.kotlinx:kotlinx-coroutines-core:1.10.2")
    api("androidx.annotation:annotation:1.9.1")
}

androidComponents.onVariants { variant ->
    val generateAbi = tasks.register<GhosttySessionAbi>("generate${variant.name.replaceFirstChar { it.uppercase() }}SessionAbi") {
        header.set(layout.projectDirectory.file("src/main/cpp/session_abi.h"))
    }
    variant.sources.kotlin?.addGeneratedSourceDirectory(generateAbi, GhosttySessionAbi::sources)
}

ghosttyNative(androidComponents.sdkComponents.ndkDirectory)

mavenPublishing {
    publishToMavenCentral()
    signAllPublications()
    pom {
        properties.set(mapOf("ghostty.commit" to ghosttyCommit(project)))
    }
}
