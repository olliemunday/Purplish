package org.purplish.app.stage

import com.google.android.filament.Box
import com.google.android.filament.Camera
import com.google.android.filament.Engine
import com.google.android.filament.EntityManager
import com.google.android.filament.Material
import com.google.android.filament.RenderTarget
import com.google.android.filament.RenderableManager
import com.google.android.filament.Renderer
import com.google.android.filament.Texture
import com.google.android.filament.TextureSampler
import com.google.android.filament.VertexBuffer
import com.google.android.filament.View
import com.google.android.filament.Viewport
import java.nio.ByteBuffer
import java.nio.ByteOrder
import kotlin.math.log2

/**
 * Draws a view out of focus and faded (soft.mat). Both work on its finished picture: a phone whose materials were made
 * see-through instead would show its inside. The phones stand side by side on black, so a third of the picture each is
 * enough to fade one alone. It costs a second pass over the whole view, so it is only for as long as something is soft.
 */
internal class Soft(private val engine: Engine, private val material: Material) {
    private val entities = EntityManager.get()
    private val scene = engine.createScene()
    private val cameraEntity = entities.create()
    private val camera: Camera = engine.createCamera(cameraEntity)
    private val sheet = entities.create()
    private val look = material.createInstance()
    private val view = engine.createView()
    private val corners: VertexBuffer = VertexBuffer.Builder().bufferCount(1).vertexCount(3)
        .attribute(VertexBuffer.VertexAttribute.POSITION, 0, VertexBuffer.AttributeType.FLOAT4).build(engine)
    private var picture: Texture? = null
    private var target: RenderTarget? = null
    private val sampler = TextureSampler(TextureSampler.MinFilter.LINEAR_MIPMAP_LINEAR, TextureSampler.MagFilter.LINEAR,
        TextureSampler.WrapMode.CLAMP_TO_EDGE)

    /** For the material between uses: Filament ends the app over one that holds a picture which is gone. */
    private val none: Texture = Texture.Builder().width(1).height(1).levels(1).sampler(Texture.Sampler.SAMPLER_2D)
        .format(Texture.InternalFormat.RGBA8).usage(Texture.Usage.COLOR_ATTACHMENT or Texture.Usage.SAMPLEABLE).build(engine)

    init {
        look.setParameter("picture", none, sampler)
        // One triangle that covers the view.
        val points = floatArrayOf(-1f, -1f, 0f, 1f, 3f, -1f, 0f, 1f, -1f, 3f, 0f, 1f)
        val b = ByteBuffer.allocateDirect(points.size * 4).order(ByteOrder.nativeOrder())
        b.asFloatBuffer().put(points)
        corners.setBufferAt(engine, 0, b)
        RenderableManager.Builder(1).boundingBox(Box(0f, 0f, 0f, 1f, 1f, 1f)).culling(false).castShadows(false)
            .receiveShadows(false).geometry(0, RenderableManager.PrimitiveType.TRIANGLES, corners).material(0, look)
            .build(engine, sheet)
        scene.addEntity(sheet)
        view.scene = scene
        view.camera = camera
        view.isPostProcessingEnabled = false   // the picture is as it is to be seen
        view.isShadowingEnabled = false
    }

    /** What [fades] are for: left of the first place, between them, right of the second (0 to 1 across the view). */
    val between = floatArrayOf(0f, 1f)
    val fades = floatArrayOf(1f, 1f, 1f)

    /** Between beginFrame and endFrame. radius: the blur's standard deviation in pixels. */
    fun draw(renderer: Renderer, what: View, radius: Float) {
        val w = what.viewport.width
        val h = what.viewport.height
        var t = picture
        if (t == null || t.getWidth(0) != w || t.getHeight(0) != h) {
            drop()
            t = Texture.Builder().width(w).height(h).levels(0xff).sampler(Texture.Sampler.SAMPLER_2D)
                .format(Texture.InternalFormat.RGBA8).usage(Texture.Usage.COLOR_ATTACHMENT or Texture.Usage.SAMPLEABLE or
                    Texture.Usage.GEN_MIPMAPPABLE).build(engine)
            target = RenderTarget.Builder().texture(RenderTarget.AttachmentPoint.COLOR, t).build(engine)
            look.setParameter("picture", t, sampler)
            view.viewport = Viewport(0, 0, w, h)
            picture = t
        }
        val blur = radius >= 0.5f
        look.setParameter("radius", if (blur) radius / w else 0f, if (blur) radius / h else 0f)
        look.setParameter("lod", if (blur) maxOf(0f, log2(radius * 0.8f)) else 0f)
        look.setParameter("between", between[0], between[1])
        look.setParameter("fades", fades[0], fades[1], fades[2])
        what.renderTarget = target
        renderer.render(what)
        what.renderTarget = null
        if (blur) t.generateMipmaps(engine)
        renderer.render(view)
    }

    /** As much memory as the screen itself: not kept while nothing is soft. */
    fun drop() {
        if (picture == null) return
        look.setParameter("picture", none, sampler)
        target?.let(engine::destroyRenderTarget)
        picture?.let(engine::destroyTexture)
        target = null
        picture = null
    }

    fun destroy() {
        drop()
        engine.destroyView(view)
        engine.destroyScene(scene)
        engine.destroyEntity(sheet)
        engine.destroyCameraComponent(cameraEntity)
        engine.destroyVertexBuffer(corners)
        engine.destroyMaterialInstance(look)
        engine.destroyTexture(none)
        entities.destroy(sheet)
        entities.destroy(cameraEntity)
    }
}
