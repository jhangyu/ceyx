allprojects {
    repositories {
        google()
        mavenCentral()
    }
}

val newBuildDir: Directory =
    rootProject.layout.buildDirectory
        .dir("../../build")
        .get()
rootProject.layout.buildDirectory.value(newBuildDir)

subprojects {
    val newSubprojectBuildDir: Directory = newBuildDir.dir(project.name)
    project.layout.buildDirectory.value(newSubprojectBuildDir)
}
subprojects {
    project.evaluationDependsOn(":app")
}

// Every Android module, including third-party plugins that declare none of
// these, builds with the SDK parts of gradle.properties.
val ceyxNdkVersion: String = providers.gradleProperty("ceyxNdkVersion").get()
val ceyxCompileSdk: Int = providers.gradleProperty("ceyxCompileSdk").get().toInt()
val ceyxBuildToolsVersion: String = providers.gradleProperty("ceyxBuildToolsVersion").get()
val ceyxCmakeVersion: String = providers.gradleProperty("ceyxCmakeVersion").get()
subprojects {
    // After the module's own build script: a plugin may set these itself (jni uses flutter.ndkVersion).
    // :app is already evaluated here by evaluationDependsOn and sets the same values itself.
    if (!state.executed) {
        afterEvaluate {
            extensions.findByType<com.android.build.gradle.BaseExtension>()?.let { android ->
                android.ndkVersion = ceyxNdkVersion
                android.compileSdkVersion(ceyxCompileSdk)
                android.buildToolsVersion = ceyxBuildToolsVersion
                // Only a module with a native build asks for a CMake version.
                if (android.externalNativeBuild.cmake.path != null) {
                    android.externalNativeBuild.cmake.version = ceyxCmakeVersion
                }
            }
        }
    }
}

tasks.register<Delete>("clean") {
    delete(rootProject.layout.buildDirectory)
}
