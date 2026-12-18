@file:Suppress("DEPRECATION")
package com.autoled.sync

import android.Manifest
import android.annotation.SuppressLint
import android.annotation.TargetApi
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.*
import android.bluetooth.le.*
import android.content.Context
import android.content.Intent
import android.content.pm.PackageManager
import android.content.pm.ServiceInfo
import android.os.Binder
import android.os.Build
import android.os.Handler
import android.os.IBinder
import android.os.Looper
import android.os.ParcelUuid
import android.telephony.PhoneStateListener
import android.telephony.TelephonyCallback
import android.telephony.TelephonyManager
import java.util.Calendar
import java.util.UUID
import java.util.concurrent.CopyOnWriteArrayList
import kotlin.math.*

data class SunTimes(val sunriseMin: Int, val sunsetMin: Int) {
    fun formatSunrise(): String = String.format("%02d:%02d", sunriseMin / 60, sunriseMin % 60)
    fun formatSunset(): String = String.format("%02d:%02d", sunsetMin / 60, sunsetMin % 60)
}

object SolarCalculator {
    fun calculateToday(latitude: Double, longitude: Double): SunTimes {
        val cal = Calendar.getInstance()
        val dayOfYear = cal.get(Calendar.DAY_OF_YEAR)
        val tzOffsetMin = cal.timeZone.getOffset(cal.timeInMillis) / 60000.0

        val gamma = (2.0 * Math.PI / 365.0) * (dayOfYear - 1)
        val eqTime = 229.18 * (
            0.000075 +
                0.001868 * cos(gamma) -
                0.032077 * sin(gamma) -
                0.014615 * cos(2.0 * gamma) -
                0.040849 * sin(2.0 * gamma)
            )
        val decl = 0.006918 -
            0.399912 * cos(gamma) +
            0.070257 * sin(gamma) -
            0.006758 * cos(2.0 * gamma) +
            0.000907 * sin(2.0 * gamma) -
            0.002697 * cos(3.0 * gamma) +
            0.00148 * sin(3.0 * gamma)

        val latRad = Math.toRadians(latitude.coerceIn(-65.0, 65.0))
        val zenithRad = Math.toRadians(90.833)
        val cosHa = ((cos(zenithRad) / (cos(latRad) * cos(decl))) - tan(latRad) * tan(decl))
            .coerceIn(-1.0, 1.0)
        val haDeg = Math.toDegrees(acos(cosHa))

        val solarNoonLocal = 720.0 - 4.0 * longitude - eqTime + tzOffsetMin
        val sunrise = (((solarNoonLocal - haDeg * 4.0).roundToInt() % 1440) + 1440) % 1440
        val sunset = (((solarNoonLocal + haDeg * 4.0).roundToInt() % 1440) + 1440) % 1440
        return SunTimes(sunrise, sunset)
    }
}

data class EspStatus(
    val connected: Boolean = false,
    val melkLinked: Boolean = false,
    val statusText: String = "Waiting for car ignition...",
    val timeSynced: Boolean = false,
    val espHour: Int = 0,
    val espMin: Int = 0,
    val nightStartMin: Int = 20 * 60,
    val nightEndMin: Int = 6 * 60,
    val reductionPct: Int = 30,
    val welcomeSweep: Boolean = true,
    val autoSun: Boolean = true,
    val otaActive: Boolean = false,
    val activeBrightnessPct: Int = 100,
    val welcomeEffectId: Int = 1,
    val welcomeGroup: Int = 0x03,
    val welcomeSpeed: Int = 75,
    val welcomeDurTenths: Int = 30,
    val aModeR: Int = 0x96,
    val aModeG: Int = 0xFF,
    val aModeB: Int = 0x06
)

@SuppressLint("MissingPermission")
class BleSyncService : Service() {

