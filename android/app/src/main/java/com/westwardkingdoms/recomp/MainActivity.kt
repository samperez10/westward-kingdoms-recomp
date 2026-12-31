package com.westwardkingdoms.recomp

import android.animation.ValueAnimator
import android.app.AlertDialog
import android.content.ClipData
import android.content.ClipboardManager
import android.content.Context
import android.content.res.AssetManager
import android.graphics.Canvas
import android.graphics.Color
import android.graphics.LinearGradient
import android.graphics.Paint
import android.graphics.RadialGradient
import android.graphics.RectF
import android.graphics.Shader
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.util.TypedValue
import android.view.Gravity
import android.view.InputDevice
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.Surface
import android.view.SurfaceHolder
import android.view.View
import android.view.WindowManager
import android.view.animation.LinearInterpolator
import android.view.inputmethod.InputMethodManager
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.ScrollView
import android.widget.TextView
import android.widget.Toast
import androidx.activity.OnBackPressedCallback
import androidx.appcompat.app.AppCompatActivity
import androidx.core.view.ViewCompat
import androidx.core.view.WindowCompat
import androidx.core.view.WindowInsetsCompat
import androidx.core.view.WindowInsetsControllerCompat
import java.io.File
import java.util.concurrent.CountDownLatch
import java.util.concurrent.atomic.AtomicInteger
import kotlin.math.abs
import kotlin.math.hypot
import kotlin.math.max

class MainActivity : AppCompatActivity(), SurfaceHolder.Callback {

    companion object {
        init {
            System.loadLibrary("westwardkingdoms")
        }

        private const val STATE_IME_VISIBLE  = 1 shl 0
        private const val STATE_IME_NUMERIC  = 1 shl 1
        private const val STATE_QUIT         = 1 shl 2
        private const val STATE_IN_GAME      = 1 shl 3
        private const val STATE_FIRST_FRAME     = 1 shl 5
        private const val STATE_PLACING_BLDG    = 1 shl 6
        private const val STATE_CAN_ROTATE_BLDG = 1 shl 7
        private const val STATE_HAS_SELECTION   = 1 shl 8

        private const val PREFS_NAME = "westwardkingdoms_prefs"
        private const val PREF_VIEW_MODE = "view_mode_v2"
        private const val PREF_PERF_MODE = "perf_mode"
        private const val PREF_TOUCH_PAD = "touch_pad_enabled"
        private const val PREF_TWO_FINGER_ORBIT = "two_finger_orbit"
        private const val PREF_CAM_SPEED = "cam_speed_level"
        private const val PREF_SHOW_FPS = "show_fps"

        private const val VIEW_CLASSIC_43 = 0 // Default: original 1024x768 everywhere
        private const val VIEW_WIDE_16_9  = 1 // 1366x768 in-game Hor+, 1024x768 menus
        private const val VIEW_FULL_WIDE  = 2 // device-aspect up to 1600x768 in-game Hor+, 1024x768 menus

        private val CAM_SPEED_PCT = intArrayOf(28, 45, 70) // Slow, Normal, Fast

        private const val BTN_LEFT  = 1
        private const val BTN_RIGHT = 2

        private const val TWO_FINGER_TAP_MAX_MS = 240L
        private const val TWO_FINGER_SLOP_PX = 24f
        private const val PINCH_STEP_PX = 36f
        private const val STALL_WATCHDOG_MS = 8000L
    }

    private lateinit var gameView: GameSurfaceView
    private lateinit var touchControls: WwTouchControlsOverlay
    private lateinit var floatingImeBar: WwFloatingImeBar
    private lateinit var quickMenu: WwQuickMenuOverlay
    private lateinit var fpsBadge: TextView
    private var splashOverlay: View? = null
    private var splashProgressBar: MedievalProgressBar? = null
    private var splashStatusLabel: TextView? = null
    private var splashPulseAnim: ValueAnimator? = null
    private var splashDotTick = 0
    private var displayedProgress = 0f
    private var splashFadingOut = false
    private val mainHandler = Handler(Looper.getMainLooper())

    private var viewMode = VIEW_CLASSIC_43
    private var touchPadEnabled = true
    private var twoFingerOrbit = false
    private var showFps = false
    private var shiftArmed = false
    private var shiftHeld = false
    private var orderArmed = false
    private var orderLocked = false
    private var hasSelection = false
    private var placingBuilding = false
    private var canRotateBuilding = false
    private var placePreviewX = 0f
    private var placePreviewY = 0f
    private var imeFieldFocused = false
    private var imeNumeric = false
    private var keyboardVisible = false
    private var imeBottomPx = 0
    private var activityPaused = false
    private var fatalShown = false
    private var stallDialogShowing = false
    private var helpDialogShowing = false
    private var lastObservedFrame = -1L
    private var lastFrameAdvanceMs = 0L

    // Multi-touch 3D RTS gesture state machine for Westward Kingdoms:
    //   - Left-Thumb Brass Compass    -> Independent Torque MoveManager camera panning
    //   - 1-finger tap/drag           -> Native Left-Mouse (select, command, lasso box-select)
    //                                    or hover-only preview while placing a building!
    //   - 2-finger drag               -> Smooth Direct Map Pan (default) or 3D Camera Orbit (toggle)
    //   - 2-finger pinch in/out       -> Native WM_MOUSEWHEEL 3D camera zoom
    //   - 2-finger quick tap          -> Native Right-Click (cancel/secondary order)
    private enum class GestureMode {
        IDLE, ONE_FINGER_LMB, ONE_FINGER_RMB, ONE_FINGER_PLACE_PREVIEW,
        TWO_FINGER_PENDING, TWO_FINGER_PAN, TWO_FINGER_ROTATE, TWO_FINGER_PINCH
    }
    private var gestureMode = GestureMode.IDLE
    private var primaryPtrId = MotionEvent.INVALID_POINTER_ID
    private var hwMouseButtons = 0
    private var lastX = 0f
    private var lastY = 0f
    private var twoDownTime = 0L
    private var twoMidStartX = 0f
    private var twoMidStartY = 0f
    private var twoLastPanX = 0f
    private var twoLastPanY = 0f
    private var twoLastPanMs = 0L
    private var twoPanVelX = 0f
    private var twoPanVelY = 0f
    private var twoStartDist = 0f
    private var twoLastPinchDist = 0f
    private val stopTwoFingerPanRunnable = Runnable {
        if (gestureMode == GestureMode.TWO_FINGER_PAN && !touchControls.isCameraPadActive()) {
            twoPanVelX = 0f
            twoPanVelY = 0f
            nativeSetCameraPadVec(0, 0)
        }
    }

