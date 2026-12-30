package org.purplish.app.stage

import android.content.Context
import android.graphics.Bitmap
import android.graphics.PointF
import android.graphics.RectF
import android.opengl.Matrix
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.Log
import android.view.Choreographer
import android.view.Display
import android.view.Surface
import android.view.SurfaceView
import com.google.android.filament.Camera
import com.google.android.filament.ColorGrading
import com.google.android.filament.Engine
import com.google.android.filament.EntityManager
import com.google.android.filament.Fence
import com.google.android.filament.Filament
import com.google.android.filament.IndirectLight
import com.google.android.filament.LightManager
import com.google.android.filament.Material
import com.google.android.filament.MaterialInstance
import com.google.android.filament.Renderer
import com.google.android.filament.Scene
import com.google.android.filament.SwapChain
import com.google.android.filament.Texture
import com.google.android.filament.TextureSampler
import com.google.android.filament.ToneMapper
import com.google.android.filament.View
import com.google.android.filament.Viewport
import com.google.android.filament.android.DisplayHelper
import com.google.android.filament.android.UiHelper
import com.google.android.filament.gltfio.AssetLoader
import com.google.android.filament.gltfio.FilamentAsset
import com.google.android.filament.gltfio.Gltfio
import com.google.android.filament.gltfio.ResourceLoader
import com.google.android.filament.gltfio.UbershaderProvider
import java.lang.ref.Reference
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.PI
import kotlin.math.hypot
import kotlin.math.tan

private const val TAG = "PurplishStage"

/**
 * The 3D stage: a device model with the guest's live screen on it. Everything here is the main thread's; what is drawn
 * goes to Filament's own thread. A frame is drawn only when something has changed: a new picture from the guest, a part
 * that moves, a finger that turns the phone.
 *
 * The camera sits at the origin and looks down -z. Places on the screen are pixels of the view, y down.
 */
class Stage(private val context: Context) : Choreographer.FrameCallback {
    /** PICKER: a row of phones to look through. RESTORE: iOS is being put on the phone, which floats in the middle and can
     *  be turned. FREE: turned and zoomed by hand. */
    enum class Mode { PICKER, RESTORE, PHONE, FREE }
    /** The phone moves a little by itself, and with the hand that holds this device. */
    private val floats: Boolean get() = mode == Mode.PICKER || mode == Mode.RESTORE

    companion object {
        const val FOV = 30.0
        init {
            Filament.init()
            Gltfio.init()
        }
    }

    private val gl = SharedGl()
    private val engine = Engine.Builder().backend(Engine.Backend.OPENGL).sharedContext(gl.context).build()
    private val renderer: Renderer = engine.createRenderer()
    private val scene: Scene = engine.createScene()
    private val view: View = engine.createView()
    private val cameraEntity = EntityManager.get().create()
    private val camera: Camera = engine.createCamera(cameraEntity)
    private val materials = UbershaderProvider(engine)
    private val loader = AssetLoader(engine, materials, EntityManager.get())
    private val resources = ResourceLoader(engine)
    private val lcdMaterial = material("lcd")
    private val glassMaterial = material("glass")
    private val glass: MaterialInstance = glassMaterial.createInstance()
    private val soft = Soft(engine, material("soft"))
    private val grading: ColorGrading
    private val light = EntityManager.get().create()
    private val studio: Texture
    private val sky: Texture
    private val indirect: IndirectLight
    private val black: Texture
    private val clamped = TextureSampler(TextureSampler.MinFilter.LINEAR_MIPMAP_LINEAR, TextureSampler.MagFilter.LINEAR,
        TextureSampler.WrapMode.CLAMP_TO_EDGE)

