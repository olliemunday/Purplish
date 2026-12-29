package org.purplish.app.ui

import android.graphics.Color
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
import androidx.compose.runtime.Composable
import androidx.compose.runtime.DisposableEffect
import androidx.compose.runtime.LaunchedEffect
import androidx.compose.runtime.getValue
import androidx.compose.runtime.mutableStateOf
import androidx.compose.runtime.saveable.rememberSaveable
import androidx.compose.runtime.saveable.rememberSaveableStateHolder
import androidx.compose.runtime.setValue

/** The app. Its screens are Compose; what runs and what is on the phone live in other processes. */
class AppActivity : ComponentActivity() {
    private val model: AppModel by viewModels()

    override fun onCreate(saved: Bundle?) {
        super.onCreate(saved)
        setContent { App() }
    }

    @Composable
    private fun App() {
        val phone = model.route.startsWith("phone:")
        val dark = isSystemInDarkTheme() || phone   // around the phone it is always dark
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
            states.SaveableStateProvider(route) {
                val arg = route.substringAfter(':', "")
                when (route.substringBefore(':')) {
                    "add" -> AddScreen(model, arg)
                    "file" -> FileScreen(model, android.net.Uri.parse(arg))
                    "job" -> JobScreen(model)
                    "manage" -> ManageScreen(model, arg)
                    "phone" -> PhoneScreen(model, arg)
                    "settings" -> SettingsScreen(model, arg)
                    "files" -> FilesScreen(model, arg)
                    else -> ListScreen(model)
                }
            }
            if (!phone) model.notice?.let { n ->
                Confirm(n.title, n.text, "OK", {}, { model.notice = null }, destructive = false, no = "")
            }
            model.conflict?.let {
                Confirm("Another iOS is running", "Only one iOS can run at a time. Shut the running one down first.",
                    "Show It", { model.boot(model.runningId) }, { model.conflict = null }, destructive = false)
            }
        }
    }

    override fun onStart() {
        super.onStart()
        model.core.setActive(true)
        model.refresh()
    }

    override fun onStop() {
        model.releaseButtons()
        model.core.setActive(false)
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