    companion object {
        val SERVICE_UUID: UUID = UUID.fromString("4fafc201-1fb5-459e-8fcc-c5c9c331914b")
        val CMD_CHAR_UUID: UUID = UUID.fromString("beb5483e-36e1-4688-b7f5-ea07361b26a8")
        val STATUS_CHAR_UUID: UUID = UUID.fromString("beb5483e-36e1-4688-b7f5-ea07361b26a9")
        val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        const val PREFS_NAME = "autoled_prefs"
        private const val KEY_MAC = "esp_mac"
        const val KEY_LAT = "solar_lat"
        const val KEY_LON = "solar_lon"
        const val KEY_AUTO_SUN = "auto_sun"
        const val KEY_WELCOME = "welcome_sweep"
        const val KEY_REDUCTION = "night_reduction"
        const val KEY_MANUAL_START = "manual_start_min"
        const val KEY_MANUAL_END = "manual_end_min"
        const val KEY_CALL_PULSE = "call_pulse_enabled"

        private const val FLAG_WELCOME_SWEEP = 0x01
        private const val FLAG_AUTO_SUN = 0x02
        private const val CHANNEL_ID = "autoled_channel"
    }

    inner class LocalBinder : Binder() {
        fun getService(): BleSyncService = this@BleSyncService
    }

    private val binder = LocalBinder()
    private val mainHandler = Handler(Looper.getMainLooper())
    private val listeners = CopyOnWriteArrayList<(EspStatus) -> Unit>()

    var currentStatus = EspStatus()
        private set

    private var bluetoothAdapter: BluetoothAdapter? = null
    private var gatt: BluetoothGatt? = null
    private var cmdChar: BluetoothGattCharacteristic? = null
    private var statusChar: BluetoothGattCharacteristic? = null
    private var isScanning = false

    private val gattQueue = kotlin.collections.ArrayDeque<() -> Boolean>()
    private var gattBusy = false
    private val gattTimeoutRunnable = Runnable {
        gattBusy = false
        drainGattQueue()
    }

    private var callListenerRegistered = false
    private var api31Callback: Any? = null
    private var legacyCallListener: PhoneStateListener? = null
    private var lastCallPulseMs = 0L

    override fun onCreate() {
        super.onCreate()
        val bm = getSystemService(Context.BLUETOOTH_SERVICE) as BluetoothManager
        bluetoothAdapter = bm.adapter
        startInForeground("Waiting for car ignition (AutoLED-Sync)")
        registerCallStateListenerIfPermitted()
        startAutoConnectOrScan()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        registerCallStateListenerIfPermitted()
        if (gatt == null && !isScanning) {
            startAutoConnectOrScan()
        }
        return START_STICKY
    }

    override fun onBind(intent: Intent?): IBinder = binder

    override fun onDestroy() {
        unregisterCallStateListener()
        stopScan()
        clearGattQueue()
        gatt?.close()
        gatt = null
        super.onDestroy()
    }

    fun onPermissionsUpdated() {
        startInForeground("Waiting for car ignition (AutoLED-Sync)")
        registerCallStateListenerIfPermitted()
        if (gatt == null && !isScanning) {
            startAutoConnectOrScan()
        }
    }

    fun addListener(listener: (EspStatus) -> Unit) {
        listeners.add(listener)
        listener(currentStatus)
    }

    fun removeListener(listener: (EspStatus) -> Unit) {
        listeners.remove(listener)
    }

    private fun publishStatus(newStatus: EspStatus) {
        currentStatus = newStatus
        mainHandler.post {
            listeners.forEach { it(newStatus) }
        }
    }

