package org.purplish.app.stage

import android.graphics.SurfaceTexture
import android.opengl.EGL14
import android.opengl.EGLConfig
import android.opengl.EGLContext
import android.opengl.EGLDisplay
import android.opengl.EGLExt
import android.opengl.EGLSurface
import android.opengl.GLES11Ext
import android.opengl.GLES30.*
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.view.Surface
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicInteger

private const val TAG = "PurplishStage"

/** An OpenGL context whose textures Filament can use too: Filament's own is made from it. */
class SharedGl {
    val display: EGLDisplay = EGL14.eglGetDisplay(EGL14.EGL_DEFAULT_DISPLAY)
    private val config: EGLConfig
    val context: EGLContext

    init {
        val version = IntArray(2)
        check(EGL14.eglInitialize(display, version, 0, version, 1)) { "eglInitialize" }
        val found = arrayOfNulls<EGLConfig>(1)
        val n = IntArray(1)
        EGL14.eglChooseConfig(display, intArrayOf(EGL14.EGL_RENDERABLE_TYPE, EGLExt.EGL_OPENGL_ES3_BIT_KHR,
            EGL14.EGL_SURFACE_TYPE, EGL14.EGL_PBUFFER_BIT, EGL14.EGL_RED_SIZE, 8, EGL14.EGL_GREEN_SIZE, 8,
            EGL14.EGL_BLUE_SIZE, 8, EGL14.EGL_NONE), 0, found, 0, 1, n, 0)
        config = checkNotNull(found[0]) { "no EGL config" }
        context = make(EGL14.EGL_NO_CONTEXT)
    }

    private fun make(share: EGLContext): EGLContext {
        val c = EGL14.eglCreateContext(display, config, share,
            intArrayOf(EGL14.EGL_CONTEXT_CLIENT_VERSION, 3, EGL14.EGL_NONE), 0)
        check(c != null && c != EGL14.EGL_NO_CONTEXT) { "eglCreateContext 0x%x".format(EGL14.eglGetError()) }
        return c
    }

    /** A context of the calling thread's own, current on it, that shares its textures with [context]. */
    fun enter(): Pair<EGLContext, EGLSurface> {
        val c = make(context)
        val s = EGL14.eglCreatePbufferSurface(display, config,
            intArrayOf(EGL14.EGL_WIDTH, 1, EGL14.EGL_HEIGHT, 1, EGL14.EGL_NONE), 0)
        check(EGL14.eglMakeCurrent(display, s, s, c)) { "eglMakeCurrent 0x%x".format(EGL14.eglGetError()) }
        return c to s
    }

    fun leave(entered: Pair<EGLContext, EGLSurface>) {
        EGL14.eglMakeCurrent(display, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_SURFACE, EGL14.EGL_NO_CONTEXT)
        EGL14.eglDestroySurface(display, entered.second)
        EGL14.eglDestroyContext(display, entered.first)
    }

    fun release() = EGL14.eglDestroyContext(display, context)
}

/**
 * The guest's screen as textures for the 3D view. The core draws into [surface], at the guest's own size; a thread of its
 * own copies every picture into one of three textures, with mip levels, and says so. The core's drawing never waits for
 * the 3D view this way, whatever that is doing: the thread that draws there also paces the guest.
 *
 * @param shown called on the main thread after a new picture is there; [latest] is it.
 */
class GuestScreen(private val gl: SharedGl, val width: Int, val height: Int, private val shown: () -> Unit) {
    private val thread = HandlerThread("guest-screen").apply { start() }
    private val handler = Handler(thread.looper)
    private val main = Handler(Looper.getMainLooper())
    private val told = Runnable { shown() }
    private lateinit var from: SurfaceTexture
    lateinit var surface: Surface
        private set
    /** Three: the one shown, the one before it, which a frame still being drawn may use, and the one written. */
    val textures = IntArray(3)
    private val newest = AtomicInteger(-1)
    /** The texture with the newest picture, -1 before the first. */
    val latest: Int get() = newest.get()
    val levels = 32 - Integer.numberOfLeadingZeros(maxOf(width, height))
    @Volatile var copies = 0L
        private set

    // the thread's own
    private var entered: Pair<EGLContext, EGLSurface>? = null
    private val source = IntArray(1)
    private val target = IntArray(1)
    private var program = 0
    private var transformAt = 0
    private val transform = FloatArray(16)