    init {
        val (ibl, sh) = cube("studio_ibl.ktx")
        studio = ibl
        sky = cube("studio_sky.ktx").first
        // As bright as in SceneKit for what mirrors it; what scatters it (white glass) would be past white here.
        val soft = FloatArray(27) { i -> (0..2).sumOf { checkNotNull(sh)[i / 3 * 3 + it].toDouble() }.toFloat() / 3 * 0.3f }
        indirect = IndirectLight.Builder().reflections(studio).irradiance(3, soft).intensity(2f).build(engine)
        scene.indirectLight = indirect
        LightManager.Builder(LightManager.Type.DIRECTIONAL).color(1f, 1f, 1f).intensity(1.8f)
            .direction(-0.479f, -0.496f, -0.725f).castShadows(false).build(engine, light)
        scene.addEntity(light)

        glass.setParameter("studio", sky, TextureSampler(TextureSampler.MinFilter.LINEAR, TextureSampler.MagFilter.LINEAR))
        glass.setParameter("strength", 1f)
        glass.setParameter("floor", 0.002f)
        black = Texture.Builder().width(1).height(1).levels(1).sampler(Texture.Sampler.SAMPLER_2D)
            .format(Texture.InternalFormat.RGBA8).build(engine)
        black.setImage(engine, 0, Texture.PixelBufferDescriptor(ByteBuffer.allocateDirect(4), Texture.Format.RGBA,
            Texture.Type.UBYTE))

        grading = ToneMapper.Linear().held { tone ->
            ColorGrading.Builder().held { it.toneMapper(tone).dimensions(64).format(ColorGrading.LutFormat.FLOAT).build(engine) }
        }
        view.colorGrading = grading
        view.antiAliasing = View.AntiAliasing.NONE   // it would blur the guest's text
        view.multiSampleAntiAliasingOptions = View.MultiSampleAntiAliasingOptions().apply { enabled = true; sampleCount = 4 }
        view.renderQuality = View.RenderQuality().apply { hdrColorBuffer = View.QualityLevel.MEDIUM }
        view.isShadowingEnabled = false
        view.scene = scene
        view.camera = camera
        camera.setExposure(1f)
        renderer.clearOptions = Renderer.ClearOptions().apply { clear = true; clearColor = doubleArrayOf(0.0, 0.0, 0.0, 1.0) }
    }

    /** Filament's builders and tone mappers free their native half when the garbage collector finds them unused, which it
     *  may while native code still works with it: these stay until [use] is done. */
    private inline fun <B : Any, T> B.held(use: (B) -> T): T = try { use(this) } finally { Reference.reachabilityFence(this) }

    private fun asset(name: String): ByteBuffer = context.assets.open(name).use {
        val b = it.readBytes()
        ByteBuffer.allocateDirect(b.size).order(ByteOrder.nativeOrder()).put(b).flip() as ByteBuffer
    }

    private fun material(name: String): Material {
        val b = asset("3d/$name.filamat")
        return Material.Builder().held { it.payload(b, b.remaining()).build(engine) }
    }

    /** A cube map from cmgen's KTX file, and the light from all around, which is written in it as text. */
    private fun cube(name: String): Pair<Texture, FloatArray?> {
        val b = asset("3d/$name").order(ByteOrder.LITTLE_ENDIAN)
        val size = b.getInt(36)
        val levels = b.getInt(56)
        val texts = b.getInt(60)
        check(b.getInt(28) == 0x8C3A && b.getInt(52) == 6) { "$name is not a cube of R11F_G11F_B10F" }
        val text = ByteArray(texts).also { b.position(64); b.get(it) }.decodeToString()
        val sh = Regex("sh\u0000([^\u0000]+)").find(text)?.groupValues?.get(1)?.trim()?.split(Regex("\\s+"))
            ?.map { it.toFloat() }?.toFloatArray()
        val t = Texture.Builder().width(size).height(size).levels(levels).sampler(Texture.Sampler.SAMPLER_CUBEMAP)
            .format(Texture.InternalFormat.R11F_G11F_B10F).build(engine)
        var at = 64 + texts
        for (level in 0 until levels) {
            val face = b.getInt(at)
            val side = maxOf(1, size shr level)
            at += 4
            b.position(at).limit(at + face * 6)
            t.setImage(engine, level, 0, 0, 0, side, side, 6, Texture.PixelBufferDescriptor(b.slice(),
                Texture.Format.RGB, Texture.Type.UINT_10F_11F_11F_REV))
            b.limit(b.capacity())
            at += face * 6
        }
        return t to sh
    }

    // ---- the window

    private val display = DisplayHelper(context)
    private var chain: SwapChain? = null
    private var width = 0
    private var height = 0
    private val window = UiHelper(UiHelper.ContextErrorPolicy.DONT_CHECK).apply {
        renderCallback = object : UiHelper.RendererCallback {
            override fun onNativeWindowChanged(surface: Surface) {
                chain?.let { engine.destroySwapChain(it) }
                chain = engine.createSwapChain(surface, swapChainFlags)
                onto = surface
                rate = 0f
                setRate()
                redraw()
            }
            override fun onDetachedFromSurface() {
                display.detach()
                onto = null
                chain?.let {
                    engine.destroySwapChain(it)
                    engine.flushAndWait()   // the surface goes when this returns
                }
                chain = null
            }
            override fun onResized(w: Int, h: Int) {
                width = w
                height = h
                view.viewport = Viewport(0, 0, w, h)
                camera.setProjection(FOV, w.toDouble() / h, 0.5, 400.0, Camera.Fov.VERTICAL)
                put(glide = false)
                redraw()
            }
        }
    }

