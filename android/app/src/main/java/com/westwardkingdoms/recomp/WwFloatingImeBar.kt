package com.westwardkingdoms.recomp

import android.content.Context
import android.graphics.Color
import android.graphics.Typeface
import android.graphics.drawable.GradientDrawable
import android.text.Editable
import android.text.InputType
import android.text.TextWatcher
import android.util.TypedValue
import android.view.Gravity
import android.view.KeyEvent
import android.view.MotionEvent
import android.view.View
import android.view.inputmethod.EditorInfo
import android.view.inputmethod.InputMethodManager
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.LinearLayout
import android.widget.TextView

/**
 * Medieval-styled floating input bar anchored directly above the Android soft keyboard.
 * Mirrors Westward Kingdoms's focused GuiTextEditCtrl / SLTextEditCtrl live via diff-synced
 * backspaces + character events so swipe typing, paste, and backspace-hold all work
 * smoothly and every typed letter is clearly visible right above the keyboard.
 */
class WwFloatingImeBar(
    context: Context,
    private val onSendChar: (Int) -> Unit,
    private val onSendKey: (Int, Boolean) -> Unit,
    private val onSubmitDone: () -> Unit,
    private val onDismissOnly: () -> Unit
) : FrameLayout(context) {

    private val barRow: LinearLayout
    private val editText: EditText
    private val btnDone: TextView
    private val btnHide: TextView

    private var syncedText: String = ""
    private var suppressWatcher: Boolean = false
    private var openActive: Boolean = false

    private fun dp(v: Float): Float =
        TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v, resources.displayMetrics)

    private fun dpInt(v: Float): Int = dp(v).toInt()

    init {
        visibility = View.GONE
        isClickable = false
        isFocusable = false

        val density = resources.displayMetrics.density
        barRow = LinearLayout(context).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(dpInt(14f), dpInt(10f), dpInt(14f), dpInt(10f))
            background = WwHudArtCache.MenuPanelDrawable(density, capDp = 12f)
            elevation = dp(10f)
            setOnTouchListener { _, _ -> true }
        }

        editText = EditText(context).apply {
            setTextColor(Color.parseColor("#FF2A1305"))
            setHintTextColor(Color.parseColor("#994F2A10"))
            hint = "Type here..."
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 15.5f)
            typeface = WwHudArtCache.serifBold
            isSingleLine = true
            setPadding(dpInt(12f), dpInt(8f), dpInt(12f), dpInt(8f))
            background = GradientDrawable().apply {
                setColor(Color.parseColor("#FFF4E2BC"))
                setStroke(dpInt(1.6f), Color.parseColor("#FF3B1B08"))
                cornerRadius = dp(6f)
            }
            imeOptions = EditorInfo.IME_ACTION_DONE or
                EditorInfo.IME_FLAG_NO_EXTRACT_UI or
                EditorInfo.IME_FLAG_NO_FULLSCREEN
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS

            setOnEditorActionListener { _, actionId, event ->
                val isEnter = actionId == EditorInfo.IME_ACTION_DONE ||
                    actionId == EditorInfo.IME_ACTION_GO ||
                    actionId == EditorInfo.IME_ACTION_SEND ||
                    (event != null && event.keyCode == KeyEvent.KEYCODE_ENTER && event.action == KeyEvent.ACTION_DOWN)
                if (isEnter) {
                    submitAndClose()
                    true
                } else {
                    false
                }
            }

            addTextChangedListener(object : TextWatcher {
                override fun beforeTextChanged(s: CharSequence?, start: Int, count: Int, after: Int) {}
                override fun onTextChanged(s: CharSequence?, start: Int, before: Int, count: Int) {}
                override fun afterTextChanged(s: Editable?) {
                    if (suppressWatcher || !openActive) return
                    val raw = s?.toString() ?: ""
                    // Filter to printable ASCII supported by Westward Kingdoms's Torque bitmap fonts
                    val clean = buildString(raw.length) {
                        for (ch in raw) {
                            if (ch.code in 0x20..0x7E) append(ch)
                        }
                    }
                    if (clean != raw) {
                        suppressWatcher = true
                        s?.replace(0, s.length, clean)
                        setSelection(clean.length)
                        suppressWatcher = false
                    }
                    syncDiffToGame(clean)
                }
            })
        }

        btnDone = TextView(context).apply {
            text = "Done"
            contentDescription = "Confirm text entry"
            setTextColor(WwUiTokens.inkDark)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 13.5f)
            typeface = WwHudArtCache.serifBold
            gravity = Gravity.CENTER
            setPadding(dpInt(16f), dpInt(9f), dpInt(16f), dpInt(10f))
            background = WwHudArtCache.MenuButtonDrawable(density, WwHudArtCache.PlaqueStyle.FOCUS)
            setOnTouchListener { v, ev ->
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> v.animatePressScale(true)
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> v.animatePressScale(false)
                }
                false
            }
            setOnClickListener { submitAndClose() }
        }

        btnHide = TextView(context).apply {
            text = "✕"
            contentDescription = "Hide keyboard"
            setTextColor(WwUiTokens.inkDark)
            setTextSize(TypedValue.COMPLEX_UNIT_SP, 14f)
            typeface = WwHudArtCache.serifBold
            gravity = Gravity.CENTER
            setPadding(dpInt(12f), dpInt(8f), dpInt(12f), dpInt(9f))
            background = WwHudArtCache.MenuButtonDrawable(density, WwHudArtCache.PlaqueStyle.IDLE)
            setOnTouchListener { v, ev ->
                when (ev.actionMasked) {
                    MotionEvent.ACTION_DOWN -> v.animatePressScale(true)
                    MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> v.animatePressScale(false)
                }
                false
            }
            setOnClickListener { dismissWithoutSubmit() }
        }

        barRow.addView(editText, LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f).apply {
            marginEnd = dpInt(8f)
        })
        barRow.addView(btnDone, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ).apply {
            marginEnd = dpInt(6f)
        })
        barRow.addView(btnHide, LinearLayout.LayoutParams(
            LinearLayout.LayoutParams.WRAP_CONTENT,
            LinearLayout.LayoutParams.WRAP_CONTENT
        ))

        addView(barRow, LayoutParams(LayoutParams.MATCH_PARENT, LayoutParams.WRAP_CONTENT, Gravity.BOTTOM))
    }

    fun isOpen(): Boolean = openActive

    fun getBarHeightPx(): Int = if (visibility == View.VISIBLE) {
        barRow.height.takeIf { it > 0 } ?: dpInt(54f)
    } else 0

    fun open(initialText: String, numeric: Boolean) {
        val clean = buildString(initialText.length) {
            for (ch in initialText) {
                if (ch.code in 0x20..0x7E) append(ch)
            }
        }
        editText.inputType = if (numeric) {
            InputType.TYPE_CLASS_NUMBER
        } else {
            InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_NO_SUGGESTIONS
        }
        suppressWatcher = true
        editText.setText(clean)
        editText.setSelection(clean.length)
        suppressWatcher = false
        syncedText = clean
        openActive = true
        visibility = View.VISIBLE

        // Ensure Torque's GuiTextEditCtrl caret is at end before diff-syncing edits
        if (clean.isNotEmpty()) {
            onSendKey(0x23, true)  // VK_END
            onSendKey(0x23, false)
        }

        editText.requestFocus()
        editText.post {
            val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
            imm.showSoftInput(editText, InputMethodManager.SHOW_IMPLICIT)
        }
    }

    fun updateImeBottomInset(imeBottomPx: Int) {
        val lp = barRow.layoutParams as LayoutParams
        val targetBottom = imeBottomPx.coerceAtLeast(0)
        if (lp.bottomMargin != targetBottom) {
            lp.bottomMargin = targetBottom
            barRow.layoutParams = lp
        }
    }

    fun close(hideSoftInput: Boolean) {
        if (!openActive && visibility != View.VISIBLE) return
        openActive = false
        visibility = View.GONE
        editText.clearFocus()
        if (hideSoftInput) {
            val imm = context.getSystemService(Context.INPUT_METHOD_SERVICE) as InputMethodManager
            imm.hideSoftInputFromWindow(editText.windowToken, 0)
        }
    }

    private fun submitAndClose() {
        onSendKey(0x0D, true)  // VK_RETURN
        onSendKey(0x0D, false)
        close(hideSoftInput = true)
        onSubmitDone()
    }

    private fun dismissWithoutSubmit() {
        close(hideSoftInput = true)
        onDismissOnly()
    }

    private fun syncDiffToGame(newText: String) {
        val oldText = syncedText
        if (newText == oldText) return
        var prefix = 0
        val minLen = minOf(oldText.length, newText.length)
        while (prefix < minLen && oldText[prefix] == newText[prefix]) {
            prefix++
        }
        val backspaces = oldText.length - prefix
        repeat(backspaces) {
            onSendKey(0x08, true)  // VK_BACK
            onSendKey(0x08, false)
        }
        for (i in prefix until newText.length) {
            onSendChar(newText[i].code)
        }
        syncedText = newText
    }
}
