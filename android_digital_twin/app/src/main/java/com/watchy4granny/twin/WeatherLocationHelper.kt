package com.watchy4granny.twin

import android.annotation.SuppressLint
import android.content.Context
import android.location.Geocoder
import android.location.Location
import android.location.LocationManager
import android.os.Build
import android.os.CancellationSignal
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONObject
import java.net.HttpURLConnection
import java.net.URL
import java.text.Normalizer
import java.util.Locale
import kotlin.coroutines.resume

data class CachedPhoneLocation(
    val lat: Double,
    val lon: Double,
    val name: String = ""
)

object WeatherLocationHelper {
    private const val PREFS_NAME = "watchy_twin_prefs"
    private const val KEY_GPS_LAT = "last_gps_lat"
    private const val KEY_GPS_LON = "last_gps_lon"
    private const val KEY_LOC_NAME = "last_loc_name"

    fun isValidCoordinates(lat: Double?, lon: Double?): Boolean {
        if (lat == null || lon == null) return false
        if (lat !in -90.0..90.0 || lon !in -180.0..180.0) return false
        if (lat == 0.0 && lon == 0.0) return false
        if (lat == 720.0 || lon == 720.0) return false
        return true
    }

    /**
     * Transliterates accented Unicode characters to plain 7-bit ASCII (0x20..0x7E)
     * so Watchy's Adafruit GFX font (aAntiCorona10pt7b) renders town/village names cleanly.
     */
    fun sanitizeLocationNameForWatchy(raw: String): String {
        if (raw.isBlank()) return ""
        val preReplaced = raw
            .replace("ø", "o").replace("Ø", "O")
            .replace("ł", "l").replace("Ł", "L")
            .replace("đ", "d").replace("Đ", "D")
            .replace("ß", "ss")
            .replace("æ", "ae").replace("Æ", "AE")
            .replace("œ", "oe").replace("Œ", "OE")
        val normalized = Normalizer.normalize(preReplaced, Normalizer.Form.NFD)
        val noDiacritics = normalized.replace(Regex("\\p{InCombiningDiacriticalMarks}+"), "")
        val sb = StringBuilder()
        var prevSpace = false
        for (ch in noDiacritics) {
            if (ch == ',' || ch == '"' || ch == '\\') continue
            if (ch.code in 0x20..0x7E) {
                if (ch == ' ') {
                    if (sb.isEmpty() || prevSpace) continue
                    prevSpace = true
                } else {
                    prevSpace = false
                }
                sb.append(ch)
                if (sb.length >= 32) break
            }
        }
        return sb.toString().trim()
    }

    fun saveCachedPhoneLocation(context: Context, lat: Double, lon: Double, name: String = "") {
        if (!isValidCoordinates(lat, lon)) return
        try {
            val prefs = context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            prefs.edit().apply {
                putString(KEY_GPS_LAT, String.format(Locale.US, "%.6f", lat))
                putString(KEY_GPS_LON, String.format(Locale.US, "%.6f", lon))
                if (name.isNotBlank()) {
                    putString(KEY_LOC_NAME, sanitizeLocationNameForWatchy(name))
                }
                apply()
            }
        } catch (_: Exception) {}
    }

    fun loadCachedPhoneLocation(context: Context): CachedPhoneLocation? {
        return try {
            val prefs = context.applicationContext.getSharedPreferences(PREFS_NAME, Context.MODE_PRIVATE)
            val lat = prefs.getString(KEY_GPS_LAT, null)?.toDoubleOrNull()
            val lon = prefs.getString(KEY_GPS_LON, null)?.toDoubleOrNull()
            val name = prefs.getString(KEY_LOC_NAME, "") ?: ""
            if (isValidCoordinates(lat, lon)) {
                CachedPhoneLocation(lat!!, lon!!, name)
            } else {
                null
            }
        } catch (_: Exception) {
            null
        }
    }