    /** What the guest draws a second. A phone that stands still shows no more than that; one that is moved about has all
     *  that the display can do, as on the iPhone (setRate in Phone3D.swift). */
    var guestHz = 60
        set(v) {
            field = v
            setRate()
        }
    private var onto: Surface? = null
    private var rate = 0f
    private fun setRate() {
        val want = if (mode == Mode.PHONE) guestHz.toFloat() else 120f
        val s = onto ?: return
        if (want == rate || !s.isValid) return
        rate = want
        s.setFrameRate(want, Surface.FRAME_RATE_COMPATIBILITY_DEFAULT)
    }

    fun attach(to: SurfaceView, on: Display?) {
        window.attachTo(to)
        if (on != null) display.attach(renderer, on)
    }

    fun detach() = window.detach()

    // ---- models

    private val loaded = HashMap<String, PhoneModel>()

    /** A phone to show: its sizes, its model, and where its body goes, seen from the front. */
    data class Place(val spec: PhoneSpec, val model: String, val body: RectF)
    private class Slot(val place: Place, val phone: PhoneModel, val shift: Float) {
        var shown = false
    }
    private var middle: Slot? = null
    private var sides = emptyList<Slot>()
    private val phone: PhoneModel? get() = middle?.phone

    private fun load(name: String): PhoneModel = loaded.getOrPut(name) {
        val begun = SystemClock.elapsedRealtime()
        val a = checkNotNull(loader.createAsset(asset("3d/models/$name.glb"))) { "$name does not load" }
        resources.loadResources(a)
        resources.evictResourceData()
        a.releaseSourceData()
        val lcd = lcdMaterial.createInstance()
        lcd.setParameter("size", 0f, 0f)
        lcd.setParameter("lcd", 0f)
        lcd.setParameter("screen", black, clamped)
        prepare(a)
        PhoneModel(engine, name, a, lcd, glass).also {
            Log.i(TAG, "$name loaded in ${SystemClock.elapsedRealtime() - begun} ms")
        }
    }

    /** Has the graphics driver make the programs of new materials now, in its own time: a phone that comes into view with
     *  none waits for them, up to a second. */
    private val prepared = HashSet<Long>()
    private var preparing = 0
    private val main = Handler(Looper.getMainLooper())
    private fun prepare(a: FilamentAsset) {
        for (m in a.instance.materialInstances.map { it.material } + lcdMaterial + glassMaterial) if (prepared.add(m.nativeObject)) {
            preparing++
            m.compile(if (seenOne) Material.CompilerPriorityQueue.LOW else Material.CompilerPriorityQueue.HIGH,
                Material.UserVariantFilterBit.DIRECTIONAL_LIGHTING, main) {
                preparing--
                redraw()
            }
        }
    }

    /**
     * What is on the stage: [place] in the middle and, in the picker, its neighbours. moved: the person has gone to the
     * one on the left (-1) or right (1), so all that is seen stays where it is, and then moves on to its new place.
     */
    fun show(mode: Mode, place: Place, left: Place?, right: Place?, moved: Int = 0) {
        val same = middle?.place == place && mode == this.mode && sides.map { it.place } == listOfNotNull(left, right)
        if (same && placed) return
        val glide = placed && mode != this.mode
        if (glide && mode != Mode.FREE) {
            held = false
            zoom = 1f
            straighten(0.7f)
        }
        val old = (sides + listOfNotNull(middle)).toList()
        if (middle?.place?.model != place.model) phone?.lcd?.let(::dark)
        val shift = sides.firstOrNull { (it.shift > 0) == (moved > 0) }?.shift ?: 0f
        this.mode = mode
        setRate()
        target.set(place.body)
        val m = Slot(place, load(place.model), 0f)
        middle = m
        sides = listOfNotNull(left?.let { side(m, it, -1) }, right?.let { side(m, it, 1) })
        val now = sides + m
        for (o in old) if (o.shown && now.none { it.phone === o.phone }) scene.removeEntities(o.phone.asset.entities)
        for (n in now) n.shown = old.any { it.phone === n.phone && it.shown }
        // The same few again and again while the person looks through them; the others are quickly read again.
        if (loaded.size > 8) for (gone in loaded.values.filter { l -> now.none { it.phone === l } }) {
            loaded.remove(gone.name)
            loader.destroyAsset(gone.asset)
            engine.destroyMaterialInstance(gone.lcd)
        }
        m.phone.mute?.travel?.set(if (silent) 1f else 0f)
        if (moved != 0 && shift != 0f) {
            slide.set(slide.value + shift)
            startOfSwipe += shift
            if (!swiping) rest()
        } else if (mode != Mode.PICKER) slide.go(0f, 0.4f)
        sway()
        showPicture()
        put(glide)
        redraw()
    }

