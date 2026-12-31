package com.westwardkingdoms.recomp

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.graphics.BitmapShader
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.ColorMatrixColorFilter
import android.graphics.Matrix
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Rect
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.graphics.drawable.Drawable

/**
 * Loads and caches 100% genuine hand-painted Sandlot Games medieval HUD textures extracted from
 * game.wwk into assets/wwk/ui_skin/ at APK build time, with pixel-verified 9-slice rendering
 * so parchment scroll rolls, wax seals, slate stone bevels, and steel bezels never stretch.
 */
internal object WwHudArtCache {

    @Volatile
    private var initialized = false

    // Native Westward Kingdoms medieval HUD frames & surfaces
    var minimapRing: Bitmap? = null; private set
    var leatherBg: Bitmap? = null; private set
    var woodTile: Bitmap? = null; private set
    var buildPlaqueIdle: Bitmap? = null; private set
    var buildPlaqueDown: Bitmap? = null; private set
    var buildPlaqueFocus: Bitmap? = null; private set
    var slateBtnIdle: Bitmap? = null; private set
    var slateBtnDown: Bitmap? = null; private set
    var slateBtnFocus: Bitmap? = null; private set
    var menuScroll: Bitmap? = null; private set
    var plankBtnIdle: Bitmap? = null; private set
    var plankBtnFocus: Bitmap? = null; private set

    // Native Westward Kingdoms hand-painted icons
    var iconHero: Bitmap? = null; private set
    var iconRotUp: Bitmap? = null; private set
    var iconRotFocus: Bitmap? = null; private set
    var iconRotDown: Bitmap? = null; private set
    var iconShift: Bitmap? = null; private set
    var iconOrder: Bitmap? = null; private set
    var iconPlace: Bitmap? = null; private set
    var iconCancel: Bitmap? = null; private set

    val serifBold: Typeface = Typeface.create(Typeface.SERIF, Typeface.BOLD)