    init {
        val ready = CountDownLatch(1)
        var failed: Throwable? = null
        handler.post {
            try { setUp() } catch (e: Throwable) { failed = e }
            ready.countDown()
        }
        ready.await()
        failed?.let { thread.quitSafely(); throw it }
    }

    private fun setUp() {
        entered = gl.enter()
        glGenTextures(1, source, 0)
        from = SurfaceTexture(source[0])
        from.setDefaultBufferSize(width, height)
        from.setOnFrameAvailableListener({ copy() }, handler)
        surface = Surface(from)
        glBindTexture(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, source[0])
        for ((name, value) in listOf(GL_TEXTURE_MIN_FILTER to GL_NEAREST, GL_TEXTURE_MAG_FILTER to GL_NEAREST))
            glTexParameteri(GLES11Ext.GL_TEXTURE_EXTERNAL_OES, name, value)

        glGenTextures(3, textures, 0)
        for (t in textures) {
            glBindTexture(GL_TEXTURE_2D, t)
            glTexStorage2D(GL_TEXTURE_2D, levels, GL_SRGB8_ALPHA8, width, height)
        }
        glGenFramebuffers(1, target, 0)
        glBindFramebuffer(GL_FRAMEBUFFER, target[0])
        program = program()
        glUseProgram(program)
        transformAt = glGetUniformLocation(program, "m")
        glViewport(0, 0, width, height)
        val e = glGetError()
        check(e == GL_NO_ERROR) { "guest screen: GL 0x%x".format(e) }
    }

    private fun copy() {
        if (entered == null) return
        from.updateTexImage()
        from.getTransformMatrix(transform)
        val to = (newest.get() + 1) % 3
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, textures[to], 0)
        glUniformMatrix4fv(transformAt, 1, false, transform, 0)
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4)
        glBindTexture(GL_TEXTURE_2D, textures[to])
        glGenerateMipmap(GL_TEXTURE_2D)
        // Another context reads it next: only once it is all there.
        val fence = glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0)
        glClientWaitSync(fence, GL_SYNC_FLUSH_COMMANDS_BIT, 100_000_000)
        glDeleteSync(fence)
        copies++
        newest.set(to)
        main.removeCallbacks(told)
        main.post(told)
    }

    /** The core must have let go of [surface], and Filament of the textures. */
    fun release() {
        handler.post {
            surface.release()
            from.release()
            glDeleteTextures(3, textures, 0)
            entered?.let(gl::leave)
            entered = null
        }
        thread.quitSafely()
        main.removeCallbacks(told)
    }

    private fun program(): Int {
        // The picture's first line goes to the texture's first line. The texture is an sRGB one, so that Filament reads
        // light from it: what is written to it has to be light too.
        val vs = """#version 300 es
            uniform mat4 m; out highp vec2 at;
            void main() {
                vec2 p = vec2(gl_VertexID & 1, gl_VertexID >> 1);
                at = (m * vec4(p.x, 1.0 - p.y, 0.0, 1.0)).xy;
                gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
            }"""
        val fs = """#version 300 es
            #extension GL_OES_EGL_image_external_essl3 : require
            precision highp float;
            uniform samplerExternalOES t; in highp vec2 at; out vec4 color;
            void main() {
                vec3 c = texture(t, at).rgb;
                color = vec4(mix(c / 12.92, pow((c + 0.055) / 1.055, vec3(2.4)), step(0.04045, c)), 1.0);
            }"""
        val p = glCreateProgram()
        for ((type, text) in listOf(GL_VERTEX_SHADER to vs, GL_FRAGMENT_SHADER to fs)) {
            val s = glCreateShader(type)
            glShaderSource(s, text)
            glCompileShader(s)
            val log = glGetShaderInfoLog(s)
            if (!log.isNullOrBlank()) Log.w(TAG, "guest screen shader: $log")
            glAttachShader(p, s)
            glDeleteShader(s)
        }
        glLinkProgram(p)
        val ok = IntArray(1)
        glGetProgramiv(p, GL_LINK_STATUS, ok, 0)
        check(ok[0] != 0) { "guest screen: ${glGetProgramInfoLog(p)}" }
        return p
    }
}