    /** On a phone the neighbours stand so far away that none is seen while the row is at rest. */
    private fun side(m: Slot, p: Place, way: Int): Slot {
        val w = m.place.body.width()
        val gap = maxOf(0.1f * w, if (width < 600 * dp) (width - w) / 2 + 8 * dp else 0f)
        return Slot(p, load(p.model), way * ((w + p.body.width()) / 2 + gap))
    }

    // ---- the picker's row

    private val dp: Float get() = context.resources.displayMetrics.density   // a foldable can have two
    private val slide = Tween(0f)     // pixels, of the whole row
    private var swiping = false
    private var startOfSwipe = 0f
    val hasSides: Boolean get() = mode == Mode.PICKER && sides.isNotEmpty()

    fun swipeBegins() {
        swiping = true
        startOfSwipe = slide.value
        slide.set(slide.value)
        idle.go(0f, 0.2f)
    }

    /** The row follows the finger, dx pixels from where it began. Which neighbour is nearest by then: -1, 0 or 1. */
    fun swipe(dx: Float): Int {
        val far = sides.maxOfOrNull { kotlin.math.abs(it.shift) } ?: return 0
        slide.set((startOfSwipe + dx).coerceIn(-1.15f * far, 1.15f * far))
        redraw()
        return nearest(slide.value)
    }

    /** Let go with this speed (pixels a second): where the row would roll to decides. The answer as from [swipe]; 0 has
     *  it roll back, else [show] is to be told. */
    fun swipeEnds(speed: Float): Int {
        swiping = false
        val k = nearest(slide.value + speed * 0.18f)
        if (k == 0) rest()
        return k
    }

    private fun nearest(x: Float): Int = sides.firstOrNull { it.shift * x < 0 && kotlin.math.abs(x) > kotlin.math.abs(it.shift) / 2 }
        ?.let { if (it.shift > 0) 1 else -1 } ?: 0

    private fun rest() {
        slide.go(0f, 0.75f, Curves.spring(11f, 0.62f)) { sway() }
        redraw()
    }

    /** In the picker the phone turns a little from side to side, unless the device's own tilt moves it. */
    private val idle = Tween(0f)
    private var sways = false
    fun sway(on: Boolean) {
        sways = on
        sway()
    }
    private fun sway() {
        if (!floats || !sways || swiping || held) {
            idle.go(0f, 0.6f)
            redraw()
            return
        }
        if (!idle.busy || idle.to == 0f) swayTo(0.28f)
        redraw()
    }
    private fun swayTo(a: Float): Unit = idle.go(a, if (idle.value == 0f) 2.5f else 3.5f) { if (floats && sways && !held) swayTo(-a) }

    /** A finger turns the phone, or has turned it: it stays as it was put until [reset]. */
    private var held = false

    /** The picker leans with the hand that holds the device: radians about the x and y axes. */
    private var leanX = 0f
    private var leanY = 0f
    fun lean(x: Float, y: Float) {
        if (kotlin.math.abs(x - leanX) < 2e-4f && kotlin.math.abs(y - leanY) < 2e-4f) return
        leanX = x
        leanY = y
        redraw()
    }

    /** The phone comes in small, faint and out of focus, and springs to its size, once it can be seen at all. */
    private val size = Tween(1f)
    private val focus = Tween(1f)
    private var entering = false
    fun enter() {
        entering = true
        size.set(0.42f)
        focus.set(0f)
        if (seenOne) spring()
        redraw()
    }
    private fun spring() {
        entering = false
        size.go(1f, 1.7f, Curves.spring(8.5f * 1.7f, 0.5f))
        focus.go(1f, 0.9f, { it })
    }

