package com.watchy4granny.twin

import android.annotation.SuppressLint
import android.content.Context
import android.location.Geocoder
import android.location.Location
import android.location.LocationManager
import android.os.Build
import android.os.CancellationSignal
import android.util.Xml
import kotlinx.coroutines.Dispatchers
import kotlinx.coroutines.async
import kotlinx.coroutines.coroutineScope
import kotlinx.coroutines.suspendCancellableCoroutine
import kotlinx.coroutines.withContext
import kotlinx.coroutines.withTimeoutOrNull
import org.json.JSONArray
import org.json.JSONObject
import org.xmlpull.v1.XmlPullParser
import java.io.StringReader
import java.net.HttpURLConnection
import java.net.URL
import java.text.Normalizer
import java.util.Locale
import kotlin.coroutines.resume
import kotlin.math.cos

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
     * so Watchy's Adafruit GFX font (aAntiCorona10pt7b) renders names cleanly.
     */
    fun sanitizeLocationNameForWatchy(raw: String, maxLen: Int = 44): String {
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
                if (sb.length >= maxLen) break
            }
        }
        return sb.toString()
            .replace(Regex("\\s*/\\s*"), "/")
            .trim()
    }

    private fun sanitizeSegment(raw: String, maxLen: Int = 22): String {
        return sanitizeLocationNameForWatchy(raw.replace("/", "-"), maxLen)
            .replace("/", "-")
            .trim()
    }

    fun formatLocationAndStation(locName: String, stationName: String): String {
        val loc = sanitizeSegment(locName, 22)
        val sta = sanitizeSegment(stationName, 22)
        return when {
            loc.isNotEmpty() && sta.isNotEmpty() -> "$loc/$sta"
            loc.isNotEmpty() -> loc
            sta.isNotEmpty() -> sta
            else -> ""
        }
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

    private fun distanceSqKm(lat1: Double, lon1: Double, lat2: Double, lon2: Double): Double {
        val dLat = (lat2 - lat1) * 111.0
        val cosLat = cos(Math.toRadians((lat1 + lat2) / 2.0))
        val dLon = (lon2 - lon1) * 111.0 * cosLat
        return dLat * dLat + dLon * dLon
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
                    val clean = sanitizeSegment(candidate)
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
                    val clean = sanitizeSegment(candidate)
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
                        val clean = sanitizeSegment(candidate)
                        if (clean.isNotEmpty()) return@withContext clean
                    }
                }
            } catch (_: Exception) {}

            ""
        }

    /**
     * Resolves the nearest physical weather observation station name for the given coordinates.
     * - Inside Estonia: official Ilmateenistus meteorological stations (observations.php).
     * - Worldwide / fallback: AviationWeather.gov live METAR observation stations.
     */
    suspend fun resolveNearestWeatherStationName(lat: Double, lon: Double): String =
        withContext(Dispatchers.IO) {
            // 1. Estonia: Official Riigi Ilmateenistus meteorological stations
            if (lat in 57.4..59.9 && lon in 21.6..28.3) {
                try {
                    val conn = (URL("https://www.ilmateenistus.ee/ilma_andmed/xml/observations.php")
                        .openConnection() as HttpURLConnection).apply {
                        connectTimeout = 5000
                        readTimeout = 5000
                        setRequestProperty("User-Agent", "Watchy4GrannyTwin/1.0")
                    }
                    if (conn.responseCode == 200) {
                        val xml = conn.inputStream.bufferedReader().use { it.readText() }
                        val parser = Xml.newPullParser()
                        parser.setInput(StringReader(xml))
                        var event = parser.eventType
                        var inStation = false
                        var currentTag = ""
                        var sName = ""
                        var sLatStr = ""
                        var sLonStr = ""
                        var sTempStr = ""

                        var bestName = ""
                        var bestDistSq = Double.MAX_VALUE

                        while (event != XmlPullParser.END_DOCUMENT) {
                            when (event) {
                                XmlPullParser.START_TAG -> {
                                    currentTag = parser.name ?: ""
                                    if (currentTag == "station") {
                                        inStation = true
                                        sName = ""
                                        sLatStr = ""
                                        sLonStr = ""
                                        sTempStr = ""
                                    }
                                }
                                XmlPullParser.TEXT -> {
                                    if (inStation) {
                                        val txt = parser.text ?: ""
                                        when (currentTag) {
                                            "name" -> sName += txt
                                            "latitude" -> sLatStr += txt
                                            "longitude" -> sLonStr += txt
                                            "airtemperature" -> sTempStr += txt
                                        }
                                    }
                                }
                                XmlPullParser.END_TAG -> {
                                    if (parser.name == "station" && inStation) {
                                        inStation = false
                                        val sLat = sLatStr.trim().toDoubleOrNull()
                                        val sLon = sLonStr.trim().toDoubleOrNull()
                                        val cleanName = sName.trim()
                                        if (cleanName.isNotEmpty() && sTempStr.trim().isNotEmpty() && sLat != null && sLon != null) {
                                            val dSq = distanceSqKm(lat, lon, sLat, sLon)
                                            if (dSq < bestDistSq && dSq <= 10000.0) {
                                                bestDistSq = dSq
                                                bestName = cleanName
                                            }
                                        }
                                    }
                                    currentTag = ""
                                }
                            }
                            event = parser.next()
                        }
                        val sanitized = sanitizeSegment(bestName)
                        if (sanitized.isNotEmpty()) return@withContext sanitized
                    }
                } catch (_: Exception) {}
            }

            // 2. Global: AviationWeather.gov METAR observation stations
            val bboxes = listOf(Pair(0.8, 1.2), Pair(2.0, 3.0))
            for ((dLat, dLon) in bboxes) {
                try {
                    val minLat = (lat - dLat).coerceAtLeast(-90.0)
                    val maxLat = (lat + dLat).coerceAtMost(90.0)
                    val minLon = (lon - dLon).coerceAtLeast(-180.0)
                    val maxLon = (lon + dLon).coerceAtMost(180.0)
                    val urlStr = String.format(
                        Locale.US,
                        "https://aviationweather.gov/api/data/metar?bbox=%.4f,%.4f,%.4f,%.4f&format=json",
                        minLat, minLon, maxLat, maxLon
                    )
                    val conn = (URL(urlStr).openConnection() as HttpURLConnection).apply {
                        connectTimeout = 5000
                        readTimeout = 5000
                        setRequestProperty("User-Agent", "Watchy4GrannyTwin/1.0")
                        setRequestProperty("Accept", "application/json")
                    }
                    if (conn.responseCode == 200) {
                        val body = conn.inputStream.bufferedReader().use { it.readText() }.trim()
                        if (body.startsWith("[")) {
                            val arr = JSONArray(body)
                            var bestName = ""
                            var bestDistSq = Double.MAX_VALUE
                            for (i in 0 until arr.length()) {
                                val obj = arr.optJSONObject(i) ?: continue
                                val sLat = obj.optDouble("lat", Double.NaN)
                                val sLon = obj.optDouble("lon", Double.NaN)
                                if (sLat.isNaN() || sLon.isNaN()) continue
                                val dSq = distanceSqKm(lat, lon, sLat, sLon)
                                if (dSq < bestDistSq) {
                                    val rawName = obj.optString("name", "").substringBefore(",").trim()
                                    val icao = obj.optString("icaoId", "").trim()
                                    val chosen = rawName.ifEmpty { icao }
                                    if (chosen.isNotEmpty()) {
                                        bestDistSq = dSq
                                        bestName = chosen
                                    }
                                }
                            }
                            val sanitized = sanitizeSegment(bestName)
                            if (sanitized.isNotEmpty()) return@withContext sanitized
                        }
                    }
                } catch (_: Exception) {}
            }

            ""
        }

    /**
     * Resolves both the nearest village/town name and the nearest weather station name in parallel,
     * returning "<locName>/<stationName>" (without spaces around "/").
     */
    suspend fun resolveLocationAndStation(
        context: Context,
        lat: Double,
        lon: Double,
        preferredLocName: String = ""
    ): String = coroutineScope {
        val cleanPreferred = sanitizeSegment(preferredLocName.substringBefore("/"), 22)
        val locDeferred = async(Dispatchers.IO) {
            if (cleanPreferred.isNotEmpty()) cleanPreferred
            else reverseGeocodeLocationName(context, lat, lon)
        }
        val stationDeferred = async(Dispatchers.IO) {
            resolveNearestWeatherStationName(lat, lon)
        }
        formatLocationAndStation(locDeferred.await(), stationDeferred.await())
    }
}
