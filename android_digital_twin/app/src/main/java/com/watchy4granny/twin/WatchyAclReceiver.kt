package com.watchy4granny.twin

import android.bluetooth.BluetoothDevice
import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.os.Build
import android.util.Log

/**
 * Listens for Bluetooth ACL connect/disconnect broadcasts for Watchy4Granny.
 * When Watchy wakes and connects to Android's BLE HID stack while the Twin UI is closed,
 * this starts WatchyCompanionService to push live Volume %, Time, and Weather, and stops it
 * immediately when Watchy disconnects.
 */
class WatchyAclReceiver : BroadcastReceiver() {

    companion object {
        private const val TAG = "WatchyAclReceiver"
    }

    override fun onReceive(context: Context, intent: Intent) {
        val action = intent.action ?: return
        if (action != BluetoothDevice.ACTION_ACL_CONNECTED &&
            action != BluetoothDevice.ACTION_ACL_DISCONNECTED
        ) return

        val device: BluetoothDevice? = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.TIRAMISU) {
            intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE, BluetoothDevice::class.java)
        } else {
            @Suppress("DEPRECATION")
            intent.getParcelableExtra(BluetoothDevice.EXTRA_DEVICE)
        }

        val name = try {
            device?.name
        } catch (_: SecurityException) {
            null
        }
        if (name != "Watchy4Granny") return

        when (action) {
            BluetoothDevice.ACTION_ACL_CONNECTED -> {
                if (!WatchyCompanionService.isUiActive) {
                    Log.i(TAG, "ACL connected for Watchy4Granny (${device?.address}); starting companion sync")
                    WatchyCompanionService.start(context.applicationContext, device?.address)
                }
            }
            BluetoothDevice.ACTION_ACL_DISCONNECTED -> {
                Log.i(TAG, "ACL disconnected for Watchy4Granny; stopping companion sync")
                WatchyCompanionService.stop(context.applicationContext)
            }
        }
    }
}