    /** When the first phone has been drawn, which can take seconds: the graphics driver makes its programs then. */
    var onFirstFrame: (() -> Unit)? = null
    private var first: Fence? = null
    var seenOne = false
        private set

    // ---- the guest's screen

    private var guest: GuestScreen? = null
    private val pictures = ArrayList<Texture>()
    private var lit = false
    private var simulate = true

    /** A surface for the core to draw a screen of this size into. The one before it must be the core's no more. */
    fun openScreen(w: Int, h: Int): Surface {
        closeScreen()
        val g = GuestScreen(gl, w, h) { showPicture() }
        guest = g
        for (id in g.textures) pictures += Texture.Builder().width(w).height(h).levels(g.levels)
            .sampler(Texture.Sampler.SAMPLER_2D).format(Texture.InternalFormat.SRGB8_A8).importTexture(id.toLong()).build(engine)
        return g.surface
    }

    fun closeScreen() {
        val g = guest ?: return
        guest = null
        showPicture()
        pictures.forEach { engine.destroyTexture(it) }
        pictures.clear()
        engine.flushAndWait()
        g.release()
    }

    /** Whether the picture is to be seen: not while iOS is off or has drawn nothing yet. */
    fun light(on: Boolean) {
        if (lit == on) return
        lit = on
        showPicture()
    }

    fun simulateLcd(on: Boolean) {
        if (simulate == on) return
        simulate = on
        showPicture()
    }

    /** What the screen shows while the guest's picture is not to be seen; null: nothing. */
    fun art(a: BootArt?) {
        if (art == a) return
        art = a
        draw()
        showPicture()
    }
    private var art: BootArt? = null
    private var artDrawn: BootArt? = null
    private var artTexture: Texture? = null
    private var artBitmap: Bitmap? = null
    private var artPixels: ByteBuffer? = null
    private var artBusy = false   // Filament still reads artPixels

    private fun draw() {
        val a = art ?: return
        if (artBusy || a == artDrawn) return
        var t = artTexture
        if (t == null || t.getWidth(0) != a.width || t.getHeight(0) != a.height) {
            phone?.lcd?.let(::dark)
            t?.let(engine::destroyTexture)
            t = Texture.Builder().width(a.width).height(a.height).levels(0xff).sampler(Texture.Sampler.SAMPLER_2D)
                .format(Texture.InternalFormat.SRGB8_A8).usage(Texture.Usage.DEFAULT or Texture.Usage.GEN_MIPMAPPABLE).build(engine)
            artTexture = t
            artBitmap = null
            artPixels = ByteBuffer.allocateDirect(a.width * a.height * 4)
        }
        val b = artBitmap?.let { a.draw(context, it) } ?: a.draw(context).also { artBitmap = it }
        val pixels = checkNotNull(artPixels)
        b.copyPixelsToBuffer(pixels.rewind() as ByteBuffer)
        pixels.rewind()
        artBusy = true
        artDrawn = a
        t.setImage(engine, 0, Texture.PixelBufferDescriptor(pixels, Texture.Format.RGBA, Texture.Type.UBYTE, main) {
            artBusy = false
            if (running && art != null && art != artDrawn) {   // it has gone on since
                draw()
                showPicture()
            }
        })
        t.generateMipmaps(engine)
    }

    private fun dark(lcd: MaterialInstance) {
        lcd.setParameter("screen", black, clamped)
        lcd.setParameter("size", 0f, 0f)
    }

    private fun showPicture() {
        val lcd = phone?.lcd ?: return
        val g = guest
        val i = g?.latest ?: -1
        if (g != null && i >= 0 && lit) {
            lcd.setParameter("screen", pictures[i], clamped)
            lcd.setParameter("size", g.width.toFloat(), g.height.toFloat())
        } else if (art != null && artTexture != null) {
            // The size is the panel's, whatever the art was drawn at: its pixels are what LCD Simulation shows.
            lcd.setParameter("screen", checkNotNull(artTexture), clamped)
            lcd.setParameter("size", checkNotNull(art).pxW.toFloat(), checkNotNull(art).pxH.toFloat())
        } else dark(lcd)
        lcd.setParameter("lcd", if (simulate) 1f else 0f)
        redraw()
    }

    // ---- where the phone is

    var mode = Mode.PICKER
        private set
    private val target = RectF()
    private val px = Tween(0f)
    private val py = Tween(0f)
    private val pz = Tween(-20f)
    private val yaw = Tween(0f)
    private val pitch = Tween(0f)
    private var zoom = 1f
    private var placed = false