    private val uiPollRunnable = object : Runnable {
        override fun run() {
            val st = nativeGetUiState()
            if ((st and STATE_QUIT) != 0 && !fatalShown) {
                finish()
                return
            }

            if (splashOverlay != null && !splashFadingOut) {
                val packed = nativeGetLoadProgress()
                val stage = (packed ushr 8) and 0xFF
                val targetPct = if ((st and STATE_FIRST_FRAME) != 0) 100 else (packed and 0xFF)
                displayedProgress = if (targetPct >= 100) {
                    100f
                } else {
                    max(displayedProgress, displayedProgress + (targetPct - displayedProgress) * 0.35f)
                }
                val pctInt = displayedProgress.toInt().coerceIn(0, 100)
                splashProgressBar?.setProgress(displayedProgress / 100f)
                val stageText = when (stage) {
                    0 -> "Loading Westward Kingdoms binary"
                    1 -> "Initializing Torque engine"
                    2 -> "Starting OpenGL & OpenAL"
                    3 -> "Loading Kingdoms assets"
                    4 -> "Preparing 3D world"
                    else -> "Ready!"
                }
                splashDotTick = (splashDotTick + 1) % 24
                val dots = when {
                    stage >= 5 -> ""
                    splashDotTick < 6 -> "."
                    splashDotTick < 12 -> ".."
                    splashDotTick < 18 -> "..."
                    else -> ".."
                }
                splashStatusLabel?.text = if (stage >= 5) "Ready! 100%" else "$stageText$dots  $pctInt%"

                if ((st and STATE_FIRST_FRAME) != 0) {
                    splashFadingOut = true
                    val sp = splashOverlay
                    val bar = splashProgressBar
                    val pulse = splashPulseAnim
                    mainHandler.postDelayed({
                        splashOverlay = null
                        splashProgressBar = null
                        splashStatusLabel = null
                        splashPulseAnim = null
                        sp?.animate()?.alpha(0f)?.setDuration(280)?.withEndAction {
                            bar?.stopAnimation()
                            pulse?.cancel()
                            sp.visibility = View.GONE
                        }?.start()
                    }, 160)
                }
            }

            val wantIme = (st and STATE_IME_VISIBLE) != 0
            val wantNum = (st and STATE_IME_NUMERIC) != 0
            if (wantIme != imeFieldFocused || (wantIme && wantNum != imeNumeric)) {
                imeFieldFocused = wantIme
                imeNumeric = wantNum
                gameView.numericMode = wantNum
                if (wantIme) {
                    openFloatingIme()
                } else {
                    closeFloatingIme(hideSoftInput = true)
                }
            }

            // Sync active 3D building placement mode (PlayGui attached ghost at 0x0090a298),
            // native rotation eligibility (PlayGui BuildingRotate1/2/3), and live settler selection
            val nowInGame = (st and STATE_IN_GAME) != 0
            val nowPlacing = (st and STATE_PLACING_BLDG) != 0 && nowInGame
            val nowCanRotate = nowPlacing && (st and STATE_CAN_ROTATE_BLDG) != 0
            val nowHasSelection = (st and STATE_HAS_SELECTION) != 0 && nowInGame
            hasSelection = nowHasSelection
            if (orderLocked && (!nowHasSelection || nowPlacing || !nowInGame)) {
                touchControls.clearOrderLock()
            }
            if (nowPlacing != placingBuilding || nowCanRotate != canRotateBuilding) {
                val enteredPlacement = nowPlacing && !placingBuilding
                placingBuilding = nowPlacing
                canRotateBuilding = nowCanRotate
                touchControls.setPlacingBuilding(nowPlacing, nowCanRotate)
                if (enteredPlacement) {
                    // Nudge the newly picked building ghost to center of 3D playfield so it
                    // pops cleanly into view instead of sitting hidden under the bottom Build bar.
                    val cx = gameView.width * 0.5f
                    val cy = gameView.height * 0.44f
                    if (cx > 0f && cy > 0f) {
                        placePreviewX = cx
                        placePreviewY = cy
                        lastX = cx
                        lastY = cy
                        nativeMouseMove(cx, cy, true)
                    }
                }
            }

            // Show touch controls STRICTLY inside active PlayGui gameplay!
            val showPad = touchPadEnabled && (st and STATE_IN_GAME) != 0 && !imeFieldFocused
            val wantVis = if (showPad) View.VISIBLE else View.GONE
            if (touchControls.visibility != wantVis) {
                if (wantVis != View.VISIBLE) {
                    touchControls.setPlacingBuilding(false, false)
                    placingBuilding = false
                    canRotateBuilding = false
                    touchControls.resetAll()
                }
                touchControls.visibility = wantVis
            }

            // Optional FPS counter badge
            if (showFps && (st and STATE_FIRST_FRAME) != 0) {
                val fps10 = nativeGetFpsX10()
                fpsBadge.text = String.format("%.1f FPS", fps10 / 10.0f)
                fpsBadge.visibility = View.VISIBLE
            } else {
                fpsBadge.visibility = View.GONE
            }

            // 8-second stall watchdog (only after first frame, while active & unpaused)
            if ((st and STATE_FIRST_FRAME) != 0 && !activityPaused && !fatalShown && !stallDialogShowing) {
                val fc = nativeGetFrameCount()
                val now = SystemClock.uptimeMillis()
                if (fc < 0L) {
                    lastFrameAdvanceMs = now
                } else if (fc != lastObservedFrame) {
                    lastObservedFrame = fc
                    lastFrameAdvanceMs = now
                } else if (lastFrameAdvanceMs > 0L && (now - lastFrameAdvanceMs) >= STALL_WATCHDOG_MS) {
                    stallDialogShowing = true
                    showStallDialog(nativeGetStallInfo())
                }
            }
            mainHandler.postDelayed(this, if (splashOverlay != null) 40L else 100L)
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        WindowCompat.setDecorFitsSystemWindows(window, false)

        WwHudArtCache.init(this)

        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        val savedViewMode = prefs.getInt(PREF_VIEW_MODE, VIEW_CLASSIC_43).coerceIn(0, 2)
        val savedPerfMode = prefs.getBoolean(PREF_PERF_MODE, false)
        val savedTouchPad = prefs.getBoolean(PREF_TOUCH_PAD, true)
        val savedTwoFingerOrbit = prefs.getBoolean(PREF_TWO_FINGER_ORBIT, false)
        val savedCamSpeed = prefs.getInt(PREF_CAM_SPEED, 1).coerceIn(0, 2)
        showFps = prefs.getBoolean(PREF_SHOW_FPS, false)
        viewMode = savedViewMode
        touchPadEnabled = savedTouchPad
        twoFingerOrbit = savedTwoFingerOrbit
        nativeSetAspectFill(false) // Never stretch! Widescreen uses true native Hor+ resolution.
        applyViewMode(savedViewMode)
        nativeSetRenderScale(if (savedPerfMode) 75 else 100)
        nativeSetCameraSpeed(CAM_SPEED_PCT[savedCamSpeed])
        nativeSetMuted(false)

        val root = FrameLayout(this).apply {
            isMotionEventSplittingEnabled = true
        }
        gameView = GameSurfaceView(this).apply {
            holder.addCallback(this@MainActivity)
            onImeChar = { ch -> nativeChar(ch) }
            onImeKey = { vk, down -> nativeKey(vk, down) }
            onImeDone = { closeFloatingIme(hideSoftInput = true) }
            setOnTouchListener { _, ev -> handleTouchEvent(ev) }
            setOnGenericMotionListener { _, ev -> handleGenericMotion(ev) }
        }
        root.addView(gameView, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        touchControls = WwTouchControlsOverlay(
            context = this,
            onCameraPadVec = { dx, dy ->
                nativeSetCameraPadVec(dx, dy)
                if ((dx != 0 || dy != 0) &&
                    (gestureMode == GestureMode.ONE_FINGER_LMB || gestureMode == GestureMode.ONE_FINGER_PLACE_PREVIEW)
                ) {
                    nativeMouseMove(lastX, lastY, true)
                }
            },
            onShiftModeChanged = { armed, held ->
                shiftArmed = armed
                shiftHeld = held
            },
            onOrderModeChanged = { armed, locked ->
                orderArmed = armed
                orderLocked = locked
            },
            canLockOrder = {
                !placingBuilding && ((nativeGetUiState() and STATE_HAS_SELECTION) != 0)
            },
            onRotateTap = {
                if (placingBuilding && canRotateBuilding) {
                    nativeKey('R'.code, true)
                    nativeKey('R'.code, false)
                }
            },
            onHeroTap = {
                nativeKey(0x70, true) // VK_F1 (Select Hero in Westward Kingdoms)
                nativeKey(0x70, false)
            },
            onPlaceConfirmTap = {
                val px = if (placePreviewX > 0f) placePreviewX else gameView.width * 0.5f
                val py = if (placePreviewY > 0f) placePreviewY else gameView.height * 0.44f
                nativeMouseMove(px, py, true)
                nativeMouseButton(BTN_LEFT, true, px, py, false)
                mainHandler.postDelayed({
                    nativeMouseButton(BTN_LEFT, false, px, py, false)
                }, 40L)
            },
            onPlaceCancelTap = {
                val px = if (placePreviewX > 0f) placePreviewX else gameView.width * 0.5f
                val py = if (placePreviewY > 0f) placePreviewY else gameView.height * 0.44f
                nativeMouseMove(px, py, true)
                nativeMouseButton(BTN_RIGHT, true, px, py, false)
                mainHandler.postDelayed({
                    nativeMouseButton(BTN_RIGHT, false, px, py, false)
                }, 40L)
            }
        ).apply {
            updateLayoutForAspect(false, computeWideTargetWidth(savedViewMode).coerceAtLeast(1024).toFloat() / 768f)
        }
        root.addView(touchControls, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        floatingImeBar = WwFloatingImeBar(
            context = this,
            onSendChar = { ch -> nativeChar(ch) },
            onSendKey = { vk, down -> nativeKey(vk, down) },
            onSubmitDone = {
                keyboardVisible = false
                nativeSetImeInset(0)
                applyImmersiveMode()
            },
            onDismissOnly = {
                keyboardVisible = false
                nativeSetImeInset(0)
                applyImmersiveMode()
            }
        )
        root.addView(floatingImeBar, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        val dp = resources.displayMetrics.density
        fpsBadge = TextView(this).apply {
            text = "60.0 FPS"
            setTextColor(Color.parseColor("#FFF7E9CE"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
            typeface = Typeface.MONOSPACE
            setPadding((8 * dp).toInt(), (4 * dp).toInt(), (8 * dp).toInt(), (4 * dp).toInt())
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#AA24140A"))
                setStroke((1 * dp).toInt(), Color.parseColor("#AAC89B54"))
                cornerRadius = 6 * dp
            }
            visibility = View.GONE
        }
        root.addView(fpsBadge, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.TOP or Gravity.START
        ).apply {
            topMargin = (10 * dp).toInt()
            marginStart = (10 * dp).toInt()
        })

        val splash = buildStartupSplash()
        splashOverlay = splash
        root.addView(splash, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        quickMenu = WwQuickMenuOverlay(
            context = this,
            initialViewMode = savedViewMode,
            initialPerfMode = savedPerfMode,
            initialTouchPad = savedTouchPad,
            initialTwoFingerOrbit = savedTwoFingerOrbit,
            initialCamSpeedLevel = savedCamSpeed,
            initialShowFps = showFps,
            onCycleViewMode = { mode ->
                val idx = mode.coerceIn(0, 2)
                viewMode = idx
                prefs.edit().putInt(PREF_VIEW_MODE, idx).apply()
                applyViewMode(idx)
            },
            onTogglePerfMode = { enabled ->
                prefs.edit().putBoolean(PREF_PERF_MODE, enabled).apply()
                nativeSetRenderScale(if (enabled) 75 else 100)
            },
            onToggleTouchPad = { enabled ->
                touchPadEnabled = enabled
                if (!enabled) touchControls.resetAll()
                prefs.edit().putBoolean(PREF_TOUCH_PAD, enabled).apply()
            },
            onToggleTwoFingerOrbit = { orbit ->
                twoFingerOrbit = orbit
                prefs.edit().putBoolean(PREF_TWO_FINGER_ORBIT, orbit).apply()
            },
            onCycleCamSpeed = { level ->
                val idx = level.coerceIn(0, 2)
                prefs.edit().putInt(PREF_CAM_SPEED, idx).apply()
                nativeSetCameraSpeed(CAM_SPEED_PCT[idx])
            },
            onToggleFps = { enabled ->
                showFps = enabled
                prefs.edit().putBoolean(PREF_SHOW_FPS, enabled).apply()
            },
            onOpenHelp = { showControlsHelpDialog() },
            onBackTap = { handleUnifiedBack() }
        )
        root.addView(quickMenu, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        setContentView(root)
        applyImmersiveMode()

        ViewCompat.setOnApplyWindowInsetsListener(root) { _, insets ->
            val imeVisibleNow = insets.isVisible(WindowInsetsCompat.Type.ime())
            val imeBottom = insets.getInsets(WindowInsetsCompat.Type.ime()).bottom
            imeBottomPx = imeBottom
            keyboardVisible = imeVisibleNow && imeBottom > 0
            floatingImeBar.updateImeBottomInset(imeBottom)
            if (keyboardVisible) {
                nativeSetImeInset(imeBottom + floatingImeBar.getBarHeightPx())
            } else {
                // User dismissed keyboard via Back / keyboard chevron: close floating bar cleanly
                // while leaving Torque's edit box focused so tapping the box again reopens it!
                if (floatingImeBar.isOpen()) {
                    floatingImeBar.close(hideSoftInput = false)
                }
                nativeSetImeInset(0)
                applyImmersiveMode()
            }
            insets
        }

        onBackPressedDispatcher.addCallback(this, object : OnBackPressedCallback(true) {
            override fun handleOnBackPressed() {
                handleUnifiedBack()
            }
        })

        val saveDir = File(filesDir, "saves").apply { mkdirs() }
        checkAndShowPreviousCrashReport(File(saveDir, "last_crash.txt"))
        nativeStart(assets, saveDir.absolutePath)

        if ((nativeGetUiState() and STATE_FIRST_FRAME) != 0) {
            splashProgressBar?.stopAnimation()
            splashPulseAnim?.cancel()
            splashPulseAnim = null
            splashOverlay?.visibility = View.GONE
            splashOverlay = null
            splashProgressBar = null
            splashStatusLabel = null
        }

        mainHandler.post(uiPollRunnable)
    }

    private fun buildStartupSplash(): View {
        val dp = resources.displayMetrics.density
        val container = FrameLayout(this).apply {
            isClickable = true
        }
        val backdrop = KingdomSplashBackdrop(this)
        container.addView(backdrop, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.MATCH_PARENT,
            FrameLayout.LayoutParams.MATCH_PARENT
        ))

        val col = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            gravity = Gravity.CENTER
        }

        val logo = ImageView(this).apply {
            setImageResource(R.drawable.ic_wwk_fg)
            scaleType = ImageView.ScaleType.FIT_CENTER
        }
        col.addView(logo, LinearLayout.LayoutParams((180 * dp).toInt(), (180 * dp).toInt()))

        val subtitle = TextView(this).apply {
            text = "WESTWARD KINGDOMS"
            setTextColor(Color.parseColor("#FFD9B372"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11.5f)
            letterSpacing = 0.22f
            typeface = Typeface.create("serif", Typeface.BOLD)
            gravity = Gravity.CENTER
            setPadding(0, (2 * dp).toInt(), 0, (12 * dp).toInt())
        }
        col.addView(subtitle)

        val bar = MedievalProgressBar(this)
        splashProgressBar = bar
        col.addView(bar, LinearLayout.LayoutParams((280 * dp).toInt(), (18 * dp).toInt()))

        val label = TextView(this).apply {
            text = "Loading Westward Kingdoms binary.  5%"
            setTextColor(Color.parseColor("#FFF7E9CE"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13f)
            typeface = Typeface.DEFAULT_BOLD
            gravity = Gravity.CENTER
            setPadding(0, (10 * dp).toInt(), 0, 0)
        }
        splashStatusLabel = label
        col.addView(label)

        container.addView(col, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.CENTER
        ))

        val recompVer = getRecompVersionName()
        val credits = TextView(this).apply {
            text = "Android Recomp v$recompVer\nPort by xnote12"
            setTextColor(Color.parseColor("#B8D9C3A0"))
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 11f)
            typeface = Typeface.MONOSPACE
            setLineSpacing(2f * dp, 1f)
        }
        container.addView(credits, FrameLayout.LayoutParams(
            FrameLayout.LayoutParams.WRAP_CONTENT,
            FrameLayout.LayoutParams.WRAP_CONTENT,
            Gravity.BOTTOM or Gravity.START
        ).apply {
            marginStart = (20 * dp).toInt()
            bottomMargin = (16 * dp).toInt()
        })

        // Smooth 60fps breathing lantern glow & gentle emblem float (cancelled on dismiss)
        val pulse = ValueAnimator.ofFloat(0f, 1f).apply {
            duration = 2200L
            repeatMode = ValueAnimator.REVERSE
            repeatCount = ValueAnimator.INFINITE
            addUpdateListener { anim ->
                val v = anim.animatedValue as Float
                backdrop.setGlowPulse(v)
                val sc = 0.985f + 0.03f * v
                logo.scaleX = sc
                logo.scaleY = sc
            }
            start()
        }
        splashPulseAnim = pulse
        return container
    }

    private class KingdomSplashBackdrop(context: Context) : View(context) {
        private var glowPulse = 0f
        private val bgPaint = Paint(Paint.ANTI_ALIAS_FLAG)
        private val auraPaint = Paint(Paint.ANTI_ALIAS_FLAG)

        fun setGlowPulse(v: Float) {
            glowPulse = v
            invalidate()
        }

        override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
            super.onSizeChanged(w, h, oldw, oldh)
            if (w > 0 && h > 0) {
                val radius = max(w, h) * 0.72f
                bgPaint.shader = RadialGradient(
                    w * 0.5f, h * 0.45f, radius,
                    intArrayOf(
                        Color.parseColor("#FF29160A"),
                        Color.parseColor("#FF140A04"),
                        Color.parseColor("#FF080402")
                    ),
                    floatArrayOf(0f, 0.55f, 1f),
                    Shader.TileMode.CLAMP
                )
            }
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 0f || h <= 0f) return
            canvas.drawRect(0f, 0f, w, h, bgPaint)
            val cx = w * 0.5f
            val cy = h * 0.43f
            val r = (minOf(w, h) * (0.34f + 0.05f * glowPulse)).coerceAtLeast(16f)
            val alpha = (34 + (26 * glowPulse).toInt()).coerceIn(0, 255)
            auraPaint.shader = RadialGradient(
                cx, cy, r,
                Color.argb(alpha, 245, 185, 76),
                Color.TRANSPARENT,
                Shader.TileMode.CLAMP
            )
            canvas.drawCircle(cx, cy, r, auraPaint)
        }
    }

    private class MedievalProgressBar(context: Context) : View(context) {
        private var progress = 0.05f
        private var shimmerPhase = 0f
        private val rect = RectF()
        private val fillRect = RectF()
        private val sheenRect = RectF()
        private val troughPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FF261409"); style = Paint.Style.FILL
        }
        private val borderPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#FFD2A35A"); style = Paint.Style.STROKE; strokeWidth = 3f
        }
        private val fillPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        private val sheenPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#44FFF8DC"); style = Paint.Style.FILL
        }
        private val shimmerPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply { style = Paint.Style.FILL }
        private val tipGlowPaint = Paint(Paint.ANTI_ALIAS_FLAG).apply {
            color = Color.parseColor("#BBFFF4C2"); style = Paint.Style.FILL
        }
        private val shimmerAnim = ValueAnimator.ofFloat(-0.35f, 1.35f).apply {
            duration = 1350L
            interpolator = LinearInterpolator()
            repeatCount = ValueAnimator.INFINITE
            addUpdateListener { anim ->
                shimmerPhase = anim.animatedValue as Float
                invalidate()
            }
            start()
        }

