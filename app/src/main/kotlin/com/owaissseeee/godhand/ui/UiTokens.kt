package com.owaissseeee.godhand.ui

import android.content.Context
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.drawable.GradientDrawable
import android.graphics.drawable.RippleDrawable
import android.view.MotionEvent
import android.view.View
import android.view.animation.PathInterpolator
import android.widget.Button
import android.widget.SeekBar
import android.widget.Switch

/**
 * Shared palette, geometry, and motion tokens derived from God Hand's
 * desert-leather, sandstone, aged brass, and vermilion title palette.
 */
object UiTokens {
    // Surfaces (warm espresso-leather hierarchy, never blue-black)
    const val BG = 0xFF14100D.toInt()
    const val SIDEBAR = 0xFF1B1511.toInt()
    const val SURFACE = 0xFF231C16.toInt()
    const val SURFACE_ALT = 0xFF29211A.toInt()
    const val SURFACE_PRESSED = 0xFF332921.toInt()
    const val DIVIDER = 0xFF342A22.toInt()
    const val STROKE = 0xFF3A2F26.toInt()

    // Text (desert parchment & sandstone)
    const val INK = 0xFFF2E6CE.toInt()
    const val INK_MUTED = 0xFFB5A58E.toInt()
    const val INK_SUBTLE = 0xFF8C7C67.toInt()

    // Brand accents
    const val VERMILION = 0xFFC93B2B.toInt()
    const val VERMILION_PRESSED = 0xFFA52D20.toInt()
    const val BRASS = 0xFFD89B34.toInt()
    const val BRASS_SOFT = 0x26D89B34
    const val BRASS_STROKE = 0x55D89B34

    // Semantics
    const val OK = 0xFF6DA668.toInt()
    const val DANGER = 0xFFDC4A3E.toInt()
    const val DANGER_SOFT = 0x22DC4A3E
    const val WARN = 0xFFD89B34.toInt()

    // Motion curves
    val EASE_OUT = PathInterpolator(0.23f, 1f, 0.32f, 1f)

    fun dp(ctx: Context, value: Float): Float = value * ctx.resources.displayMetrics.density
    fun dpInt(ctx: Context, value: Int): Int = (value * ctx.resources.displayMetrics.density).toInt()

    fun cardDrawable(ctx: Context, fill: Int = SURFACE, stroke: Int = DIVIDER, radiusDp: Float = 6f): GradientDrawable {
        return GradientDrawable().apply {
            setColor(fill)
            setStroke(dpInt(ctx, 1), stroke)
            cornerRadius = dp(ctx, radiusDp)
        }
    }

    fun rippleButtonBg(
        ctx: Context,
        fill: Int,
        ripple: Int = 0x26D89B34,
        stroke: Int = Color.TRANSPARENT,
        strokeWidthDp: Int = 1,
        radiusDp: Float = 4f
    ): RippleDrawable {
        val base = GradientDrawable().apply {
            setColor(fill)
            if (stroke != Color.TRANSPARENT) {
                setStroke(dpInt(ctx, strokeWidthDp), stroke)
            }
            cornerRadius = dp(ctx, radiusDp)
        }
        val mask = GradientDrawable().apply {
            setColor(Color.WHITE)
            cornerRadius = dp(ctx, radiusDp)
        }
        return RippleDrawable(ColorStateList.valueOf(ripple), base, mask)
    }

    fun stylePrimaryButton(btn: Button, ctx: Context, radiusDp: Float = 4f) {
        styleSecondaryButton(btn, ctx, textColor = INK, stroke = STROKE, radiusDp = radiusDp)
    }

    fun styleSecondaryButton(btn: Button, ctx: Context, textColor: Int = INK, stroke: Int = STROKE, radiusDp: Float = 4f) {
        btn.isAllCaps = false
        btn.setTextColor(textColor)
        btn.letterSpacing = 0.01f
        btn.background = rippleButtonBg(ctx, SURFACE, 0x26D89B34, stroke = stroke, radiusDp = radiusDp)
        attachPressScale(btn)
    }

    fun styleDangerButton(btn: Button, ctx: Context, radiusDp: Float = 4f) {
        styleSecondaryButton(btn, ctx, textColor = INK, stroke = STROKE, radiusDp = radiusDp)
    }

    fun styleSwitch(sw: Switch) {
        val states = arrayOf(
            intArrayOf(android.R.attr.state_checked),
            intArrayOf(-android.R.attr.state_checked)
        )
        sw.thumbTintList = ColorStateList(states, intArrayOf(BRASS, 0xFFB8AB99.toInt()))
        sw.trackTintList = ColorStateList(states, intArrayOf(0x66D89B34, 0xFF3A3129.toInt()))
    }

    fun styleSeekBar(seek: SeekBar) {
        seek.progressTintList = ColorStateList.valueOf(BRASS)
        seek.progressBackgroundTintList = ColorStateList.valueOf(0xFF3A3129.toInt())
        seek.thumbTintList = ColorStateList.valueOf(INK)
    }

    /**
     * Tactile press feedback: subtle scale down on press, crisp ease-out return.
     */
    fun attachPressScale(view: View, pressedScale: Float = 0.97f) {
        view.setOnTouchListener { v, event ->
            when (event.actionMasked) {
                MotionEvent.ACTION_DOWN -> {
                    v.animate()
                        .scaleX(pressedScale)
                        .scaleY(pressedScale)
                        .setDuration(90L)
                        .setInterpolator(EASE_OUT)
                        .start()
                }
                MotionEvent.ACTION_UP, MotionEvent.ACTION_CANCEL -> {
                    v.animate()
                        .scaleX(1f)
                        .scaleY(1f)
                        .setDuration(150L)
                        .setInterpolator(EASE_OUT)
                        .start()
                }
            }
            false
        }
    }

    fun animateTabContentIn(view: View) {
        view.animate().cancel()
        val shift = dp(view.context, 5f)
        view.alpha = 0f
        view.translationY = shift
        view.animate()
            .alpha(1f)
            .translationY(0f)
            .setDuration(160L)
            .setInterpolator(EASE_OUT)
            .start()
    }

    fun animateDialogOpen(view: View) {
        view.animate().cancel()
        view.alpha = 0f
        view.scaleX = 0.97f
        view.scaleY = 0.97f
        view.animate()
            .alpha(1f)
            .scaleX(1f)
            .scaleY(1f)
            .setDuration(180L)
            .setInterpolator(EASE_OUT)
            .start()
    }
}