    private fun put(glide: Boolean) {
        val s = middle?.place?.spec ?: return
        if (width == 0 || height == 0 || target.height() <= 0) return
        val perUnit = target.height() / s.units
        val d = height / (2 * tan(FOV / 2 * PI / 180).toFloat() * perUnit) * zoom
        val x = (target.centerX() - width / 2f) / perUnit * zoom
        val y = (height / 2f - target.centerY()) / perUnit * zoom
        if (glide) {
            px.go(x, 0.75f)
            py.go(y, 0.75f)
            pz.go(-d, 0.75f)
        } else {
            px.set(x)
            py.set(y)
            pz.set(-d)
        }
        placed = true
        redraw()
    }

    private fun straighten(seconds: Float) {
        yaw.go(0f, seconds)
        pitch.go(0f, seconds)
        redraw()
    }

    /** By hand, in radians. */
    fun turn(dyaw: Float, dpitch: Float) {
        if (!held) {
            held = true
            yaw.set(yaw.value + idle.value)   // from where it has swayed to
            idle.set(0f)
        }
        touched = System.nanoTime()
        yaw.set(yaw.value + dyaw)
        pitch.set((pitch.value + dpitch).coerceIn(-1.3f, 1.3f))
        redraw()
    }

    /** by above 1: closer. */
    fun zoom(by: Float) {
        touched = System.nanoTime()
        zoom = (zoom / by).coerceIn(0.45f, 2.5f)
        put(glide = false)
    }

    fun reset() {
        held = false
        zoom = 1f
        straighten(0.45f)
        put(glide = true)
        sway()
    }

    private var silent = false
    fun silent(on: Boolean) {
        if (silent == on) return
        silent = on
        phone?.mute?.travel?.go(if (on) 1f else 0f, 0.12f)
        redraw()
    }

    fun press(button: Int, down: Boolean) {
        phone?.keys?.get(button)?.travel?.go(if (down) 1f else 0f, if (down) 0.05f else 0.12f)
        redraw()
    }

    private fun turned(m: FloatArray, x: Float, y: Float) {
        Matrix.rotateM(m, 0, x * 180 / PI.toFloat(), 1f, 0f, 0f)
        Matrix.rotateM(m, 0, y * 180 / PI.toFloat(), 0f, 1f, 0f)
    }

    private val tweens = listOf(px, py, pz, yaw, pitch, slide, idle, size, focus)
    private val matrix = FloatArray(16)
    private fun matrix(): FloatArray {
        Matrix.setIdentityM(matrix, 0)
        val p = middle?.place ?: return matrix
        Matrix.translateM(matrix, 0, px.value + slide.value * p.spec.units / target.height() * zoom, py.value, pz.value)
        if (floats) turned(matrix, leanX, leanY)
        Matrix.scaleM(matrix, 0, size.value, size.value, size.value)
        turned(matrix, pitch.value, yaw.value + idle.value)
        return matrix
    }

    private fun matrixOf(s: Slot): FloatArray {
        val m = FloatArray(16)
        Matrix.setIdentityM(m, 0)
        val b = s.place.body
        val perUnit = b.height() / s.place.spec.units
        Matrix.translateM(m, 0, (b.centerX() + s.shift + slide.value - width / 2f) / perUnit, (height / 2f - b.centerY()) / perUnit,
            -height / (2 * tan(FOV / 2 * PI / 180).toFloat() * perUnit))
        turned(m, leanX, leanY)
        return m
    }

    /** Whether a phone of the row reaches into the view: the others are not in the scene at all. */
    private fun seen(s: Slot): Boolean {   // at rest none, however wide the view is
        val x = s.place.body.centerX() + s.shift + slide.value
        val half = s.place.body.width() * 0.6f
        return mode == Mode.PICKER && slide.value != 0f && x + half > 0 && x - half < width
    }

    /** A phone that leaves the view fades instead of being cut off at its edge: all there until a third of it is outside,
     *  gone when a seventh is left (carouselFX in Phone3D.swift). */
    private fun fade(s: Slot): Float {
        val w = s.place.body.width() / width
        val from = maxOf(0f, (1 - w) / 2) + 0.35f * w
        val t = ((kotlin.math.abs(s.place.body.centerX() + s.shift + slide.value - width / 2f) / width - from) / (0.5f * w)).coerceIn(0f, 1f)
        return 1 - t * t * (3 - 2 * t)
    }

