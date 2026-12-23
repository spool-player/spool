package com.sachk.spool;

import android.content.Context;
import android.content.Intent;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import java.util.ArrayList;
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

    // Addresses and shared text waiting for the app, which may still be loading.
    private static final List<String> openRequests = new ArrayList<>();

    private static native void nativeOpenRequested();

    public static synchronized String[] takeOpenRequests()
    {
        String[] requests = openRequests.toArray(new String[0]);
        openRequests.clear();
        return requests;
    }

    private static synchronized void queueOpenRequest(String request)
    {
        openRequests.add(request);
    }

    private static void requestOpen(Intent intent)
    {
        CharSequence request = null;
        if (Intent.ACTION_VIEW.equals(intent.getAction()))
            request = intent.getDataString();
        else if (Intent.ACTION_SEND.equals(intent.getAction()))
            request = intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
        if (request == null)
            return;
        queueOpenRequest(request.toString());
        try {
            nativeOpenRequested();
        } catch (UnsatisfiedLinkError notLoaded) {
            // The app takes what is waiting when it starts.
        }
    }
}
