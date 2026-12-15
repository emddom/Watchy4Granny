package com.watchy4granny.twin

import android.annotation.SuppressLint
import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.bluetooth.*
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.content.pm.ServiceInfo
import android.location.LocationManager
import android.media.AudioManager
import android.os.Build
import android.os.IBinder
import android.util.Log
import androidx.core.app.NotificationCompat
import androidx.core.content.ContextCompat
import kotlinx.coroutines.*
import kotlinx.coroutines.sync.Mutex
import kotlinx.coroutines.sync.withLock
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.nio.charset.StandardCharsets
import java.util.*
import kotlin.coroutines.Continuation
import kotlin.coroutines.resume
import kotlin.math.roundToInt

/**
 * Lightweight, event-driven background companion service for Watchy4Granny.
 *
 * Wakes only when Watchy4Granny connects over Bluetooth while the main Twin UI is closed:
 * - Pushes current phone time/timezone and media volume % (VOL:<pct>)
 * - Subscribes to VOLUME_CHANGED_ACTION for instant Vol% updates during BLE Remote use
 * - Subscribes to Watchy STATUS GATT notifications to fulfill SW3 / daily weather syncs
 * - Never switches Watchy out of BLE Remote mode and never transfers the 5 KB screen framebuffer
 * - Stops itself immediately when Watchy disconnects (e.g., after Watchy's 2-minute idle sleep)
 */
@SuppressLint("MissingPermission")
class WatchyCompanionService : Service() {

    companion object {
        private const val TAG = "WatchyCompanionSvc"
        private const val CHANNEL_ID = "watchy_companion_sync"
        private const val NOTIFICATION_ID = 4102
        private const val EXTRA_DEVICE_ADDRESS = "device_address"
        private val CCCD_UUID: UUID = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb")

        @Volatile
        var isUiActive: Boolean = false

        @Volatile
        var isRunning: Boolean = false

        fun start(context: Context, deviceAddress: String? = null) {
            if (isUiActive) return
            val appCtx = context.applicationContext
            val intent = Intent(appCtx, WatchyCompanionService::class.java).apply {
                if (!deviceAddress.isNullOrBlank()) {
                    putExtra(EXTRA_DEVICE_ADDRESS, deviceAddress)
                }
            }
            try {
                ContextCompat.startForegroundService(appCtx, intent)
            } catch (e: Exception) {
                Log.w(TAG, "Background FGS start blocked (${e.javaClass.simpleName}): ${e.message}")
            }
        }

        fun stop(context: Context) {
            if (!isRunning) return
            try {
                context.applicationContext.stopService(
                    Intent(context.applicationContext, WatchyCompanionService::class.java)
                )
            } catch (_: Exception) {}
        }
    }

    private val scope = CoroutineScope(SupervisorJob() + Dispatchers.IO)
    private val bleMutex = Mutex()

    private var bluetoothGatt: BluetoothGatt? = null
    private var charTime: BluetoothGattCharacteristic? = null
    private var charLoc: BluetoothGattCharacteristic? = null
    private var charWeat: BluetoothGattCharacteristic? = null
    private var charStatus: BluetoothGattCharacteristic? = null

    private var pendingReadCont: Continuation<ByteArray?>? = null
    private var pendingWriteCont: Continuation<Boolean>? = null
    private var pendingDescWriteCont: Continuation<Boolean>? = null

    private var connectedAddress: String? = null
    private var gattReady = false
    private var serviceRefreshRetried = false
    private var lastSentVolumePct = -1
    private var lastWeatherReqSeq = "0"
    private var volumeReceiverRegistered = false
    private var connectTimeoutJob: Job? = null

