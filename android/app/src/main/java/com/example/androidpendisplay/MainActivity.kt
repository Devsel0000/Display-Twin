// File: app/src/main/java/com/example/androidpendisplay/MainActivity.kt
package com.example.androidpendisplay

import android.app.AlertDialog
import android.content.ActivityNotFoundException
import android.content.Context
import android.content.Intent
import android.content.res.ColorStateList
import android.graphics.Color
import android.graphics.drawable.ColorDrawable
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.PowerManager
import android.util.Log
import android.view.Gravity
import android.view.HapticFeedbackConstants
import android.view.LayoutInflater
import android.view.SurfaceHolder
import android.view.View
import android.view.ViewGroup
import android.widget.Button
import android.widget.CheckBox
import android.widget.EditText
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.PopupWindow
import android.widget.RadioButton
import android.widget.RadioGroup
import android.widget.TextView
import android.widget.Toast
import androidx.core.widget.doAfterTextChanged
import androidx.appcompat.app.AppCompatActivity
import org.json.JSONArray
import org.json.JSONObject
import java.util.UUID
import java.util.concurrent.atomic.AtomicBoolean

data class CustomExpressKey(
    val id: String = UUID.randomUUID().toString(),
    var label: String,
    var ctrl: Boolean,
    var shift: Boolean,
    var alt: Boolean,
    var key: String
)

class MainActivity : AppCompatActivity() {
    private var decoder: H264Decoder? = null
    private var decoderPipeline: DecoderPipeline? = null
    private var upscaler: UpscaleRenderer? = null
    private var udpReceiver: UdpReceiver? = null
    private var videoReassembler: VideoReassembler? = null
    private var penSender: PenInputSender? = null
    private var controlChannel: ControlChannel? = null
    private var statusPopup: PopupWindow? = null
    private var connectCardPopup: PopupWindow? = null
    private var wifiLock: WifiManager.WifiLock? = null
    private var wakeLock: PowerManager.WakeLock? = null
    @Volatile private var lastStats: VideoReassembler.Stats? = null
    @Volatile private var lastDecodeMsX10 = 0
    private lateinit var penSurfaceView: PenSurfaceView
    private lateinit var inkOverlayView: InkOverlayView

    // Express Edge Dock UI components
    private lateinit var expressEdgeRoot: LinearLayout
    private lateinit var expressDockPanel: View
    private lateinit var btnFoldHandle: View
    private lateinit var iconFoldArrow: ImageView
    private lateinit var statusDetailPanel: View
    private lateinit var statusDetailText: TextView
    private lateinit var statusDot: View
    private lateinit var textFps: TextView
    private lateinit var textRtt: TextView
    private lateinit var btnUndo: View
    private lateinit var btnRedo: View
    private lateinit var btnEraser: View
    private lateinit var iconEraser: ImageView
    private lateinit var textEraser: TextView
    private lateinit var btnTouchLock: View
    private lateinit var iconTouchLock: ImageView
    private lateinit var textTouchLock: TextView
    private lateinit var btnSettings: View
    private lateinit var btnToggleIp: Button
    private lateinit var btnRequestKeyframe: Button
    private lateinit var dockCustomKeysContainer: LinearLayout

    private var localIp = "Unavailable"
    private var peakRefreshRate = 0f
    private var detailExpanded = false
    private var dockFolded = false
    private var initialConnectCardShown = false
    private var isEraserActive = false
    private var isTouchLockActive = false
    private var dockPosition = "left"
    private var eraserMode = "hotkey"
    private var eraserHotkey = "E"
    private var brushHotkey = "B"
    private var inkColor = Color.BLACK
    private var showIps = false
    private var lastCompletedFrames = 0L

    // Custom express keys list
    private val customKeys = mutableListOf<CustomExpressKey>()

    private val statsHandler = Handler(Looper.getMainLooper())
    private val statsRunnable = object : Runnable {
        override fun run() {
            updateStatus()
            statsHandler.postDelayed(this, 1000L)
        }
    }
    private val isInitialized = AtomicBoolean(false)
    private val TAG = "MainActivity"

