package org.purplish.app.stage

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorMatrix
import android.graphics.ColorMatrixColorFilter
import android.graphics.Paint
import android.graphics.Path
import android.graphics.RectF

/**
 * What the phone's screen shows while iOS does not draw it: the Apple logo as iOS starts, and under it the bar while iOS
 * is restored. The sizes are those of restoreImage in ui/Sources/Phone3D.swift, measured there on real frames.
 *
 * flat: the logo and the thin bar of iOS 7 and later. white: all of it inverted, as phones with a white front have it.
 * step: how far the restore is, 0 to [STEPS]; -1: no bar.
 */
data class BootArt(val pxW: Int, val pxH: Int, val flat: Boolean, val white: Boolean, val step: Int = -1) {
    // Drawn at two pixels a point, with the 640 x 960 picture in the middle: the first phones and the iPads with one
    // pixel a point get twice their own size.
    private val k = if (pxW >= 640 && pxW != 768) 1 else 2
    val width: Int get() = pxW * k
    val height: Int get() = pxH * k

    /** into: a bitmap of [width] x [height] to use again. */
    fun draw(context: Context, into: Bitmap = Bitmap.createBitmap(width, height, Bitmap.Config.ARGB_8888)): Bitmap {
        val c = Canvas(into)
        val dx = (width - 640) / 2f
        val dy = (height - 960) / 2f
        fun grey(v: Int) = (if (white) 255 - v else v).let { Color.rgb(it, it, it) }
        c.drawColor(grey(0))
        c.drawBitmap(logo(context, flat), null, RectF(dx, dy, dx + 640, dy + 960), Paint(Paint.FILTER_BITMAP_FLAG).apply {
            if (white) colorFilter = ColorMatrixColorFilter(ColorMatrix(floatArrayOf(
                -1f, 0f, 0f, 0f, 255f, 0f, -1f, 0f, 0f, 255f, 0f, 0f, -1f, 0f, 255f, 0f, 0f, 0f, 1f, 0f)))
        })
        if (step < 0) return into
        val p = step.toFloat() / STEPS
        val paint = Paint(Paint.ANTI_ALIAS_FLAG)
        if (flat) {
            val bar = RectF(dx + 131, dy + 592, dx + 131 + 378, dy + 592 + 6)
            paint.color = grey(77)
            c.drawRoundRect(bar, 3f, 3f, paint)
            if (p > 0) {
                paint.color = grey(255)
                bar.right = bar.left + maxOf(bar.height(), bar.width() * p)   // never less than a dot
                c.drawRoundRect(bar, 3f, 3f, paint)
            }
            return into
        }
        // The iPad's bar has 72 points at each side.
        val bar = if (pxW == 768) RectF(144f, dy + 580, width - 144f, dy + 580 + 26)
                  else RectF(dx + 144, dy + 580, dx + 144 + 352, dy + 580 + 26)
        val line = 3.5f
        paint.color = grey(181)
        if (p > 0) {
            // Clipped to the bar's own shape: it fills into the curve on the left and follows the one on the right.
            c.save()
            c.clipPath(Path().apply { addRoundRect(bar, bar.height() / 2, bar.height() / 2, Path.Direction.CW) })
            c.drawRect(bar.left, bar.top, bar.left + bar.width() * p, bar.bottom, paint)
            c.restore()
        }
        paint.style = Paint.Style.STROKE
        paint.strokeWidth = line
        bar.inset(line / 2, line / 2)
        c.drawRoundRect(bar, bar.height() / 2, bar.height() / 2, paint)
        return into
    }

    companion object {
        const val STEPS = 400

        /** The art of an iOS on a phone of this look; progress 0 to 1, null: iOS starts. */
        fun of(board: String, version: String, look: Look?, pxW: Int, pxH: Int, progress: Float? = null) =
            BootArt(pxW, pxH, isFlat(version), isWhite(board, version, look),
                if (progress == null) -1 else (progress.coerceIn(0f, 1f) * STEPS).toInt())

        private fun isFlat(version: String) = (version.substringBefore('.').toIntOrNull() ?: 0) >= 7

        /** The iPhone 5 and later (ui/Sources/Phone.swift, whiteBoot), with iOS 7 or later. */
        private val sinceFive = setOf("n41ap", "n42ap", "n48ap", "n49ap", "n51ap", "n53ap", "n61ap", "n56ap", "n71ap", "n71map",
            "n66ap", "n66map", "n69ap", "n69uap", "d10ap", "d11ap", "d101ap", "d111ap")
        fun isWhite(board: String, version: String, look: Look?): Boolean =
            isFlat(version) && board in sinceFive && look != null &&
                listOf(16, 8, 0).all { (look.front shr it and 0xff) > 0x80 }

        private val logos = arrayOfNulls<Bitmap>(2)
        /** ui/boot.jpeg and ui/boot7.png, 640 x 960 with the logo in its place. */
        private fun logo(context: Context, flat: Boolean): Bitmap = synchronized(logos) {
            val i = if (flat) 1 else 0
            logos[i] ?: context.assets.open(if (flat) "boot/boot7.png" else "boot/boot.jpeg").use {
                checkNotNull(BitmapFactory.decodeStream(it, null, BitmapFactory.Options().apply { inScaled = false })) { "boot picture" }
            }.also { logos[i] = it }
        }
    }
}
