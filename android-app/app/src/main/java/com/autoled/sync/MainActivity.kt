package com.autoled.sync

import android.Manifest
import android.app.Activity
import android.content.ComponentName
import android.content.Context
import android.content.Intent
import android.content.ServiceConnection
import android.content.pm.PackageManager
import android.graphics.Color
import android.graphics.Typeface
import android.os.Build
import android.os.Bundle
import android.os.IBinder
import android.text.InputType
import android.view.Gravity
import android.view.View
import android.widget.*

class MainActivity : Activity() {

    private var service: BleSyncService? = null
    private var bound = false
    private var initialFieldsLoaded = false

    private lateinit var tvStatus: TextView
    private lateinit var swAutoSun: Switch
    private lateinit var layoutAutoSun: LinearLayout
    private lateinit var tvSunPreview: TextView
    private lateinit var etLat: EditText
    private lateinit var etLon: EditText
    private lateinit var layoutManualHours: LinearLayout
    private lateinit var etManualStart: EditText
    private lateinit var etManualEnd: EditText
    private lateinit var tvReductionLabel: TextView
    private lateinit var sbReduction: SeekBar
    private lateinit var swWelcomeSweep: Switch

    // Welcome Addressable Animation UI
    private lateinit var rbGroup03: RadioButton
    private lateinit var rbGroup06: RadioButton
    private lateinit var etEffectId: EditText
    private lateinit var tvWelcomeSpeed: TextView
    private lateinit var sbWelcomeSpeed: SeekBar
    private lateinit var tvWelcomeDur: TextView
    private lateinit var sbWelcomeDur: SeekBar

    // A-Mode Green Fine-Tuner UI
    private lateinit var viewColorPreview: View
    private lateinit var tvAModeHex: TextView
    private lateinit var sbARed: SeekBar
    private lateinit var sbAGreen: SeekBar
    private lateinit var sbABlue: SeekBar

    private lateinit var swCallPulse: Switch
    private lateinit var btnOta: Button
    private lateinit var tvOtaInfo: TextView

    private val statusListener: (EspStatus) -> Unit = { st ->
        tvStatus.text = st.statusText
        tvStatus.setTextColor(
            if (st.connected) Color.parseColor("#4CAF50") else Color.parseColor("#FFB74D")
        )

        if (st.connected && !initialFieldsLoaded) {
            initialFieldsLoaded = true
            swAutoSun.isChecked = st.autoSun
            swWelcomeSweep.isChecked = st.welcomeSweep
            sbReduction.progress = st.reductionPct
            tvReductionLabel.text = "Night reduction: -${st.reductionPct}% (output ${100 - st.reductionPct}%)"
            if (!st.autoSun) {
                etManualStart.setText(formatMin(st.nightStartMin))
                etManualEnd.setText(formatMin(st.nightEndMin))
            }

            etEffectId.setText(st.welcomeEffectId.toString())
            if (st.welcomeGroup == 0x06) rbGroup06.isChecked = true else rbGroup03.isChecked = true
            sbWelcomeSpeed.progress = st.welcomeSpeed.coerceIn(1, 100)
            tvWelcomeSpeed.text = "Animation Speed: ${sbWelcomeSpeed.progress}%"
            sbWelcomeDur.progress = st.welcomeDurTenths.coerceIn(15, 80)
            tvWelcomeDur.text = String.format("Welcome Duration: %.1f s", sbWelcomeDur.progress / 10.0)

            sbARed.progress = st.aModeR
            sbAGreen.progress = st.aModeG
            sbABlue.progress = st.aModeB
            updateAModeSwatch()
            refreshSunModeVisibility()
        }
        if (!st.connected) {
            initialFieldsLoaded = false
        }

        btnOta.text = if (st.otaActive) "Disable OTA Wi-Fi" else "Enable OTA Wi-Fi for Firmware Update"
        tvOtaInfo.text = if (st.otaActive) {
            "OTA ACTIVE — Connect laptop to Wi-Fi: AutoLED-OTA (pass: ota12345), IP: 192.168.4.1"
        } else {
            "ESP32 Wi-Fi is off during driving."
        }
    }

