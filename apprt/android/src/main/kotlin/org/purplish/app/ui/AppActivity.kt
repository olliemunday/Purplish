package org.purplish.app.ui

import android.content.Intent
import android.content.pm.ActivityInfo
import android.graphics.Color
import android.net.Uri
import android.os.Bundle
import android.view.KeyEvent
import androidx.activity.ComponentActivity
import androidx.activity.SystemBarStyle
import androidx.activity.compose.BackHandler
import androidx.activity.compose.rememberLauncherForActivityResult
import androidx.activity.compose.setContent
import androidx.activity.enableEdgeToEdge
import androidx.activity.result.contract.ActivityResultContracts
import androidx.activity.viewModels
import androidx.compose.foundation.isSystemInDarkTheme
import androidx.compose.foundation.layout.Column
import androidx.compose.foundation.layout.fillMaxSize
import androidx.compose.material3.AlertDialog
import androidx.compose.material3.Text
import androidx.compose.material3.TextButton
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.runtime.setValue
import androidx.compose.ui.Alignment
import androidx.compose.ui.Modifier
import androidx.compose.ui.viewinterop.AndroidView
import androidx.core.content.IntentCompat
import androidx.core.view.isVisible

/** The app. Its screens are Compose; what runs and what is on the phone live in other processes. */
class AppActivity : ComponentActivity() {
    private val model: AppModel by viewModels()

    override fun onCreate(saved: Bundle?) {
        super.onCreate(saved)
        if (saved == null) opened(intent)
        setContent { App() }
    }

    override fun onNewIntent(intent: Intent) {
        super.onNewIntent(intent)
        opened(intent)
    }

    /** "Open with" and "Share" from another app. */
    private fun opened(intent: Intent) {
        val uri = when (intent.action) {
            Intent.ACTION_VIEW -> intent.data
            Intent.ACTION_SEND -> IntentCompat.getParcelableExtra(intent, Intent.EXTRA_STREAM, Uri::class.java)
            else -> null
        }
        if (uri != null) model.open(uri)
    }

    @Composable
    private fun App() {
        val phone = model.route.startsWith("phone:")
        val stage = if (model.welcomed && !model.stageFailed) rememberStage(model) else null
        val onStage = phone || stage != null && (model.route == "list" || model.route == "job" && model.restoring != null)
        val dark = isSystemInDarkTheme() || onStage   // around the phone it is always dark
        // A phone stays upright there, so that tilting it turns iOS (by the sensors) and not Android's window.
        LaunchedEffect(onStage) {
            requestedOrientation = if (onStage && resources.configuration.smallestScreenWidthDp < 600)
                ActivityInfo.SCREEN_ORIENTATION_PORTRAIT else ActivityInfo.SCREEN_ORIENTATION_UNSPECIFIED
        }
        DisposableEffect(dark) {
            val bars = SystemBarStyle.auto(Color.TRANSPARENT, Color.TRANSPARENT) { dark }
            enableEdgeToEdge(bars, bars)
            window.isNavigationBarContrastEnforced = false   // the app's own background is behind the buttons
            onDispose {}
        }
        // One request at a time: what turns up while the person is being asked waits for the answer.
        var asking by rememberSaveable { mutableStateOf(false) }
        val permissions = rememberLauncherForActivityResult(ActivityResultContracts.RequestMultiplePermissions()) {
            asking = false
            model.answered(it.keys)
        }
        LaunchedEffect(model.ask, asking) {
            if (!asking && model.ask.isNotEmpty()) {
                asking = true
                permissions.launch(model.ask.toTypedArray())
                model.asked()
            }
        }
        PurplishTheme(dark) {
            if (!model.welcomed) {
                Welcome(model)
                return@PurplishTheme
            }
            val states = rememberSaveableStateHolder()
            val route = model.route
            BackHandler(model.stack.size > 1 && !phone) { model.pop() }
            if (stage != null) AndroidView({ stage }, Modifier.fillMaxSize(), update = {
                it.isVisible = !phone || model.display != "adaptive"   // iOS's screen alone has a view of its own
            })
            states.SaveableStateProvider(route) {
                val arg = route.substringAfter(':', "")
                when (route.substringBefore(':')) {
                    "add" -> AddScreen(model, arg)
                    "file" -> FileScreen(model, android.net.Uri.parse(arg))
                    "job" -> {
                        val ios = model.restoring
                        val job = model.job
                        if (stage != null && ios != null) RestoreScreen(model, stage, ios)
                        // Ended while nobody looked: back to the devices, unless it never said what it was for.
                        else if (stage != null && model.runningId.isEmpty() && job.exists && !job.active &&
                            model.catalog?.find(job.device) != null) LaunchedEffect(Unit) { model.leaveJob() }
                        else JobScreen(model)
                    }
                    "manage" -> ManageScreen(model, arg)
                    "phone" -> PhoneScreen(model, arg, stage)
                    "settings" -> SettingsScreen(model, arg)
                    "files" -> FilesScreen(model, arg)
                    else -> if (stage != null) Picker(model, stage) else ListScreen(model)
                }
            }
            if (!phone) model.notice?.let { n ->
                Confirm(n.title, n.text, "OK", {}, { model.notice = null }, destructive = false, no = "")
            }
            model.lowMemory?.let { LowMemoryDialog(model, it) }
            model.opened?.let { file ->
                val ios = model.catalog?.find(model.runningId)?.takeIf { model.phonePage is PhonePage.Live }
                if (ios != null) Confirm("Install ${file.name}?", "It goes into iOS ${ios.version} on ${ios.name}.", "Install",
                    { model.installOpened(file) }, { model.forgetOpened() }, destructive = false)
                else if (!phone && !file.told) Confirm("Start an iOS first", "${file.name} can be installed once an iOS runs. Start the one it should go into.",
                    "OK", {}, { file.told = true }, destructive = false, no = "")
            }
            model.conflict?.let {
                Confirm("Another iOS is running", "Only one iOS can run at a time. Shut the running one down first.",
                    "OK", {}, { model.conflict = null }, destructive = false, no = "")
            }
        }
    }

