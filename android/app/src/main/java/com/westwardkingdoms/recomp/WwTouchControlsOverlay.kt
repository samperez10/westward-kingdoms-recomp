package com.westwardkingdoms.recomp

import android.animation.ValueAnimator
import android.content.Context
import android.graphics.Bitmap
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.Paint
import android.graphics.Path
import android.graphics.Rect
import android.graphics.RectF
import android.util.TypedValue
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.MotionEvent
import android.view.View
import android.view.animation.DecelerateInterpolator
import android.widget.FrameLayout
import android.widget.LinearLayout
import androidx.core.view.ViewCompat
import kotlin.math.PI
import kotlin.math.atan2
import kotlin.math.cos
import kotlin.math.hypot
import kotlin.math.min
import kotlin.math.roundToInt
import kotlin.math.sin

/**
 * Native Westward Kingdoms dark-inked storybook palette (matches Menu/Store/Town/Quests buttons).
 */
internal object WwUiTokens {
    val inkDark         = Color.parseColor("#FF2A1305") // Deep burnt-espresso ink on honey wood
    val inkLight        = Color.parseColor("#FFFFF4DC") // Warm parchment ink on crimson wood
    val inkSubtle       = Color.parseColor("#A83B1C08") // Etched dark ink for dial crosshairs
    val inkActiveArrow  = Color.parseColor("#FFFFF1B8") // Warm sunlit parchment arrow when active
    val inkArmedPip     = Color.parseColor("#FF9E1F14") // Hand-painted frontier red wax seal pip
    val inkLockedPip    = Color.parseColor("#FF2E8B45") // Frontier emerald lock seal (continuous ORDER)
    val inkLockedRing   = Color.parseColor("#FFFFE082") // Sunlit gold outer ring for locked indicator
}

internal fun View.animatePressScale(pressed: Boolean) {
    val target = if (pressed) 0.96f else 1.0f
    if (!ValueAnimator.areAnimatorsEnabled()) {
        scaleX = target
        scaleY = target
        return
    }
    animate().cancel()
    animate()
        .scaleX(target)
        .scaleY(target)
        .setDuration(130L)
        .setInterpolator(DecelerateInterpolator())
        .start()
}

/**
 * 100% genuine Westward Kingdoms hand-painted HUD touch controls for Android:
 *  - Left Side: Adaptive Minimap-Frame Compass Pad (uses Westward Kingdoms's actual circular
 *    `minimapframe.png` barrel-wood ring, `leatherbackground.jpg` saddle-leather dial,
 *    and matte hand-inked wood knob — zero shiny synthetic gradients!):
 *      - Classic 4:3 & Wide 16:9: Fitted cleanly inside the left black bar (zero map overlap)
 *      - Full Wide (edge-to-edge): Floating on-demand compass medallion safely above the Minimap
 *        that blooms right under your thumb and vanishes on lift!
 *  - Right Side: Authentic 9-sliced `menubtn.png` iron-bracket wooden plaques with Westward Kingdoms's
 *    real hand-painted game icons (Sheriff Star, Rotate Cabin, Settler Couple, Cowboy Glove,
 *    and green Checkmark / red X during 2-step building placement).
 *  - Dynamically height-clamped across all 3 view modes so buttons NEVER overlap the Hero
 *    Portrait below or the Quick Menu / Back tabs above on any phone screen!
 */