    private fun startInForeground(text: String) {
        val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val ch = NotificationChannel(CHANNEL_ID, "AutoLED Sync", NotificationManager.IMPORTANCE_LOW)
            nm.createNotificationChannel(ch)
        }
        val pi = PendingIntent.getActivity(
            this, 0, Intent(this, MainActivity::class.java),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        val notif = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            Notification.Builder(this, CHANNEL_ID)
        } else {
            Notification.Builder(this)
        }
            .setContentTitle("AutoLED Sync")
            .setContentText(text)
            .setSmallIcon(android.R.drawable.stat_sys_data_bluetooth)
            .setContentIntent(pi)
            .setOngoing(true)
            .build()

        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(1, notif, ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE)
            } else {
                startForeground(1, notif)
            }
        } catch (_: SecurityException) {
            publishStatus(currentStatus.copy(connected = false, statusText = "Grant Bluetooth permission to start"))
            stopSelf()
        }
    }

    fun registerCallStateListenerIfPermitted() {
        if (callListenerRegistered) return
        if (checkSelfPermission(Manifest.permission.READ_PHONE_STATE) != PackageManager.PERMISSION_GRANTED) {
            return
        }
        val tm = getSystemService(Context.TELEPHONY_SERVICE) as? TelephonyManager ?: return
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                val cb = Api31TelephonyHelper.register(tm, mainExecutor) { state ->
                    handleCallStateChanged(state)
                }
                api31Callback = cb
            } else {
                val listener = object : PhoneStateListener() {
                    override fun onCallStateChanged(state: Int, phoneNumber: String?) {
                        handleCallStateChanged(state)
                    }
                }
                tm.listen(listener, PhoneStateListener.LISTEN_CALL_STATE)
                legacyCallListener = listener
            }
            callListenerRegistered = true
        } catch (_: Exception) {}
    }

    private fun unregisterCallStateListener() {
        if (!callListenerRegistered) return
        val tm = getSystemService(Context.TELEPHONY_SERVICE) as? TelephonyManager
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                api31Callback?.let { Api31TelephonyHelper.unregister(tm, it) }
            } else {
                legacyCallListener?.let { tm?.listen(it, PhoneStateListener.LISTEN_NONE) }
            }
        } catch (_: Exception) {}
        callListenerRegistered = false
    }

    private fun handleCallStateChanged(state: Int) {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        if (!prefs.getBoolean(KEY_CALL_PULSE, true)) return
        if (!currentStatus.connected) return

        if (state == TelephonyManager.CALL_STATE_RINGING) {
            val now = System.currentTimeMillis()
            if (now - lastCallPulseMs > 4000L) {
                lastCallPulseMs = now
                triggerCallPulse(2)
            }
        }
    }

    @TargetApi(Build.VERSION_CODES.S)
    private object Api31TelephonyHelper {
        fun register(
            tm: TelephonyManager,
            executor: java.util.concurrent.Executor,
            onState: (Int) -> Unit
        ): TelephonyCallback {
            val cb = object : TelephonyCallback(), TelephonyCallback.CallStateListener {
                override fun onCallStateChanged(state: Int) {
                    onState(state)
                }
            }
            tm.registerTelephonyCallback(executor, cb)
            return cb
        }

        fun unregister(tm: TelephonyManager?, cb: Any) {
            if (cb is TelephonyCallback) {
                tm?.unregisterTelephonyCallback(cb)
            }
        }
    }

    fun resetPairingAndScan() {
        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit().remove(KEY_MAC).apply()
        clearGattQueue()
        gatt?.close()
        gatt = null
        startAutoConnectOrScan()
    }

    private fun startAutoConnectOrScan() {
        val adapter = bluetoothAdapter
        if (adapter == null || !adapter.isEnabled) {
            publishStatus(currentStatus.copy(connected = false, statusText = "Turn on phone Bluetooth"))
            return
        }
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S &&
            checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) != PackageManager.PERMISSION_GRANTED
        ) {
            publishStatus(currentStatus.copy(connected = false, statusText = "Waiting for Bluetooth permission"))
            return
        }

        val savedMac = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).getString(KEY_MAC, null)
        if (!savedMac.isNullOrEmpty()) {
            val device = adapter.getRemoteDevice(savedMac)
            publishStatus(currentStatus.copy(connected = false, statusText = "Waiting for ignition ($savedMac)..."))
            gatt?.close()
            gatt = device.connectGatt(this, true, gattCallback, BluetoothDevice.TRANSPORT_LE)
        } else {
            startFirstTimeScan()
        }
    }

    private fun startFirstTimeScan() {
        val scanner = bluetoothAdapter?.bluetoothLeScanner ?: return
        if (isScanning) return
        isScanning = true
        publishStatus(currentStatus.copy(connected = false, statusText = "Scanning for AutoLED-Sync..."))

        val filter = ScanFilter.Builder().setServiceUuid(ParcelUuid(SERVICE_UUID)).build()
        val settings = ScanSettings.Builder().setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build()
        scanner.startScan(listOf(filter), settings, scanCallback)
    }

    private fun stopScan() {
        if (!isScanning) return
        isScanning = false
        try {
            bluetoothAdapter?.bluetoothLeScanner?.stopScan(scanCallback)
        } catch (_: Exception) {}
    }

    private val scanCallback = object : ScanCallback() {
        override fun onScanResult(callbackType: Int, result: ScanResult) {
            val dev = result.device ?: return
            stopScan()
            getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
                .edit().putString(KEY_MAC, dev.address).apply()
            publishStatus(currentStatus.copy(statusText = "Found ESP32, connecting..."))
            gatt?.close()
            gatt = dev.connectGatt(this@BleSyncService, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
        }
    }

    private fun enqueueGattOp(op: () -> Boolean) {
        mainHandler.post {
            gattQueue.addLast(op)
            if (!gattBusy) {
                drainGattQueue()
            }
        }
    }

    private fun drainGattQueue() {
        mainHandler.removeCallbacks(gattTimeoutRunnable)
        while (gattQueue.isNotEmpty()) {
            val next = gattQueue.removeFirstOrNull() ?: break
            val started = try { next() } catch (_: Exception) { false }
            if (started) {
                gattBusy = true
                mainHandler.postDelayed(gattTimeoutRunnable, 1500L)
                return
            }
        }
        gattBusy = false
    }

    private fun completeGattOp() {
        mainHandler.post {
            gattBusy = false
            drainGattQueue()
        }
    }

    private fun clearGattQueue() {
        mainHandler.removeCallbacks(gattTimeoutRunnable)
        gattQueue.clear()
        gattBusy = false
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(g: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                clearGattQueue()
                publishStatus(currentStatus.copy(connected = true, statusText = "Connected, syncing clock & sun times..."))
                startInForeground("Connected to car ESP32")
                g.discoverServices()
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                clearGattQueue()
                cmdChar = null
                statusChar = null
                g.close()
                gatt = null
                startInForeground("Waiting for car ignition (AutoLED-Sync)")
                mainHandler.postDelayed({ startAutoConnectOrScan() }, 600)
            }
        }

        override fun onServicesDiscovered(g: BluetoothGatt, status: Int) {
            if (status != BluetoothGatt.GATT_SUCCESS) return
            val svc = g.getService(SERVICE_UUID) ?: return
            cmdChar = svc.getCharacteristic(CMD_CHAR_UUID)
            statusChar = svc.getCharacteristic(STATUS_CHAR_UUID)

            enableStatusNotifications()
            syncCurrentTime()
            pushAutoSunScheduleIfEnabled()
            requestStatusRead()
        }

        override fun onCharacteristicWrite(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int) {
            completeGattOp()
        }

        override fun onDescriptorWrite(g: BluetoothGatt, descriptor: BluetoothGattDescriptor, status: Int) {
            completeGattOp()
        }

        override fun onCharacteristicRead(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                parseStatusBytes(characteristic.value)
            }
            completeGattOp()
        }

        override fun onCharacteristicRead(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, value: ByteArray, status: Int) {
            if (status == BluetoothGatt.GATT_SUCCESS) {
                parseStatusBytes(value)
            }
            completeGattOp()
        }

        override fun onCharacteristicChanged(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic) {
            parseStatusBytes(characteristic.value)
        }

        override fun onCharacteristicChanged(g: BluetoothGatt, characteristic: BluetoothGattCharacteristic, value: ByteArray) {
            parseStatusBytes(value)
        }
    }

    private fun enableStatusNotifications() {
        enqueueGattOp {
            val g = gatt ?: return@enqueueGattOp false
            val ch = statusChar ?: return@enqueueGattOp false
            g.setCharacteristicNotification(ch, true)
            val desc = ch.getDescriptor(CCCD_UUID) ?: return@enqueueGattOp false
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                g.writeDescriptor(desc, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) == BluetoothStatusCodes.SUCCESS
            } else {
                desc.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                g.writeDescriptor(desc)
            }
        }
    }

    private fun requestStatusRead() {
        enqueueGattOp {
            val g = gatt ?: return@enqueueGattOp false
            val ch = statusChar ?: return@enqueueGattOp false
            g.readCharacteristic(ch)
        }
    }

    private fun writeCommand(bytes: ByteArray, readStatusAfter: Boolean = true) {
        enqueueGattOp {
            val g = gatt ?: return@enqueueGattOp false
            val ch = cmdChar ?: return@enqueueGattOp false
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                g.writeCharacteristic(ch, bytes, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT) == BluetoothStatusCodes.SUCCESS
            } else {
                ch.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
                ch.value = bytes
                g.writeCharacteristic(ch)
            }
        }
        if (readStatusAfter) {
            requestStatusRead()
        }
    }

    private fun parseStatusBytes(data: ByteArray?) {
        if (data == null || data.size < 10) return
        val synced = data[0].toInt() != 0
        val h = data[1].toInt() and 0xFF
        val m = data[2].toInt() and 0xFF
        val nStart = ((data[3].toInt() and 0xFF) shl 8) or (data[4].toInt() and 0xFF)
        val nEnd = ((data[5].toInt() and 0xFF) shl 8) or (data[6].toInt() and 0xFF)
        val red = data[7].toInt() and 0xFF
        val flags = data[8].toInt() and 0xFF
        val activeBr = data[9].toInt() and 0xFF

        val welcome = (flags and FLAG_WELCOME_SWEEP) != 0
        val autoSun = (flags and FLAG_AUTO_SUN) != 0
        val ota = (flags and 0x04) != 0
        val melk = (flags and 0x08) != 0

        val wEffect = if (data.size >= 17) (data[10].toInt() and 0xFF) else currentStatus.welcomeEffectId
        val wGroup = if (data.size >= 17) (data[11].toInt() and 0xFF) else currentStatus.welcomeGroup
        val wSpeed = if (data.size >= 17) (data[12].toInt() and 0xFF) else currentStatus.welcomeSpeed
        val wDur = if (data.size >= 17) (data[13].toInt() and 0xFF) else currentStatus.welcomeDurTenths
        val aR = if (data.size >= 17) (data[14].toInt() and 0xFF) else currentStatus.aModeR
        val aG = if (data.size >= 17) (data[15].toInt() and 0xFF) else currentStatus.aModeG
        val aB = if (data.size >= 17) (data[16].toInt() and 0xFF) else currentStatus.aModeB

        val timeStr = String.format("%02d:%02d", h, m)
        val melkStr = if (melk) "MELK Linked" else "Searching MELK..."
        publishStatus(
            EspStatus(
                connected = true,
                melkLinked = melk,
                statusText = "Connected • Clock $timeStr • $melkStr • Output $activeBr%",
                timeSynced = synced,
                espHour = h,
                espMin = m,
                nightStartMin = nStart,
                nightEndMin = nEnd,
                reductionPct = red,
                welcomeSweep = welcome,
                autoSun = autoSun,
                otaActive = ota,
                activeBrightnessPct = activeBr,
                welcomeEffectId = wEffect,
                welcomeGroup = wGroup,
                welcomeSpeed = wSpeed,
                welcomeDurTenths = wDur,
                aModeR = aR,
                aModeG = aG,
                aModeB = aB
            )
        )
    }

    fun syncCurrentTime() {
        val cal = Calendar.getInstance()
        val h = cal.get(Calendar.HOUR_OF_DAY)
        val m = cal.get(Calendar.MINUTE)
        val s = cal.get(Calendar.SECOND)
        writeCommand(byteArrayOf(0x01.toByte(), h.toByte(), m.toByte(), s.toByte()), readStatusAfter = false)
    }

    private fun pushAutoSunScheduleIfEnabled() {
        val prefs = getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
        if (!prefs.getBoolean(KEY_AUTO_SUN, true)) return

        val lat = prefs.getFloat(KEY_LAT, 45.25f).toDouble()
        val lon = prefs.getFloat(KEY_LON, 19.85f).toDouble()
        val sun = SolarCalculator.calculateToday(lat, lon)
        val reduction = prefs.getInt(KEY_REDUCTION, 30)
        val welcome = prefs.getBoolean(KEY_WELCOME, true)

        sendLightingConfig(
            startMin = sun.sunsetMin,
            endMin = sun.sunriseMin,
            reductionPct = reduction,
            welcomeSweep = welcome,
            autoSun = true
        )
    }

    fun sendLightingConfig(
        startMin: Int,
        endMin: Int,
        reductionPct: Int,
        welcomeSweep: Boolean,
        autoSun: Boolean
    ) {
        val s = startMin.coerceIn(0, 1439)
        val e = endMin.coerceIn(0, 1439)
        val r = reductionPct.coerceIn(0, 85)
        var flags = 0
        if (welcomeSweep) flags = flags or FLAG_WELCOME_SWEEP
        if (autoSun) flags = flags or FLAG_AUTO_SUN

        getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE).edit()
            .putBoolean(KEY_AUTO_SUN, autoSun)
            .putBoolean(KEY_WELCOME, welcomeSweep)
            .putInt(KEY_REDUCTION, r)
            .apply()

        val pkt = byteArrayOf(
            0x02.toByte(),
            ((s shr 8) and 0xFF).toByte(),
            (s and 0xFF).toByte(),
            ((e shr 8) and 0xFF).toByte(),
            (e and 0xFF).toByte(),
            r.toByte(),
            flags.toByte()
        )
        writeCommand(pkt, readStatusAfter = true)
    }

    fun setOtaMode(enable: Boolean) {
        writeCommand(byteArrayOf(0x03.toByte(), (if (enable) 1 else 0).toByte()), readStatusAfter = true)
    }

    fun triggerCallPulse(pulses: Int = 2) {
        writeCommand(byteArrayOf(0x04.toByte(), pulses.coerceIn(0, 5).toByte()), readStatusAfter = false)
    }

    fun sendWelcomeAnimConfig(
        effectId: Int,
        groupByte: Int,
        speedPct: Int,
        durTenths: Int,
        action: Int
    ) {
        val eid = effectId.coerceIn(0, 255)
        val grp = groupByte.coerceIn(0, 255)
        val spd = speedPct.coerceIn(1, 100)
        val dur = durTenths.coerceIn(10, 100)
        val act = action.coerceIn(0, 2)
        val pkt = byteArrayOf(
            0x05.toByte(),
            eid.toByte(),
            grp.toByte(),
            spd.toByte(),
            dur.toByte(),
            act.toByte()
        )
        writeCommand(pkt, readStatusAfter = (act != 0))
    }

    fun sendAModeColor(r: Int, g: Int, b: Int, saveToFlash: Boolean) {
        val rc = r.coerceIn(0, 255)
        val gc = g.coerceIn(0, 255)
        val bc = b.coerceIn(0, 255)
        val act = if (saveToFlash) 1 else 0
        val pkt = byteArrayOf(
            0x06.toByte(),
            rc.toByte(),
            gc.toByte(),
            bc.toByte(),
            act.toByte()
        )
        writeCommand(pkt, readStatusAfter = saveToFlash)
    }
}