    override fun onStart() {
        super.onStart()
        model.core.setActive(true)
        model.front = true
        model.refresh()
    }

    override fun onStop() {
        model.releaseButtons()
        model.core.setActive(false)
        model.front = false
        model.stageWorks()
        super.onStop()
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (!hasFocus) model.releaseButtons()
        else if (model.route.startsWith("phone:")) hideBars(this, true)
    }

    override fun dispatchKeyEvent(e: KeyEvent): Boolean {
        val button = when (e.keyCode) {
            KeyEvent.KEYCODE_VOLUME_UP -> Core.VOLUME_UP
            KeyEvent.KEYCODE_VOLUME_DOWN -> Core.VOLUME_DOWN
            else -> return super.dispatchKeyEvent(e)
        }
        // A key that went down for the guest comes up for it too, whatever has covered the screen since.
        if (e.action == KeyEvent.ACTION_UP) {
            model.press(button, false)
            return model.keysToGuest || super.dispatchKeyEvent(e)
        }
        if (!model.keysToGuest) return super.dispatchKeyEvent(e)
        if (e.repeatCount == 0) model.press(button, true)
        return true
    }
}

@Composable
private fun LowMemoryDialog(model: AppModel, m: AppModel.LowMemory) {
    AlertDialog(model::refuseMemory, {
        Column(horizontalAlignment = Alignment.End) {
            TextButton({ model.acceptMemory(never = false) }) { Text("Continue") }
            TextButton({ model.acceptMemory(never = true) }) { Text("Continue, Don't Show Again") }
            TextButton(model::refuseMemory) { Text("Cancel") }
        }
    }, title = { Text((if (m.short) "Not Enough" else "Low") + " Memory for iOS ${m.version}") }, text = {
        Text((if (m.short) "It may start, but most apps will close or not open. "
              else "It will work, but it will be slow at times, and apps and games may freeze, close or not open. ") +
            "This is a known limit of devices with ${m.ram} GB of RAM or less and can't be fixed. " +
            "iOS ${m.best} and earlier run better on this device.")
    })
}