    /**
     * Attempts to obtain the phone's current live location (Fused/Network/GPS on API 30+),
     * falling back to the freshest cached LocationManager fix across all providers.
     */
    @SuppressLint("MissingPermission")
    suspend fun getCurrentPhoneLocation(context: Context): Pair<Double, Double>? {
        val lm = context.applicationContext.getSystemService(Context.LOCATION_SERVICE) as? LocationManager
            ?: return null

        // 1. Try a fresh fix on Android 11+ (API 30+)
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            val providers = buildList {
                if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                    add(LocationManager.FUSED_PROVIDER)
                }
                add(LocationManager.NETWORK_PROVIDER)
                add(LocationManager.GPS_PROVIDER)
            }
            for (provider in providers) {
                val enabled = try {
                    lm.isProviderEnabled(provider)
                } catch (_: Exception) {
                    false
                }
                if (!enabled) continue

                val fresh: Location? = withTimeoutOrNull(4500L) {
                    suspendCancellableCoroutine { cont ->
                        val signal = CancellationSignal()
                        cont.invokeOnCancellation { signal.cancel() }
                        try {
                            lm.getCurrentLocation(
                                provider,
                                signal,
                                context.applicationContext.mainExecutor
                            ) { loc ->
                                if (cont.isActive) cont.resume(loc)
                            }
                        } catch (_: Exception) {
                            if (cont.isActive) cont.resume(null)
                        }
                    }
                }
                if (fresh != null && isValidCoordinates(fresh.latitude, fresh.longitude)) {
                    saveCachedPhoneLocation(context, fresh.latitude, fresh.longitude)
                    return Pair(fresh.latitude, fresh.longitude)
                }
            }
        }

        // 2. Fallback: pick the freshest getLastKnownLocation across providers
        val candidateProviders = buildList {
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
                add(LocationManager.FUSED_PROVIDER)
            }
            add(LocationManager.GPS_PROVIDER)
            add(LocationManager.NETWORK_PROVIDER)
            add(LocationManager.PASSIVE_PROVIDER)
        }
        var best: Location? = null
        for (provider in candidateProviders) {
            val loc = try {
                lm.getLastKnownLocation(provider)
            } catch (_: Exception) {
                null
            }
            if (loc != null && isValidCoordinates(loc.latitude, loc.longitude)) {
                if (best == null || loc.time > best.time) {
                    best = loc
                }
            }
        }
        if (best != null) {
            saveCachedPhoneLocation(context, best.latitude, best.longitude)
            return Pair(best.latitude, best.longitude)
        }
        return null
    }

    /**
     * Resolves the nearest village / town / city name for the given coordinates.
     * Priority: OpenStreetMap Nominatim -> BigDataCloud -> Android Geocoder.
     */
    suspend fun reverseGeocodeLocationName(context: Context, lat: Double, lon: Double): String =
        withContext(Dispatchers.IO) {
            // 1. OpenStreetMap Nominatim (great village/town resolution worldwide)
            try {
                val urlStr = String.format(
                    Locale.US,
                    "https://nominatim.openstreetmap.org/reverse?format=jsonv2&lat=%.6f&lon=%.6f&zoom=14&addressdetails=1&accept-language=en",
                    lat, lon
                )
                val conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                    connectTimeout = 5000
                    readTimeout = 5000
                    setRequestProperty("User-Agent", "Watchy4GrannyTwin/1.0 (https://github.com/emddom/Watchy4Granny)")
                    setRequestProperty("Accept", "application/json")
                }
                if (conn.responseCode == 200) {
                    val body = conn.inputStream.bufferedReader().use { it.readText() }
                    val json = JSONObject(body)
                    val addr = json.optJSONObject("address")
                    val candidate = if (addr != null) {
                        listOf(
                            "village",
                            "town",
                            "city",
                            "hamlet",
                            "municipality",
                            "suburb",
                            "neighbourhood",
                            "county",
                            "state"
                        ).firstNotNullOfOrNull { key ->
                            addr.optString(key, "").trim().takeIf { it.isNotEmpty() }
                        } ?: json.optString("name", "").trim()
                    } else {
                        json.optString("name", "").trim()
                    }
                    val clean = sanitizeLocationNameForWatchy(candidate)
                    if (clean.isNotEmpty()) return@withContext clean
                }
            } catch (_: Exception) {}

            // 2. BigDataCloud free reverse geocode fallback
            try {
                val urlStr = String.format(
                    Locale.US,
                    "https://api.bigdatacloud.net/data/reverse-geocode-client?latitude=%.6f&longitude=%.6f&localityLanguage=en",
                    lat, lon
                )
                val conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                    connectTimeout = 5000
                    readTimeout = 5000
                }
                if (conn.responseCode == 200) {
                    val body = conn.inputStream.bufferedReader().use { it.readText() }
                    val json = JSONObject(body)
                    val candidate = listOf("locality", "city", "principalSubdivision")
                        .firstNotNullOfOrNull { key ->
                            json.optString(key, "").trim().takeIf { it.isNotEmpty() }
                        } ?: ""
                    val clean = sanitizeLocationNameForWatchy(candidate)
                    if (clean.isNotEmpty()) return@withContext clean
                }
            } catch (_: Exception) {}

            // 3. Android built-in Geocoder fallback
            try {
                if (Geocoder.isPresent()) {
                    val geocoder = Geocoder(context.applicationContext, Locale.ENGLISH)
                    @Suppress("DEPRECATION")
                    val list = geocoder.getFromLocation(lat, lon, 1)
                    val first = list?.firstOrNull()
                    if (first != null) {
                        val candidate = listOf(
                            first.locality,
                            first.subLocality,
                            first.subAdminArea,
                            first.adminArea
                        ).firstOrNull { !it.isNullOrBlank() } ?: ""
                        val clean = sanitizeLocationNameForWatchy(candidate)
                        if (clean.isNotEmpty()) return@withContext clean
                    }
                }
            } catch (_: Exception) {}

            ""
        }
}
