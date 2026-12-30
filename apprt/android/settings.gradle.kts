// The Android app (org.purplish.app) as one Gradle project. Run it through tools/android-app.sh, which keeps every
// output outside the repository. Nothing but the two repositories below is ever contacted.
pluginManagement {
    repositories {
        google { content { includeGroupByRegex("androidx(\\..*)?"); includeGroupByRegex("com\\.(android|google\\.testing)(\\..*)?") } }
        mavenCentral()
    }
}
dependencyResolutionManagement {
    repositoriesMode = RepositoriesMode.FAIL_ON_PROJECT_REPOS
    repositories {
        google { content { includeGroupByRegex("androidx(\\..*)?"); includeGroupByRegex("com\\.android(\\..*)?") } }
        mavenCentral()
    }
}
rootProject.name = "purplish"
