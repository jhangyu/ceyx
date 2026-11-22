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

// Every Android module, including third-party plugins that declare no
// ndkVersion, builds native code with the app's NDK (gradle.properties).
val ceyxNdkVersion: String = providers.gradleProperty("ceyxNdkVersion").get()
subprojects {
    // After the module's own build script: a plugin may set ndkVersion itself (jni uses flutter.ndkVersion).
    // :app is already evaluated here by evaluationDependsOn and sets the same value itself.
    if (!state.executed) {
        afterEvaluate {
            extensions.findByType<com.android.build.gradle.BaseExtension>()?.ndkVersion = ceyxNdkVersion
        }
    }
}

tasks.register<Delete>("clean") {
    delete(rootProject.layout.buildDirectory)
}