        fun stopAnimation() {
            shimmerAnim.cancel()
        }

        override fun onDetachedFromWindow() {
            shimmerAnim.cancel()
            super.onDetachedFromWindow()
        }

        fun setProgress(p: Float) {
            val clamped = p.coerceIn(0f, 1f)
            if (clamped != progress) {
                progress = clamped
                invalidate()
            }
        }

        override fun onSizeChanged(w: Int, h: Int, oldw: Int, oldh: Int) {
            super.onSizeChanged(w, h, oldw, oldh)
            if (w > 0 && h > 0) {
                fillPaint.shader = LinearGradient(
                    0f, 0f, w.toFloat(), 0f,
                    Color.parseColor("#FFB96E18"),
                    Color.parseColor("#FFF9D870"),
                    Shader.TileMode.CLAMP
                )
            }
        }

        override fun onDraw(canvas: Canvas) {
            val w = width.toFloat()
            val h = height.toFloat()
            if (w <= 6f || h <= 6f) return
            val r = h * 0.5f
            rect.set(2f, 2f, w - 2f, h - 2f)
            canvas.drawRoundRect(rect, r, r, troughPaint)
            val pad = 4f
            val innerW = (w - pad * 2f).coerceAtLeast(0f)
            val fw = innerW * progress
            if (fw >= 4f) {
                val fr = (h - pad * 2f) * 0.5f
                fillRect.set(pad, pad, pad + fw, h - pad)
                canvas.drawRoundRect(fillRect, fr, fr, fillPaint)

                // Top specular highlight
                sheenRect.set(pad + 2f, pad + 1f, (pad + fw - 2f).coerceAtLeast(pad + 2f), pad + (h - pad * 2f) * 0.42f)
                canvas.drawRoundRect(sheenRect, fr * 0.5f, fr * 0.5f, sheenPaint)

                // Sweeping golden shimmer band across filled bar
                val sx = pad + innerW * shimmerPhase
                val band = innerW * 0.28f
                shimmerPaint.shader = LinearGradient(
                    sx - band, 0f, sx + band, h,
                    intArrayOf(Color.TRANSPARENT, Color.parseColor("#99FFFBE0"), Color.TRANSPARENT),
                    floatArrayOf(0f, 0.5f, 1f),
                    Shader.TileMode.CLAMP
                )
                canvas.drawRoundRect(fillRect, fr, fr, shimmerPaint)

                // Soft glowing leading edge while loading
                if (progress < 0.99f) {
                    canvas.drawCircle(pad + fw - fr * 0.4f, h * 0.5f, fr * 0.65f, tipGlowPaint)
                }
            }
            canvas.drawRoundRect(rect, r, r, borderPaint)
        }
    }

    private fun applyImmersiveMode() {
        val ctrl = WindowInsetsControllerCompat(window, window.decorView)
        ctrl.systemBarsBehavior = WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
        ctrl.hide(WindowInsetsCompat.Type.systemBars())
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) applyImmersiveMode()
    }

    override fun onResume() {
        super.onResume()
        activityPaused = false
        lastFrameAdvanceMs = SystemClock.uptimeMillis()
        nativeSetPaused(false)
        applyImmersiveMode()
    }

    override fun onPause() {
        activityPaused = true
        releaseAllGestures()
        touchControls.resetAll()
        nativeSetPaused(true)
        super.onPause()
    }

    override fun onDestroy() {
        mainHandler.removeCallbacks(uiPollRunnable)
        splashProgressBar?.stopAnimation()
        splashPulseAnim?.cancel()
        splashPulseAnim = null
        if (isFinishing) {
            nativeShutdown()
        } else {
            nativeDetachActivity()
        }
        super.onDestroy()
    }

    override fun surfaceCreated(holder: SurfaceHolder) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {
        nativeSetSurface(holder.surface)
    }

    override fun surfaceDestroyed(holder: SurfaceHolder) {
        nativeSetSurface(null)
    }

    // ---- Hardware Mouse / Trackpad / Stylus ----

    private fun handleGenericMotion(ev: MotionEvent): Boolean {
        // Strictly match real USB/Bluetooth mice (never touchscreen/stylus hover!)
        if (!ev.isFromSource(InputDevice.SOURCE_MOUSE)) return false
        nativeSetHwMouse(true)
        val shift = (ev.metaState and KeyEvent.META_SHIFT_ON) != 0
        return when (ev.actionMasked) {
            MotionEvent.ACTION_HOVER_MOVE, MotionEvent.ACTION_HOVER_ENTER -> {
                nativeMouseMove(ev.x, ev.y, true)
                true
            }
            MotionEvent.ACTION_HOVER_EXIT -> {
                nativeMouseMove(ev.x, ev.y, false)
                true
            }
            MotionEvent.ACTION_BUTTON_PRESS -> {
                val btn = when (ev.actionButton) {
                    MotionEvent.BUTTON_SECONDARY, MotionEvent.BUTTON_STYLUS_SECONDARY -> BTN_RIGHT
                    MotionEvent.BUTTON_PRIMARY -> BTN_LEFT
                    else -> 0
                }
                if (btn != 0 && (hwMouseButtons and btn) == 0) {
                    hwMouseButtons = hwMouseButtons or btn
                    nativeMouseMove(ev.x, ev.y, true)
                    nativeMouseButton(btn, true, ev.x, ev.y, shift)
                    true
                } else btn != 0
            }
            MotionEvent.ACTION_BUTTON_RELEASE -> {
                val btn = when (ev.actionButton) {
                    MotionEvent.BUTTON_SECONDARY, MotionEvent.BUTTON_STYLUS_SECONDARY -> BTN_RIGHT
                    MotionEvent.BUTTON_PRIMARY -> BTN_LEFT
                    else -> 0
                }
                if (btn != 0 && (hwMouseButtons and btn) != 0) {
                    hwMouseButtons = hwMouseButtons and btn.inv()
                    nativeMouseButton(btn, false, ev.x, ev.y, shift)
                    true
                } else btn != 0
            }
            MotionEvent.ACTION_SCROLL -> {
                val vscroll = ev.getAxisValue(MotionEvent.AXIS_VSCROLL)
                if (vscroll != 0f) {
                    nativeMouseWheel((vscroll * 120f).toInt(), ev.x, ev.y)
                    true
                } else false
            }
            else -> false
        }
    }

    private fun computeWideTargetWidth(mode: Int): Int {
        return when (mode) {
            VIEW_WIDE_16_9 -> 1366 // true 16:9 Hor+ widescreen in-game, crisp 4:3 in menus
            VIEW_FULL_WIDE -> {
                val dm = resources.displayMetrics
                val lw = max(dm.widthPixels, dm.heightPixels).toFloat()
                val lh = minOf(dm.widthPixels, dm.heightPixels).toFloat().coerceAtLeast(1f)
                val target = ((lw / lh) * 768f).toInt().coerceIn(1280, 1600)
                target and 1.inv()
            }
            else -> 0 // VIEW_CLASSIC_43: original 1024x768 everywhere
        }
    }

    private fun applyViewMode(mode: Int) {
        val targetW = computeWideTargetWidth(mode)
        nativeSetWideGameWidth(targetW)
        val effW = if (targetW > 1024) targetW else 1024
        if (::touchControls.isInitialized) {
            touchControls.updateLayoutForAspect(false, effW.toFloat() / 768f)
        }
    }

    private fun isInPillarboxMargin(x: Float): Boolean {
        val vh = gameView.height.toFloat()
        if (vh <= 0f) return false
        return !nativeIsPointInViewport(x, vh * 0.5f)
    }

    private fun isInPlayfield(y: Float): Boolean {
        val vh = gameView.height.toFloat()
        if (vh <= 0f) return true
        val ny = y / vh
        // Top HUD bar (Menu/Store/Town/Quests) is ny < 0.075;
        // bottom HUD (including native BuildingRotate1/2/3 at y=512..570 -> ny=0.667..0.742) is ny >= 0.655
        return ny in 0.075f..0.655f
    }

    // ---- Multi-Touch Westward Kingdoms 3D RTS Gesture Controller ----

    private fun handleTouchEvent(ev: MotionEvent): Boolean {
        if (quickMenu.isExpanded() && ev.actionMasked == MotionEvent.ACTION_DOWN) {
            quickMenu.closeDrawer()
            return true
        }

        if (ev.getToolType(0) == MotionEvent.TOOL_TYPE_MOUSE) {
            nativeSetHwMouse(true)
            return handleHardwareMouseTouch(ev)
        }
        nativeSetHwMouse(false)

        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                // Strictly ignore touches in the black pillarbox margins outside the live blitted
                // viewport (never blocks any rendered pixel in Classic 4:3, Wide 16:9, or Full Wide!)
                if (!nativeIsPointInViewport(ev.x, ev.y)) {
                    gestureMode = GestureMode.IDLE
                    return true
                }
                primaryPtrId = ev.getPointerId(0)
                lastX = ev.x
                lastY = ev.y
                val useShift = shiftArmed || shiftHeld
                val inPlayfield = isInPlayfield(lastY)
                val useOrder = orderArmed || (orderLocked && inPlayfield)
                if (placingBuilding && !useOrder && inPlayfield) {
                    // Safe 2-step building placement: dragging on the 3D playfield moves the ghost
                    // blueprint smoothly WITHOUT sending BTN_LEFT (zero accidental deployments!).
                    gestureMode = GestureMode.ONE_FINGER_PLACE_PREVIEW
                    placePreviewX = lastX
                    placePreviewY = lastY
                    nativeMouseMove(lastX, lastY, true)
                } else if (useOrder) {
                    gestureMode = GestureMode.ONE_FINGER_RMB
                    nativeMouseMove(lastX, lastY, true)
                    nativeMouseButton(BTN_RIGHT, true, lastX, lastY, useShift)
                } else {
                    gestureMode = GestureMode.ONE_FINGER_LMB
                    nativeMouseMove(lastX, lastY, true)
                    nativeMouseButton(BTN_LEFT, true, lastX, lastY, useShift)
                }
            }

            MotionEvent.ACTION_POINTER_DOWN -> {
                if (ev.pointerCount == 2) {
                    // Never hijack a stray palm in the black pillarbox into a 2-finger gesture,
                    // and never drop an active drag if a 2nd finger brushes the black margin!
                    val newIdx = ev.actionIndex
                    if (!nativeIsPointInViewport(ev.getX(newIdx), ev.getY(newIdx))) {
                        return true
                    }
                    if (gestureMode == GestureMode.IDLE &&
                        !nativeIsPointInViewport(ev.getX(0), ev.getY(0))
                    ) {
                        return true
                    }
                    if (gestureMode == GestureMode.ONE_FINGER_LMB) {
                        nativeMouseButton(BTN_LEFT, false, lastX, lastY, false)
                    } else if (gestureMode == GestureMode.ONE_FINGER_RMB) {
                        nativeMouseButton(BTN_RIGHT, false, lastX, lastY, false)
                    }
                    val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                    val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                    val dist = hypot((ev.getX(1) - ev.getX(0)).toDouble(), (ev.getY(1) - ev.getY(0)).toDouble()).toFloat()
                    twoMidStartX = mx
                    twoMidStartY = my
                    twoStartDist = dist
                    twoLastPinchDist = dist
                    lastX = mx
                    lastY = my
                    twoDownTime = SystemClock.uptimeMillis()
                    gestureMode = GestureMode.TWO_FINGER_PENDING
                    nativeMouseMove(mx, my, true)
                }
            }

            MotionEvent.ACTION_MOVE -> {
                when (gestureMode) {
                    GestureMode.ONE_FINGER_LMB, GestureMode.ONE_FINGER_RMB -> {
                        val idx = ev.findPointerIndex(primaryPtrId)
                        if (idx >= 0) {
                            lastX = ev.getX(idx)
                            lastY = ev.getY(idx)
                            nativeMouseMove(lastX, lastY, true)
                        }
                    }
                    GestureMode.ONE_FINGER_PLACE_PREVIEW -> {
                        val idx = ev.findPointerIndex(primaryPtrId)
                        if (idx >= 0) {
                            lastX = ev.getX(idx)
                            lastY = ev.getY(idx)
                            placePreviewX = lastX
                            placePreviewY = lastY
                            nativeMouseMove(lastX, lastY, true)
                        }
                    }
                    GestureMode.TWO_FINGER_PENDING -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            val dist = hypot((ev.getX(1) - ev.getX(0)).toDouble(), (ev.getY(1) - ev.getY(0)).toDouble()).toFloat()
                            val pinchDelta = abs(dist - twoStartDist)
                            val moveDelta = hypot((mx - twoMidStartX).toDouble(), (my - twoMidStartY).toDouble()).toFloat()
                            if (pinchDelta > TWO_FINGER_SLOP_PX && pinchDelta >= moveDelta * 0.85f) {
                                gestureMode = GestureMode.TWO_FINGER_PINCH
                                twoLastPinchDist = twoStartDist
                            } else if (moveDelta > TWO_FINGER_SLOP_PX) {
                                if (twoFingerOrbit) {
                                    // Optional 3D free camera orbit (SPACE + mouse drag)
                                    gestureMode = GestureMode.TWO_FINGER_ROTATE
                                    nativeKey(0x20, true) // VK_SPACE
                                    nativeMouseMove(mx, my, true)
                                } else {
                                    // Default mobile RTS QoL: smooth direct 2-finger map pan!
                                    gestureMode = GestureMode.TWO_FINGER_PAN
                                    twoLastPanX = mx
                                    twoLastPanY = my
                                    twoLastPanMs = SystemClock.uptimeMillis()
                                    twoPanVelX = 0f
                                    twoPanVelY = 0f
                                }
                            }
                            lastX = mx
                            lastY = my
                        }
                    }
                    GestureMode.TWO_FINGER_PAN -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            val now = SystemClock.uptimeMillis()
                            val dtMs = (now - twoLastPanMs).coerceIn(8L, 80L)
                            val ddx = mx - twoLastPanX
                            val ddy = my - twoLastPanY
                            twoLastPanX = mx
                            twoLastPanY = my
                            twoLastPanMs = now
                            // Natural map-grab panning (EMA-smoothed across 60/90/120Hz touch rates,
                            // matched to thumb compass pad speed & Quick Menu Cam Speed setting)
                            val norm = (minOf(gameView.width, gameView.height).toFloat().coerceAtLeast(360f)) * 0.0014f
                            val instVx = (ddx / dtMs.toFloat()) / norm
                            val instVy = (ddy / dtMs.toFloat()) / norm
                            twoPanVelX = twoPanVelX * 0.45f + instVx * 0.55f
                            twoPanVelY = twoPanVelY * 0.45f + instVy * 0.55f
                            val vx = if (abs(twoPanVelX) < 0.025f) 0f else twoPanVelX
                            val vy = if (abs(twoPanVelY) < 0.025f) 0f else twoPanVelY
                            val panDx = (-vx * 1300f).toInt().coerceIn(-1000, 1000)
                            val panDy = (-vy * 1300f).toInt().coerceIn(-1000, 1000)
                            nativeSetCameraPadVec(panDx, panDy)
                            mainHandler.removeCallbacks(stopTwoFingerPanRunnable)
                            mainHandler.postDelayed(stopTwoFingerPanRunnable, 105L)
                            lastX = mx
                            lastY = my
                        }
                    }
                    GestureMode.TWO_FINGER_PINCH -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            val dist = hypot((ev.getX(1) - ev.getX(0)).toDouble(), (ev.getY(1) - ev.getY(0)).toDouble()).toFloat()
                            val delta = dist - twoLastPinchDist
                            if (abs(delta) >= PINCH_STEP_PX) {
                                val steps = (delta / PINCH_STEP_PX).toInt()
                                nativeMouseWheel(steps * 120, mx, my)
                                twoLastPinchDist += steps * PINCH_STEP_PX
                            }
                            lastX = mx
                            lastY = my
                        }
                    }
                    GestureMode.TWO_FINGER_ROTATE -> {
                        if (ev.pointerCount >= 2) {
                            val mx = (ev.getX(0) + ev.getX(1)) * 0.5f
                            val my = (ev.getY(0) + ev.getY(1)) * 0.5f
                            lastX = mx
                            lastY = my
                            nativeMouseMove(mx, my, true)
                        }
                    }
                    GestureMode.IDLE -> {}
                }
            }

            MotionEvent.ACTION_POINTER_UP -> {
                if (gestureMode == GestureMode.TWO_FINGER_PENDING) {
                    val dt = SystemClock.uptimeMillis() - twoDownTime
                    if (dt <= TWO_FINGER_TAP_MAX_MS) {
                        nativeMouseMove(twoMidStartX, twoMidStartY, true)
                        nativeMouseButton(BTN_RIGHT, true, twoMidStartX, twoMidStartY, false)
                        nativeMouseButton(BTN_RIGHT, false, twoMidStartX, twoMidStartY, false)
                    }
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                } else if (gestureMode == GestureMode.TWO_FINGER_PAN && ev.pointerCount <= 2) {
                    mainHandler.removeCallbacks(stopTwoFingerPanRunnable)
                    if (!touchControls.isCameraPadActive()) nativeSetCameraPadVec(0, 0)
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                } else if (gestureMode == GestureMode.TWO_FINGER_ROTATE && ev.pointerCount <= 2) {
                    nativeKey(0x20, false) // release VK_SPACE
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                } else if (gestureMode == GestureMode.TWO_FINGER_PINCH && ev.pointerCount <= 2) {
                    gestureMode = GestureMode.IDLE
                    nativeMouseMove(lastX, lastY, false)
                }
            }

            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                val usedLmb = (gestureMode == GestureMode.ONE_FINGER_LMB)
                val usedRmb = (gestureMode == GestureMode.ONE_FINGER_RMB)
                val tapX = lastX
                val tapY = lastY
                releaseAllGestures()
                if (usedLmb || usedRmb) touchControls.disarmShiftIfOneShot()
                if (usedRmb) touchControls.disarmOrderIfOneShot()
                // Reopen Fix: if user closed the keyboard earlier and just tapped the focused
                // edit box again, Torque keeps STATE_IME_VISIBLE=true -> reopen floating IME!
                if (usedLmb && imeFieldFocused && !keyboardVisible && nativeIsPointInImeBox(tapX, tapY)) {
                    openFloatingIme()
                }
            }
        }
        return true
    }

    private fun syncHardwareMouseButtons(ev: MotionEvent, x: Float, y: Float, shift: Boolean) {
        val state = ev.buttonState
        var mask = 0
        if ((state and MotionEvent.BUTTON_PRIMARY) != 0) mask = mask or BTN_LEFT
        if ((state and (MotionEvent.BUTTON_SECONDARY or MotionEvent.BUTTON_STYLUS_SECONDARY)) != 0) {
            mask = mask or BTN_RIGHT
        }
        // Fallback if a device delivers ACTION_DOWN with buttonState == 0
        if (ev.actionMasked == MotionEvent.ACTION_DOWN && mask == 0) mask = BTN_LEFT
        if (ev.actionMasked == MotionEvent.ACTION_UP || ev.actionMasked == MotionEvent.ACTION_CANCEL) mask = 0
        val changed = mask xor hwMouseButtons
        if ((changed and BTN_LEFT) != 0) {
            nativeMouseButton(BTN_LEFT, (mask and BTN_LEFT) != 0, x, y, shift)
        }
        if ((changed and BTN_RIGHT) != 0) {
            nativeMouseButton(BTN_RIGHT, (mask and BTN_RIGHT) != 0, x, y, shift)
        }
        hwMouseButtons = mask
    }

    private fun handleHardwareMouseTouch(ev: MotionEvent): Boolean {
        val x = ev.x
        val y = ev.y
        val shift = (ev.metaState and KeyEvent.META_SHIFT_ON) != 0
        when (ev.actionMasked) {
            MotionEvent.ACTION_DOWN -> {
                nativeMouseMove(x, y, true)
                syncHardwareMouseButtons(ev, x, y, shift)
            }
            MotionEvent.ACTION_MOVE -> {
                nativeMouseMove(x, y, true)
                syncHardwareMouseButtons(ev, x, y, shift)
            }
            MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                syncHardwareMouseButtons(ev, x, y, shift)
                nativeMouseMove(x, y, false)
            }
        }
        return true
    }

    private fun releaseAllGestures() {
        mainHandler.removeCallbacks(stopTwoFingerPanRunnable)
        when (gestureMode) {
            GestureMode.ONE_FINGER_LMB -> nativeMouseButton(BTN_LEFT, false, lastX, lastY, shiftArmed || shiftHeld)
            GestureMode.ONE_FINGER_RMB -> nativeMouseButton(BTN_RIGHT, false, lastX, lastY, shiftArmed || shiftHeld)
            GestureMode.TWO_FINGER_PAN -> {
                if (!touchControls.isCameraPadActive()) nativeSetCameraPadVec(0, 0)
            }
            GestureMode.TWO_FINGER_ROTATE -> nativeKey(0x20, false)
            else -> {}
        }
        gestureMode = GestureMode.IDLE
        primaryPtrId = MotionEvent.INVALID_POINTER_ID
        nativeMouseMove(lastX, lastY, false)
    }

    // ---- Hardware Keyboard Forwarding ----

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        if (keyCode == KeyEvent.KEYCODE_VOLUME_UP || keyCode == KeyEvent.KEYCODE_VOLUME_DOWN) {
            return super.onKeyDown(keyCode, event)
        }
        val vk = androidKeyToVk(keyCode)
        if (vk != 0) {
            nativeKey(vk, true)
            return true
        }
        return super.onKeyDown(keyCode, event)
    }

    override fun onKeyUp(keyCode: Int, event: KeyEvent): Boolean {
        val vk = androidKeyToVk(keyCode)
        if (vk != 0) {
            nativeKey(vk, false)
            return true
        }
        return super.onKeyUp(keyCode, event)
    }

    private fun androidKeyToVk(kc: Int): Int = when (kc) {
        KeyEvent.KEYCODE_TAB -> 0x09
        KeyEvent.KEYCODE_DPAD_UP -> 0x26
        KeyEvent.KEYCODE_DPAD_DOWN -> 0x28
        KeyEvent.KEYCODE_DPAD_LEFT -> 0x25
        KeyEvent.KEYCODE_DPAD_RIGHT -> 0x27
        KeyEvent.KEYCODE_SPACE -> 0x20
        KeyEvent.KEYCODE_ENTER, KeyEvent.KEYCODE_NUMPAD_ENTER -> 0x0D
        KeyEvent.KEYCODE_DEL -> 0x08
        KeyEvent.KEYCODE_FORWARD_DEL -> 0x2E
        KeyEvent.KEYCODE_ESCAPE -> 0x1B
        KeyEvent.KEYCODE_SHIFT_LEFT, KeyEvent.KEYCODE_SHIFT_RIGHT -> 0x10
        KeyEvent.KEYCODE_CTRL_LEFT, KeyEvent.KEYCODE_CTRL_RIGHT -> 0x11
        KeyEvent.KEYCODE_ALT_LEFT, KeyEvent.KEYCODE_ALT_RIGHT -> 0x12
        KeyEvent.KEYCODE_PAGE_UP -> 0x21
        KeyEvent.KEYCODE_PAGE_DOWN -> 0x22
        KeyEvent.KEYCODE_MOVE_HOME -> 0x24
        KeyEvent.KEYCODE_MOVE_END -> 0x23
        KeyEvent.KEYCODE_PLUS, KeyEvent.KEYCODE_EQUALS -> 0xBB
        KeyEvent.KEYCODE_MINUS -> 0xBD
        KeyEvent.KEYCODE_NUMPAD_ADD -> 0x6B
        KeyEvent.KEYCODE_NUMPAD_SUBTRACT -> 0x6D
        KeyEvent.KEYCODE_NUMPAD_2 -> 0x62
        KeyEvent.KEYCODE_NUMPAD_4 -> 0x64
        KeyEvent.KEYCODE_NUMPAD_6 -> 0x66
        KeyEvent.KEYCODE_NUMPAD_8 -> 0x68
        in KeyEvent.KEYCODE_F1..KeyEvent.KEYCODE_F12 -> 0x70 + (kc - KeyEvent.KEYCODE_F1)
        in KeyEvent.KEYCODE_A..KeyEvent.KEYCODE_Z -> 'A'.code + (kc - KeyEvent.KEYCODE_A)
        in KeyEvent.KEYCODE_0..KeyEvent.KEYCODE_9 -> '0'.code + (kc - KeyEvent.KEYCODE_0)
        else -> 0
    }

    // ---- Soft Keyboard / Floating IME Bar / Dialogs / JNI Callbacks ----

    private fun openFloatingIme() {
        val currentText = nativeGetImeText()
        floatingImeBar.open(currentText, imeNumeric)
        if (imeBottomPx > 0) {
            floatingImeBar.updateImeBottomInset(imeBottomPx)
            nativeSetImeInset(imeBottomPx + floatingImeBar.getBarHeightPx())
        }
    }

    private fun closeFloatingIme(hideSoftInput: Boolean) {
        floatingImeBar.close(hideSoftInput)
        keyboardVisible = false
        nativeSetImeInset(0)
        applyImmersiveMode()
    }

    private fun handleUnifiedBack() {
        if (quickMenu.isExpanded()) {
            quickMenu.closeDrawer()
            return
        }
        if (keyboardVisible || floatingImeBar.isOpen()) {
            closeFloatingIme(hideSoftInput = true)
            return
        }
        // Always send ESC cleanly in gameplay & sub-menus; prompt Exit Game only when on Main Menu
        val st = nativeGetUiState()
        if ((st and STATE_IN_GAME) != 0) {
            nativeKey(0x1B, true)
            nativeKey(0x1B, false)
        } else {
            // Send ESC first so sub-menus (Options / Load / Sandbox / Dialogs) step back naturally;
            // on Main Menu, Torque ignores ESC cleanly or user can tap the in-game EXIT signpost.
            // Wait: if on Main Menu with no dialog open, show Exit Game confirmation via Back.
            nativeKey(0x1B, true)
            nativeKey(0x1B, false)
        }
    }

    private fun confirmExitDialog() {
        AlertDialog.Builder(this)
            .setTitle("Exit Westward Kingdoms")
            .setMessage("Return to Android home screen? Any unsaved town progress will be lost.")
            .setNegativeButton("Cancel", null)
            .setPositiveButton("Exit Game") { _, _ -> finish() }
            .show()
    }

    @Suppress("unused") // Called from JNI on Win32 MessageBoxA/W
    fun showMessageBox(caption: String, text: String, flags: Int): Int {
        val latch = CountDownLatch(1)
        val result = AtomicInteger(1) // IDOK
        runOnUiThread {
            val type = flags and 0x0F
            val b = AlertDialog.Builder(this)
                .setTitle(caption.ifEmpty { "Westward Kingdoms" })
                .setMessage(text)
                .setCancelable(false)
            when (type) {
                4 -> { // MB_YESNO
                    b.setPositiveButton("Yes") { _, _ -> result.set(6); latch.countDown() }
                    b.setNegativeButton("No")  { _, _ -> result.set(7); latch.countDown() }
                }
                1 -> { // MB_OKCANCEL
                    b.setPositiveButton("OK")     { _, _ -> result.set(1); latch.countDown() }
                    b.setNegativeButton("Cancel") { _, _ -> result.set(2); latch.countDown() }
                }
                else -> {
                    b.setPositiveButton("OK") { _, _ -> result.set(1); latch.countDown() }
                }
            }
            b.show()
        }
        try { latch.await() } catch (_: InterruptedException) {}
        return result.get()
    }

    private fun getRecompVersionName(): String = try {
        packageManager.getPackageInfo(packageName, 0).versionName ?: "1.0.0"
    } catch (_: Exception) {
        "1.0.0"
    }

    @Suppress("DEPRECATION")
    private fun getRecompVersionHeader(): String = try {
        val pi = packageManager.getPackageInfo(packageName, 0)
        val vn = pi.versionName ?: "1.0.0"
        val vc = if (android.os.Build.VERSION.SDK_INT >= 28) pi.longVersionCode else pi.versionCode.toLong()
        "version=v$vn ($vc)"
    } catch (_: Exception) {
        "version=v1.0.0"
    }

    private fun checkAndShowPreviousCrashReport(crashFile: File) {
        if (!crashFile.exists() || crashFile.length() <= 0L) return
        val raw = try {
            crashFile.readText().trim()
        } catch (_: Exception) {
            ""
        }
        try { crashFile.delete() } catch (_: Exception) {}
        if (raw.isEmpty()) return
        val trace = "${getRecompVersionHeader()}\n$raw"
        mainHandler.post {
            val box = ScrollView(this).apply {
                val pad = (16 * resources.displayMetrics.density).toInt()
                setPadding(pad, pad / 2, pad, pad / 2)
                addView(TextView(this@MainActivity).apply {
                    text = trace
                    typeface = Typeface.MONOSPACE
                    setTextIsSelectable(true)
                    setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                })
            }
            AlertDialog.Builder(this)
                .setTitle("Previous Session Crash Report")
                .setView(box)
                .setNeutralButton("Copy Diagnostics") { _, _ ->
                    val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    cm.setPrimaryClip(ClipData.newPlainText("WWKCrash", trace))
                    Toast.makeText(this, "Copied crash report to clipboard", Toast.LENGTH_SHORT).show()
                }
                .setPositiveButton("Continue", null)
                .show()
        }
    }

    @Suppress("unused") // Called from JNI on fatal recomp_unimplemented() trap
    fun showFatalError(msg: String) {
        fatalShown = true
        val fullMsg = "${getRecompVersionHeader()}\n$msg"
        runOnUiThread {
            val box = ScrollView(this).apply {
                val pad = (16 * resources.displayMetrics.density).toInt()
                setPadding(pad, pad / 2, pad, pad / 2)
                addView(TextView(this@MainActivity).apply {
                    text = fullMsg
                    typeface = Typeface.MONOSPACE
                    setTextIsSelectable(true)
                    setTextSize(TypedValue.COMPLEX_UNIT_SP, 12f)
                })
            }
            AlertDialog.Builder(this)
                .setTitle("Westward Kingdoms Runtime Trap")
                .setView(box)
                .setCancelable(false)
                .setNeutralButton("Copy Diagnostics") { _, _ ->
                    val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    cm.setPrimaryClip(ClipData.newPlainText("WWKTrap", fullMsg))
                    Toast.makeText(this, "Copied diagnostics to clipboard", Toast.LENGTH_SHORT).show()
                    finish()
                }
                .setPositiveButton("Close") { _, _ -> finish() }
                .show()
        }
    }

    private fun showStallDialog(info: String) {
        runOnUiThread {
            AlertDialog.Builder(this)
                .setTitle("Westward Kingdoms Not Responding")
                .setMessage("No new frames for 8 seconds.\n\n$info")
                .setNeutralButton("Copy Trace") { _, _ ->
                    val cm = getSystemService(Context.CLIPBOARD_SERVICE) as ClipboardManager
                    cm.setPrimaryClip(ClipData.newPlainText("WWKStall", info))
                    Toast.makeText(this, "Copied stall trace", Toast.LENGTH_SHORT).show()
                    stallDialogShowing = false
                    lastFrameAdvanceMs = SystemClock.uptimeMillis()
                }
                .setNegativeButton("Keep Waiting") { _, _ ->
                    stallDialogShowing = false
                    lastFrameAdvanceMs = SystemClock.uptimeMillis()
                }
                .setPositiveButton("Exit") { _, _ -> finish() }
                .show()
        }
    }

    @Suppress("unused") // Called from JNI on Main Menu Help button (ShellExecuteA/W)
    fun showControlsHelpDialog() {
        if (helpDialogShowing) return
        helpDialogShowing = true
        runOnUiThread {
            val guide = """
                TOUCH & 3D CAMERA CONTROLS
                • 1-Finger Tap: Select Hero, Settler, Building, or HUD button
                • 1-Finger Drag: Drag settler dotted line to destination, or lasso-select multiple settlers
                • 2-Finger Drag: Smooth direct map pan (switch to 3D Camera Orbit anytime in Quick Menu)
                • 2-Finger Pinch: Zoom 3D camera in / out
                • 2-Finger Quick Tap: Instant Right-Click (order / cancel)
                • Left Compass Pad: 360° analog pan (docked in Classic 4:3; floating on-demand along the left edge in Wide modes so you can pan while dragging a settler's dotted line!)

                ACTION PLAQUES (IN-GAME)
                • ORDER (Flag): Tap once for a single Right-Click order; long-press while a settler is selected to lock continuous orders (emerald ring) so you can tap freely while they move — auto-clears when focus is lost or tapped again
                • SHIFT (Multi-Select): Tap to arm or hold to add/remove units from selection
                • ROT (Rotate Arrow): Rotate 3D building before placing (R)
                • HERO (Hero Badge): Jump camera to Hero (F1)

                BUILDING PLACEMENT (2-STEP SAFE TOUCH)
                • Select a building -> drag with 1 finger to position the ghost blueprint (zero accidental placement!)
                • Tap ROT to rotate rotatable structures, then tap gold PLACE (✓) to deploy or crimson CANCEL (✕) to cancel.

                QUICK MENU (RIGHT EDGE TAB ‹)
                • Switch View (Classic 4:3 / Wide 16:9 / Full Wide — menus stay unstretched 4:3), Perf Mode (75% GPU scale), Touch Pad, 2-Finger Pan/Orbit, Cam Speed, and FPS counter.

                EXTERNAL MOUSE & KEYBOARD (EXPERIMENTAL)
                • Basic USB/Bluetooth mouse (left/right click, hover, wheel zoom) and keyboard forwarding (WASD/Arrows, Space+Mouse orbit, R rotate, B build, F1-F6 locate & quest hotkeys).
            """.trimIndent()

            AlertDialog.Builder(this)
                .setTitle("Westward Kingdoms — Controls & Help")
                .setMessage(guide)
                .setOnDismissListener { helpDialogShowing = false }
                .setPositiveButton("Got It", null)
                .show()
        }
    }

    // ---- Native JNI Declarations ----
    private external fun nativeStart(assets: AssetManager, saveDir: String)
    private external fun nativeDetachActivity()
    private external fun nativeSetSurface(surface: Surface?)
    private external fun nativeSetPaused(paused: Boolean)
    private external fun nativeSetAspectFill(fill: Boolean)
    private external fun nativeSetMuted(muted: Boolean)
    private external fun nativeSetImeInset(px: Int)
    private external fun nativeSetHwMouse(active: Boolean)
    private external fun nativeMouseMove(vx: Float, vy: Float, touching: Boolean)
    private external fun nativeMouseButton(btn: Int, down: Boolean, vx: Float, vy: Float, shift: Boolean)
    private external fun nativeMouseWheel(delta: Int, vx: Float, vy: Float)
    private external fun nativeKey(vk: Int, down: Boolean)
    private external fun nativeChar(ch: Int)
    private external fun nativeSetCameraPadVec(dx: Int, dy: Int)
    private external fun nativeSetCameraSpeed(pct: Int)
    private external fun nativeSetWideGameWidth(width: Int)
    private external fun nativeSetRenderScale(pct: Int)
    private external fun nativeGetGameWidth(): Int
    private external fun nativeGetImeText(): String
    private external fun nativeIsPointInViewport(vx: Float, vy: Float): Boolean
    private external fun nativeIsPointInImeBox(vx: Float, vy: Float): Boolean
    private external fun nativeGetLoadProgress(): Int
    private external fun nativeGetFrameCount(): Long
    private external fun nativeGetFpsX10(): Int
    private external fun nativeGetStallInfo(): String
    private external fun nativeGetUiState(): Int
    private external fun nativeShutdown()
}
