// SPDX-License-Identifier: Apache-2.0
//
// Thin NativeActivity wrapper for DXR Marble. The game runs in native code
// (android_main in main.cpp); this class only does what needs the Java side:
//   1. Push the authoritative 4-way display rotation (Surface.ROTATION_*) to
//      native, at launch and on every rotation including 180-degree flips. The
//      sensor remap into the game's screen-aligned frame depends on it.
//   2. Sample this window's on-screen rect once per Choreographer frame and push
//      it to native, which forwards changes to the runtime
//      (XR_DXR_android_surface_binding, xrSetAndroidWindowGeometryDXR). A pure
//      window move is reported to nobody else.
//   3. Apply the runtime's mini-window layout hint (runtime#1396).
//   4. Forward touches (double tap = recalibrate, detected natively).
//   5. Play haptics for ball hits, called from native over JNI.
// Orientation is NOT locked (INV-11.1).

package com.displayxr.demo.marble

import android.app.AlertDialog
import android.app.NativeActivity
import android.content.Context
import android.content.pm.ActivityInfo
import android.content.res.Configuration
import android.graphics.Point
import android.hardware.display.DisplayManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.os.SystemClock
import android.os.VibrationEffect
import android.os.Vibrator
import android.os.VibratorManager
import android.util.Log
import android.view.Choreographer
import android.view.Gravity
import android.view.MotionEvent
import android.view.WindowManager

class MainActivity : NativeActivity() {

    companion object {
        private const val TAG = "marble"

        init {
            // Binds the Java_… symbols below (NativeActivity also dlopens the lib
            // for android_main).
            System.loadLibrary("marble")
        }
    }

    private external fun nativeSetRotation(rotation: Int)
    private external fun nativeOnTouch(action: Int, x: Float, y: Float, pointerCount: Int, eventTimeMs: Long)
    private external fun nativeSetWindowRect(
        x: Int, y: Int, w: Int, h: Int, panelW: Int, panelH: Int, displayId: Int,
    )
    private external fun nativeGetWindowLayoutRequest(out: IntArray): Boolean
    private external fun nativeRuntimeUnavailable(): Boolean
    private external fun nativeXrReady(): Boolean

    // ------------------------------------------------------------------ haptics
    //
    // Called from the native render thread (JNI). It must return at once, so the
    // vibrator call is posted to its own HandlerThread. Native side already
    // rate-limits; a second guard here keeps a burst from queueing up.
    private var vibrator: Vibrator? = null
    private var hapticThread: HandlerThread? = null
    private var hapticHandler: Handler? = null
    private var primitivesOk = false
    private var thudOk = false
    @Volatile private var lastHapticMs = 0L