    // PC IP: loaded from SharedPreferences, editable at runtime.
    private var pcIp: String = NetworkUtils.DEFAULT_PC_IP
    private val videoPort = 5000
    private val inputPort = 5001

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)

        window.decorView.systemUiVisibility = (
                View.SYSTEM_UI_FLAG_FULLSCREEN or
                        View.SYSTEM_UI_FLAG_HIDE_NAVIGATION or
                        View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY or
                        View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN or
                        View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION or
                        View.SYSTEM_UI_FLAG_LAYOUT_STABLE
                )

        // Request high-refresh display mode (~120Hz)
        @Suppress("DEPRECATION")
        windowManager.defaultDisplay.let { display ->
            val current = display.mode
            display.supportedModes
                .filter { it.physicalWidth == current.physicalWidth && it.physicalHeight == current.physicalHeight }
                .minByOrNull { Math.abs(it.refreshRate - TARGET_REFRESH_HZ) }
                ?.let { best ->
                    window.attributes = window.attributes.apply { preferredDisplayModeId = best.modeId }
                    peakRefreshRate = best.refreshRate
                }
        }

        penSurfaceView = findViewById(R.id.penSurfaceView)
        inkOverlayView = findViewById(R.id.inkOverlayView)
        penSurfaceView.setInkOverlay(inkOverlayView)

        loadSettings()
        setupExpressDock()

        localIp = NetworkUtils.getLocalIpAddress()
        updateStatus()
        Log.d(TAG, "Android IP: $localIp, PC IP: $pcIp")

        penSurfaceView.holder.addCallback(object : SurfaceHolder.Callback {
            override fun surfaceCreated(holder: SurfaceHolder) {
                Log.d(TAG, "Surface created")
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R && peakRefreshRate > 0f) {
                    holder.surface.setFrameRate(peakRefreshRate, android.view.Surface.FRAME_RATE_COMPATIBILITY_DEFAULT)
                }
                initialize()
                // Show initial connection card overlay once on first launch
                if (!initialConnectCardShown) {
                    initialConnectCardShown = true
                    penSurfaceView.post {
                        showConnectCardPopup()
                    }
                }
            }
            override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) {}
            override fun surfaceDestroyed(holder: SurfaceHolder) {
                release()
            }
        })
    }

    private fun loadSettings() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        pcIp = prefs.getString(KEY_PC_IP, null) ?: NetworkUtils.DEFAULT_PC_IP
        dockPosition = prefs.getString(KEY_DOCK_POSITION, "left") ?: "left"
        eraserMode = prefs.getString(KEY_ERASER_MODE, "hotkey") ?: "hotkey"
        eraserHotkey = prefs.getString(KEY_ERASER_HOTKEY, "E") ?: "E"
        brushHotkey = prefs.getString(KEY_BRUSH_HOTKEY, "B") ?: "B"
        inkColor = prefs.getInt(KEY_INK_COLOR, Color.BLACK)
        inkOverlayView.setInkColor(inkColor)

        // Load custom keys
        customKeys.clear()
        val customKeysJson = prefs.getString(KEY_CUSTOM_KEYS, null)
        if (!customKeysJson.isNullOrEmpty()) {
            try {
                val array = JSONArray(customKeysJson)
                for (i in 0 until array.length()) {
                    val obj = array.getJSONObject(i)
                    customKeys.add(
                        CustomExpressKey(
                            id = obj.optString("id", UUID.randomUUID().toString()),
                            label = obj.optString("label", "Key"),
                            ctrl = obj.optBoolean("ctrl", false),
                            shift = obj.optBoolean("shift", false),
                            alt = obj.optBoolean("alt", false),
                            key = obj.optString("key", "S")
                        )
                    )
                }
            } catch (e: Exception) {
                Log.e(TAG, "Failed to parse custom keys", e)
            }
        } else {
            // Default presets: [Save: Ctrl+S], [Brush-: '['], [Brush+: ']']
            customKeys.add(CustomExpressKey(label = "Save", ctrl = true, shift = false, alt = false, key = "S"))
            customKeys.add(CustomExpressKey(label = "Br-", ctrl = false, shift = false, alt = false, key = "["))
            customKeys.add(CustomExpressKey(label = "Br+", ctrl = false, shift = false, alt = false, key = "]"))
        }
    }

    private fun saveSettings() {
        val array = JSONArray()
        for (item in customKeys) {
            val obj = JSONObject()
            obj.put("id", item.id)
            obj.put("label", item.label)
            obj.put("ctrl", item.ctrl)
            obj.put("shift", item.shift)
            obj.put("alt", item.alt)
            obj.put("key", item.key)
            array.put(obj)
        }

        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_PC_IP, pcIp)
            .putString(KEY_DOCK_POSITION, dockPosition)
            .putString(KEY_ERASER_MODE, eraserMode)
            .putString(KEY_ERASER_HOTKEY, eraserHotkey)
            .putString(KEY_BRUSH_HOTKEY, brushHotkey)
            .putInt(KEY_INK_COLOR, inkColor)
            .putString(KEY_CUSTOM_KEYS, array.toString())
            .apply()
    }

    private fun setupExpressDock() {
        val panel = layoutInflater.inflate(R.layout.express_edge_dock, null)
        expressEdgeRoot = panel.findViewById(R.id.expressEdgeRoot)
        expressDockPanel = panel.findViewById(R.id.expressDockPanel)
        btnFoldHandle = panel.findViewById(R.id.btnFoldHandle)
        iconFoldArrow = panel.findViewById(R.id.iconFoldArrow)
        statusDetailPanel = panel.findViewById(R.id.statusDetailPanel)
        statusDetailText = panel.findViewById(R.id.statusDetailText)
        statusDot = panel.findViewById(R.id.statusDot)
        textFps = panel.findViewById(R.id.textFps)
        textRtt = panel.findViewById(R.id.textRtt)
        btnUndo = panel.findViewById(R.id.btnUndo)
        btnRedo = panel.findViewById(R.id.btnRedo)
        btnEraser = panel.findViewById(R.id.btnEraser)
        iconEraser = panel.findViewById(R.id.iconEraser)
        textEraser = panel.findViewById(R.id.textEraser)
        btnTouchLock = panel.findViewById(R.id.btnTouchLock)
        iconTouchLock = panel.findViewById(R.id.iconTouchLock)
        textTouchLock = panel.findViewById(R.id.textTouchLock)
        btnSettings = panel.findViewById(R.id.btnSettings)
        btnToggleIp = panel.findViewById(R.id.btnToggleIp)
        btnRequestKeyframe = panel.findViewById(R.id.btnRequestKeyframe)
        dockCustomKeysContainer = panel.findViewById(R.id.dockCustomKeysContainer)

        val popup = PopupWindow(
            panel,
            ViewGroup.LayoutParams.WRAP_CONTENT,
            ViewGroup.LayoutParams.WRAP_CONTENT,
            false,  // Non-focusable so canvas touch continues smoothly
        )
        statusPopup = popup

        // Render dynamic custom keys
        renderCustomDockKeys()

        penSurfaceView.post {
            if (!isFinishing && !isDestroyed) {
                repositionDock()
            }
        }

        // Fold / Unfold Dock Handle
        btnFoldHandle.setOnClickListener {
            btnFoldHandle.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
            dockFolded = !dockFolded
            expressDockPanel.visibility = if (dockFolded) View.GONE else View.VISIBLE
            statusDetailPanel.visibility = View.GONE
            detailExpanded = false
            updateFoldArrow()
            statusPopup?.update()
        }

        // Status Header (Click: Show Connect Card, Long-Click: Telemetry)
        val statusHeader = panel.findViewById<View>(R.id.statusHeader)
        statusHeader.setOnClickListener {
            triggerFeedback(statusHeader)
            showConnectCardPopup()
        }
        statusHeader.setOnLongClickListener {
            statusHeader.performHapticFeedback(HapticFeedbackConstants.LONG_PRESS)
            detailExpanded = !detailExpanded
            statusDetailPanel.visibility = if (detailExpanded) View.VISIBLE else View.GONE
            if (detailExpanded) renderTelemetry()
            statusPopup?.update()
            true
        }

        // Express Key: Undo (Ctrl + Z)
        btnUndo.setOnClickListener {
            triggerFeedback(btnUndo)
            controlChannel?.sendHotkey(ControlChannel.HOTKEY_MOD_CTRL, ControlChannel.VK_Z)
        }

        // Express Key: Redo (Ctrl + Y)
        btnRedo.setOnClickListener {
            triggerFeedback(btnRedo)
            controlChannel?.sendHotkey(ControlChannel.HOTKEY_MOD_CTRL, ControlChannel.VK_Y)
        }

        // Express Key: Eraser <-> Brush Toggle
        btnEraser.setOnClickListener {
            triggerFeedback(btnEraser)
            val nextActive = !isEraserActive

            if (eraserMode == "hotkey") {
                val targetKey = if (nextActive) eraserHotkey else brushHotkey
                val vk = resolveVkCode(targetKey)
                if (vk == 0) {
                    showToast("지원하지 않는 단축키: $targetKey")
                } else {
                    isEraserActive = nextActive
                    updateEraserButtonUi()
                    controlChannel?.sendHotkey(0, vk)
                    showToast(if (isEraserActive) "지우개 ($eraserHotkey)" else "브러시 ($brushHotkey)")
                }
            } else {
                isEraserActive = nextActive
                updateEraserButtonUi()
                penSurfaceView.isEraserMode = isEraserActive
                showToast(if (isEraserActive) "Windows Ink 지우개 ON" else "지우개 OFF")
            }
        }

        // Express Key: Palm / Touch Lock Toggle
        btnTouchLock.setOnClickListener {
            triggerFeedback(btnTouchLock)
            isTouchLockActive = !isTouchLockActive
            updateTouchLockUi()
            penSurfaceView.touchSink = if (isTouchLockActive) null else { contacts ->
                controlChannel?.sendTouch(contacts)
            }
            showToast(if (isTouchLockActive) "터치 잠금 (펜만 입력)" else "멀티터치 허용")
        }

        // Settings Button
        btnSettings.setOnClickListener {
            triggerFeedback(btnSettings)
            showSettingsDialog()
        }

        // Telemetry IP Visibility Toggle
        btnToggleIp.setOnClickListener {
            btnToggleIp.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
            showIps = !showIps
            btnToggleIp.text = if (showIps) "IP 가리기" else "IP 보기"
            renderTelemetry()
        }

        // Request Keyframe (PLI) Button
        btnRequestKeyframe.setOnClickListener {
            btnRequestKeyframe.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
            controlChannel?.sendPli()
            showToast("PC에 새 화면을 요청했습니다")
        }
    }

    /** Dynamically populates custom express buttons into the dock. */
    private fun renderCustomDockKeys() {
        dockCustomKeysContainer.removeAllViews()
        val inflater = LayoutInflater.from(this)

        for (item in customKeys) {
            val keyView = inflater.inflate(R.layout.item_dock_custom_btn, dockCustomKeysContainer, false)
            val textLabel = keyView.findViewById<TextView>(R.id.textDockCustomLabel)
            val textCombo = keyView.findViewById<TextView>(R.id.textDockCustomCombo)

            textLabel.text = item.label
            val comboStr = comboOf(item.ctrl, item.shift, item.alt, item.key)
            textCombo.text = comboStr

            keyView.setOnClickListener {
                triggerFeedback(keyView)
                var mods = 0
                if (item.ctrl) mods = mods or ControlChannel.HOTKEY_MOD_CTRL
                if (item.shift) mods = mods or ControlChannel.HOTKEY_MOD_SHIFT
                if (item.alt) mods = mods or ControlChannel.HOTKEY_MOD_ALT
                val vk = resolveVkCode(item.key)
                if (vk == 0) {
                    showToast("지원하지 않는 키: ${item.key}")
                } else {
                    controlChannel?.sendHotkey(mods, vk)
                    showToast("${item.label} ($comboStr)")
                }
            }

            dockCustomKeysContainer.addView(keyView)
        }
        constrainDockHeight()
        statusPopup?.update()
    }

    /** Shows the prominent Initial Connection Card in the center of the screen. */
    private fun showConnectCardPopup() {
        if (isFinishing || isDestroyed) return
        if (connectCardPopup?.isShowing == true) return

        val view = layoutInflater.inflate(R.layout.overlay_connect_card, null)
        val editQuickPcIp = view.findViewById<EditText>(R.id.editQuickPcIp)
        val btnQuickConnect = view.findViewById<Button>(R.id.btnQuickConnect)
        val btnQuickScanQr = view.findViewById<Button>(R.id.btnQuickScanQr)
        val btnQuickDiscover = view.findViewById<Button>(R.id.btnQuickDiscover)
        val btnQuickTethering = view.findViewById<Button>(R.id.btnQuickTethering)
        val btnDismiss = view.findViewById<Button>(R.id.btnDismissConnectCard)

        editQuickPcIp.setText(pcIp)

        val popup = PopupWindow(
            view,
            (600 * resources.displayMetrics.density).toInt(),
            ViewGroup.LayoutParams.WRAP_CONTENT,
            true  // Focusable so keyboard works on EditText
        ).apply {
            setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))
            isOutsideTouchable = true
        }
        connectCardPopup = popup

        btnQuickConnect.setOnClickListener {
            val newIp = editQuickPcIp.text.toString().trim()
            if (!isValidIpv4(newIp)) {
                showToast(getString(R.string.toast_invalid_ip))
                return@setOnClickListener
            }
            applyPcIp(newIp, force = true)
            popup.dismiss()
        }

        btnQuickScanQr.setOnClickListener {
            popup.dismiss()
            scanQr()
        }

        btnQuickDiscover.setOnClickListener {
            popup.dismiss()
            discoverHosts()
        }

        btnQuickTethering.setOnClickListener {
            openTetheringSettings()
        }

        btnDismiss.setOnClickListener {
            popup.dismiss()
        }

        popup.showAtLocation(penSurfaceView, Gravity.CENTER, 0, 0)
    }

    private fun triggerFeedback(view: View) {
        view.performHapticFeedback(HapticFeedbackConstants.VIRTUAL_KEY)
        view.animate().cancel()
        view.scaleX = 0.92f
        view.scaleY = 0.92f
        view.alpha = 0.6f
        view.animate()
            .scaleX(1f)
            .scaleY(1f)
            .alpha(1f)
            .setDuration(110L)
            .start()
    }

    private fun comboOf(ctrl: Boolean, shift: Boolean, alt: Boolean, key: String) = buildString {
        if (ctrl) append("^")
        if (shift) append("+")
        if (alt) append("!")
        append(key.uppercase())
    }

    private fun updateEraserButtonUi() {
        if (isEraserActive) {
            btnEraser.setBackgroundResource(R.drawable.express_btn_active_bg)
            iconEraser.setColorFilter(PAPER)
            textEraser.setTextColor(PAPER)
        } else {
            btnEraser.setBackgroundResource(R.drawable.express_btn_bg)
            iconEraser.setColorFilter(PAPER)
            textEraser.setTextColor(MUTED)
        }
    }

    private fun updateTouchLockUi() {
        if (isTouchLockActive) {
            btnTouchLock.setBackgroundResource(R.drawable.express_btn_active_bg)
            iconTouchLock.setColorFilter(PAPER)
            textTouchLock.setTextColor(PAPER)
        } else {
            btnTouchLock.setBackgroundResource(R.drawable.express_btn_bg)
            iconTouchLock.setColorFilter(PAPER)
            textTouchLock.setTextColor(MUTED)
        }
    }

    private fun updateFoldArrow() {
        val isRight = dockPosition == "right"
        if (dockFolded) {
            iconFoldArrow.setImageResource(if (isRight) R.drawable.ic_chevron_left else R.drawable.ic_chevron_right)
        } else {
            iconFoldArrow.setImageResource(if (isRight) R.drawable.ic_chevron_right else R.drawable.ic_chevron_left)
        }
        iconFoldArrow.setColorFilter(PAPER)
    }

    private fun repositionDock() {
        val popup = statusPopup ?: return
        val density = resources.displayMetrics.density
        val margin = (10 * density).toInt()
        val isRight = dockPosition == "right"
        val gravity = if (isRight) {
            Gravity.TOP or Gravity.END
        } else {
            Gravity.TOP or Gravity.START
        }

        // Order root children so the fold handle and telemetry panel always
        // face toward the center of the screen regardless of left/right edge.
        expressEdgeRoot.removeAllViews()
        val handleLp = btnFoldHandle.layoutParams as LinearLayout.LayoutParams
        val detailLp = statusDetailPanel.layoutParams as LinearLayout.LayoutParams
        val gapHandle = (2 * density).toInt()
        val gapDetail = (6 * density).toInt()
        if (isRight) {
            handleLp.marginStart = 0
            handleLp.marginEnd = gapHandle
            detailLp.marginStart = 0
            detailLp.marginEnd = gapDetail
            expressEdgeRoot.addView(statusDetailPanel)
            expressEdgeRoot.addView(btnFoldHandle)
            expressEdgeRoot.addView(expressDockPanel)
        } else {
            handleLp.marginStart = gapHandle
            handleLp.marginEnd = 0
            detailLp.marginStart = gapDetail
            detailLp.marginEnd = 0
            expressEdgeRoot.addView(expressDockPanel)
            expressEdgeRoot.addView(btnFoldHandle)
            expressEdgeRoot.addView(statusDetailPanel)
        }
        btnFoldHandle.layoutParams = handleLp
        statusDetailPanel.layoutParams = detailLp
        btnFoldHandle.setBackgroundResource(
            if (isRight) R.drawable.express_fold_handle_right_bg else R.drawable.express_fold_handle_bg
        )

        constrainDockHeight()
        if (popup.isShowing) {
            popup.dismiss()
        }
        popup.showAtLocation(penSurfaceView, gravity, margin, margin)
        updateFoldArrow()
    }

    private fun resolveVkCode(keyText: String): Int {
        val trimmed = keyText.trim().uppercase()
        if (trimmed.length == 1) {
            val c = trimmed[0]
            if (c in 'A'..'Z') return c.code
            if (c in '0'..'9') return c.code
        }
        if (trimmed.startsWith("F") && trimmed.length in 2..3) {
            val fn = trimmed.substring(1).toIntOrNull()
            if (fn != null && fn in 1..12) return 0x70 + (fn - 1)
        }
        return when (trimmed) {
            "SPACE" -> ControlChannel.VK_SPACE
            "TAB" -> ControlChannel.VK_TAB
            "ENTER", "RETURN" -> ControlChannel.VK_RETURN
            "ESC", "ESCAPE" -> ControlChannel.VK_ESCAPE
            "BACK", "BACKSPACE", "BS" -> ControlChannel.VK_BACK
            "DEL", "DELETE" -> 0x2E
            "INS", "INSERT" -> 0x2D
            "HOME" -> 0x24
            "END" -> 0x23
            "PGUP" -> 0x21
            "PGDN" -> 0x22
            "LEFT" -> 0x25
            "UP" -> 0x26
            "RIGHT" -> 0x27
            "DOWN" -> 0x28
            "[" -> ControlChannel.VK_OEM_4
            "]" -> ControlChannel.VK_OEM_6
            "," -> 0xBC
            "." -> 0xBE
            "/" -> 0xBF
            "-" -> 0xBD
            "=" -> 0xBB
            else -> 0
        }
    }

    private fun showSettingsDialog() {
        val dialogView = layoutInflater.inflate(R.layout.dialog_settings, null)

        val btnCloseIcon = dialogView.findViewById<Button>(R.id.btnCloseSettingsIcon)
        val editPcIp = dialogView.findViewById<EditText>(R.id.editPcIp)
        val btnDiscoverPc = dialogView.findViewById<Button>(R.id.btnDiscoverPc)
        val btnScanQr = dialogView.findViewById<Button>(R.id.btnScanQr)
        val btnOpenTethering = dialogView.findViewById<Button>(R.id.btnOpenTethering)

        val rgEraserMode = dialogView.findViewById<RadioGroup>(R.id.rgEraserMode)
        val rbEraserHotkey = dialogView.findViewById<RadioButton>(R.id.rbEraserHotkey)
        val rbEraserInkFlag = dialogView.findViewById<RadioButton>(R.id.rbEraserInkFlag)
        val layoutEraserKeyInput = dialogView.findViewById<View>(R.id.layoutEraserKeyInput)
        val editEraserKey = dialogView.findViewById<EditText>(R.id.editEraserKey)
        val editBrushKey = dialogView.findViewById<EditText>(R.id.editBrushKey)
        val chipPresetE = dialogView.findViewById<Button>(R.id.chipPresetE)
        val chipPresetB = dialogView.findViewById<Button>(R.id.chipPresetB)

        val btnAddCustomKey = dialogView.findViewById<Button>(R.id.btnAddCustomKey)
        val customKeysContainer = dialogView.findViewById<LinearLayout>(R.id.customKeysContainer)

        val rgDockPosition = dialogView.findViewById<RadioGroup>(R.id.rgDockPosition)
        val rbDockLeft = dialogView.findViewById<RadioButton>(R.id.rbDockLeft)
        val rbDockRight = dialogView.findViewById<RadioButton>(R.id.rbDockRight)

        val btnCancel = dialogView.findViewById<Button>(R.id.btnCancelSettings)
        val btnSave = dialogView.findViewById<Button>(R.id.btnSaveSettings)

        // Initialize values
        editPcIp.setText(pcIp)
        editEraserKey.setText(eraserHotkey)
        editBrushKey.setText(brushHotkey)

        // Preview ink swatches: applied on save like the rest of the dialog.
        var workingInk = inkColor
        val inkRow = dialogView.findViewById<LinearLayout>(R.id.inkColorRow)
        val dp = resources.displayMetrics.density
        val inkStrokes = listOf(R.id.inkStrokeDark, R.id.inkStrokeLight).map { dialogView.findViewById<View>(it) }
        fun paintSwatches() {
            for (v in inkStrokes) v.background = android.graphics.drawable.GradientDrawable().apply {
                cornerRadius = 2 * dp
                setColor(workingInk)
            }
            for (i in 0 until inkRow.childCount) {
                val color = INK_CHOICES[i]
                (inkRow.getChildAt(i).background as android.graphics.drawable.GradientDrawable).setStroke(
                    ((if (color == workingInk) 3 else 1) * dp).toInt(),
                    if (color == workingInk) Color.parseColor("#90CAF9") else Color.parseColor("#2C5A93")
                )
            }
        }
        for (color in INK_CHOICES) {
            inkRow.addView(View(this).apply {
                background = android.graphics.drawable.GradientDrawable().apply {
                    shape = android.graphics.drawable.GradientDrawable.OVAL
                    setColor(color)
                }
                layoutParams = LinearLayout.LayoutParams((36 * dp).toInt(), (36 * dp).toInt()).apply {
                    marginEnd = (12 * dp).toInt()
                }
                setOnClickListener { workingInk = color; paintSwatches() }
            })
        }
        paintSwatches()

        if (eraserMode == "ink_flag") {
            rbEraserInkFlag.isChecked = true
            layoutEraserKeyInput.alpha = 0.5f
        } else {
            rbEraserHotkey.isChecked = true
            layoutEraserKeyInput.alpha = 1.0f
        }

        if (dockPosition == "right") {
            rbDockRight.isChecked = true
        } else {
            rbDockLeft.isChecked = true
        }

        rgEraserMode.setOnCheckedChangeListener { _, checkedId ->
            layoutEraserKeyInput.alpha = if (checkedId == R.id.rbEraserHotkey) 1.0f else 0.5f
        }

        chipPresetE.setOnClickListener {
            editEraserKey.setText("E")
            editBrushKey.setText("B")
        }
        chipPresetB.setOnClickListener {
            editEraserKey.setText("E")
            editBrushKey.setText("E")
        }

        // Working copy of custom keys for this dialog session
        val workingKeys = customKeys.map { it.copy() }.toMutableList()

        fun syncWorkingKeysFromViews() {
            for (i in 0 until customKeysContainer.childCount) {
                val itemView = customKeysContainer.getChildAt(i)
                val editLabel = itemView.findViewById<EditText>(R.id.editCustomLabel)
                val chkCtrl = itemView.findViewById<CheckBox>(R.id.chkCtrl)
                val chkShift = itemView.findViewById<CheckBox>(R.id.chkShift)
                val chkAlt = itemView.findViewById<CheckBox>(R.id.chkAlt)
                val editChar = itemView.findViewById<EditText>(R.id.editCustomChar)

                if (i < workingKeys.size) {
                    workingKeys[i].label = editLabel.text.toString().trim().ifEmpty { "Key" }
                    workingKeys[i].ctrl = chkCtrl.isChecked
                    workingKeys[i].shift = chkShift.isChecked
                    workingKeys[i].alt = chkAlt.isChecked
                    workingKeys[i].key = editChar.text.toString().trim().ifEmpty { "A" }
                }
            }
        }

        fun rebuildCustomKeysList() {
            customKeysContainer.removeAllViews()
            val inflater = LayoutInflater.from(this)

            for ((index, item) in workingKeys.withIndex()) {
                val itemView = inflater.inflate(R.layout.item_custom_express_key, customKeysContainer, false)
                val editLabel = itemView.findViewById<EditText>(R.id.editCustomLabel)
                val chkCtrl = itemView.findViewById<CheckBox>(R.id.chkCtrl)
                val chkShift = itemView.findViewById<CheckBox>(R.id.chkShift)
                val chkAlt = itemView.findViewById<CheckBox>(R.id.chkAlt)
                val editChar = itemView.findViewById<EditText>(R.id.editCustomChar)
                val btnDelete = itemView.findViewById<Button>(R.id.btnDeleteCustomKey)

                editLabel.setText(item.label)
                chkCtrl.isChecked = item.ctrl
                chkShift.isChecked = item.shift
                chkAlt.isChecked = item.alt
                editChar.setText(item.key)

                val previewLabel = itemView.findViewById<TextView>(R.id.textPreviewLabel)
                val previewCombo = itemView.findViewById<TextView>(R.id.textPreviewCombo)
                fun refreshPreview() {
                    previewLabel.text = editLabel.text.toString().trim().ifEmpty { "Key" }
                    previewCombo.text = comboOf(chkCtrl.isChecked, chkShift.isChecked, chkAlt.isChecked,
                        editChar.text.toString().trim().ifEmpty { "A" })
                }
                refreshPreview()
                editLabel.doAfterTextChanged { refreshPreview() }
                editChar.doAfterTextChanged { refreshPreview() }
                for (c in listOf(chkCtrl, chkShift, chkAlt)) c.setOnCheckedChangeListener { _, _ -> refreshPreview() }

                btnDelete.setOnClickListener {
                    syncWorkingKeysFromViews()
                    if (index < workingKeys.size) {
                        workingKeys.removeAt(index)
                    }
                    rebuildCustomKeysList()
                }

                customKeysContainer.addView(itemView)
            }
        }

        rebuildCustomKeysList()

        btnAddCustomKey.setOnClickListener {
            syncWorkingKeysFromViews()
            workingKeys.add(CustomExpressKey(label = "Key", ctrl = true, shift = false, alt = false, key = "A"))
            rebuildCustomKeysList()
        }

        val dialog = AlertDialog.Builder(this)
            .setView(dialogView)
            .create()

        dialog.window?.setBackgroundDrawable(ColorDrawable(Color.TRANSPARENT))

        btnCloseIcon.setOnClickListener { dialog.dismiss() }

        btnDiscoverPc.setOnClickListener {
            dialog.dismiss()
            discoverHosts()
        }

        btnScanQr.setOnClickListener {
            dialog.dismiss()
            scanQr()
        }

        btnOpenTethering.setOnClickListener {
            openTetheringSettings()
        }

        btnCancel.setOnClickListener {
            dialog.dismiss()
        }

        btnSave.setOnClickListener {
            val newIp = editPcIp.text.toString().trim()
            if (!isValidIpv4(newIp)) {
                showToast(getString(R.string.toast_invalid_ip))
                return@setOnClickListener
            }

            // Sync edited values from customKeysContainer views
            syncWorkingKeysFromViews()

            customKeys.clear()
            customKeys.addAll(workingKeys)

            val newEraserMode = if (rbEraserInkFlag.isChecked) "ink_flag" else "hotkey"
            val newEraserKey = editEraserKey.text.toString().trim().ifEmpty { "E" }
            val newBrushKey = editBrushKey.text.toString().trim().ifEmpty { "B" }
            val newDockPos = if (rbDockRight.isChecked) "right" else "left"

            val dockChanged = (newDockPos != dockPosition)
            pcIp = newIp
            dockPosition = newDockPos
            eraserMode = newEraserMode
            eraserHotkey = newEraserKey
            brushHotkey = newBrushKey
            inkColor = workingInk
            inkOverlayView.setInkColor(inkColor)

            saveSettings()

            // Sync eraser mode
            if (eraserMode == "ink_flag") {
                penSurfaceView.isEraserMode = isEraserActive
            } else {
                penSurfaceView.isEraserMode = false
            }

            renderCustomDockKeys()

            if (dockChanged) {
                repositionDock()
            }

            applyPcIp(newIp)
            dialog.dismiss()
            showToast("설정이 저장되었습니다.")
        }

        dialog.show()
        val dm = resources.displayMetrics
        val targetWidth = (dm.widthPixels * 0.9f).coerceAtMost(1180f * dm.density).toInt()
        val targetHeight = (dm.heightPixels * 0.86f).toInt()
        dialog.window?.setLayout(targetWidth, targetHeight)
    }

    private fun constrainDockHeight() {
        val dm = resources.displayMetrics
        val maxDockHeight = (dm.heightPixels * 0.82f).toInt()
        expressDockPanel.post {
            val measured = expressDockPanel.measuredHeight
            if (measured > maxDockHeight) {
                expressDockPanel.layoutParams.height = maxDockHeight
                expressDockPanel.requestLayout()
                statusPopup?.update()
            }
        }
    }

    private fun openTetheringSettings() {
        try {
            startActivity(Intent("android.settings.TETHER_SETTINGS"))
        } catch (e: ActivityNotFoundException) {
            try {
                startActivity(Intent(android.provider.Settings.ACTION_WIRELESS_SETTINGS))
            } catch (e2: ActivityNotFoundException) {
                showToast(getString(R.string.toast_tethering_settings_unavailable))
            }
        }
    }

    private fun buildStatus(): ControlChannel.ClientStatus {
        val stats = videoReassembler?.consumeStats()
        val decodeMsX10 = decoderPipeline?.consumeDecodeMsX10() ?: 0
        lastStats = stats
        lastDecodeMsX10 = decodeMsX10
        return ControlChannel.ClientStatus(
            decodeQueueLength = decoderPipeline?.queueLength() ?: 0,
            lossPermille = stats?.lossPermille ?: 0,
            completedFps = stats?.completedFps ?: 0,
            droppedFrames = (stats?.droppedFrames ?: 0) + (decoderPipeline?.consumeDropped() ?: 0),
            decodeMsX10 = decodeMsX10,
        )
    }

    private fun acquireLocks() {
        try {
            val wifiManager = applicationContext.getSystemService(Context.WIFI_SERVICE) as WifiManager
            val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                WifiManager.WIFI_MODE_FULL_LOW_LATENCY
            } else {
                @Suppress("DEPRECATION")
                WifiManager.WIFI_MODE_FULL_HIGH_PERF
            }
            wifiLock = wifiManager.createWifiLock(mode, "DisplayTwin::Wifi").apply {
                setReferenceCounted(false)
                acquire()
            }
            val powerManager = getSystemService(Context.POWER_SERVICE) as PowerManager
            wakeLock = powerManager.newWakeLock(
                PowerManager.PARTIAL_WAKE_LOCK, "DisplayTwin::Wake"
            ).apply {
                setReferenceCounted(false)
                acquire(WAKE_LOCK_TIMEOUT_MS)
            }
        } catch (e: Exception) {
            Log.w(TAG, "Could not acquire wifi/wake locks", e)
        }
    }

    private fun releaseLocks() {
        try {
            wifiLock?.takeIf { it.isHeld }?.release()
            wakeLock?.takeIf { it.isHeld }?.release()
        } catch (e: Exception) {
            Log.w(TAG, "Lock release failed", e)
        }
        wifiLock = null
        wakeLock = null
    }

    private fun updateStatus() {
        val completed = videoReassembler?.completedFrames() ?: 0L
        val fps = (completed - lastCompletedFrames).coerceAtLeast(0L)
        lastCompletedFrames = completed
        val connected = isInitialized.get() && fps > 0

        textFps.text = if (connected) "${fps}fps" else "-- fps"
        statusDot.backgroundTintList = ColorStateList.valueOf(
            if (connected) 0xFF4CB86B.toInt() else 0xFFE0A93B.toInt()
        )

        // Auto dismiss initial connect card when stream starts flowing
        if (connected && connectCardPopup?.isShowing == true) {
            connectCardPopup?.dismiss()
        }

        val channel = controlChannel
        textRtt.text = when {
            channel == null -> "-- ms"
            channel.rttMs > 0 -> "${channel.rttMs}ms"
            channel.hasClockOffset -> "<1ms"
            else -> "-- ms"
        }

        if (channel != null && channel.rttMs > 0) {
            inkOverlayView.setRoundTripMs(channel.rttMs, lastDecodeMsX10 / 10.0f)
        }

        if (detailExpanded) {
            renderTelemetry()
        }
    }

    private fun renderTelemetry() {
        val channel = controlChannel
        val stats = lastStats
        val body = buildString {
            append("태블릿 IP\t${shown(localIp)}\n")
            append("PC IP\t${shown(pcIp)}\n")
            append("왕복 지연\t")
            append(when {
                channel == null -> "-"
                channel.rttMs > 0 -> "${channel.rttMs} ms"
                channel.hasClockOffset -> "<1 ms"
                else -> "-"
            })
            append(if (channel?.hasClockOffset == true) " (시계 맞춤)\n" else "\n")
            append("세션\t")
            append(
                when {
                    channel == null -> "꺼짐"
                    channel.sessionId != 0 -> "0x%08x".format(channel.sessionId)
                    else -> "확인 중"
                }
            )
            append("\n손실\t")
            append(if (stats != null) "%.1f%%".format(stats.lossPermille / 10.0) else "-")
            append("   복구 ${stats?.recoveredFragments ?: 0}   화면 요청 ${channel?.pliCount() ?: 0}\n")
            append("디코더\t대기 ${decoderPipeline?.queueLength() ?: 0}")
            append("   ${"%.1f".format(lastDecodeMsX10 / 10.0)} ms")
            append("   버림 ${decoderPipeline?.droppedFrames() ?: 0}\n")
            append("펜 재전송\t${penSender?.retransmitCount() ?: 0}\n")
            append("지우개 키\t$eraserHotkey ↔ $brushHotkey\n")
            append("사용자 키\t${customKeys.size}개\n")
            append("${videoReassembler?.stats() ?: "UDP=0"}\n")
            append(decoder?.stats() ?: "decoder=none")
        }
        // Korean labels are wider than monospace cells, so align values on a tab stop.
        statusDetailText.text = android.text.SpannableString(body).apply {
            setSpan(android.text.style.TabStopSpan.Standard((84 * resources.displayMetrics.density).toInt()),
                0, length, android.text.Spanned.SPAN_INCLUSIVE_INCLUSIVE)
        }
    }

    private fun shown(ip: String) = if (showIps) ip else "•••"

    private fun isValidIpv4(ip: String): Boolean {
        val parts = ip.trim().split(".")
        if (parts.size != 4) return false
        return parts.all { part -> part.toIntOrNull()?.let { it in 0..255 } == true }
    }

    private fun applyPcIp(ip: String, force: Boolean = false) {
        if (ip == pcIp && !force) return
        pcIp = ip
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            .edit()
            .putString(KEY_PC_IP, ip)
            .apply()
        showToast(getString(R.string.toast_ip_saved, shown(ip)))
        release()
        initialize()
    }

    private fun scanQr() {
        com.google.mlkit.vision.codescanner.GmsBarcodeScanning.getClient(this).startScan()
            .addOnSuccessListener { barcode ->
                val uri = android.net.Uri.parse(barcode.rawValue.orEmpty())
                val ip = uri.host
                if (uri.scheme != "dtwin" || ip == null || !isValidIpv4(ip)) {
                    showToast(getString(R.string.toast_qr_invalid))
                } else {
                    applyPcIp(ip, force = true)
                }
            }
            .addOnFailureListener { showToast(getString(R.string.toast_qr_failed)) }
    }

    private fun discoverHosts() {
        showToast(getString(R.string.toast_searching))
        Thread {
            val hosts = Discovery.search()
            runOnUiThread {
                if (hosts.isEmpty()) {
                    showToast(getString(R.string.toast_no_pc_found))
                    return@runOnUiThread
                }
                val labels = hosts.map { "${it.name} (${it.ip})" }.toTypedArray()
                AlertDialog.Builder(this)
                    .setTitle(R.string.dialog_pick_pc_title)
                    .setItems(labels) { _, index ->
                        applyPcIp(hosts[index].ip)
                    }
                    .setNegativeButton(R.string.dialog_cancel, null)
                    .show()
            }
        }.start()
    }

    private fun initialize() {
        if (isInitialized.getAndSet(true)) return

        Log.d(TAG, "Initializing components...")
        acquireLocks()

        penSender = PenInputSender(
            ip = pcIp,
            port = inputPort,
            sessionIdProvider = { controlChannel?.sessionId ?: 0 },
            rttMsProvider = { controlChannel?.rttMs ?: 0 },
        ).apply {
            connect { success ->
                if (!success) {
                    Log.e(TAG, "PenInputSender connect failed")
                    showToast(getString(R.string.toast_pen_connect_failed))
                }
            }
        }

        upscaler = UpscaleRenderer(penSurfaceView.holder.surface).takeIf { it.start() }
        decoder = H264Decoder(upscaler?.inputSurface ?: penSurfaceView.holder.surface) { width, height ->
            upscaler?.setVideoSize(width, height)
            runOnUiThread {
                penSurfaceView.setVideoSize(width, height)
                inkOverlayView.setVideoSize(width, height)
            }
        }
        if (decoder?.init() != true) {
            Log.e(TAG, "Decoder init failed")
            showToast(getString(R.string.toast_decoder_failed))
            release()
            return
        }

        val channel = ControlChannel(
            pcIp = pcIp,
            statusProvider = { buildStatus() },
            onSession = { id ->
                Log.d(TAG, "Session established: $id")
                videoReassembler?.reset()
            },
            onBusy = { showToast(getString(R.string.toast_pc_busy)) },
        )
        channel.onPenAck = { sequence -> penSender?.onAck(sequence) }
        controlChannel = channel
        channel.start()

        decoderPipeline = DecoderPipeline(
            decoder = decoder!!,
            onNeedKeyframe = { controlChannel?.sendPli() },
            pcClockMs = { controlChannel?.takeIf { it.hasClockOffset }?.pcNowMs() },
        ).also { it.start() }

        videoReassembler = VideoReassembler(
            onFrame = { data, timestampMs, frameId ->
                decoderPipeline?.submit(data, timestampMs, frameId)
            },
            onFrameLost = { controlChannel?.sendPli() },
            expectedSessionId = { controlChannel?.sessionId ?: 0 },
        )
        udpReceiver = UdpReceiver(videoPort, pcIp) { data, length ->
            videoReassembler?.accept(data, length)
        }

        if (udpReceiver?.start() != true) {
            Log.e(TAG, "UDP receiver start failed")
            showToast(getString(R.string.toast_receiver_failed))
            release()
            return
        }

        lastCompletedFrames = 0L
        statsHandler.removeCallbacks(statsRunnable)
        statsHandler.post(statsRunnable)

        penSender?.let { penSurfaceView.setPenSender(it) }
        penSurfaceView.touchSink = if (isTouchLockActive) null else { contacts ->
            controlChannel?.sendTouch(contacts)
        }

        updateStatus()
        Log.d(TAG, "Initialization complete")
    }

    private fun release() {
        if (!isInitialized.getAndSet(false)) return

        Log.d(TAG, "Releasing components...")
        statsHandler.removeCallbacks(statsRunnable)
        inkOverlayView.onPenCancel()
        penSurfaceView.setPenSender(null)
        penSurfaceView.touchSink = null
        videoReassembler = null
        udpReceiver?.stop()
        udpReceiver = null
        controlChannel?.stop()
        controlChannel = null
        decoderPipeline?.stop()
        decoderPipeline = null
        decoder?.release()
        decoder = null
        upscaler?.release()
        upscaler = null
        penSender?.close()
        penSender = null
        lastCompletedFrames = 0L
        lastStats = null
        releaseLocks()
        Log.d(TAG, "Release complete")
    }

    private fun showToast(message: String) {
        runOnUiThread {
            Toast.makeText(this, message, Toast.LENGTH_SHORT).show()
        }
    }

    override fun onDestroy() {
        super.onDestroy()
        statusPopup?.dismiss()
        statusPopup = null
        connectCardPopup?.dismiss()
        connectCardPopup = null
        release()
    }

    companion object {
        private const val TARGET_REFRESH_HZ = 120f
        private const val PREFS_NAME = "display_twin_prefs"
        private const val KEY_PC_IP = "pc_ip"
        private const val KEY_DOCK_POSITION = "dock_position"
        private const val KEY_ERASER_MODE = "eraser_mode"
        private const val KEY_ERASER_HOTKEY = "eraser_hotkey"
        private const val KEY_BRUSH_HOTKEY = "brush_hotkey"
        private const val KEY_CUSTOM_KEYS = "custom_express_keys"
        private const val PAPER = 0xFFE3F2FD.toInt()
        private const val MUTED = 0xFF8FAAC6.toInt()
        private const val KEY_INK_COLOR = "ink_color"
        private val INK_CHOICES = intArrayOf(
            Color.BLACK, Color.WHITE,
            Color.parseColor("#FFD43B"), Color.parseColor("#22D3EE"),
            Color.parseColor("#FF3D7F"), Color.parseColor("#FF5A1F")
        )
        private const val WAKE_LOCK_TIMEOUT_MS = 4 * 60 * 60 * 1000L
    }
}