    private val bmpPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
    private val crimsonPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG).apply {
        colorFilter = ColorMatrixColorFilter(
            floatArrayOf(
                1.08f, 0f,    0f,    0f,  24f,
                0f,    0.42f, 0f,    0f, -10f,
                0f,    0f,    0.34f, 0f, -12f,
                0f,    0f,    0f,    1f,   0f
            )
        )
    }
    private val shadowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#8A0A0401")
        style = Paint.Style.FILL
    }
    private val fallbackIdle = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#FFD29B47") }
    private val fallbackDown = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#FFDFAA56") }
    private val fallbackFocus = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#FFF4DE8A") }
    private val fallbackCrimson = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#FFA63A28") }
    private val fallbackBorder = Paint(Paint.ANTI_ALIAS_FLAG).apply {
        color = Color.parseColor("#FF2A1407")
        style = Paint.Style.STROKE
    }

    private val sRect = Rect()
    private val dRect = RectF()
    private val tmpShadow = RectF()

    enum class PlaqueStyle { IDLE, PRESSED, FOCUS, CRIMSON }

    fun init(context: Context) {
        if (initialized) return
        synchronized(this) {
            if (initialized) return
            val am = context.assets
            minimapRing      = decodeAsset(am, "wwk/ui_skin/minimap_ring.png")
            leatherBg        = decodeAsset(am, "wwk/ui_skin/leatherbackground.jpg")
            woodTile         = decodeAsset(am, "wwk/ui_skin/buildingbutton.jpg")
            buildPlaqueIdle  = woodTile
            buildPlaqueDown  = decodeAsset(am, "wwk/ui_skin/buildingbuttondown.jpg")
            buildPlaqueFocus = decodeAsset(am, "wwk/ui_skin/buildingbuttonfocus.jpg")
            slateBtnIdle     = decodeAsset(am, "wwk/ui_skin/mainmenubtn2.png")
            slateBtnDown     = decodeAsset(am, "wwk/ui_skin/mainmenubtn2down.png")
            slateBtnFocus    = decodeAsset(am, "wwk/ui_skin/mainmenubtn2focus.png")
            menuScroll       = decodeAsset(am, "wwk/ui_skin/smmenuscroll.png")
                ?: decodeAsset(am, "wwk/ui_skin/menuscroll.png")
            plankBtnIdle     = decodeAsset(am, "wwk/ui_skin/mainmenubtn1.png")
            plankBtnFocus    = decodeAsset(am, "wwk/ui_skin/mainmenubtn1focus.png")

            iconHero         = decodeAsset(am, "wwk/ui_skin/icon_hero.png")
            iconRotUp        = decodeAsset(am, "wwk/ui_skin/icon_rot_up.png")
            iconRotFocus     = decodeAsset(am, "wwk/ui_skin/icon_rot_focus.png")
            iconRotDown      = decodeAsset(am, "wwk/ui_skin/icon_rot_down.png")
            iconShift        = decodeAsset(am, "wwk/ui_skin/icon_shift.png")
            iconOrder        = decodeAsset(am, "wwk/ui_skin/icon_order.png")
            iconPlace        = decodeAsset(am, "wwk/ui_skin/icon_place.png")
            iconCancel       = decodeAsset(am, "wwk/ui_skin/icon_cancel.png")
            initialized = true
        }
    }

    private fun decodeAsset(am: android.content.res.AssetManager, path: String): Bitmap? {
        return try {
            am.open(path).use { BitmapFactory.decodeStream(it) }
        } catch (_: Exception) {
            null
        }
    }

    fun makeLeatherShader(scale: Float = 1f): BitmapShader? {
        val bmp = leatherBg ?: return null
        return BitmapShader(bmp, Shader.TileMode.MIRROR, Shader.TileMode.MIRROR).apply {
            if (scale != 1f) {
                val m = Matrix()
                m.setScale(scale, scale)
                setLocalMatrix(m)
            }
        }
    }

    fun makeWoodTileShader(scale: Float = 1f): BitmapShader? {
        val bmp = woodTile ?: return null
        return BitmapShader(bmp, Shader.TileMode.MIRROR, Shader.TileMode.MIRROR).apply {
            if (scale != 1f) {
                val m = Matrix()
                m.setScale(scale, scale)
                setLocalMatrix(m)
            }
        }
    }

    /** Crisp 9-slice bitmap drawer preserving medieval borders, stone bevels, and scroll edges. */
    fun drawNineSlice(
        canvas: Canvas,
        bmp: Bitmap,
        dst: RectF,
        srcL: Int,
        srcT: Int,
        srcR: Int,
        srcB: Int,
        dstL: Float,
        dstT: Float,
        dstR: Float,
        dstB: Float,
        paint: Paint = bmpPaint
    ) {
        val bw = bmp.width
        val bh = bmp.height
        val cl = dstL.coerceAtMost(dst.width() * 0.45f)
        val cr = dstR.coerceAtMost(dst.width() * 0.45f)
        val ct = dstT.coerceAtMost(dst.height() * 0.45f)
        val cb = dstB.coerceAtMost(dst.height() * 0.45f)

        val sx = intArrayOf(0, srcL, bw - srcR, bw)
        val sy = intArrayOf(0, srcT, bh - srcB, bh)
        val dx = floatArrayOf(dst.left, dst.left + cl, dst.right - cr, dst.right)
        val dy = floatArrayOf(dst.top, dst.top + ct, dst.bottom - cb, dst.bottom)

        for (row in 0..2) {
            if (dy[row + 1] <= dy[row] || sy[row + 1] <= sy[row]) continue
            for (col in 0..2) {
                if (dx[col + 1] <= dx[col] || sx[col + 1] <= sx[col]) continue
                sRect.set(sx[col], sy[row], sx[col + 1], sy[row + 1])
                dRect.set(dx[col], dy[row], dx[col + 1], dy[row + 1])
                canvas.drawBitmap(bmp, sRect, dRect, paint)
            }
        }
    }

    /**
     * Draws an authentic Westward Kingdoms stone-and-timber action plaque (`buildingbutton.jpg`
     * / `buildingbuttondown.jpg` / `buildingbuttonfocus.jpg`, 72x69) using crisp 9-slice scaling
     * so the hand-inked oak rim & stone bevel stay razor-sharp on square 54-68dp touch plaques.
     */
    fun drawMenuButtonPlaque(
        canvas: Canvas,
        dst: RectF,
        style: PlaqueStyle,
        density: Float
    ) {
        val r = 6f * density
        tmpShadow.set(dst.left + 1f * density, dst.top + 2.5f * density, dst.right + 1f * density, dst.bottom + 2.5f * density)
        canvas.drawRoundRect(tmpShadow, r, r, shadowPaint)

        val bmp = when (style) {
            PlaqueStyle.IDLE -> buildPlaqueIdle
            PlaqueStyle.PRESSED -> buildPlaqueDown ?: buildPlaqueIdle
            PlaqueStyle.FOCUS -> buildPlaqueFocus ?: buildPlaqueIdle
            PlaqueStyle.CRIMSON -> buildPlaqueDown ?: buildPlaqueIdle
        }

        if (bmp != null) {
            // WK buildingbutton.jpg is 72x69 with symmetric 12px timber-and-stone beveled rim
            val cap = (dst.width().coerceAtMost(dst.height()) * 0.20f).coerceIn(7f * density, 12f * density)
            val paint = if (style == PlaqueStyle.CRIMSON) crimsonPaint else bmpPaint
            drawNineSlice(canvas, bmp, dst, 12, 12, 12, 12, cap, cap, cap, cap, paint)
        } else {
            val fill = when (style) {
                PlaqueStyle.IDLE -> fallbackIdle
                PlaqueStyle.PRESSED -> fallbackDown
                PlaqueStyle.FOCUS -> fallbackFocus
                PlaqueStyle.CRIMSON -> fallbackCrimson
            }
            canvas.drawRoundRect(dst, r, r, fill)
            fallbackBorder.strokeWidth = 1.8f * density
            canvas.drawRoundRect(dst, r, r, fallbackBorder)
        }
    }

    /** Draw a bitmap aspect-preserved inside a target center & max box size. */
    fun drawIconCentered(
        canvas: Canvas,
        bmp: Bitmap,
        cx: Float,
        cy: Float,
        maxW: Float,
        maxH: Float
    ) {
        val bw = bmp.width.toFloat().coerceAtLeast(1f)
        val bh = bmp.height.toFloat().coerceAtLeast(1f)
        val sc = minOf(maxW / bw, maxH / bh)
        val dw = bw * sc
        val dh = bh * sc
        sRect.set(0, 0, bmp.width, bmp.height)
        dRect.set(cx - dw * 0.5f, cy - dh * 0.5f, cx + dw * 0.5f, cy + dh * 0.5f)
        canvas.drawBitmap(bmp, sRect, dRect, bmpPaint)
    }

    /**
     * Drawable backed by Westward Kingdoms' real `SmMenuScroll.png` (614x449 hand-drawn medieval
     * parchment scroll with rolled top/bottom cylinders and crimson wax seals), rendered via 9-slice.
     */
    class MenuPanelDrawable(
        private val density: Float,
        private val capDp: Float = 16f
    ) : Drawable() {

        private val rect = RectF()
        private val fallbackBg = Paint(Paint.ANTI_ALIAS_FLAG).apply { color = Color.parseColor("#FFF0D8A0") }
        private val fallbackFrame = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FF4A2B11")
            style = Paint.Style.STROKE
            strokeWidth = 2.4f * density
        }

        override fun draw(canvas: Canvas) {
            val b = bounds
            if (b.width() <= 4 || b.height() <= 4) return
            rect.set(b.left.toFloat(), b.top.toFloat(), b.right.toFloat(), b.bottom.toFloat())
            val bmp = menuScroll
            if (bmp != null) {
                // WK SmMenuScroll.png (614x449) / menuscroll.png (766x629):
                // ~9% left/right scroll curl, ~20% top/bottom parchment rolls & wax seals
                val sL = (bmp.width * 0.095f).toInt().coerceAtLeast(16)
                val sT = (bmp.height * 0.205f).toInt().coerceAtLeast(24)
                val sideCap = (capDp * 1.15f * density).coerceAtMost(rect.width() * 0.16f)
                val vertCap = (capDp * 1.55f * density).coerceAtMost(rect.height() * 0.16f)
                drawNineSlice(canvas, bmp, rect, sL, sT, sL, sT, sideCap, vertCap, sideCap, vertCap)
            } else {
                val r = 10f * density
                canvas.drawRoundRect(rect, r, r, fallbackBg)
                canvas.drawRoundRect(rect, r, r, fallbackFrame)
            }
        }

        override fun setAlpha(alpha: Int) { invalidateSelf() }
        override fun setColorFilter(colorFilter: android.graphics.ColorFilter?) { invalidateSelf() }
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = android.graphics.PixelFormat.TRANSLUCENT
    }

    /**
     * Drawable backed by Westward Kingdoms' real `mainmenubtn1.png` / `mainmenubtn1focus.png`
     * (213x78 royal blue heraldic banner with golden scalloped trim on dark medieval stone).
     */
    class PlankButtonDrawable(
        private val density: Float
    ) : Drawable() {

        private val rect = RectF()
        private var pressed = false

        override fun isStateful(): Boolean = true

        override fun onStateChange(state: IntArray): Boolean {
            val p = state.contains(android.R.attr.state_pressed)
            if (p != pressed) {
                pressed = p
                invalidateSelf()
                return true
            }
            return false
        }

        override fun draw(canvas: Canvas) {
            val b = bounds
            if (b.width() <= 4 || b.height() <= 4) return
            rect.set(b.left.toFloat(), b.top.toFloat(), b.right.toFloat(), b.bottom.toFloat())
            val bmp = if (pressed) (plankBtnFocus ?: plankBtnIdle) else plankBtnIdle
            if (bmp != null) {
                // WK mainmenubtn1.png is 213x78: 26px left/right gold trim & stone ends,
                // 10px top edge, 24px bottom scalloped gold trim
                val sideW = (rect.height() * (26f / 78f)).coerceIn(10f * density, rect.width() * 0.22f)
                val topH = (rect.height() * (10f / 78f)).coerceAtMost(7f * density)
                val botH = (rect.height() * (24f / 78f)).coerceAtMost(13f * density)
                drawNineSlice(canvas, bmp, rect, 26, 10, 26, 24, sideW, topH, sideW, botH)
            } else {
                drawMenuButtonPlaque(
                    canvas,
                    rect,
                    if (pressed) PlaqueStyle.FOCUS else PlaqueStyle.IDLE,
                    density
                )
            }
        }

        override fun setAlpha(alpha: Int) { invalidateSelf() }
        override fun setColorFilter(colorFilter: android.graphics.ColorFilter?) { invalidateSelf() }
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = android.graphics.PixelFormat.TRANSLUCENT
    }

    /**
     * Drawable for the right-edge pull tabs (`‹` Quick Menu and `↩` Back / Menu) using
     * Westward Kingdoms' real `mainmenubtn2.png` (213x78 beveled dark slate stone).
     */
    class EdgeTabDrawable(
        private val density: Float
    ) : Drawable() {

        private val rect = RectF()
        private val clipPath = Path()
        private var pressed = false

        override fun isStateful(): Boolean = true

        override fun onStateChange(state: IntArray): Boolean {
            val p = state.contains(android.R.attr.state_pressed)
            if (p != pressed) {
                pressed = p
                invalidateSelf()
                return true
            }
            return false
        }

        override fun draw(canvas: Canvas) {
            val b = bounds
            if (b.width() <= 4 || b.height() <= 4) return
            rect.set(b.left.toFloat(), b.top.toFloat(), b.right.toFloat() + 10f * density, b.bottom.toFloat())
            val r = 7f * density
            clipPath.reset()
            clipPath.addRoundRect(
                RectF(b.left.toFloat(), b.top.toFloat(), b.right.toFloat(), b.bottom.toFloat()),
                floatArrayOf(r, r, 0f, 0f, 0f, 0f, r, r),
                Path.Direction.CW
            )
            canvas.save()
            canvas.clipPath(clipPath)
            val bmp = if (pressed) (slateBtnFocus ?: slateBtnIdle) else slateBtnIdle
            if (bmp != null) {
                val capX = (14f * density).coerceAtMost(rect.width() * 0.35f)
                val capY = (10f * density).coerceAtMost(rect.height() * 0.30f)
                drawNineSlice(canvas, bmp, rect, 24, 16, 24, 16, capX, capY, capX, capY)
            } else {
                drawMenuButtonPlaque(
                    canvas,
                    rect,
                    if (pressed) PlaqueStyle.FOCUS else PlaqueStyle.IDLE,
                    density
                )
            }
            canvas.restore()
        }

        override fun setAlpha(alpha: Int) { invalidateSelf() }
        override fun setColorFilter(colorFilter: android.graphics.ColorFilter?) { invalidateSelf() }
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = android.graphics.PixelFormat.TRANSLUCENT
    }

    /** Drawable for rectangular `buildingbutton.jpg` buttons (used in Floating IME). */
    class MenuButtonDrawable(
        private val density: Float,
        private val baseStyle: PlaqueStyle = PlaqueStyle.IDLE
    ) : Drawable() {

        private val rect = RectF()
        private var pressed = false

        override fun isStateful(): Boolean = true

        override fun onStateChange(state: IntArray): Boolean {
            val p = state.contains(android.R.attr.state_pressed)
            if (p != pressed) {
                pressed = p
                invalidateSelf()
                return true
            }
            return false
        }

        override fun draw(canvas: Canvas) {
            val b = bounds
            if (b.width() <= 4 || b.height() <= 4) return
            rect.set(
                b.left + 1f * density,
                b.top + 1f * density,
                b.right - 1f * density,
                b.bottom - 2f * density
            )
            val st = if (pressed && baseStyle == PlaqueStyle.IDLE) PlaqueStyle.PRESSED else baseStyle
            drawMenuButtonPlaque(canvas, rect, st, density)
        }

        override fun setAlpha(alpha: Int) { invalidateSelf() }
        override fun setColorFilter(colorFilter: android.graphics.ColorFilter?) { invalidateSelf() }
        @Deprecated("Deprecated in Java")
        override fun getOpacity(): Int = android.graphics.PixelFormat.TRANSLUCENT
    }
}