    /** Into [soft], what is to be seen of each phone now, and the blur's radius in pixels. null: all is sharp and there. */
    private fun softness(): Float? {
        val m = middle ?: return null
        val coming = focus.value
        val there = minOf(1f, 2 * coming)
        soft.fades.fill(there)
        soft.between[0] = 0f
        soft.between[1] = 1f
        if (mode == Mode.PICKER && slide.value != 0f) {
            soft.fades[1] *= fade(m)
            val x = m.place.body.centerX() + slide.value
            val half = m.place.body.width() / 2
            for (s in sides) {
                val i = if (s.shift < 0) 0 else 2
                // The neighbours come out of the dark as the row begins to move.
                soft.fades[i] *= fade(s) * minOf(1f, kotlin.math.abs(slide.value) / (0.12f * kotlin.math.abs(s.shift)))
                val gap = kotlin.math.abs(s.shift) - half - s.place.body.width() / 2
                soft.between[i / 2] = (x + (half + gap / 2) * (if (i == 0) -1 else 1)) / width
            }
        }
        val radius = 22f / 3 * dp * (1 - coming) * (1 - coming)
        return radius.takeIf { it >= 0.5f || soft.fades.any { f -> f < 0.999f } }
    }

    // ---- places on the phone

    /** A point of the model's space, on the screen. */
    private fun project(x: Float, y: Float, z: Float): PointF {
        val p = FloatArray(4)
        Matrix.multiplyMV(p, 0, matrix(), 0, floatArrayOf(x, y, z, 1f), 0)
        val f = height / 2f / tan(FOV / 2 * PI / 180).toFloat()
        return PointF(width / 2f + p[0] / -p[2] * f, height / 2f - p[1] / -p[2] * f)
    }

    private fun around(b: PhoneModel.Box3): RectF {
        val r = RectF(Float.MAX_VALUE, Float.MAX_VALUE, -Float.MAX_VALUE, -Float.MAX_VALUE)
        for (i in 0..7) {
            val p = project(if (i and 1 == 0) b.x0 else b.x1, if (i and 2 == 0) b.y0 else b.y1, if (i and 4 == 0) b.z0 else b.z1)
            r.set(minOf(r.left, p.x), minOf(r.top, p.y), maxOf(r.right, p.x), maxOf(r.bottom, p.y))
        }
        return r
    }

    /** The guest's screen and a button, as boxes on the view. null: there is none, or no phone yet. */
    fun screenBounds(): RectF? = phone?.takeIf { placed }?.let { around(it.screen) }
    fun keyBounds(button: Int): RectF? = phone?.takeIf { placed }?.keys?.get(button)?.let { around(it.box) }

    /** The front faces the viewer, seen from the screen's place. */
    fun frontFacing(): Boolean {
        val m = matrix()
        // the front's direction (the model's z) against the way to the camera, which is at the origin
        return m[8] * -m[12] + m[9] * -m[13] + m[10] * -m[14] > 0
    }

    /** Where on the guest's screen a point of the view is: 0 to 1 each way, y down; outside of that beside the screen.
     *  null: the screen's front cannot be seen. */
    fun onScreen(x: Float, y: Float): PointF? {
        val s = phone?.screen ?: return null
        if (!placed || !frontFacing()) return null
        val inverse = FloatArray(16)
        if (!Matrix.invertM(inverse, 0, matrix(), 0)) return null
        val f = height / 2f / tan(FOV / 2 * PI / 180).toFloat()
        val eye = FloatArray(4)
        val way = FloatArray(4)
        Matrix.multiplyMV(eye, 0, inverse, 0, floatArrayOf(0f, 0f, 0f, 1f), 0)
        Matrix.multiplyMV(way, 0, inverse, 0, floatArrayOf((x - width / 2f) / f, (height / 2f - y) / f, -1f, 0f), 0)
        if (way[2] >= -1e-6f) return null
        val t = ((s.z0 + s.z1) / 2 - eye[2]) / way[2]
        return PointF((eye[0] + way[0] * t - s.x0) / (s.x1 - s.x0), (s.y1 - eye[1] - way[1] * t) / (s.y1 - s.y0))
    }

