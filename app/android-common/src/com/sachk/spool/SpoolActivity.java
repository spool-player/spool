package com.sachk.spool;

import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.pm.ProviderInfo;
import android.database.Cursor;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.ParcelFileDescriptor;
import android.os.Process;
import android.provider.OpenableColumns;
import java.io.IOException;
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
    // loading. Four strings each: action, address or text, type, "lent" or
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
        if (Intent.ACTION_SEND.equals(action)) {
            // Text beside a shared file is about that file. The file is what
            // was shared, and Spool offers to take links only.
            final CharSequence text
                = intent.hasExtra(Intent.EXTRA_STREAM) ? "" : intent.getCharSequenceExtra(Intent.EXTRA_TEXT);
            if (text != null)
                queueOpenRequest(action, text.toString(), "", false);
            return;
        }
        if (!Intent.ACTION_VIEW.equals(action) || intent.getData() == null)
            return;
        // What an address is made of can read differently once it is written
        // out, and written out is how it is opened.
        final Uri address = Uri.parse(intent.getData().toString());
        final String type = intent.getType();
        final boolean lent = isLent(intent, address);
        if (type != null || !lent) {
            queueOpenRequest(action, address.toString(), type == null ? "" : type, lent);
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
            queueOpenRequest(action, address.toString(), known == null ? "" : known, true);
        }).start();
    }

    // Whether the sender lends the file at this address. The flag alone says
    // little: Android holds the sender to it only for the scheme as written
    // here, and what Spool may read already came from somebody else.
    private boolean isLent(Intent intent, Uri address)
    {
        final int read = Intent.FLAG_GRANT_READ_URI_PERMISSION;
        final String owner = address.getAuthority();
        if ((intent.getFlags() & read) == 0 || owner == null || !owner.equals(intent.getData().getAuthority())
            || !ContentResolver.SCHEME_CONTENT.equals(address.getScheme()))
            return false;
        if (checkUriPermission(address, Process.myPid(), Process.myUid(), read) == PackageManager.PERMISSION_GRANTED)
            return true;
        // Android notes no loan of what every app may read anyway.
        final ProviderInfo provider = getPackageManager().resolveContentProvider(owner, 0);
        return provider != null && provider.exported && provider.readPermission == null
            && (provider.pathPermissions == null || provider.pathPermissions.length == 0);
    }

    // Opens the very address that was lent. Android knows it by its spelling,
    // and Qt spells a document's address its own way before opening it. Answers
    // with the descriptor and the owner's name for the file, or with nothing.
    public static String[] openLent(Context context, String address)
    {
        final ContentResolver resolver = context.getContentResolver();
        final Uri uri = Uri.parse(address);
        String name = "";
        try (Cursor file = resolver.query(uri, new String[] { OpenableColumns.DISPLAY_NAME }, null, null, null)) {
            final int column = file == null ? -1 : file.getColumnIndex(OpenableColumns.DISPLAY_NAME);
            if (column >= 0 && file.moveToFirst() && file.getString(column) != null)
                name = file.getString(column);
        } catch (RuntimeException unnamed) {
            // It may still open.
        }
        try (ParcelFileDescriptor file = resolver.openFileDescriptor(uri, "r")) {
            return file == null ? new String[0] : new String[] { Integer.toString(file.detachFd()), name };
        } catch (IOException | RuntimeException refused) {
            return new String[0];
        }
    }

    private static void queueOpenRequest(String action, String data, String type, boolean lent)
    {
        synchronized (SpoolActivity.class) {
            openRequests.addAll(Arrays.asList(action, data, type, lent ? "lent" : ""));
        }
        try {
            nativeOpenRequested();
        } catch (UnsatisfiedLinkError notLoaded) {
            // The app takes what is waiting when it starts.
        }
    }
}
