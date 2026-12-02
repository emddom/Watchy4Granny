package com.watchy4granny.twin

import android.companion.AssociationInfo
import android.companion.CompanionDeviceService
import android.os.Build
import android.util.Log
import androidx.annotation.RequiresApi
import java.util.Locale

/**
 * Android Companion Device Manager (CDM) presence service (Android 12+ / API 31+).
 *
 * The OS binds this service automatically ONLY when the associated Watchy4Granny device
 * appears/connects over BLE—requiring zero background scanning or persistent app process.
 */
@RequiresApi(Build.VERSION_CODES.S)
class WatchyPresenceService : CompanionDeviceService() {

    companion object {
        private const val TAG = "WatchyPresenceSvc"
    }

    @RequiresApi(Build.VERSION_CODES.TIRAMISU)
    override fun onDeviceAppeared(associationInfo: AssociationInfo) {
        val mac = associationInfo.deviceMacAddress?.toString()?.trim()?.uppercase(Locale.US)
        Log.i(TAG, "CDM device appeared: $mac")
        WatchyCompanionService.start(applicationContext, mac)
    }

    @RequiresApi(Build.VERSION_CODES.TIRAMISU)
    override fun onDeviceDisappeared(associationInfo: AssociationInfo) {
        Log.i(TAG, "CDM device disappeared: ${associationInfo.deviceMacAddress}")
        WatchyCompanionService.stop(applicationContext)
    }

    @Deprecated("Deprecated in API 33")
    override fun onDeviceAppeared(address: String) {
        val mac = address.trim().uppercase(Locale.US)
        Log.i(TAG, "CDM device appeared (legacy): $mac")
        WatchyCompanionService.start(applicationContext, mac)
    }

    @Deprecated("Deprecated in API 33")
    override fun onDeviceDisappeared(address: String) {
        Log.i(TAG, "CDM device disappeared (legacy): $address")
        WatchyCompanionService.stop(applicationContext)
    }
}