    /** The button at a point, or the nearest one no further than [slop] pixels: they are a few mm wide. */
    fun keyAt(x: Float, y: Float, slop: Float, homeSlop: Float): Int? {
        var best: Int? = null
        var near = Float.MAX_VALUE
        for (b in phone?.keys?.keys ?: return null) {
            if (b == 0 && !frontFacing()) continue   // the back covers it
            val r = keyBounds(b) ?: continue
            val d = hypot(maxOf(r.left - x, 0f, x - r.right), maxOf(r.top - y, 0f, y - r.bottom))
            if (d <= (if (b == 0) homeSlop else slop) && d < near) {
                best = b
                near = d
            }
        }
        return best
    }

    // ---- frames

    private var owed = 0         // frames still to draw though nothing moves
    private var posted = false
    private var running = false
    private var last = 0L
    private var due = 0L         // when the next one is wanted at 60 a second
    private var refused = 0      // by Filament, as the GPU is behind
    private var touched = 0L     // when a finger last turned or zoomed it
    private var softFrames = 0   // since the last one that was
    private var drawn = 0L
    private var told = 0L
    private var toldDrawn = 0L
    private var toldCopies = 0L
    private val stats = Log.isLoggable(TAG, Log.DEBUG)   // adb shell setprop log.tag.PurplishStage DEBUG

    /** Not while the app is out of sight. */
    fun run(on: Boolean) {
        running = on
        if (!on) return
        draw()
        showPicture()
        redraw()
    }

    fun redraw() {
        owed = 1
        if (running && !posted) {
            posted = true
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    override fun doFrame(now: Long) {
        posted = false
        val chain = chain
        if (!running || chain == null) return
        // No more than the guest has: that only costs it time. Its sway alone does not need more either.
        val quick = if (mode == Mode.PHONE) guestHz > 60
            else swiping || slide.busy || size.busy || yaw.busy || pz.busy || now - touched < 200_000_000
        if (!quick && now < due - 4_000_000) {
            posted = true
            Choreographer.getInstance().postFrameCallback(this)
            return
        }
        first?.let {
            if (it.wait(Fence.Mode.FLUSH, 0) == Fence.FenceStatus.CONDITION_SATISFIED) {
                engine.destroyFence(it)
                first = null
                seenOne = true
                if (entering) spring()
                onFirstFrame?.invoke()
            }
        }
        var moving = first != null || preparing > 0   // comes back until that is known
        for (t in tweens) moving = t.step(now) or moving
        for (s in sides + listOfNotNull(middle)) {
            val on = s === middle || seen(s)
            if (on != s.shown) {
                s.shown = on
                if (on) scene.addEntities(s.phone.asset.entities) else scene.removeEntities(s.phone.asset.entities)
            }
            if (!on) continue
            moving = s.phone.step(now) or moving
            engine.transformManager.setTransform(engine.transformManager.getInstance(s.phone.asset.root),
                if (s === middle) matrix() else matrixOf(s))
        }
        if (moving) owed = 1
        if (owed > 0) {
            if (renderer.beginFrame(chain, now)) {
                val radius = softness()
                if (radius == null) renderer.render(view) else soft.draw(renderer, view, radius)
                softFrames = if (radius == null) softFrames + 1 else 0
                if (softFrames == 120) soft.drop()
                renderer.endFrame()
                owed--
                drawn++
                if (stats && now - last in 60_000_000..3_000_000_000 && slide.value != 0f) Log.i(TAG, "waited ${(now - last) / 1_000_000} ms")
                last = now
                due = maxOf(due + 16_666_667, now)   // 60 on average on a 90 Hz display too
                if (middle != null && !seenOne && first == null) first = engine.createFence()
            } else refused++
            posted = true
            Choreographer.getInstance().postFrameCallback(this)
        }
        if (stats && now - told > 2_000_000_000) {
            val copies = guest?.copies ?: 0
            if (told > 0) Log.i(TAG, "%.1f frames a second, %.1f pictures, %d refused".format((drawn - toldDrawn) * 1e9 / (now - told),
                (copies - toldCopies) * 1e9 / (now - told), refused))
            refused = 0
            told = now
            toldDrawn = drawn
            toldCopies = copies
        }
    }

    fun destroy() {
        running = false
        Choreographer.getInstance().removeFrameCallback(this)
        closeScreen()
        window.detach()
        loaded.values.forEach {
            loader.destroyAsset(it.asset)
            engine.destroyMaterialInstance(it.lcd)
        }
        loaded.clear()
        artTexture?.let(engine::destroyTexture)
        soft.destroy()
        engine.destroyMaterialInstance(glass)
        engine.destroy()   // and all that is left in it
        gl.release()
    }
}
