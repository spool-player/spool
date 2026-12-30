package com.sachk.spool;

import android.Manifest;
import android.app.Activity;
import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.app.job.JobInfo;
import android.app.job.JobParameters;
import android.app.job.JobScheduler;
import android.app.job.JobService;
import android.content.BroadcastReceiver;
import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.content.pm.ServiceInfo;
import android.net.NetworkCapabilities;
import android.net.NetworkRequest;
import android.os.Build;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.PowerManager;
import android.text.format.Formatter;

// DownloadManager owns the files, connections and retries. Android owns the
// time to run them. All the state below is confined to Android's main thread.
public final class DownloadService extends Service {
    private static final String CHANNEL = "downloads";
    private static final int PROGRESS = 73;
    private static final int STOPPED = 74;
    private static final int FLAGS = PendingIntent.FLAG_IMMUTABLE | PendingIntent.FLAG_UPDATE_CURRENT;
    private static final Handler main = new Handler(Looper.getMainLooper());
    private static Notification latest;
    private static Notification pendingStart;
    private static boolean attached;
    private static boolean stoppedNotice;
    private static boolean requested;
    private static boolean running;
    private static Runnable publish;
    private PowerManager.WakeLock lock;

    private static native void pauseAll();

    public static final class Pause extends BroadcastReceiver {
        @Override public void onReceive(Context context, Intent intent)
        {
            if (latest != null)
                pauseAll();
        }
    }

    private static boolean television(Context context)
    {
        return context.getResources().getBoolean(R.bool.spool_window_fullscreen)
            || context.getPackageManager().hasSystemFeature(PackageManager.FEATURE_LEANBACK);
    }

    private static void askOnce(Activity activity)
    {
        if (Build.VERSION.SDK_INT < 33 || television(activity)
            || activity.checkSelfPermission(Manifest.permission.POST_NOTIFICATIONS) == PackageManager.PERMISSION_GRANTED)
            return;
        SharedPreferences prefs = activity.getSharedPreferences(CHANNEL, MODE_PRIVATE);
        if (prefs.getBoolean("asked", false))
            return;
        prefs.edit().putBoolean("asked", true).apply();
        activity.requestPermissions(new String[] { Manifest.permission.POST_NOTIFICATIONS }, PROGRESS);
    }

    private static Notification.Builder notice(Context context)
    {
        Intent open = SpoolActivity.launchIntent(context);
        if (open == null)
            open = new Intent(context, SpoolActivity.class);
        open.setAction("com.sachk.spool.DOWNLOADS");
        return new Notification.Builder(context, CHANNEL)
            .setSmallIcon(android.R.drawable.stat_sys_download)
            .setContentIntent(PendingIntent.getActivity(context, PROGRESS, open, FLAGS))
            .setOnlyAlertOnce(true)
            .setShowWhen(false)
            .setLocalOnly(true);
    }

    private static void interrupted(Context context)
    {
        if (television(context))
            return;
        NotificationManager manager = context.getSystemService(NotificationManager.class);
        if (manager.areNotificationsEnabled())
            manager.notify(STOPPED, notice(context).setAutoCancel(true)
                .setContentTitle(context.getString(R.string.downloads_stopped)).build());
    }

