package com.K1rAQu.Machlator

import android.app.Notification
import android.app.NotificationChannel
import android.app.NotificationManager
import android.app.PendingIntent
import android.app.Service
import android.content.Context
import android.content.Intent
import android.content.pm.ServiceInfo
import android.graphics.BitmapFactory
import android.os.IBinder
import android.util.Log

/**
 * Foreground service of the ":game" process. While it runs, Android treats the process as user-visible work, so
 * switching to another app (a call, a messenger) does not put a multi-gigabyte game into the "cached" class that
 * the low-memory killer empties first.
 *
 * Started with plain startService() from GameActivity (the activity is in the foreground at that point), never
 * with startForegroundService(): if startForeground() is refused, the service simply stops and the game runs as it
 * did before 0.1.96, instead of the system killing the process for a missing foreground notification.
 *
 * The notification names the running game (its library name, RunningGameNotice) and shows its icon when the library
 * has one; no game is named in this code.
 */
class GameKeepAliveService : Service() {
    companion object {
        private const val TAG = "MLR_KEEPALIVE"
        private const val CHANNEL_ID = "machlator_game"
        private const val NOTIFICATION_ID = 2077
        private const val EXTRA_NAME = "game_name"
        private const val EXTRA_ID = "game_id"

        /** [game] = the library entry being run (its name and icon go into the notification); null = unknown. */
        fun start(ctx: Context, game: GameEntry?) {
            try {
                ctx.startService(Intent(ctx, GameKeepAliveService::class.java)
                    .putExtra(EXTRA_NAME, game?.name ?: "")
                    .putExtra(EXTRA_ID, game?.id ?: ""))
            } catch (e: Exception) {
                Log.w(TAG, "startService failed: $e")
            }
        }

        fun stop(ctx: Context) {
            try {
                ctx.stopService(Intent(ctx, GameKeepAliveService::class.java))
            } catch (e: Exception) {
                Log.w(TAG, "stopService failed: $e")
            }
        }
    }

    override fun onBind(intent: Intent?): IBinder? = null

    // The game this run is for: its name and its library entry.
    private var name = ""
    private var id = ""

    /** The player swiped the app away in the recent apps: the game ends with it, and this service with the game. */
    override fun onTaskRemoved(rootIntent: Intent?) {
        GameActivity.swipedAway(applicationContext) {
            runCatching {
                (getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager).notify(NOTIFICATION_ID, notice(closing = true))
            }.onFailure { Log.w(TAG, "closing notice: $it") }
        }
    }

    override fun onStartCommand(intent: Intent?, flags: Int, startId: Int): Int {
        try {
            L10n.load(this)
            // The game this run is for: from the start intent, else the library's current game (same process).
            name = intent?.getStringExtra(EXTRA_NAME)?.takeIf { it.isNotBlank() } ?: GameLibrary.current?.name ?: ""
            id = intent?.getStringExtra(EXTRA_ID)?.takeIf { it.isNotBlank() } ?: GameLibrary.current?.id ?: ""
            val nm = getSystemService(Context.NOTIFICATION_SERVICE) as NotificationManager
            nm.createNotificationChannel(
                NotificationChannel(CHANNEL_ID, str(R.string.game_running), NotificationManager.IMPORTANCE_LOW).apply {
                    setShowBadge(false)
                },
            )
            startForeground(NOTIFICATION_ID, notice(closing = false), ServiceInfo.FOREGROUND_SERVICE_TYPE_MEDIA_PLAYBACK)
        } catch (e: Exception) {
            // Not allowed on this device / Android version: the game keeps running without the service.
            Log.w(TAG, "startForeground refused: $e")
            stopSelf()
        }
        // Not restarted after the process was killed: there is no game to keep alive then.
        return START_NOT_STICKY
    }

    /** The notification: the running game, a tap goes back to it; or, [closing], that it is on its way out. */
    private fun notice(closing: Boolean): Notification {
        val builder = Notification.Builder(this, CHANNEL_ID)
            .setContentTitle(RunningGameNotice.title(name))
            .setContentText(if (closing) str(R.string.notice_closing) else RunningGameNotice.text(name))
            .setSmallIcon(android.R.drawable.ic_media_play)
            .setOngoing(true)
        if (!closing) builder.setContentIntent(PendingIntent.getActivity(
            this,
            0,
            Intent(this, GameActivity::class.java).addFlags(Intent.FLAG_ACTIVITY_REORDER_TO_FRONT),
            PendingIntent.FLAG_IMMUTABLE or PendingIntent.FLAG_UPDATE_CURRENT,
        ))
        // The game's own icon (the library keeps it as a PNG), when there is one.
        if (id.isNotEmpty()) {
            runCatching {
                val f = GameLibrary.iconFile(this, id)
                if (f.isFile) BitmapFactory.decodeFile(f.absolutePath)?.let { builder.setLargeIcon(it) }
            }.onFailure { Log.w(TAG, "game icon: $it") }
        }
        return builder.build()
    }
}
