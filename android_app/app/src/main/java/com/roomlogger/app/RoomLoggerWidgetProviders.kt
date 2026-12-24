package com.roomlogger.app

import android.appwidget.AppWidgetManager
import android.appwidget.AppWidgetProvider
import android.content.Context
import android.content.Intent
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
        triggerAsyncFetch(context, showRefreshing = false)
    }

    override fun onReceive(context: Context, intent: Intent) {
        super.onReceive(context, intent)
        if (intent.action == WidgetDataManager.ACTION_REFRESH_WIDGETS) {
            WidgetDataManager.renderAllWidgets(context, refreshing = true)
            triggerAsyncFetch(context, showRefreshing = true)
        }
    }

    private fun triggerAsyncFetch(context: Context, showRefreshing: Boolean) {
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