    public static void update(Context context, String title, long received, long total, int waiting, boolean visible)
    {
        main.post(() -> {
            Context app = context.getApplicationContext();
            NotificationManager manager = app.getSystemService(NotificationManager.class);
            if (!attached || (stoppedNotice && (title != null || waiting == 0))) {
                stoppedNotice = false;
                attached = true;
                manager.cancel(STOPPED);
            }
            if (title == null) {
                if (latest == null)
                    return;
                if (!visible && waiting > 0) {
                    interrupted(app);
                    stoppedNotice = true;
                }
                if (Build.VERSION.SDK_INT < 34 && requested && !running)
                    pendingStart = latest;
                latest = null;
                SpoolActivity.downloadsInterrupted = null;
                if (publish != null) {
                    main.removeCallbacks(publish);
                    publish = null;
                }
                // A foreground start must reach startForeground even when the
                // file finished before Android delivered onStartCommand.
                if (pendingStart != null)
                    return;
                if (requested) {
                    if (Build.VERSION.SDK_INT >= 34)
                        app.getSystemService(JobScheduler.class).cancel(PROGRESS);
                    else
                        app.stopService(new Intent(app, DownloadService.class));
                }
                requested = false;
                running = false;
                return;
            }
            if (latest == null) {
                NotificationChannel channel = new NotificationChannel(CHANNEL, app.getString(R.string.downloads),
                    NotificationManager.IMPORTANCE_LOW);
                channel.setShowBadge(false);
                manager.createNotificationChannel(channel);
                SpoolActivity.downloadsInterrupted = () -> interrupted(app);
            }
            int percent = total > 0 ? (int)Math.min(100, received * 100.0 / total) : 0;
            String progress = total > 0 ? percent + "%" : Formatter.formatFileSize(app, received);
            latest = notice(app).setOngoing(true).setCategory(Notification.CATEGORY_PROGRESS)
                .setContentTitle(title.isEmpty() ? app.getString(R.string.downloads) : title)
                .setContentText(waiting == 0 ? progress : app.getString(R.string.downloads_waiting, progress, waiting))
                .setProgress(100, percent, total <= 0)
                .addAction(new Notification.Action.Builder(android.R.drawable.ic_media_pause,
                    app.getString(R.string.downloads_pause),
                    PendingIntent.getBroadcast(app, PROGRESS, new Intent(app, Pause.class), FLAGS)).build())
                .build();
            if (!requested && visible) {
                try {
                    if (Build.VERSION.SDK_INT >= 34) {
                        // A local server needs no internet validation. Qt applies the viewer's Wi-Fi rule.
                        NetworkRequest network = new NetworkRequest.Builder()
                            .removeCapability(NetworkCapabilities.NET_CAPABILITY_INTERNET)
                            .removeCapability(NetworkCapabilities.NET_CAPABILITY_VALIDATED)
                            .removeCapability(NetworkCapabilities.NET_CAPABILITY_NOT_VPN)
                            .build();
                        JobInfo job = new JobInfo.Builder(PROGRESS, new ComponentName(app, TransferJob.class))
                            .setRequiredNetwork(network).setUserInitiated(true).build();
                        requested = app.getSystemService(JobScheduler.class).schedule(job) == JobScheduler.RESULT_SUCCESS;
                    } else {
                        requested = app.startForegroundService(new Intent(app, DownloadService.class)) != null;
                    }
                } catch (IllegalStateException | SecurityException denied) {
                    // The activity may have left the foreground since Qt sent the update.
                }
                if (context instanceof Activity)
                    askOnce((Activity)context);
            }
            if (running && publish == null) {
                publish = () -> {
                    publish = null;
                    if (running && latest != null)
                        manager.notify(PROGRESS, latest);
                };
                main.postDelayed(publish, 1000);
            }
        });
    }

    // Android 14 and up. JobScheduler supplies the wake lock and removes
    // the ongoing notification when the job stops.
    public static final class TransferJob extends JobService {
        @Override public boolean onStartJob(JobParameters params)
        {
            if (latest == null) {
                // A late start after completion is different from a cold
                // restart with no Qt owner in this process.
                if (!attached)
                    interrupted(this);
                return false;
            }
            setNotification(params, PROGRESS, latest, JOB_END_NOTIFICATION_POLICY_REMOVE);
            running = true;
            return true;
        }

        @Override public boolean onStopJob(JobParameters params)
        {
            running = false;
            return latest != null && params.getStopReason() != JobParameters.STOP_REASON_USER;
        }
    }

    // Before Android 14 a dataSync foreground service protects the same queue.
    @Override public int onStartCommand(Intent intent, int flags, int startId)
    {
        Notification progress = latest != null ? latest : pendingStart;
        pendingStart = null;
        if (progress == null)
            progress = notice(this).setContentTitle(getString(R.string.downloads)).build();
        if (Build.VERSION.SDK_INT >= 29)
            startForeground(PROGRESS, progress, ServiceInfo.FOREGROUND_SERVICE_TYPE_DATA_SYNC);
        else
            startForeground(PROGRESS, progress);
        if (latest == null) {
            requested = false;
            if (!attached)
                interrupted(this);
            stopSelf(startId);
            return START_NOT_STICKY;
        }
        if (lock == null) {
            lock = getSystemService(PowerManager.class).newWakeLock(PowerManager.PARTIAL_WAKE_LOCK, "Spool:Downloads");
            lock.acquire();
        }
        running = true;
        return START_STICKY;
    }

    @Override public void onTimeout(int startId, int type)
    {
        stopSelf();
    }

    @Override public void onDestroy()
    {
        running = false;
        if (lock != null)
            lock.release();
        super.onDestroy();
    }

    @Override public IBinder onBind(Intent intent)
    {
        return null;
    }
}
