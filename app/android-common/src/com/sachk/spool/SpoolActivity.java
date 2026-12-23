package com.sachk.spool;

import android.content.Context;
import android.content.Intent;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;
import org.qtproject.qt.android.bindings.QtActivity;

/**
 * The activity takes the launch screen's exit into our own hands, and what
 * other apps ask this one to open.
 *
 * From Android 12 the platform animates its launch frame away while the
 * activity's window comes up behind it. Both frames here are the same picture,
 * so that animation cross-fades an image with itself: two half-transparent
 * copies never add back to one, and the mark visibly dims and returns. There is
 * nothing to reveal, so there is nothing to animate -- removing the platform's
 * frame the moment it offers hands over on a single frame instead.
 */
public class SpoolActivity extends QtActivity {
    public static String[] mediaAudioRoute(Context context)
    {
        AudioManager manager = context.getSystemService(AudioManager.class);
        if (manager == null || Build.VERSION.SDK_INT < 33)
            return new String[0];
        AudioAttributes media = new AudioAttributes.Builder().setUsage(AudioAttributes.USAGE_MEDIA).build();
        List<AudioDeviceInfo> devices = manager.getAudioDevicesForAttributes(media);
        if (devices.size() != 1)
            return new String[0];
        AudioDeviceInfo device = devices.get(0);
        return new String[] { Integer.toString(device.getType()), device.getProductName().toString(),
            mediaAudioLayout(device) };
    }

    private static String mediaAudioLayout(AudioDeviceInfo device)
    {
        int channels = 0;
        for (int count : device.getChannelCounts())
            channels = Math.max(channels, count);
        if (channels == 1)
            return "mono";
        if (channels == 2)
            return "stereo";

        // A count alone cannot distinguish multichannel speaker positions.
        final int surroundSide = AudioFormat.CHANNEL_OUT_5POINT1
            ^ (AudioFormat.CHANNEL_OUT_BACK_LEFT | AudioFormat.CHANNEL_OUT_BACK_RIGHT
                | AudioFormat.CHANNEL_OUT_SIDE_LEFT | AudioFormat.CHANNEL_OUT_SIDE_RIGHT);
        for (int mask : device.getChannelMasks()) {
            if (channels == 6 && mask == AudioFormat.CHANNEL_OUT_5POINT1)
                return "5.1";
            if (channels == 6 && mask == surroundSide)
                return "5.1(side)";
            if (channels == 8 && mask == AudioFormat.CHANNEL_OUT_7POINT1_SURROUND)
                return "7.1";
        }
        return "";
    }

    @Override
    public void onCreate(Bundle savedInstanceState)
    {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Registered before the base class starts anything, so the platform
            // never gets as far as playing its own exit.
            getSplashScreen().setOnExitAnimationListener(view -> view.remove());
        }
        super.onCreate(savedInstanceState);
        // A restored activity, or one reopened from the recents list, still
        // carries the intent it was first started with.
        if (savedInstanceState == null
            && (getIntent().getFlags() & Intent.FLAG_ACTIVITY_LAUNCHED_FROM_HISTORY) == 0)
            requestOpen(getIntent());
    }

    @Override
    public void onNewIntent(Intent intent)
    {
        super.onNewIntent(intent);
        requestOpen(intent);
    }

    // What other apps asked for, waiting for the app, which may still be
    // loading. Four strings each: action, address or text, type, "granted" or
    // empty. The app decides which of them it opens.
    private static final List<String> openRequests = new ArrayList<>();

    private static native void nativeOpenRequested();

    public static synchronized String[] takeOpenRequests()
    {
        String[] requests = openRequests.toArray(new String[0]);
        openRequests.clear();
        return requests;
    }

    private void requestOpen(Intent intent)
    {
        final String action = intent.getAction();
        CharSequence request = null;
        if (Intent.ACTION_VIEW.equals(action))
            request = intent.getDataString();
        else if (Intent.ACTION_SEND.equals(action))
            request = intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
        if (request == null)
            return;
        final String data = request.toString();
        final String granted = (intent.getFlags() & Intent.FLAG_GRANT_READ_URI_PERMISSION) != 0 ? "granted" : "";
        final String type = intent.getType();
        final Uri address = intent.getData();
        if (type != null || !Intent.ACTION_VIEW.equals(action) || !"content".equals(address.getScheme())) {
            queueOpenRequest(action, data, type == null ? "" : type, granted);
            return;
        }
        // Only the app that lends the file knows its type, and may take its time.
        final Context context = getApplicationContext();
        new Thread(() -> {
            String known = null;
            try {
                known = context.getContentResolver().getType(address);
            } catch (RuntimeException refused) {
                // Without a type it is not opened.
            }
            queueOpenRequest(action, data, known == null ? "" : known, granted);
        }).start();
    }

    private static void queueOpenRequest(String action, String data, String type, String granted)
    {
        synchronized (SpoolActivity.class) {
            openRequests.addAll(Arrays.asList(action, data, type, granted));
        }
        try {
            nativeOpenRequested();
        } catch (UnsatisfiedLinkError notLoaded) {
            // The app takes what is waiting when it starts.
        }
    }
}
