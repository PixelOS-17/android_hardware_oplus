/*
 * SPDX-FileCopyrightText: 2027 The LineageOS Project
 * SPDX-License-Identifier: Apache-2.0
 */

package org.lineageos.settings.esimswitcher

import android.app.Application

class EsimSwitcherApplication : Application() {
    override fun onCreate() {
        super.onCreate()
        ScreenStateSender(this).start()
    }
}
