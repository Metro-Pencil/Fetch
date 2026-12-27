/* VERSION RULE: Bump the app version by +1 (e.g. 4.0.1 -> 4.0.2 across app-version.json, ui.js, index.html, sw.js, build.gradle.kts) on EVERY edit, even a single line or word change. */
package com.roomlogger.app

import android.appwidget.AppWidgetManager
import android.appwidget.AppWidgetProvider
import android.content.Context
import android.content.Intent
import android.os.Bundle
import java.util.concurrent.Executors

abstract class BaseRoomLoggerWidgetProvider : AppWidgetProvider() {

    companion object {
        private val widgetExecutor = Executors.newSingleThreadExecutor()
    }

    override fun onUpdate(
        context: Context,
        appWidgetManager: AppWidgetManager,
        appWidgetIds: IntArray
    ) {
        WidgetDataManager.renderAllWidgets(context, refreshing = false)
        triggerAsyncFetch(context)
    }

    override fun onAppWidgetOptionsChanged(
        context: Context,
        appWidgetManager: AppWidgetManager,
        appWidgetId: Int,
        newOptions: Bundle
    ) {
        super.onAppWidgetOptionsChanged(context, appWidgetManager, appWidgetId, newOptions)
        // Re-render at exact resized dimensions so sparkline graph stays razor-sharp
        WidgetDataManager.renderAllWidgets(context, refreshing = false)
    }

    override fun onReceive(context: Context, intent: Intent) {
        super.onReceive(context, intent)
        if (intent.action == WidgetDataManager.ACTION_REFRESH_WIDGETS) {
            WidgetDataManager.renderAllWidgets(context, refreshing = true)
            triggerAsyncFetch(context)
        }
    }

    private fun triggerAsyncFetch(context: Context) {
        val pending = goAsync()
        val appCtx = context.applicationContext
        widgetExecutor.execute {
            try {
                WidgetDataManager.fetchFromFirebaseSync(appCtx)
            } catch (_: Exception) {
            } finally {
                try {
                    WidgetDataManager.renderAllWidgets(appCtx, refreshing = false)
                } catch (_: Exception) {
                }
                try {
                    pending.finish()
                } catch (_: Exception) {
                }
            }
        }
    }
}

class CompactClimateWidgetProvider : BaseRoomLoggerWidgetProvider()
class FullStatusWidgetProvider : BaseRoomLoggerWidgetProvider()
class SlimBarWidgetProvider : BaseRoomLoggerWidgetProvider()