    private val volumeReceiver = object : BroadcastReceiver() {
        override fun onReceive(ctx: Context?, intent: Intent?) {
            if (intent?.action != "android.media.VOLUME_CHANGED_ACTION") return
            val streamType = intent.getIntExtra("android.media.EXTRA_VOLUME_STREAM_TYPE", -1)
            if (streamType != -1 && streamType != AudioManager.STREAM_MUSIC) return
            if (!gattReady) return
            val pct = getPhoneMediaVolumePct()
            if (pct >= 0 && pct != lastSentVolumePct) {
                scope.launch {
                    bleMutex.withLock {
                        if (gattReady) {
                            syncPhoneVolumeUnlocked()
                        }
                    }
                }
            }
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    override fun onCreate() {
        super.onCreate()
        isRunning = true
        ensureNotificationChannel()
        registerVolumeObserver()
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        if (isUiActive) {
            stopSelf()
            return START_NOT_STICKY
        }

        val notification = buildNotification("Syncing volume, time & weather")
        try {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q) {
                startForeground(
                    NOTIFICATION_ID,
                    notification,
                    ServiceInfo.FOREGROUND_SERVICE_TYPE_CONNECTED_DEVICE
                )
            } else {
                startForeground(NOTIFICATION_ID, notification)
            }
        } catch (e: Exception) {
            Log.e(TAG, "Failed to enter foreground: ${e.message}")
            stopSelf()
            return START_NOT_STICKY
        }

        val requestedAddr = intent?.getStringExtra(EXTRA_DEVICE_ADDRESS)
        connectIfNeeded(requestedAddr)
        return START_NOT_STICKY
    }

    override fun onDestroy() {
        isRunning = false
        gattReady = false
        connectTimeoutJob?.cancel()
        if (volumeReceiverRegistered) {
            try {
                unregisterReceiver(volumeReceiver)
            } catch (_: Exception) {}
            volumeReceiverRegistered = false
        }
        pendingReadCont?.resume(null)
        pendingReadCont = null
        pendingWriteCont?.resume(false)
        pendingWriteCont = null
        pendingDescWriteCont?.resume(false)
        pendingDescWriteCont = null
        try {
            bluetoothGatt?.disconnect()
            bluetoothGatt?.close()
        } catch (_: Exception) {}
        bluetoothGatt = null
        scope.cancel()
        super.onDestroy()
    }

    private fun ensureNotificationChannel() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
            val nm = getSystemService(NotificationManager::class.java) ?: return
            if (nm.getNotificationChannel(CHANNEL_ID) == null) {
                val ch = NotificationChannel(
                    CHANNEL_ID,
                    "Watchy Background Sync",
                    NotificationManager.IMPORTANCE_LOW
                ).apply {
                    description = "Active briefly while Watchy4Granny is connected over BLE"
                    setShowBadge(false)
                }
                nm.createNotificationChannel(ch)
            }
        }
    }

    private fun buildNotification(text: String): Notification {
        val openIntent = Intent(this, MainActivity::class.java).apply {
            flags = Intent.FLAG_ACTIVITY_SINGLE_TOP or Intent.FLAG_ACTIVITY_CLEAR_TOP
        }
        val pi = PendingIntent.getActivity(
            this,
            0,
            openIntent,
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT
        )
        return NotificationCompat.Builder(this, CHANNEL_ID)
            .setSmallIcon(R.mipmap.ic_launcher)
            .setContentTitle("Watchy4Granny Connected")
            .setContentText(text)
            .setOngoing(true)
            .setSilent(true)
            .setPriority(NotificationCompat.PRIORITY_LOW)
            .setContentIntent(pi)
            .build()
    }

    private fun registerVolumeObserver() {
        try {
            val filter = IntentFilter("android.media.VOLUME_CHANGED_ACTION")
            ContextCompat.registerReceiver(
                this,
                volumeReceiver,
                filter,
                ContextCompat.RECEIVER_EXPORTED
            )
            volumeReceiverRegistered = true
        } catch (_: Exception) {}
    }

    private fun connectIfNeeded(requestedAddress: String?) {
        val btManager = getSystemService(Context.BLUETOOTH_SERVICE) as? BluetoothManager
        val adapter = btManager?.adapter
        if (adapter == null || !adapter.isEnabled) {
            stopSelf()
            return
        }

        val normalizedAddr = requestedAddress?.trim()?.uppercase(Locale.US)
        val device: BluetoothDevice? = try {
            if (!normalizedAddr.isNullOrBlank() && BluetoothAdapter.checkBluetoothAddress(normalizedAddr)) {
                adapter.getRemoteDevice(normalizedAddr)
            } else {
                btManager.getConnectedDevices(BluetoothProfile.GATT)
                    .firstOrNull { it.name == "Watchy4Granny" }
                    ?: adapter.bondedDevices?.firstOrNull { it.name == "Watchy4Granny" }
            }
        } catch (e: Exception) {
            Log.w(TAG, "Unable to resolve Watchy device ($normalizedAddr): ${e.message}")
            try {
                btManager.getConnectedDevices(BluetoothProfile.GATT)
                    .firstOrNull { it.name == "Watchy4Granny" }
                    ?: adapter.bondedDevices?.firstOrNull { it.name == "Watchy4Granny" }
            } catch (_: Exception) {
                null
            }
        }

        if (device == null) {
            if (bluetoothGatt == null) {
                stopSelf()
            }
            return
        }

        if (bluetoothGatt != null && connectedAddress.equals(device.address, ignoreCase = true)) {
            if (gattReady) {
                scope.launch {
                    bleMutex.withLock {
                        if (gattReady) {
                            syncPhoneVolumeUnlocked(force = true)
                            checkInitialStatusAndWeatherUnlocked()
                        }
                    }
                }
            }
            return
        }

        try {
            bluetoothGatt?.close()
        } catch (_: Exception) {}

        connectedAddress = device.address
        gattReady = false
        serviceRefreshRetried = false
        lastSentVolumePct = -1
        lastWeatherReqSeq = "0"
        Log.i(TAG, "Connecting background GATT to Watchy4Granny (${device.address})")

        connectTimeoutJob?.cancel()
        connectTimeoutJob = scope.launch {
            delay(15_000L)
            if (!gattReady) {
                Log.i(TAG, "Watchy did not respond within 15s; stopping companion service.")
                stopSelf()
            }
        }

        bluetoothGatt = device.connectGatt(this, false, gattCallback, BluetoothDevice.TRANSPORT_LE)
    }

    private val gattCallback = object : BluetoothGattCallback() {
        override fun onConnectionStateChange(gatt: BluetoothGatt, status: Int, newState: Int) {
            if (newState == BluetoothProfile.STATE_CONNECTED) {
                Log.i(TAG, "Background GATT connected; requesting MTU 517")
                if (!gatt.requestMtu(517)) {
                    gatt.discoverServices()
                }
            } else if (newState == BluetoothProfile.STATE_DISCONNECTED) {
                Log.i(TAG, "Watchy disconnected (status=$status); stopping companion service.")
                gattReady = false
                stopSelf()
            }
        }

        override fun onMtuChanged(gatt: BluetoothGatt, mtu: Int, status: Int) {
            gatt.discoverServices()
        }

        override fun onServicesDiscovered(gatt: BluetoothGatt, status: Int) {
            val srv = gatt.getService(WatchyBleManager.SERVICE_UUID)
            if (srv == null) {
                if (!serviceRefreshRetried) {
                    serviceRefreshRetried = true
                    Log.w(TAG, "Digital Twin service not in cache; refreshing GATT cache & retrying...")
                    try {
                        gatt.javaClass.getMethod("refresh").invoke(gatt)
                    } catch (_: Exception) {}
                    scope.launch {
                        delay(500L)
                        gatt.discoverServices()
                    }
                    return
                }
                Log.w(TAG, "Digital Twin service not found; stopping companion service.")
                stopSelf()
                return
            }

            charTime = srv.getCharacteristic(WatchyBleManager.CHAR_TIME_UUID)
            charLoc = srv.getCharacteristic(WatchyBleManager.CHAR_LOC_UUID)
            charWeat = srv.getCharacteristic(WatchyBleManager.CHAR_WEAT_UUID)
            charStatus = srv.getCharacteristic(WatchyBleManager.CHAR_STATUS_UUID)

            gattReady = true
            connectTimeoutJob?.cancel()

            scope.launch {
                bleMutex.withLock {
                    if (!gattReady) return@withLock
                    enableStatusNotificationsUnlocked(gatt)
                    val weatherRequested = checkInitialStatusAndWeatherUnlocked()
                    syncPhoneTimeUnlocked()
                    syncPhoneVolumeUnlocked(force = true)
                    if (!weatherRequested && gattReady) {
                        delay(400L)
                        if (gattReady) {
                            checkInitialStatusAndWeatherUnlocked()
                        }
                    }
                }
            }
        }

        @Deprecated("Deprecated in Java")
        override fun onCharacteristicRead(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int
        ) {
            @Suppress("DEPRECATION")
            val bytes = if (status == BluetoothGatt.GATT_SUCCESS) characteristic.value else null
            val cont = pendingReadCont
            pendingReadCont = null
            cont?.resume(bytes)
        }

        override fun onCharacteristicRead(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray,
            status: Int
        ) {
            val bytes = if (status == BluetoothGatt.GATT_SUCCESS) value else null
            val cont = pendingReadCont
            pendingReadCont = null
            cont?.resume(bytes)
        }

        override fun onCharacteristicWrite(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            status: Int
        ) {
            val cont = pendingWriteCont
            pendingWriteCont = null
            cont?.resume(status == BluetoothGatt.GATT_SUCCESS)
        }

        override fun onDescriptorWrite(
            gatt: BluetoothGatt,
            descriptor: BluetoothGattDescriptor,
            status: Int
        ) {
            val cont = pendingDescWriteCont
            pendingDescWriteCont = null
            cont?.resume(status == BluetoothGatt.GATT_SUCCESS)
        }

        @Deprecated("Deprecated in Java")
        override fun onCharacteristicChanged(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic
        ) {
            @Suppress("DEPRECATION")
            handleCharacteristicChanged(characteristic.uuid, characteristic.value)
        }

        override fun onCharacteristicChanged(
            gatt: BluetoothGatt,
            characteristic: BluetoothGattCharacteristic,
            value: ByteArray
        ) {
            handleCharacteristicChanged(characteristic.uuid, value)
        }
    }

    private fun handleCharacteristicChanged(uuid: UUID, value: ByteArray?) {
        if (uuid != WatchyBleManager.CHAR_STATUS_UUID || value == null) return
        val sStr = String(value, StandardCharsets.UTF_8)
        val parts = sStr.split(",")
        val reqSeq = if (parts.size >= 7) parts[6].trim() else "0"
        val reqType = if (parts.size >= 8) parts[7].trim() else "1"
        Log.i(TAG, "Status notify: $sStr (reqSeq=$reqSeq, reqType=$reqType, last=$lastWeatherReqSeq)")
        if (reqSeq == "0") {
            lastWeatherReqSeq = "0"
        } else if (reqSeq != lastWeatherReqSeq) {
            lastWeatherReqSeq = reqSeq
            val updateLoc = (reqType == "2")
            scope.launch {
                fetchAndPushWeather(updateLocation = updateLoc)
            }
        }
    }

    private suspend fun readCharBytes(c: BluetoothGattCharacteristic?): ByteArray? {
        val gatt = bluetoothGatt ?: return null
        val ch = c ?: return null
        return withTimeoutOrNull(4000L) {
            suspendCancellableCoroutine { cont ->
                pendingReadCont = cont
                if (!gatt.readCharacteristic(ch)) {
                    pendingReadCont = null
                    cont.resume(null)
                }
            }
        }
    }

    @Suppress("DEPRECATION")
    private suspend fun writeCharString(c: BluetoothGattCharacteristic?, text: String): Boolean {
        val gatt = bluetoothGatt ?: return false
        val ch = c ?: return false
        val data = text.toByteArray(StandardCharsets.UTF_8)
        return withTimeoutOrNull(4000L) {
            suspendCancellableCoroutine { cont ->
                pendingWriteCont = cont
                ch.writeType = BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT
                ch.value = data
                if (!gatt.writeCharacteristic(ch)) {
                    pendingWriteCont = null
                    cont.resume(false)
                }
            }
        } ?: false
    }

    @Suppress("DEPRECATION")
    private suspend fun enableStatusNotificationsUnlocked(gatt: BluetoothGatt) {
        val ch = charStatus ?: return
        gatt.setCharacteristicNotification(ch, true)
        val cccd = ch.getDescriptor(CCCD_UUID) ?: return
        withTimeoutOrNull(3000L) {
            suspendCancellableCoroutine<Boolean> { cont ->
                pendingDescWriteCont = cont
                val started = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
                    gatt.writeDescriptor(cccd, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE) ==
                        BluetoothStatusCodes.SUCCESS
                } else {
                    cccd.value = BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE
                    gatt.writeDescriptor(cccd)
                }
                if (!started) {
                    pendingDescWriteCont = null
                    cont.resume(false)
                }
            }
        }
    }

    private fun getPhoneMediaVolumePct(): Int {
        return try {
            val am = getSystemService(Context.AUDIO_SERVICE) as? AudioManager ?: return -1
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.M && am.isStreamMute(AudioManager.STREAM_MUSIC)) {
                return 0
            }
            val current = am.getStreamVolume(AudioManager.STREAM_MUSIC)
            val max = am.getStreamMaxVolume(AudioManager.STREAM_MUSIC)
            if (max <= 0) return -1
            ((current * 100f) / max).roundToInt().coerceIn(0, 100)
        } catch (_: Exception) {
            -1
        }
    }

    private suspend fun syncPhoneTimeUnlocked() {
        val ch = charTime ?: return
        val epochSec = System.currentTimeMillis() / 1000L
        val tzId = TimeZone.getDefault().id ?: ""
        val payload = if (tzId.isNotEmpty()) "$epochSec,$tzId" else "$epochSec"
        writeCharString(ch, payload)
    }

    private suspend fun syncPhoneVolumeUnlocked(force: Boolean = false) {
        val ch = charTime ?: return
        val pct = getPhoneMediaVolumePct()
        if (pct < 0) return
        if (!force && pct == lastSentVolumePct) return
        if (writeCharString(ch, "VOL:$pct")) {
            lastSentVolumePct = pct
            Log.i(TAG, "Background pushed volume: $pct%")
        }
    }

    private suspend fun checkInitialStatusAndWeatherUnlocked(): Boolean {
        val bytes = readCharBytes(charStatus) ?: return false
        val sStr = String(bytes, StandardCharsets.UTF_8)
        val parts = sStr.split(",")
        val reqSeq = if (parts.size >= 7) parts[6].trim() else "0"
        val reqType = if (parts.size >= 8) parts[7].trim() else "1"
        Log.i(TAG, "Status read: $sStr (reqSeq=$reqSeq, reqType=$reqType, last=$lastWeatherReqSeq)")
        if (reqSeq == "0") {
            lastWeatherReqSeq = "0"
            return false
        } else if (reqSeq != lastWeatherReqSeq) {
            lastWeatherReqSeq = reqSeq
            val updateLoc = (reqType == "2")
            scope.launch {
                fetchAndPushWeather(updateLocation = updateLoc)
            }
            return true
        }
        return false
    }

    private suspend fun fetchAndPushWeather(updateLocation: Boolean = false) {
        try {
            var lat: Double? = null
            var lon: Double? = null
            var locName = ""

            if (updateLocation) {
                val phoneLoc = WeatherLocationHelper.getCurrentPhoneLocation(this@WatchyCompanionService)
                if (phoneLoc != null) {
                    lat = phoneLoc.first
                    lon = phoneLoc.second
                    Log.i(TAG, "SW4 background GPS fix: $lat, $lon")
                } else {
                    val cached = WeatherLocationHelper.loadCachedPhoneLocation(this@WatchyCompanionService)
                    if (cached != null) {
                        lat = cached.lat
                        lon = cached.lon
                        Log.i(TAG, "SW4 background fallback to cached phone GPS: $lat, $lon")
                    }
                }
            }

            if (lat == null || lon == null) {
                bleMutex.withLock {
                    readCharBytes(charLoc)?.let { bytes ->
                        val parts = String(bytes, StandardCharsets.UTF_8).split(",")
                        if (parts.size >= 2) {
                            val lt = parts[0].trim().toDoubleOrNull()
                            val ln = parts[1].trim().toDoubleOrNull()
                            if (WeatherLocationHelper.isValidCoordinates(lt, ln)) {
                                lat = lt
                                lon = ln
                                if (parts.size >= 3 && !updateLocation) {
                                    locName = WeatherLocationHelper.sanitizeLocationNameForWatchy(parts[2].trim())
                                }
                            }
                        }
                    }
                }
            }

            if (lat == null || lon == null) {
                val phoneLoc = WeatherLocationHelper.getCurrentPhoneLocation(this@WatchyCompanionService)
                if (phoneLoc != null) {
                    lat = phoneLoc.first
                    lon = phoneLoc.second
                }
            }

            val finalLat = lat ?: 59.446008
            val finalLon = lon ?: 24.737912

            if (updateLocation || locName.isBlank() || !locName.contains("/")) {
                val preferred = if (updateLocation) "" else locName
                locName = WeatherLocationHelper.resolveLocationAndStation(
                    this@WatchyCompanionService,
                    finalLat,
                    finalLon,
                    preferredLocName = preferred
                )
            }
            if (locName.isNotBlank()) {
                WeatherLocationHelper.saveCachedPhoneLocation(this@WatchyCompanionService, finalLat, finalLon, locName)
            }

            val urlStr = String.format(
                Locale.US,
                "https://api.open-meteo.com/v1/forecast?latitude=%.6f&longitude=%.6f&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,surface_pressure,wind_speed_10m&wind_speed_unit=ms",
                finalLat, finalLon
            )
            val conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                connectTimeout = 7000
                readTimeout = 7000
            }
            val body = conn.inputStream.bufferedReader().use { it.readText() }
            val root = JSONObject(body)
            val elev = root.optDouble("elevation", 0.0).roundToInt()
            val current = root.getJSONObject("current")
            val tempC = current.getDouble("temperature_2m").roundToInt()
            val feelsC = current.getDouble("apparent_temperature").roundToInt()
            val code = current.getInt("weather_code")
            val hum = current.getDouble("relative_humidity_2m").roundToInt()
            val windMs = String.format(Locale.US, "%.1f", current.getDouble("wind_speed_10m"))
            val pres = current.getDouble("surface_pressure").roundToInt()

            val weatherPayload = if (locName.isNotEmpty()) {
                "$tempC,$feelsC,$code,$hum,$windMs,$pres,$elev,$locName"
            } else {
                "$tempC,$feelsC,$code,$hum,$windMs,$pres,$elev"
            }
            val locPayload = if (locName.isNotEmpty()) {
                String.format(Locale.US, "%.6f,%.6f,%s", finalLat, finalLon, locName)
            } else {
                String.format(Locale.US, "%.6f,%.6f", finalLat, finalLon)
            }

            bleMutex.withLock {
                if (!gattReady) return@withLock
                writeCharString(charLoc, locPayload)
                writeCharString(charWeat, weatherPayload)
                syncPhoneTimeUnlocked()
                Log.i(TAG, "Background pushed weather: $weatherPayload (loc=$locPayload)")
            }
        } catch (e: Exception) {
            lastWeatherReqSeq = "0"
            Log.w(TAG, "Background weather push failed: ${e.message}")
        }
    }
}