    private fun initHaptics() {
        vibrator = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            (getSystemService(Context.VIBRATOR_MANAGER_SERVICE) as VibratorManager).defaultVibrator
        } else {
            @Suppress("DEPRECATION")
            getSystemService(Context.VIBRATOR_SERVICE) as Vibrator
        }
        val v = vibrator
        if (v == null || !v.hasVibrator()) {
            Log.i(TAG, "haptics: no vibrator")
            vibrator = null
            return
        }
        primitivesOk = Build.VERSION.SDK_INT >= Build.VERSION_CODES.R &&
            v.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_CLICK)
        thudOk = Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            v.areAllPrimitivesSupported(VibrationEffect.Composition.PRIMITIVE_THUD)
        hapticThread = HandlerThread("marble-haptics").also { it.start() }
        hapticHandler = Handler(hapticThread!!.looper)
        Log.i(TAG, "haptics: ready (primitives=${primitivesOk}, amplitude=${v.hasAmplitudeControl()})")
    }

    // Test hooks read once by native at start-up (intent extras, app-local):
    //   adb shell am start -n com.displayxr.demo.marble/.MainActivity --ei level 2 --ef autowin_s 8
    // "level" picks the first level (0 first_drop, 1 second_floor, 2 long_way_down);
    // "autowin_s" > 0 fakes ExitReached that many seconds into every level, to
    // exercise the win pause and the level switch without playing.
    @Suppress("unused") // called from native
    fun getStartLevel(): Int = intent?.getIntExtra("level", 0) ?: 0

    @Suppress("unused") // called from native
    fun getAutoWinSeconds(): Float = intent?.getFloatExtra("autowin_s", 0f) ?: 0f

    // Rendering launch options (docs/app.md "Performance options"), e.g.
    //   adb shell am start -n com.displayxr.demo.marble/.MainActivity --ei msaa 2 --ef scale 0.85
    // Integer options: msaa, upscale, cube, lid, scene, order, lite, aniso, wood, crystal,
    // jolt_src, jolt_log. Float: scale, relief_gain, depth_mm, head_x_mm,
    // head_y_mm, view_mm.
    // A missing extra returns def (the shipped default).
    @Suppress("unused") // called from native
    fun getIntOption(name: String, def: Int): Int = intent?.getIntExtra(name, def) ?: def

    @Suppress("unused") // called from native
    fun getFloatOption(name: String, def: Float): Float = intent?.getFloatExtra(name, def) ?: def

    @Suppress("unused") // called from native
    fun getStringOption(name: String, def: String): String = intent?.getStringExtra(name) ?: def

    /** strength in (0, 1]. Called from native; returns immediately. */
    @Suppress("unused")
    // type: 0 wall, 1 floor, 2 lid, 3 land, 4 event (gem/exit), 5 arrival thunk.
    // No amplitude control (the NP02J): strength becomes duration, 14 + 30 s ms,
    // so an ordinary wall hit (s ~0.3) is ~23 ms, a landing or thunk 25 to 44 ms.
    fun onBallHit(strength: Float, type: Int) {
        val h = hapticHandler ?: return
        val now = SystemClock.uptimeMillis()
        if (now - lastHapticMs < 25) return
        lastHapticMs = now
        val s = strength.coerceIn(0.05f, 1.0f)
        h.post {
            val v = vibrator ?: return@post
            try {
                if (primitivesOk && Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
                    val heavy = (type == 3 || type == 5) && thudOk && Build.VERSION.SDK_INT >= Build.VERSION_CODES.S
                    val prim = if (heavy) VibrationEffect.Composition.PRIMITIVE_THUD
                               else VibrationEffect.Composition.PRIMITIVE_CLICK
                    v.vibrate(VibrationEffect.startComposition().addPrimitive(prim, s).compose())
                } else {
                    val amp = if (v.hasAmplitudeControl()) (s * 255f).toInt().coerceIn(1, 255)
                              else VibrationEffect.DEFAULT_AMPLITUDE
                    v.vibrate(VibrationEffect.createOneShot((14 + 30 * s).toLong(), amp))
                }
            } catch (_: Throwable) {
            }
        }
    }

    // ------------------------------------------------------- runtime unreachable
    private val runtimePackage = "org.freedesktop.monado.openxr_runtime.out_of_process"

    private fun watchForRuntimeUnavailable() {
        val handler = Handler(Looper.getMainLooper())
        handler.postDelayed(
            object : Runnable {
                var tries = 0
                override fun run() {
                    if (isFinishing) return
                    val unavailable = try { nativeRuntimeUnavailable() } catch (_: Throwable) { false }
                    if (unavailable) {
                        showRuntimeMissingDialog()
                        return
                    }
                    val ready = try { nativeXrReady() } catch (_: Throwable) { false }
                    if (ready) return
                    if (tries++ < 15) handler.postDelayed(this, 1000)
                }
            },
            2000,
        )
    }

    private fun showRuntimeMissingDialog() {
        try {
            AlertDialog.Builder(this)
                .setTitle("DisplayXR not running")
                .setMessage(
                    "Couldn't reach the DisplayXR runtime.\n\n" +
                        "Open the DisplayXR app once, then reopen DXR Marble.",
                )
                .setCancelable(false)
                .setPositiveButton("Open DisplayXR") { _, _ ->
                    val intent = packageManager.getLaunchIntentForPackage(runtimePackage)
                    if (intent != null) startActivity(intent)
                    finish()
                }
                .setNegativeButton("Close") { _, _ -> finish() }
                .show()
        } catch (_: Throwable) {
        }
    }

    // --------------------------------------------------------------- window rect
    private val locationOnScreen = IntArray(2)
    private var lastRect = intArrayOf(Int.MIN_VALUE, Int.MIN_VALUE, -1, -1, -1, -1, -1)
    private var rectPollRunning = false
    private val layoutRequest = IntArray(2)
    private var miniLayoutW = 0
    private var miniLayoutH = 0

    private val rectCallback = object : Choreographer.FrameCallback {
        override fun doFrame(frameTimeNanos: Long) {
            if (!rectPollRunning) return
            sampleWindowRect()
            Choreographer.getInstance().postFrameCallback(this)
        }
    }

    /** runtime#1396: apply (or undo) the runtime's requested window layout. */
    private fun updateMiniWindowLayout() {
        val win = window ?: return
        val active = try { nativeGetWindowLayoutRequest(layoutRequest) } catch (_: Throwable) { false }
        if (active) {
            val w = layoutRequest[0]
            val h = layoutRequest[1]
            if (w <= 0 || h <= 0 || (w == miniLayoutW && h == miniLayoutH)) return
            miniLayoutW = w
            miniLayoutH = h
            val lp = win.attributes
            lp.gravity = Gravity.TOP or Gravity.START
            lp.width = w
            lp.height = h
            win.attributes = lp
            Log.i(TAG, "miniWindow1to1: window layout -> ${w}x$h")
        } else if (miniLayoutW != 0 || miniLayoutH != 0) {
            miniLayoutW = 0
            miniLayoutH = 0
            val lp = win.attributes
            lp.gravity = Gravity.NO_GRAVITY
            lp.width = WindowManager.LayoutParams.MATCH_PARENT
            lp.height = WindowManager.LayoutParams.MATCH_PARENT
            win.attributes = lp
            Log.i(TAG, "miniWindow1to1: window layout restored")
        }
    }

    private fun sampleWindowRect() {
        updateMiniWindowLayout()
        val view = window?.decorView ?: return
        val w = view.width
        val h = view.height
        if (w <= 0 || h <= 0) return
        view.getLocationOnScreen(locationOnScreen)
        val display = view.display ?: return
        val real = Point()
        @Suppress("DEPRECATION")
        display.getRealSize(real)
        val next = intArrayOf(locationOnScreen[0], locationOnScreen[1], w, h, real.x, real.y, display.displayId)
        if (next.contentEquals(lastRect)) return
        lastRect = next
        try {
            nativeSetWindowRect(next[0], next[1], next[2], next[3], next[4], next[5], next[6])
        } catch (_: Throwable) {
        }
    }

    // ------------------------------------------------------------------ rotation
    private val displayListener = object : DisplayManager.DisplayListener {
        override fun onDisplayChanged(displayId: Int) = pushRotation()
        override fun onDisplayAdded(displayId: Int) {}
        override fun onDisplayRemoved(displayId: Int) {}
    }

    private fun pushRotation() {
        @Suppress("DEPRECATION")
        val rotation = windowManager.defaultDisplay.rotation
        try {
            nativeSetRotation(rotation)
        } catch (_: Throwable) {
        }
    }

    // ----------------------------------------------------------------- lifecycle
    override fun onCreate(savedInstanceState: Bundle?) {
        // Do NOT lock orientation (INV-11.1).
        requestedOrientation = ActivityInfo.SCREEN_ORIENTATION_FULL_SENSOR
        super.onCreate(savedInstanceState)
        window.addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON)
        initHaptics()
        pushRotation()
        (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
            .registerDisplayListener(displayListener, null)
        watchForRuntimeUnavailable()
    }

    override fun onConfigurationChanged(newConfig: Configuration) {
        super.onConfigurationChanged(newConfig)
        pushRotation()
    }

    // The runtime's display overlay is not touchable, so touches land on this
    // activity window; forward them to native (double tap = recalibrate,
    // three-finger tap = restart the level).
    override fun dispatchTouchEvent(event: MotionEvent): Boolean {
        try {
            nativeOnTouch(event.actionMasked, event.rawX, event.rawY, event.pointerCount, event.eventTime)
        } catch (_: Throwable) {
        }
        return true
    }

    override fun onResume() {
        super.onResume()
        pushRotation()
        if (!rectPollRunning) {
            lastRect = intArrayOf(Int.MIN_VALUE, Int.MIN_VALUE, -1, -1, -1, -1, -1)
            rectPollRunning = true
            Choreographer.getInstance().postFrameCallback(rectCallback)
        }
    }

    override fun onPause() {
        rectPollRunning = false
        Choreographer.getInstance().removeFrameCallback(rectCallback)
        super.onPause()
    }

    override fun onDestroy() {
        try {
            (getSystemService(Context.DISPLAY_SERVICE) as DisplayManager)
                .unregisterDisplayListener(displayListener)
        } catch (_: Throwable) {
        }
        hapticThread?.quitSafely()
        super.onDestroy()
    }
}
