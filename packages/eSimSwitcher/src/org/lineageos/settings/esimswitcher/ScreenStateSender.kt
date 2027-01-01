/*
 * SPDX-FileCopyrightText: 2027 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.settings.esimswitcher

import android.content.BroadcastReceiver
import android.content.Context
import android.content.Intent
import android.content.IntentFilter
import android.os.PowerManager
import android.os.ServiceManager
import android.util.Log
import java.util.concurrent.atomic.AtomicInteger
import vendor.oplus.hardware.subsys_interface.subsys_radio.ISubsysRadio

/**
 * Tells the vendor radio daemon whether the screen is on. Stock does this from the framework;
 * without it the daemon keeps its 1 Hz link reports and other indications on while the screen is
 * off, which wakes the phone about once a second on mobile data.
 */
class ScreenStateSender(private val context: Context) {
    private val receiver =
        object : BroadcastReceiver() {
            override fun onReceive(context: Context, intent: Intent) {
                send(intent.action == Intent.ACTION_SCREEN_ON)
            }
        }

    fun start() {
        val filter =
            IntentFilter().apply {
                addAction(Intent.ACTION_SCREEN_ON)
                addAction(Intent.ACTION_SCREEN_OFF)
            }
        context.registerReceiver(receiver, filter)
        send(context.getSystemService(PowerManager::class.java).isInteractive)
    }

    private fun send(screenOn: Boolean) {
        for (slot in SLOTS) {
            try {
                val radio =
                    ISubsysRadio.Stub.asInterface(
                        ServiceManager.checkService("${ISubsysRadio.DESCRIPTOR}/$slot")
                    ) ?: continue
                if (!screenOn) {
                    // After it starts, the daemon already thinks the screen is off and ignores
                    // a plain "off", so it would keep reporting. Send "on" first.
                    radio.sendScreenState(serial.incrementAndGet(), SCREEN_ON)
                }
                val state = if (screenOn) SCREEN_ON else SCREEN_OFF
                radio.sendScreenState(serial.incrementAndGet(), state)
            } catch (e: Exception) {
                Log.e(TAG, "Failed to send the screen state to $slot", e)
            }
        }
    }

    companion object {
        private const val TAG = "OplusScreenStateSender"
        private const val SCREEN_OFF = 0
        private const val SCREEN_ON = 1
        private val SLOTS = arrayOf("slot1", "slot2")
        private val serial = AtomicInteger(0x53430000)
    }
}