class WwTouchControlsOverlay(
    context: Context,
    private val onCameraPadVec: (Int, Int) -> Unit,
    private val onShiftModeChanged: (armed: Boolean, held: Boolean) -> Unit,
    private val onOrderModeChanged: (armed: Boolean, locked: Boolean) -> Unit,
    private val onRotateTap: () -> Unit,
    private val onHeroTap: () -> Unit,
    private val onPlaceConfirmTap: () -> Unit = {},
    private val onPlaceCancelTap: () -> Unit = {},
    private val canLockOrder: () -> Boolean = { true }
) : FrameLayout(context) {

    private var aspectFill = false
    private var gameAspectRatio = 4f / 3f
    private var placingBuilding = false
    private var canRotateBuilding = false
    private var rightRailVertical = false
    private val cameraZone: NativeCompassZoneView
    private val rightGrid: ActionGridContainer
    private val topRow: LinearLayout
    private val botRow: LinearLayout
    private val btnHero: NativeActionButton
    private val btnRotate: NativeActionButton
    private val btnShift: NativeToggleButton
    private val btnOrder: NativeToggleButton
    private val rightHitPadPx: Int

    private fun dp(v: Float): Float =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, resources.displayMetrics)

    private fun dpInt(v: Float): Int = dp(v).toInt()

    init {
        isClickable = false
        isFocusable = false
        isMotionEventSplittingEnabled = true
        visibility = View.GONE

        cameraZone = NativeCompassZoneView(context) { dx, dy -> onCameraPadVec(dx, dy) }
        addView(
            cameraZone,
            LayoutParams(dpInt(168f), dpInt(200f), Gravity.START or Gravity.BOTTOM)
        )

        rightHitPadPx = dpInt(10f)
        rightGrid = ActionGridContainer(context).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER_HORIZONTAL
            isMotionEventSplittingEnabled = true
            setPadding(rightHitPadPx, rightHitPadPx, rightHitPadPx, rightHitPadPx)
            clipChildren = false
            clipToPadding = false
        }

        topRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            isMotionEventSplittingEnabled = true
            clipChildren = false
            clipToPadding = false
        }
        botRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER
            isMotionEventSplittingEnabled = true
            clipChildren = false
            clipToPadding = false
        }

        btnHero = NativeActionButton(
            context = context,
            iconKind = IconKind.HERO,
            label = "HERO",
            desc = "Select Hero (F1)",
            onQuickTap = { onHeroTap() }
        )
        btnRotate = NativeActionButton(
            context = context,
            iconKind = IconKind.ROTATE,
            label = "ROT",
            desc = "Rotate Building (R)",
            onQuickTap = { onRotateTap() }
        ).apply {
            setDimmed(true) // Dimmed until placing a rotatable building (matches native BuildingRotate1..3)
        }
        btnShift = NativeToggleButton(
            context = context,
            iconKind = IconKind.SHIFT,
            label = "SHIFT",
            desc = "Multi-select (Shift+Click)",
            onModeChanged = { armed, held -> onShiftModeChanged(armed, held) }
        )
        btnOrder = NativeToggleButton(
            context = context,
            iconKind = IconKind.ORDER,
            label = "ORDER",
            desc = "Tap for one-shot order, long-press to lock continuous orders until selection clears",
            longPressLockMode = true,
            canLock = canLockOrder,
            onModeChanged = { armed, locked -> onOrderModeChanged(armed, locked) }
        )

        val btnSz = dpInt(56f)
        val gap = dpInt(8f)
        topRow.addView(btnHero, LinearLayout.LayoutParams(btnSz, btnSz).apply { marginEnd = gap })
        topRow.addView(btnRotate, LinearLayout.LayoutParams(btnSz, btnSz))
        botRow.addView(btnShift, LinearLayout.LayoutParams(btnSz, btnSz).apply { marginEnd = gap })
        botRow.addView(btnOrder, LinearLayout.LayoutParams(btnSz, btnSz))

        rightGrid.addView(topRow, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply { bottomMargin = gap })
        rightGrid.addView(botRow)
        rightGrid.setActionButtons(listOf(btnHero, btnRotate, btnShift, btnOrder))

        addView(
            rightGrid,
            LayoutParams(LayoutParams.WRAP_CONTENT, LayoutParams.WRAP_CONTENT, Gravity.END or Gravity.BOTTOM)
        )
        clipChildren = false
        clipToPadding = false
    }

    fun isCameraPadActive(): Boolean = cameraZone.isActive()

    fun updateLayoutForAspect(fill: Boolean, gameAspect: Float = 4f / 3f) {
        val clampedAspect = gameAspect.coerceIn(1.2f, 2.2f)
        if (aspectFill == fill && kotlin.math.abs(gameAspectRatio - clampedAspect) < 0.005f) {
            return
        }
        aspectFill = fill
        gameAspectRatio = clampedAspect
        cameraZone.reset()
        applyAlignedLayout(width, height)
    }

    fun setPlacingBuilding(placing: Boolean, canRotate: Boolean = true) {
        if (placingBuilding == placing && canRotateBuilding == canRotate) return
        placingBuilding = placing
        canRotateBuilding = canRotate
        if (placing) {
            btnOrder.setContextualAction(
                icon = IconKind.PLACE,
                text = "PLACE",
                plaqueStyle = WwHudArtCache.PlaqueStyle.FOCUS,
                inkColor = WwUiTokens.inkDark,
                onTap = { onPlaceConfirmTap() }
            )
            btnShift.setContextualAction(
                icon = IconKind.CANCEL,
                text = "CANCEL",
                plaqueStyle = WwHudArtCache.PlaqueStyle.CRIMSON,
                inkColor = WwUiTokens.inkLight,
                onTap = { onPlaceCancelTap() }
            )
            btnRotate.setHighlighted(canRotate)
            btnRotate.setDimmed(!canRotate)
        } else {
            btnOrder.clearContextualAction()
            btnShift.clearContextualAction()
            btnRotate.setHighlighted(false)
            btnRotate.setDimmed(true)
        }
    }

    fun disarmShiftIfOneShot() {
        btnShift.disarmIfOneShot()
    }

    fun disarmOrderIfOneShot() {
        btnOrder.disarmIfOneShot()
    }

    fun clearOrderLock() {
        btnOrder.clearLock()
    }

    fun resetAll() {
        cameraZone.reset()
        btnHero.reset()
        btnRotate.reset()
        btnShift.reset()
        btnOrder.reset()
    }

    override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
        super.onSizeChanged(w, h, oldw, oldh)
        applyAlignedLayout(w, h)
    }

    override fun onLayout(changed: Boolean, left: Int, top: Int, right: Int, bottom: Int) {
        super.onLayout(changed, left, top, right, bottom)
        updateSystemGestureExclusion()
    }

    /**
     * Exclude the right-edge action button grid (ORDER/SHIFT/HERO/ROT) and left-edge compass
     * from Android 10+ edge-swipe Back gestures so pressing near the bezel never gets eaten
     * or delayed by the OS gesture recognizer. Respects Android's 200dp per-edge cap.
     */
    private fun updateSystemGestureExclusion() {
        if (width <= 0 || height <= 0) return
        val maxEdgeH = dpInt(196f)
        val rects = ArrayList<Rect>(2)

        if (rightGrid.width > 0 && rightGrid.height > 0) {
            val pad = dpInt(8f)
            val rb = (rightGrid.bottom + pad).coerceAtMost(height)
            val rt = maxOf(rightGrid.top - pad, rb - maxEdgeH).coerceAtLeast(0)
            val rl = (rightGrid.left - pad).coerceAtLeast(0)
            rects.add(Rect(rl, rt, width, rb))
        }

        if (cameraZone.width > 0 && cameraZone.height > 0) {
            val cb = cameraZone.bottom.coerceAtMost(height)
            val ct = maxOf(cameraZone.top, cb - maxEdgeH).coerceAtLeast(0)
            val cr = cameraZone.right.coerceAtMost(width)
            if (cr > 0 && cb > ct) {
                rects.add(Rect(0, ct, cr, cb))
            }
        }

        ViewCompat.setSystemGestureExclusionRects(this, rects)
    }

    private fun rebuildRightRail(verticalRail: Boolean, btnSizePx: Int, gapPx: Int) {
        if (verticalRail != rightRailVertical) {
            rightRailVertical = verticalRail
            topRow.removeAllViews()
            botRow.removeAllViews()
            rightGrid.removeAllViews()
            if (verticalRail) {
                val order = listOf(btnHero, btnRotate, btnShift, btnOrder)
                for (i in order.indices) {
                    rightGrid.addView(order[i], LinearLayout.LayoutParams(btnSizePx, btnSizePx).apply {
                        bottomMargin = if (i < order.lastIndex) gapPx else 0
                    })
                }
            } else {
                topRow.addView(btnHero, LinearLayout.LayoutParams(btnSizePx, btnSizePx).apply { marginEnd = gapPx })
                topRow.addView(btnRotate, LinearLayout.LayoutParams(btnSizePx, btnSizePx))
                botRow.addView(btnShift, LinearLayout.LayoutParams(btnSizePx, btnSizePx).apply { marginEnd = gapPx })
                botRow.addView(btnOrder, LinearLayout.LayoutParams(btnSizePx, btnSizePx))
                rightGrid.addView(topRow, LinearLayout.LayoutParams(
                    LinearLayout.LayoutParams.WRAP_CONTENT,
                    LinearLayout.LayoutParams.WRAP_CONTENT
                ).apply { bottomMargin = gapPx })
                rightGrid.addView(botRow)
            }
        } else {
            val btns = listOf(btnHero, btnRotate, btnShift, btnOrder)
            for (i in btns.indices) {
                (btns[i].layoutParams as? LinearLayout.LayoutParams)?.apply {
                    width = btnSizePx
                    height = btnSizePx
                    if (verticalRail) {
                        marginEnd = 0
                        bottomMargin = if (i < btns.lastIndex) gapPx else 0
                    } else {
                        bottomMargin = 0
                        marginEnd = if (i == 0 || i == 2) gapPx else 0
                    }
                }
            }
            if (!verticalRail) {
                (topRow.layoutParams as? LinearLayout.LayoutParams)?.bottomMargin = gapPx
            }
        }
        rightGrid.requestLayout()
    }

    private fun applyAlignedLayout(vw: Int, vh: Int) {
        if (vw <= 0 || vh <= 0) return

        val gameW = min(vw.toFloat(), vh * gameAspectRatio)
        val sideMarginPx = if (aspectFill) 0f else (vw - gameW) * 0.5f

        // Top right edge holds Quick Menu tab (10..64dp) + Back tab (70..114dp) -> keep 122dp top clearance
        val topTabsClearance = dp(122f)

        // Three crisp zero-overlap layout regimes:
        //  1. Classic 4:3 pillarbox  (side >= 122dp): Docked full Compass + 2x2 plaques in side bars
        //  2. Wide 16:9 pillarbox    (side >= 60dp):  Docked fitted Compass + 1x4 rail in side bars
        //  3. Full Wide edge-to-edge (side < 60dp):   Floating Compass above Minimap + compact 2x2
        //                                             plaques cleanly above Hero Barrel Portrait!
        val classicBar = !aspectFill && sideMarginPx >= dp(122f)
        val wideBar    = !aspectFill && !classicBar && sideMarginPx >= dp(60f)

        val zoneLp = cameraZone.layoutParams as LayoutParams
        val rightLp = rightGrid.layoutParams as LayoutParams

        val btnIdleAlpha: Float

        if (classicBar) {
            val compassDiam = min(dp(108f), sideMarginPx - dp(12f)).coerceAtLeast(dp(84f))
            zoneLp.width = sideMarginPx.toInt().coerceAtLeast(dpInt(132f))
            zoneLp.height = (vh * 0.62f).toInt().coerceAtLeast(dpInt(180f))
            zoneLp.marginStart = 0
            zoneLp.bottomMargin = dpInt(8f)
            cameraZone.configure(
                floating = false,
                captureWidthPx = sideMarginPx,
                compassRadiusPx = compassDiam * 0.5f,
                dockCenterX = sideMarginPx * 0.5f,
                dockBottomInsetPx = dp(18f) + compassDiam * 0.5f
            )

            val gapPx = dpInt(8f)
            val btnSizePx = min(dp(68f), (sideMarginPx - dp(16f)) * 0.5f).toInt().coerceAtLeast(dpInt(54f))
            rebuildRightRail(verticalRail = false, btnSizePx = btnSizePx, gapPx = gapPx)

            val railW = btnSizePx * 2 + gapPx
            val visEnd = ((sideMarginPx - railW) * 0.5f).toInt().coerceAtLeast(dpInt(6f))
            rightLp.marginEnd = (visEnd - rightHitPadPx).coerceAtLeast(0)
            rightLp.bottomMargin = (dpInt(14f) - rightHitPadPx).coerceAtLeast(0)
            btnIdleAlpha = 0.98f
        } else if (wideBar) {
            // Wide 16:9: Fitted docked Minimap-ring Compass cleanly inside left black bar (zero map overlap!)
            val compassDiam = min(dp(86f), sideMarginPx - dp(6f)).coerceAtLeast(dp(60f))
            zoneLp.width = maxOf(sideMarginPx.toInt(), (compassDiam + dp(20f)).toInt())
            zoneLp.height = (vh * 0.64f).toInt().coerceAtLeast(dpInt(180f))
            zoneLp.marginStart = 0
            zoneLp.bottomMargin = dpInt(10f)
            cameraZone.configure(
                floating = false,
                captureWidthPx = sideMarginPx,
                compassRadiusPx = compassDiam * 0.5f,
                dockCenterX = sideMarginPx * 0.5f,
                dockBottomInsetPx = dp(16f) + compassDiam * 0.5f
            )

            // 1x4 vertical rail 100% inside right black bar, height-clamped cleanly below top tabs!
            val gapPx = dpInt(6f)
            val botMargin = dpInt(12f)
            val maxStackH = (vh - topTabsClearance - botMargin).coerceAtLeast(dp(196f))
            val maxBtnByH = ((maxStackH - gapPx * 3) / 4f).toInt()
            val maxBtnByW = (sideMarginPx - dp(6f)).toInt()
            val btnSizePx = minOf(dpInt(58f), maxBtnByW, maxBtnByH).coerceAtLeast(dpInt(46f))
            rebuildRightRail(verticalRail = true, btnSizePx = btnSizePx, gapPx = gapPx)

            val visEnd = ((sideMarginPx - btnSizePx) * 0.5f).toInt().coerceAtLeast(dpInt(4f))
            rightLp.marginEnd = (visEnd - rightHitPadPx).coerceAtLeast(0)
            rightLp.bottomMargin = (botMargin - rightHitPadPx).coerceAtLeast(0)
            btnIdleAlpha = 0.96f
        } else {
            // Full Wide edge-to-edge:
            //  - Left: Floating on-demand Compass medallion safely above Minimap (blooms under thumb!)
            //  - Right: Ergonomic 2x2 grid cleanly above Hero Barrel Portrait — pulled slightly
            //           inward from bezel and excluded from Android back-edge gesture!
            val compassRadius = dp(46f)
            val aboveMinimap = (vh * 0.31f).toInt().coerceAtLeast(dpInt(110f))
            zoneLp.width = (compassRadius * 2f + dp(30f)).toInt()
            zoneLp.height = (vh - aboveMinimap - dpInt(48f)).coerceAtLeast(dpInt(140f))
            zoneLp.marginStart = 0
            zoneLp.bottomMargin = aboveMinimap
            cameraZone.configure(
                floating = true,
                captureWidthPx = dp(54f),
                compassRadiusPx = compassRadius,
                dockCenterX = dp(24f),
                dockBottomInsetPx = dp(42f)
            )

            val gapPx = dpInt(7f)
            val abovePortrait = (vh * 0.26f).toInt().coerceAtLeast(dpInt(94f))
            val availH = (vh - topTabsClearance - abovePortrait).coerceAtLeast(dp(100f))
            val maxBtnByH = ((availH - gapPx) / 2f).toInt()
            val btnSizePx = minOf(dpInt(54f), maxBtnByH).coerceAtLeast(dpInt(46f))
            rebuildRightRail(verticalRail = false, btnSizePx = btnSizePx, gapPx = gapPx)

            rightLp.marginEnd = (dpInt(14f) - rightHitPadPx).coerceAtLeast(0)
            rightLp.bottomMargin = (abovePortrait - rightHitPadPx).coerceAtLeast(0)
            btnIdleAlpha = 0.90f
        }

        cameraZone.layoutParams = zoneLp
        cameraZone.requestLayout()

        btnHero.idleAlpha = btnIdleAlpha; btnHero.refreshAlpha()
        btnRotate.idleAlpha = btnIdleAlpha; btnRotate.refreshAlpha()
        btnShift.idleAlpha = btnIdleAlpha; btnShift.refreshAlpha()
        btnOrder.idleAlpha = btnIdleAlpha; btnOrder.refreshAlpha()

        rightGrid.layoutParams = rightLp
        rightGrid.requestLayout()
        requestLayout()
        invalidate()
    }

    private enum class IconKind { HERO, ROTATE, SHIFT, ORDER, PLACE, CANCEL }

    /**
     * Action button grid container with a 10dp touch halo: any tap or long-press that lands
     * slightly outside a button edge (or in the gap between buttons) is transparently routed
     * to the nearest enabled action button so angled thumb presses never drop!
     */
    private class ActionGridContainer(context: Context) : LinearLayout(context) {
        private var buttons: List<View> = emptyList()
        private var forwardedTarget: View? = null
        private var forwardOffsetX = 0f
        private var forwardOffsetY = 0f
        private val childRect = Rect()

        fun setActionButtons(list: List<View>) {
            buttons = list
        }

        private fun findNearestButton(x: Float, y: Float): Pair<View, Rect>? {
            var bestView: View? = null
            var bestRect: Rect? = null
            var bestDist = Float.MAX_VALUE
            for (v in buttons) {
                if (v.visibility != View.VISIBLE || !v.isEnabled || v.width <= 0 || v.height <= 0) continue
                childRect.set(0, 0, v.width, v.height)
                try {
                    offsetDescendantRectToMyCoords(v, childRect)
                } catch (_: IllegalArgumentException) {
                    continue
                }
                val dx = when {
                    x < childRect.left -> childRect.left - x
                    x > childRect.right -> x - childRect.right
                    else -> 0f
                }
                val dy = when {
                    y < childRect.top -> childRect.top - y
                    y > childRect.bottom -> y - childRect.bottom
                    else -> 0f
                }
                val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
                if (dist < bestDist) {
                    bestDist = dist
                    bestView = v
                    bestRect = Rect(childRect)
                }
            }
            return if (bestView != null && bestRect != null) Pair(bestView, bestRect) else null
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    val found = findNearestButton(ev.x, ev.y) ?: return false
                    forwardedTarget = found.first
                    forwardOffsetX = -found.second.left.toFloat()
                    forwardOffsetY = -found.second.top.toFloat()
                    val copy = MotionEvent.obtain(ev)
                    copy.offsetLocation(forwardOffsetX, forwardOffsetY)
                    val handled = found.first.onTouchEvent(copy)
                    copy.recycle()
                    if (!handled) forwardedTarget = null
                    return handled
                }
                MotionEvent.ACTION_MOVE, MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    val target = forwardedTarget ?: return false
                    val copy = MotionEvent.obtain(ev)
                    copy.offsetLocation(forwardOffsetX, forwardOffsetY)
                    val handled = target.onTouchEvent(copy)
                    copy.recycle()
                    if (ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL) {
                        forwardedTarget = null
                    }
                    return handled
                }
            }
            return super.onTouchEvent(ev)
        }
    }

    /**
     * Native Westward Kingdoms Minimap-Frame Compass Pad:
     *  - Outer ring: Westward Kingdoms's real hand-painted circular `minimap_ring.png` (cropped directly
     *    from `minimapframe.png`) — matches the Minimap right next to it 100%!
     *  - Interior dial: Westward Kingdoms's real `leatherbackground.jpg` warm saddle leather with subtle
     *    hand-inked compass ticks.
     *  - Center knob: Matte hand-painted wooden medallion with dark espresso outline (zero shiny
     *    synthetic/AI-style radial gradients!).
     */
    private class NativeCompassZoneView(
        context: Context,
        private val onVecChanged: (Int, Int) -> Unit
    ) : View(context) {

        private var floatingMode = false
        private var captureWidthPx = 120f
        private var compassRadiusPx = 50f
        private var dockCenterX = 60f
        private var dockBottomInsetPx = 68f

        private var activePtrId = MotionEvent.INVALID_POINTER_ID
        private var anchorX = 0f
        private var anchorY = 0f
        private var knobNx = 0f
        private var knobNy = 0f
        private var drawnKnobNx = 0f
        private var drawnKnobNy = 0f
        private var drawnLitMask = -1
        private var lastDx = 0
        private var lastDy = 0
        private var litMask = 0

        private val d = resources.displayMetrics.density
        private val bmpPaint = Paint(Paint.ANTI_ALIAS_FLAG or Paint.FILTER_BITMAP_FLAG)
        private val shadowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#880A0401"); style = Paint.Style.FILL
        }
        private val leatherPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.parseColor("#FF7A4420")
        }
        private val dialVignettePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#521B0A03"); style = Paint.Style.FILL
        }
        private val inkTrackPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#66261004"); style = Paint.Style.STROKE; strokeWidth = 1.4f * d
        }
        private val inkLinePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#99321506"); style = Paint.Style.STROKE
            strokeWidth = 2.6f * d; strokeCap = Paint.Cap.ROUND
        }
        private val arrowIdlePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#CC2E1406"); style = Paint.Style.FILL
        }
        private val arrowActivePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = WwUiTokens.inkActiveArrow; style = Paint.Style.FILL
        }
        private val arrowStrokePaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#DD220E04"); style = Paint.Style.STROKE; strokeWidth = 1.1f * d
        }
        private val puckWoodPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            style = Paint.Style.FILL
            color = Color.parseColor("#FFC8893E")
        }
        private val puckRimSteel = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FF8C847A"); style = Paint.Style.STROKE; strokeWidth = 2.2f * d
        }
        private val puckDarkOutline = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FF210E04"); style = Paint.Style.STROKE; strokeWidth = 1.8f * d
        }
        private val puckCenterRing = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#BB3A1B08"); style = Paint.Style.STROKE; strokeWidth = 1.3f * d
        }
        private val puckCenterDot = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFE9CFA0"); style = Paint.Style.FILL
        }
        private val fallbackRingPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FF9A6228"); style = Paint.Style.STROKE; strokeWidth = 8f * d
        }

        private val srcRect = Rect()
        private val dstRect = RectF()
        private val arrowPath = Path()

        init {
            contentDescription = "Western compass 360-degree camera pan control"
            WwHudArtCache.makeLeatherShader(0.45f * d.coerceAtLeast(1f))?.let {
                leatherPaint.shader = it
            }
            WwHudArtCache.makeWoodTileShader(0.9f * d.coerceAtLeast(1f))?.let {
                puckWoodPaint.shader = it
            }
        }

        fun isActive(): Boolean = activePtrId != MotionEvent.INVALID_POINTER_ID

        fun configure(
            floating: Boolean,
            captureWidthPx: Float,
            compassRadiusPx: Float,
            dockCenterX: Float,
            dockBottomInsetPx: Float
        ) {
            this.floatingMode = floating
            this.captureWidthPx = captureWidthPx
            this.compassRadiusPx = compassRadiusPx
            this.dockCenterX = dockCenterX
            this.dockBottomInsetPx = dockBottomInsetPx
            invalidate()
        }

        fun reset() {
            activePtrId = MotionEvent.INVALID_POINTER_ID
            knobNx = 0f
            knobNy = 0f
            drawnKnobNx = 0f
            drawnKnobNy = 0f
            drawnLitMask = -1
            litMask = 0
            if (lastDx != 0 || lastDy != 0) {
                lastDx = 0
                lastDy = 0
                onVecChanged(0, 0)
            }
            invalidate()
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    if (ev.x > captureWidthPx) return false
                    if (!floatingMode) {
                        val cy = height - dockBottomInsetPx
                        if (ev.y < cy - compassRadiusPx * 1.65f) return false
                    }
                    activePtrId = ev.getPointerId(0)
                    val margin = compassRadiusPx + 6f * d
                    if (floatingMode) {
                        anchorX = ev.x.coerceIn(margin, (width - margin).coerceAtLeast(margin))
                        anchorY = ev.y.coerceIn(margin, (height - margin).coerceAtLeast(margin))
                    } else {
                        anchorX = dockCenterX.coerceIn(margin, (width - margin).coerceAtLeast(margin))
                        anchorY = (height - dockBottomInsetPx).coerceIn(margin, (height - margin).coerceAtLeast(margin))
                    }
                    updateFromPoint(ev.x, ev.y)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_MOVE -> {
                    val idx = ev.findPointerIndex(activePtrId)
                    if (idx >= 0) updateFromPoint(ev.getX(idx), ev.getY(idx))
                    return true
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    reset()
                    return true
                }
                MotionEvent.ACTION_POINTER_UP -> {
                    val idx = ev.actionIndex
                    if (ev.getPointerId(idx) == activePtrId) reset()
                    return true
                }
            }
            return activePtrId != MotionEvent.INVALID_POINTER_ID
        }

        private fun updateFromPoint(x: Float, y: Float) {
            val maxR = (compassRadiusPx * 0.64f).coerceAtLeast(22f)
            val dx = x - anchorX
            val dy = y - anchorY
            val dist = hypot(dx.toDouble(), dy.toDouble()).toFloat()
            val clamped = min(dist, maxR)
            val ang = atan2(dy.toDouble(), dx.toDouble())
            knobNx = if (dist > 0.5f) ((cos(ang) * clamped) / maxR).toFloat() else 0f
            knobNy = if (dist > 0.5f) ((sin(ang) * clamped) / maxR).toFloat() else 0f

            val dead = 0.16f
            val norm = (clamped / maxR).coerceIn(0f, 1f)
            var outDx = 0
            var outDy = 0
            var mask = 0
            if (norm > dead) {
                val lin = ((norm - dead) / (1f - dead)).coerceIn(0f, 1f)
                val curved = lin * lin
                outDx = (cos(ang) * curved * 1000.0).roundToInt().coerceIn(-1000, 1000)
                outDy = (sin(ang) * curved * 1000.0).roundToInt().coerceIn(-1000, 1000)
                val deg = Math.toDegrees(ang)
                if (deg > -157.5 && deg < -22.5) mask = mask or 4
                if (deg > 22.5 && deg < 157.5)   mask = mask or 8
                if (deg > -67.5 && deg < 67.5)   mask = mask or 2
                if (deg > 112.5 || deg < -112.5) mask = mask or 1
            }
            litMask = mask
            if (outDx != lastDx || outDy != lastDy) {
                lastDx = outDx
                lastDy = outDy
                onVecChanged(outDx, outDy)
            }
            val movedPx = hypot(((knobNx - drawnKnobNx) * maxR).toDouble(), ((knobNy - drawnKnobNy) * maxR).toDouble()).toFloat()
            if (movedPx >= 1.5f * d || litMask != drawnLitMask) {
                drawnKnobNx = knobNx
                drawnKnobNy = knobNy
                drawnLitMask = litMask
                invalidate()
            }
        }

        override fun onDraw(canvas: Canvas) {
            if (width <= 8 || height <= 8) return
            val active = activePtrId != MotionEvent.INVALID_POINTER_ID

            if (floatingMode && !active) {
                // Full Wide idle: compact authentic Minimap-ring medallion safely above the Minimap
                val hx = dockCenterX.coerceIn(20f * d, (captureWidthPx - 12f * d).coerceAtLeast(20f * d))
                val hy = (height - dockBottomInsetPx).coerceIn(24f * d, (height - 24f * d).coerceAtLeast(24f * d))
                val hr = 18f * d
                drawCompassDial(canvas, hx, hy, hr, active = false, compactHint = true)
                return
            }

            val r = compassRadiusPx.coerceAtLeast(26f * d)
            val cx = if (active) anchorX else dockCenterX.coerceIn(r + 3f * d, (width - r - 3f * d).coerceAtLeast(r + 3f * d))
            val cy = if (active) anchorY else (height - dockBottomInsetPx).coerceIn(r + 3f * d, (height - r - 3f * d).coerceAtLeast(r + 3f * d))

            drawCompassDial(canvas, cx, cy, r, active = active, compactHint = false)
        }

        private fun drawCompassDial(
            canvas: Canvas,
            cx: Float,
            cy: Float,
            r: Float,
            active: Boolean,
            compactHint: Boolean
        ) {
            // 1. Natural drop shadow
            canvas.drawCircle(cx, cy + 2.5f * d, r * 0.98f, shadowPaint)

            // 2. Saddle-leather interior dial (real Westward Kingdoms `leatherbackground.jpg`)
            val dialR = r * 0.78f
            canvas.drawCircle(cx, cy, dialR, leatherPaint)
            canvas.drawCircle(cx, cy, dialR, dialVignettePaint)

            if (!compactHint) {
                // Hand-inked inner track ring & faint diagonal compass rose ticks
                canvas.drawCircle(cx, cy, dialR * 0.56f, inkTrackPaint)
                val tIn = dialR * 0.62f
                val tOut = dialR * 0.80f
                for (i in 0 until 4) {
                    val a = PI * 0.25 + i * PI * 0.5
                    val ca = cos(a).toFloat()
                    val sa = sin(a).toFloat()
                    canvas.drawLine(cx + ca * tIn, cy + sa * tIn, cx + ca * tOut, cy + sa * tOut, inkTrackPaint)
                }
            }

            // 3. Hand-inked cardinal directional arrowheads
            val ar = dialR * (if (compactHint) 0.52f else 0.68f)
            val ah = dialR * (if (compactHint) 0.26f else 0.20f)
            drawTri(canvas, cx, cy - ar, 0f, -ah, ah * 0.70f, (litMask and 4) != 0)
            drawTri(canvas, cx, cy + ar, 0f,  ah, ah * 0.70f, (litMask and 8) != 0)
            drawTri(canvas, cx - ar, cy, -ah, 0f, ah * 0.70f, (litMask and 1) != 0)
            drawTri(canvas, cx + ar, cy,  ah, 0f, ah * 0.70f, (litMask and 2) != 0)

            // 4. Authentic hand-painted Westward Kingdoms circular `minimap_ring.png` bezel right on top!
            val ringBmp = WwHudArtCache.minimapRing
            if (ringBmp != null) {
                srcRect.set(0, 0, ringBmp.width, ringBmp.height)
                dstRect.set(cx - r, cy - r, cx + r, cy + r)
                canvas.drawBitmap(ringBmp, srcRect, dstRect, bmpPaint)
            } else {
                canvas.drawCircle(cx, cy, r * 0.86f, fallbackRingPaint)
                canvas.drawCircle(cx, cy, r * 0.96f, puckDarkOutline)
            }

            if (compactHint) {
                canvas.drawCircle(cx, cy, 2.4f * d, arrowIdlePaint)
                return
            }

            // 5. Matte hand-painted wooden & brushed-steel center thumb medallion (ZERO glossy digital orb!)
            val kx = cx + knobNx * (dialR * 0.46f)
            val ky = cy + knobNy * (dialR * 0.46f)
            if (active && hypot((kx - cx).toDouble(), (ky - cy).toDouble()) > 3f) {
                canvas.drawLine(cx, cy, kx, ky, inkLinePaint)
            }

            val kr = r * 0.26f
            canvas.drawCircle(kx, ky + 2f * d, kr, shadowPaint)
            canvas.drawCircle(kx, ky, kr, puckWoodPaint)
            canvas.drawCircle(kx, ky, kr - 1.2f * d, puckRimSteel)
            canvas.drawCircle(kx, ky, kr, puckDarkOutline)
            canvas.drawCircle(kx, ky, kr * 0.48f, puckCenterRing)
            canvas.drawCircle(kx, ky, kr * 0.18f, puckCenterDot)
            canvas.drawCircle(kx, ky, kr * 0.18f, arrowStrokePaint)
        }

        private fun drawTri(canvas: Canvas, px: Float, py: Float, vx: Float, vy: Float, halfW: Float, active: Boolean) {
            arrowPath.reset()
            arrowPath.moveTo(px + vx, py + vy)
            arrowPath.lineTo(
                px - vy * 0.5f - vx * 0.35f + (if (vy != 0f) -halfW else 0f),
                py + vx * 0.5f - vy * 0.35f + (if (vx != 0f) -halfW else 0f)
            )
            arrowPath.lineTo(
                px + vy * 0.5f - vx * 0.35f + (if (vy != 0f) halfW else 0f),
                py - vx * 0.5f - vy * 0.35f + (if (vx != 0f) halfW else 0f)
            )
            arrowPath.close()
            canvas.drawPath(arrowPath, if (active) arrowActivePaint else arrowIdlePaint)
            if (active) canvas.drawPath(arrowPath, arrowStrokePaint)
        }
    }

    /** Draws Westward Kingdoms's real hand-painted game icon bitmap for each action button. */
    private object NativeIcons {
        fun resolve(kind: IconKind, pressed: Boolean, lit: Boolean): Bitmap? = when (kind) {
            IconKind.HERO -> WwHudArtCache.iconHero
            IconKind.ROTATE -> when {
                pressed -> WwHudArtCache.iconRotDown ?: WwHudArtCache.iconRotUp
                lit -> WwHudArtCache.iconRotFocus ?: WwHudArtCache.iconRotUp
                else -> WwHudArtCache.iconRotUp
            }
            IconKind.SHIFT -> WwHudArtCache.iconShift
            IconKind.ORDER -> WwHudArtCache.iconOrder
            IconKind.PLACE -> WwHudArtCache.iconPlace
            IconKind.CANCEL -> WwHudArtCache.iconCancel
        }
    }

    /** Authentic 9-sliced `menubtn.png` wooden toggle plaque (`ORDER`/`PLACE` & `SHIFT`/`CANCEL`). */
    private class NativeToggleButton(
        context: Context,
        private val iconKind: IconKind,
        private val label: String,
        desc: String,
        private val longPressLockMode: Boolean = false,
        private val canLock: () -> Boolean = { true },
        private val onModeChanged: (armed: Boolean, secondary: Boolean) -> Unit
    ) : View(context) {

        var idleAlpha: Float = 0.96f
        private var armed = false
        private var held = false
        private var locked = false
        private var pressing = false
        private var longPressFired = false
        private var wasLockedOnDown = false
        private var downMs = 0L

        private val longPressRunnable = Runnable {
            if (longPressLockMode && pressing && ctxIcon == null) {
                longPressFired = true
                if (canLock()) {
                    locked = true
                    armed = false
                    performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
                    onModeChanged(false, true)
                } else {
                    // No settler currently selected: fall back cleanly to arming one-shot ORDER
                    // so a long press never silently disappears!
                    locked = false
                    armed = true
                    performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                    onModeChanged(true, false)
                }
                refreshAlpha()
                invalidate()
            }
        }

        private var ctxIcon: IconKind? = null
        private var ctxLabel: String? = null
        private var ctxPlaqueStyle: WwHudArtCache.PlaqueStyle = WwHudArtCache.PlaqueStyle.FOCUS
        private var ctxInkColor: Int = WwUiTokens.inkDark
        private var ctxOnTap: (() -> Unit)? = null
        private var ctxPressed = false

        private val d = resources.displayMetrics.density
        private val dstRect = RectF()
        private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER; typeface = WwHudArtCache.serifBold
        }
        private val pipFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = WwUiTokens.inkArmedPip; style = Paint.Style.FILL
        }
        private val pipStroke = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = WwUiTokens.inkDark; style = Paint.Style.STROKE; strokeWidth = 1.1f * d
        }
        private val lockPipFill = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = WwUiTokens.inkLockedPip; style = Paint.Style.FILL
        }
        private val lockPipRing = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = WwUiTokens.inkLockedRing; style = Paint.Style.STROKE; strokeWidth = 1.6f * d
        }

        init {
            contentDescription = desc
        }

        fun refreshAlpha() {
            alpha = if (ctxIcon != null || armed || held || locked || pressing) 1.0f else idleAlpha
        }

        fun setContextualAction(
            icon: IconKind,
            text: String,
            plaqueStyle: WwHudArtCache.PlaqueStyle,
            inkColor: Int,
            onTap: () -> Unit
        ) {
            removeCallbacks(longPressRunnable)
            if (armed || held || locked) {
                armed = false
                held = false
                locked = false
                onModeChanged(false, false)
            }
            pressing = false
            longPressFired = false
            ctxIcon = icon
            ctxLabel = text
            ctxPlaqueStyle = plaqueStyle
            ctxInkColor = inkColor
            ctxOnTap = onTap
            ctxPressed = false
            contentDescription = text
            refreshAlpha()
            invalidate()
        }

        fun clearContextualAction() {
            removeCallbacks(longPressRunnable)
            ctxIcon = null
            ctxLabel = null
            ctxOnTap = null
            ctxPressed = false
            pressing = false
            longPressFired = false
            contentDescription = label
            animatePressScale(false)
            refreshAlpha()
            invalidate()
        }

        fun disarmIfOneShot() {
            if (armed && !held) {
                armed = false
                onModeChanged(false, if (longPressLockMode) locked else false)
                refreshAlpha()
                invalidate()
            }
        }

        fun clearLock() {
            if (locked) {
                locked = false
                onModeChanged(armed, false)
                refreshAlpha()
                invalidate()
            }
        }

        fun reset() {
            removeCallbacks(longPressRunnable)
            armed = false
            held = false
            locked = false
            pressing = false
            longPressFired = false
            wasLockedOnDown = false
            ctxPressed = false
            animatePressScale(false)
            onModeChanged(false, false)
            refreshAlpha()
            invalidate()
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            if (ctxIcon != null) {
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        downMs = ev.eventTime
                        ctxPressed = true
                        animatePressScale(true)
                        invalidate()
                        return true
                    }
                    MotionEvent.ACTION_UP -> {
                        val dt = ev.eventTime - downMs
                        val slop = 16f * d
                        val inside = ev.x in -slop..(width + slop) && ev.y in -slop..(height + slop)
                        ctxPressed = false
                        animatePressScale(false)
                        if (dt < 650L && inside) ctxOnTap?.invoke()
                        invalidate()
                        return true
                    }
                    MotionEvent.ACTION_CANCEL -> {
                        ctxPressed = false
                        animatePressScale(false)
                        invalidate()
                        return true
                    }
                }
                return true
            }
            if (longPressLockMode) {
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> {
                        downMs = ev.eventTime
                        pressing = true
                        longPressFired = false
                        wasLockedOnDown = locked
                        performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
                        animatePressScale(true)
                        removeCallbacks(longPressRunnable)
                        if (!locked) {
                            postDelayed(longPressRunnable, 300L)
                        }
                        refreshAlpha()
                        invalidate()
                        return true
                    }
                    MotionEvent.ACTION_MOVE -> {
                        if (pressing && !longPressFired) {
                            val slop = 36f * d
                            if (ev.x < -slop || ev.x > width + slop || ev.y < -slop || ev.y > height + slop) {
                                removeCallbacks(longPressRunnable)
                            }
                        }
                        return true
                    }
                    MotionEvent.ACTION_UP -> {
                        removeCallbacks(longPressRunnable)
                        val slop = 36f * d
                        val inside = ev.x in -slop..(width + slop) && ev.y in -slop..(height + slop)
                        pressing = false
                        animatePressScale(false)
                        if (!longPressFired) {
                            if (wasLockedOnDown) {
                                locked = false
                                armed = false
                                onModeChanged(false, false)
                            } else if (inside) {
                                armed = !armed
                                onModeChanged(armed, false)
                            }
                        }
                        longPressFired = false
                        wasLockedOnDown = false
                        refreshAlpha()
                        invalidate()
                        return true
                    }
                    MotionEvent.ACTION_CANCEL -> {
                        removeCallbacks(longPressRunnable)
                        pressing = false
                        longPressFired = false
                        wasLockedOnDown = false
                        animatePressScale(false)
                        refreshAlpha()
                        invalidate()
                        return true
                    }
                }
                return true
            }
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    downMs = ev.eventTime
                    held = true
                    animatePressScale(true)
                    onModeChanged(armed, true)
                    refreshAlpha()
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    val dt = ev.eventTime - downMs
                    held = false
                    animatePressScale(false)
                    if (dt < 340L) {
                        armed = !armed
                    }
                    onModeChanged(armed, false)
                    refreshAlpha()
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    held = false
                    animatePressScale(false)
                    onModeChanged(armed, false)
                    refreshAlpha()
                    invalidate()
                    return true
                }
            }
            return true
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 4f || h <= 4f) return
            val pad = 1.5f * d
            dstRect.set(pad, pad, w - pad, h - pad - 1.5f * d)

            val cIcon = ctxIcon
            if (cIcon != null) {
                val style = if (ctxPressed && ctxPlaqueStyle == WwHudArtCache.PlaqueStyle.FOCUS) {
                    WwHudArtCache.PlaqueStyle.PRESSED
                } else {
                    ctxPlaqueStyle
                }
                WwHudArtCache.drawMenuButtonPlaque(canvas, dstRect, style, d)
                NativeIcons.resolve(cIcon, ctxPressed, true)?.let { bmp ->
                    WwHudArtCache.drawIconCentered(canvas, bmp, w * 0.5f, h * 0.40f, w * 0.52f, h * 0.44f)
                }
                drawLabel(canvas, ctxLabel ?: "", w, h, ctxInkColor)
                return
            }

            val lit = armed || held || locked
            val style = when {
                pressing && !lit -> WwHudArtCache.PlaqueStyle.PRESSED
                lit -> WwHudArtCache.PlaqueStyle.FOCUS
                else -> WwHudArtCache.PlaqueStyle.IDLE
            }
            WwHudArtCache.drawMenuButtonPlaque(canvas, dstRect, style, d)

            NativeIcons.resolve(iconKind, held || pressing, lit)?.let { bmp ->
                WwHudArtCache.drawIconCentered(canvas, bmp, w * 0.5f, h * 0.41f, w * 0.56f, h * 0.46f)
            }

            if (locked) {
                val px = w - pad - 8.5f * d
                val py = pad + 8.5f * d
                canvas.drawCircle(px, py, 4.4f * d, lockPipRing)
                canvas.drawCircle(px, py, 3.2f * d, lockPipFill)
                canvas.drawCircle(px, py, 3.2f * d, pipStroke)
            } else if (lit) {
                val px = w - pad - 8.5f * d
                val py = pad + 8.5f * d
                canvas.drawCircle(px, py, 3.0f * d, pipFill)
                canvas.drawCircle(px, py, 3.0f * d, pipStroke)
            }
            drawLabel(canvas, label, w, h, WwUiTokens.inkDark)
        }

        private fun drawLabel(canvas: Canvas, text: String, w: Float, h: Float, ink: Int) {
            labelPaint.textSize = (h * 0.175f).coerceAtLeast(8.5f * d)
            labelPaint.color = ink
            val ty = h * 0.79f - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
            canvas.drawText(text, w * 0.5f, ty, labelPaint)
        }
    }

    /** Authentic 9-sliced `menubtn.png` wooden action plaque (`HERO` & `ROT`). */
    private class NativeActionButton(
        context: Context,
        private val iconKind: IconKind,
        private val label: String,
        desc: String,
        private val onQuickTap: () -> Unit
    ) : View(context) {

        var idleAlpha: Float = 0.96f
        private var pressed = false
        private var highlighted = false
        private var dimmed = false
        private var downMs = 0L

        private val d = resources.displayMetrics.density
        private val dstRect = RectF()
        private val labelPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            textAlign = Paint.Align.CENTER; typeface = WwHudArtCache.serifBold; color = WwUiTokens.inkDark
        }

        init {
            contentDescription = desc
        }

        fun refreshAlpha() {
            alpha = when {
                dimmed -> 0.36f
                highlighted || pressed -> 1.0f
                else -> idleAlpha
            }
        }

        fun setHighlighted(on: Boolean) {
            if (highlighted == on) return
            highlighted = on
            refreshAlpha()
            invalidate()
        }

        fun setDimmed(on: Boolean) {
            if (dimmed == on) return
            dimmed = on
            isEnabled = !on
            if (on && pressed) {
                pressed = false
                animatePressScale(false)
            }
            refreshAlpha()
            invalidate()
        }

        fun reset() {
            pressed = false
            animatePressScale(false)
            refreshAlpha()
            invalidate()
        }

        override fun onTouchEvent(ev: MotionEvent): Boolean {
            if (dimmed) return false
            when (ev.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    pressed = true
                    downMs = ev.eventTime
                    refreshAlpha()
                    animatePressScale(true)
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_UP -> {
                    val dt = ev.eventTime - downMs
                    val slop = 28f * d
                    val inside = ev.x in -slop..(width + slop) && ev.y in -slop..(height + slop)
                    pressed = false
                    refreshAlpha()
                    animatePressScale(false)
                    if (dt < 800L && inside) onQuickTap()
                    invalidate()
                    return true
                }
                MotionEvent.ACTION_CANCEL -> {
                    reset()
                    return true
                }
            }
            return true
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 4f || h <= 4f) return
            val pad = 1.5f * d
            dstRect.set(pad, pad, w - pad, h - pad - 1.5f * d)

            val style = when {
                pressed -> WwHudArtCache.PlaqueStyle.PRESSED
                highlighted -> WwHudArtCache.PlaqueStyle.FOCUS
                else -> WwHudArtCache.PlaqueStyle.IDLE
            }
            WwHudArtCache.drawMenuButtonPlaque(canvas, dstRect, style, d)

            NativeIcons.resolve(iconKind, pressed, highlighted)?.let { bmp ->
                WwHudArtCache.drawIconCentered(canvas, bmp, w * 0.5f, h * 0.41f, w * 0.56f, h * 0.46f)
            }

            labelPaint.textSize = (h * 0.175f).coerceAtLeast(8.5f * d)
            val ty = h * 0.79f - (labelPaint.descent() + labelPaint.ascent()) * 0.5f
            canvas.drawText(label, w * 0.5f, ty, labelPaint)
        }
    }
}