    private val connection = object : ServiceConnection {
        override fun onServiceConnected(name: ComponentName?, binder: IBinder?) {
            service = (binder as BleSyncService.LocalBinder).getService()
            bound = true
            service?.addListener(statusListener)
        }

        override fun onServiceDisconnected(name: ComponentName?) {
            bound = false
            service = null
        }
    }

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        buildUi()
        ensurePermissionsAndStart()
    }

    override fun onDestroy() {
        if (bound) {
            service?.removeListener(statusListener)
            unbindService(connection)
            bound = false
        }
        super.onDestroy()
    }

    private fun formatMin(totalMin: Int): String {
        val h = (totalMin / 60).coerceIn(0, 23)
        val m = (totalMin % 60).coerceIn(0, 59)
        return String.format("%02d:%02d", h, m)
    }

    private fun parseHhMm(text: String, fallbackMin: Int): Int {
        val parts = text.trim().split(":")
        if (parts.size == 2) {
            val h = parts[0].toIntOrNull()
            val m = parts[1].toIntOrNull()
            if (h != null && m != null && h in 0..23 && m in 0..59) {
                return h * 60 + m
            }
        }
        val hourOnly = text.trim().toIntOrNull()
        if (hourOnly != null && hourOnly in 0..23) return hourOnly * 60
        return fallbackMin
    }

    private fun updateSunPreviewText() {
        val lat = etLat.text.toString().toDoubleOrNull() ?: 45.25
        val lon = etLon.text.toString().toDoubleOrNull() ?: 19.85
        val sun = SolarCalculator.calculateToday(lat, lon)
        tvSunPreview.text = "Today's schedule: Sunset ${sun.formatSunset()} -> Sunrise ${sun.formatSunrise()}"
    }

    private fun refreshSunModeVisibility() {
        val auto = swAutoSun.isChecked
        layoutAutoSun.visibility = if (auto) View.VISIBLE else View.GONE
        layoutManualHours.visibility = if (auto) View.GONE else View.VISIBLE
        if (auto) updateSunPreviewText()
    }

    private fun updateAModeSwatch() {
        val r = sbARed.progress
        val g = sbAGreen.progress
        val b = sbABlue.progress
        viewColorPreview.setBackgroundColor(Color.rgb(r, g, b))
        tvAModeHex.text = String.format("A-Mode RGB: R=%d, G=%d, B=%d (#%02X%02X%02X)", r, g, b, r, g, b)
    }

    private fun selectedWelcomeGroup(): Int = if (rbGroup06.isChecked) 0x06 else 0x03

    private fun pushWelcomeCommand(action: Int) {
        val id = (etEffectId.text.toString().toIntOrNull() ?: 1).coerceIn(0, 255)
        etEffectId.setText(id.toString())
        val spd = sbWelcomeSpeed.progress.coerceIn(1, 100)
        val dur = sbWelcomeDur.progress.coerceIn(15, 80)
        service?.sendWelcomeAnimConfig(id, selectedWelcomeGroup(), spd, dur, action)
    }

    private fun buildUi() {
        val prefs = getSharedPreferences(BleSyncService.PREFS_NAME, Context.MODE_PRIVATE)

        val scroll = ScrollView(this).apply {
            setBackgroundColor(Color.parseColor("#121212"))
        }
        val root = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(48, 56, 48, 64)
        }

        val title = TextView(this).apply {
            text = "AutoLED Sync v2.0"
            textSize = 24f
            setTypeface(null, Typeface.BOLD)
            setTextColor(Color.WHITE)
        }
        root.addView(title)

        tvStatus = TextView(this).apply {
            text = "Starting BLE service..."
            textSize = 15f
            setPadding(0, 12, 0, 24)
            setTextColor(Color.parseColor("#FFB74D"))
        }
        root.addView(tvStatus)

        val btnSyncNow = Button(this).apply {
            text = "Sync Clock Now"
            setOnClickListener {
                service?.syncCurrentTime()
                Toast.makeText(this@MainActivity, "Time synced", Toast.LENGTH_SHORT).show()
            }
        }
        root.addView(btnSyncNow)

        // --- Section 1: Night Dimming & Sunrise/Sunset ---
        root.addView(sectionHeader("Night Dimming Schedule"))

        swAutoSun = Switch(this).apply {
            text = "Automatic Sunrise & Sunset"
            setTextColor(Color.WHITE)
            isChecked = prefs.getBoolean(BleSyncService.KEY_AUTO_SUN, true)
            setPadding(0, 12, 0, 12)
            setOnCheckedChangeListener { _, _ -> refreshSunModeVisibility() }
        }
        root.addView(swAutoSun)

        layoutAutoSun = LinearLayout(this).apply {
            orientation = LinearLayout.VERTICAL
            setPadding(0, 4, 0, 12)
        }
        tvSunPreview = TextView(this).apply {
            setTextColor(Color.parseColor("#81C784"))
            textSize = 14f
            setPadding(0, 0, 0, 8)
        }
        layoutAutoSun.addView(tvSunPreview)

        val rowCoords = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
        }
        val lblLat = TextView(this).apply {
            text = "Lat: "
            setTextColor(Color.LTGRAY)
        }
        etLat = EditText(this).apply {
            setText(prefs.getFloat(BleSyncService.KEY_LAT, 45.25f).toString())
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_DECIMAL or InputType.TYPE_NUMBER_FLAG_SIGNED
            setTextColor(Color.WHITE)
            layoutParams = LinearLayout.LayoutParams(210, LinearLayout.LayoutParams.WRAP_CONTENT)
        }
        val lblLon = TextView(this).apply {
            text = "   Lon: "
            setTextColor(Color.LTGRAY)
        }
        etLon = EditText(this).apply {
            setText(prefs.getFloat(BleSyncService.KEY_LON, 19.85f).toString())
            inputType = InputType.TYPE_CLASS_NUMBER or InputType.TYPE_NUMBER_FLAG_DECIMAL or InputType.TYPE_NUMBER_FLAG_SIGNED
            setTextColor(Color.WHITE)
            layoutParams = LinearLayout.LayoutParams(210, LinearLayout.LayoutParams.WRAP_CONTENT)
        }
        rowCoords.addView(lblLat)
        rowCoords.addView(etLat)
        rowCoords.addView(lblLon)
        rowCoords.addView(etLon)
        layoutAutoSun.addView(rowCoords)
        root.addView(layoutAutoSun)

        layoutManualHours = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 8, 0, 12)
        }
        val lblStart = TextView(this).apply {
            text = "From (HH:MM): "
            setTextColor(Color.LTGRAY)
        }
        etManualStart = EditText(this).apply {
            setText(formatMin(prefs.getInt(BleSyncService.KEY_MANUAL_START, 20 * 60)))
            inputType = InputType.TYPE_CLASS_DATETIME or InputType.TYPE_DATETIME_VARIATION_TIME
            setTextColor(Color.WHITE)
            layoutParams = LinearLayout.LayoutParams(180, LinearLayout.LayoutParams.WRAP_CONTENT)
        }
        val lblEnd = TextView(this).apply {
            text = "   To: "
            setTextColor(Color.LTGRAY)
        }
        etManualEnd = EditText(this).apply {
            setText(formatMin(prefs.getInt(BleSyncService.KEY_MANUAL_END, 6 * 60)))
            inputType = InputType.TYPE_CLASS_DATETIME or InputType.TYPE_DATETIME_VARIATION_TIME
            setTextColor(Color.WHITE)
            layoutParams = LinearLayout.LayoutParams(180, LinearLayout.LayoutParams.WRAP_CONTENT)
        }
        layoutManualHours.addView(lblStart)
        layoutManualHours.addView(etManualStart)
        layoutManualHours.addView(lblEnd)
        layoutManualHours.addView(etManualEnd)
        root.addView(layoutManualHours)

        val savedRed = prefs.getInt(BleSyncService.KEY_REDUCTION, 30)
        tvReductionLabel = TextView(this).apply {
            text = "Night reduction: -$savedRed% (output ${100 - savedRed}%)"
            setTextColor(Color.LTGRAY)
            setPadding(0, 8, 0, 6)
        }
        root.addView(tvReductionLabel)

        sbReduction = SeekBar(this).apply {
            max = 85
            progress = savedRed
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                    tvReductionLabel.text = "Night reduction: -$p% (output ${100 - p}%)"
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        root.addView(sbReduction)

        swWelcomeSweep = Switch(this).apply {
            text = "Play Addressable Welcome Animation on Ignition"
            setTextColor(Color.WHITE)
            isChecked = prefs.getBoolean(BleSyncService.KEY_WELCOME, true)
            setPadding(0, 16, 0, 16)
        }
        root.addView(swWelcomeSweep)

        val btnSaveSchedule = Button(this).apply {
            text = "Save Schedule & Welcome Toggle"
            setOnClickListener {
                val auto = swAutoSun.isChecked
                val startMin: Int
                val endMin: Int

                if (auto) {
                    val lat = (etLat.text.toString().toFloatOrNull() ?: 45.25f).coerceIn(-65f, 65f)
                    val lon = (etLon.text.toString().toFloatOrNull() ?: 19.85f).coerceIn(-180f, 180f)
                    prefs.edit()
                        .putFloat(BleSyncService.KEY_LAT, lat)
                        .putFloat(BleSyncService.KEY_LON, lon)
                        .apply()
                    updateSunPreviewText()
                    val sun = SolarCalculator.calculateToday(lat.toDouble(), lon.toDouble())
                    startMin = sun.sunsetMin
                    endMin = sun.sunriseMin
                } else {
                    startMin = parseHhMm(etManualStart.text.toString(), 20 * 60)
                    endMin = parseHhMm(etManualEnd.text.toString(), 6 * 60)
                    prefs.edit()
                        .putInt(BleSyncService.KEY_MANUAL_START, startMin)
                        .putInt(BleSyncService.KEY_MANUAL_END, endMin)
                        .apply()
                }

                service?.sendLightingConfig(
                    startMin = startMin,
                    endMin = endMin,
                    reductionPct = sbReduction.progress,
                    welcomeSweep = swWelcomeSweep.isChecked,
                    autoSun = auto
                )
                Toast.makeText(this@MainActivity, "Saved to ESP32 flash", Toast.LENGTH_SHORT).show()
            }
        }
        root.addView(btnSaveSchedule)

        // --- Section 2: Addressable Welcome Animation Explorer ---
        root.addView(sectionHeader("Welcome Addressable Animation"))

        val rgGroup = RadioGroup(this).apply {
            orientation = RadioGroup.HORIZONTAL
            setPadding(0, 8, 0, 8)
        }
        rbGroup03 = RadioButton(this).apply {
            text = "Group 0x03 (MELK/OA)"
            setTextColor(Color.LTGRAY)
            isChecked = true
        }
        rbGroup06 = RadioButton(this).apply {
            text = "Group 0x06 (Symphony)"
            setTextColor(Color.LTGRAY)
        }
        rgGroup.addView(rbGroup03)
        rgGroup.addView(rbGroup06)
        root.addView(rgGroup)

        val rowEffectStepper = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            gravity = Gravity.CENTER_VERTICAL
            setPadding(0, 4, 0, 8)
        }
        val btnPrevEff = Button(this).apply {
            text = "< Prev"
            setOnClickListener {
                val cur = etEffectId.text.toString().toIntOrNull() ?: 1
                val next = if (cur <= 0) 255 else cur - 1
                etEffectId.setText(next.toString())
                pushWelcomeCommand(0)
            }
        }
        val lblEff = TextView(this).apply {
            text = "  Effect ID: "
            setTextColor(Color.LTGRAY)
        }
        etEffectId = EditText(this).apply {
            setText("1")
            inputType = InputType.TYPE_CLASS_NUMBER
            setTextColor(Color.WHITE)
            gravity = Gravity.CENTER
            layoutParams = LinearLayout.LayoutParams(150, LinearLayout.LayoutParams.WRAP_CONTENT)
        }
        val btnNextEff = Button(this).apply {
            text = "Next >"
            setOnClickListener {
                val cur = etEffectId.text.toString().toIntOrNull() ?: 1
                val next = if (cur >= 255) 0 else cur + 1
                etEffectId.setText(next.toString())
                pushWelcomeCommand(0)
            }
        }
        rowEffectStepper.addView(btnPrevEff)
        rowEffectStepper.addView(lblEff)
        rowEffectStepper.addView(etEffectId)
        rowEffectStepper.addView(btnNextEff)
        root.addView(rowEffectStepper)

        val rowPresets = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 0, 0, 8)
        }
        listOf(1, 7, 25, 128).forEach { presetId ->
            val btnPreset = Button(this).apply {
                text = "ID $presetId"
                layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
                setOnClickListener {
                    etEffectId.setText(presetId.toString())
                    pushWelcomeCommand(0)
                }
            }
            rowPresets.addView(btnPreset)
        }
        root.addView(rowPresets)

        tvWelcomeSpeed = TextView(this).apply {
            text = "Animation Speed: 75%"
            setTextColor(Color.LTGRAY)
            setPadding(0, 6, 0, 4)
        }
        root.addView(tvWelcomeSpeed)

        sbWelcomeSpeed = SeekBar(this).apply {
            max = 100
            progress = 75
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                    val v = p.coerceAtLeast(1)
                    tvWelcomeSpeed.text = "Animation Speed: $v%"
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        root.addView(sbWelcomeSpeed)

        tvWelcomeDur = TextView(this).apply {
            text = "Welcome Duration: 3.0 s"
            setTextColor(Color.LTGRAY)
            setPadding(0, 6, 0, 4)
        }
        root.addView(tvWelcomeDur)

        sbWelcomeDur = SeekBar(this).apply {
            max = 80
            progress = 30
            setOnSeekBarChangeListener(object : SeekBar.OnSeekBarChangeListener {
                override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                    val v = p.coerceAtLeast(15)
                    tvWelcomeDur.text = String.format("Welcome Duration: %.1f s", v / 10.0)
                }
                override fun onStartTrackingTouch(sb: SeekBar?) {}
                override fun onStopTrackingTouch(sb: SeekBar?) {}
            })
        }
        root.addView(sbWelcomeDur)

        val rowWelActions = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 8, 0, 8)
        }
        val btnPreviewWel = Button(this).apply {
            text = "Preview"
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener { pushWelcomeCommand(0) }
        }
        val btnSaveWel = Button(this).apply {
            text = "Save Welcome Effect"
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener {
                pushWelcomeCommand(1)
                Toast.makeText(this@MainActivity, "Welcome animation saved", Toast.LENGTH_SHORT).show()
            }
        }
        rowWelActions.addView(btnPreviewWel)
        rowWelActions.addView(btnSaveWel)
        root.addView(rowWelActions)

        // --- Section 3: Giulia A-Mode Lime-Chartreuse Color Tuner ---
        root.addView(sectionHeader("Giulia A-Mode Green Color"))

        viewColorPreview = View(this).apply {
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 64).apply {
                topMargin = 12
                bottomMargin = 8
            }
        }
        root.addView(viewColorPreview)

        tvAModeHex = TextView(this).apply {
            setTextColor(Color.LTGRAY)
            setPadding(0, 4, 0, 8)
        }
        root.addView(tvAModeHex)

        val rgbListener = object : SeekBar.OnSeekBarChangeListener {
            override fun onProgressChanged(sb: SeekBar?, p: Int, fromUser: Boolean) {
                updateAModeSwatch()
            }
            override fun onStartTrackingTouch(sb: SeekBar?) {}
            override fun onStopTrackingTouch(sb: SeekBar?) {}
        }

        val lblR = TextView(this).apply { text = "Red Mix (Warm Lime / Yellow):"; setTextColor(Color.LTGRAY) }
        sbARed = SeekBar(this).apply { max = 255; progress = 0x96; setOnSeekBarChangeListener(rgbListener) }
        val lblG = TextView(this).apply { text = "Green:"; setTextColor(Color.LTGRAY) }
        sbAGreen = SeekBar(this).apply { max = 255; progress = 0xFF; setOnSeekBarChangeListener(rgbListener) }
        val lblB = TextView(this).apply { text = "Blue (keep low to avoid mint):"; setTextColor(Color.LTGRAY) }
        sbABlue = SeekBar(this).apply { max = 255; progress = 0x06; setOnSeekBarChangeListener(rgbListener) }

        root.addView(lblR)
        root.addView(sbARed)
        root.addView(lblG)
        root.addView(sbAGreen)
        root.addView(lblB)
        root.addView(sbABlue)

        val rowAColorBtns = LinearLayout(this).apply {
            orientation = LinearLayout.HORIZONTAL
            setPadding(0, 10, 0, 8)
        }
        val btnResetLime = Button(this).apply {
            text = "Giulia Lime"
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener {
                sbARed.progress = 0x96
                sbAGreen.progress = 0xFF
                sbABlue.progress = 0x06
                updateAModeSwatch()
                service?.sendAModeColor(0x96, 0xFF, 0x06, false)
            }
        }
        val btnPreviewA = Button(this).apply {
            text = "Preview"
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener {
                service?.sendAModeColor(sbARed.progress, sbAGreen.progress, sbABlue.progress, false)
            }
        }
        val btnSaveA = Button(this).apply {
            text = "Save Color"
            layoutParams = LinearLayout.LayoutParams(0, LinearLayout.LayoutParams.WRAP_CONTENT, 1f)
            setOnClickListener {
                service?.sendAModeColor(sbARed.progress, sbAGreen.progress, sbABlue.progress, true)
                Toast.makeText(this@MainActivity, "A-Mode color saved to ESP32", Toast.LENGTH_SHORT).show()
            }
        }
        rowAColorBtns.addView(btnResetLime)
        rowAColorBtns.addView(btnPreviewA)
        rowAColorBtns.addView(btnSaveA)
        root.addView(rowAColorBtns)

        // --- Section 4: Silent Incoming Call Pulse ---
        root.addView(sectionHeader("Incoming Call Alert"))

        swCallPulse = Switch(this).apply {
            text = "Pulse Cabin Lights Twice on Incoming Call"
            setTextColor(Color.WHITE)
            isChecked = prefs.getBoolean(BleSyncService.KEY_CALL_PULSE, true)
            setPadding(0, 12, 0, 12)
            setOnCheckedChangeListener { _, checked ->
                prefs.edit().putBoolean(BleSyncService.KEY_CALL_PULSE, checked).apply()
                if (checked && checkSelfPermission(Manifest.permission.READ_PHONE_STATE) != PackageManager.PERMISSION_GRANTED) {
                    requestPermissions(arrayOf(Manifest.permission.READ_PHONE_STATE), 102)
                } else {
                    service?.registerCallStateListenerIfPermitted()
                }
            }
        }
        root.addView(swCallPulse)

        val btnTestPulse = Button(this).apply {
            text = "Test Incoming Call Pulse"
            setOnClickListener { service?.triggerCallPulse(2) }
        }
        root.addView(btnTestPulse)

        // --- Section 5: OTA Firmware Update ---
        root.addView(sectionHeader("OTA Wireless Firmware Update"))

        tvOtaInfo = TextView(this).apply {
            text = "ESP32 Wi-Fi is off during driving."
            setTextColor(Color.LTGRAY)
            setPadding(0, 8, 0, 12)
        }
        root.addView(tvOtaInfo)

        btnOta = Button(this).apply {
            text = "Enable OTA Wi-Fi for Firmware Update"
            setOnClickListener {
                val active = service?.currentStatus?.otaActive == true
                service?.setOtaMode(!active)
            }
        }
        root.addView(btnOta)

        val spacer = Space(this).apply {
            layoutParams = LinearLayout.LayoutParams(LinearLayout.LayoutParams.MATCH_PARENT, 48)
        }
        root.addView(spacer)

        val btnReset = Button(this).apply {
            text = "Rescan / Replace ESP32"
            setOnClickListener { service?.resetPairingAndScan() }
        }
        root.addView(btnReset)

        updateAModeSwatch()
        refreshSunModeVisibility()

        scroll.addView(root)
        setContentView(scroll)
    }

    private fun sectionHeader(titleText: String): TextView {
        return TextView(this).apply {
            text = "\n$titleText"
            textSize = 18f
            setTypeface(null, Typeface.BOLD)
            setTextColor(Color.WHITE)
        }
    }

    private fun hasBlePermissions(): Boolean {
        return if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED &&
                checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED
        } else {
            checkSelfPermission(Manifest.permission.ACCESS_FINE_LOCATION) == PackageManager.PERMISSION_GRANTED
        }
    }

    private fun ensurePermissionsAndStart() {
        val needed = mutableListOf<String>()
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            needed.add(Manifest.permission.BLUETOOTH_SCAN)
            needed.add(Manifest.permission.BLUETOOTH_CONNECT)
        } else {
            needed.add(Manifest.permission.ACCESS_FINE_LOCATION)
        }
        needed.add(Manifest.permission.READ_PHONE_STATE)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            needed.add(Manifest.permission.POST_NOTIFICATIONS)
        }

        val missing = needed.filter { checkSelfPermission(it) != PackageManager.PERMISSION_GRANTED }
        if (missing.isNotEmpty()) {
            requestPermissions(missing.toTypedArray(), 101)
        } else {
            startAndBindBleService()
        }
    }

    override fun onRequestPermissionsResult(requestCode: Int, permissions: Array<String>, grantResults: IntArray) {
        super.onRequestPermissionsResult(requestCode, permissions, grantResults)
        if (hasBlePermissions()) {
            startAndBindBleService()
            service?.onPermissionsUpdated()
        } else {
            tvStatus.text = "Bluetooth permission is required to connect to ESP32."
        }
    }

    private fun startAndBindBleService() {
        val intent = Intent(this, BleSyncService::class.java)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            startForegroundService(intent)
        } else {
            startService(intent)
        }
        if (!bound) {
            bindService(intent, connection, Context.BIND_AUTO_CREATE)
        }
    }
}
