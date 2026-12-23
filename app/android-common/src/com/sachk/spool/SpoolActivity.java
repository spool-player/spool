package com.sachk.spool;

import android.app.UiModeManager;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.media.AudioAttributes;
import android.media.AudioDeviceInfo;
import android.media.AudioFormat;
import android.media.AudioManager;
import android.os.Build;
import android.os.Bundle;
import android.provider.Settings;
import android.view.HapticFeedbackConstants;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.VelocityTracker;
import android.view.WindowManager;
import android.window.OnBackInvokedCallback;
import android.window.OnBackInvokedDispatcher;
import java.util.List;
import org.qtproject.qt.android.bindings.QtActivity;

/**
 * The activity exists to take the launch screen's exit into our own hands, and
 * for the few things only an activity can ask of a handset.
 *
 * From Android 12 the platform animates its launch frame away while the
 * activity's window comes up behind it. Both frames here are the same picture,
 * so that animation cross-fades an image with itself: two half-transparent
 * copies never add back to one, and the mark visibly dims and returns. There is
 * nothing to reveal, so there is nothing to animate -- removing the platform's
 * frame the moment it offers hands over on a single frame instead.
 */
public class SpoolActivity extends QtActivity {
    private static VelocityTracker touchTracker;
    private static volatile float[] liftedTouch = { 0, 0 };

    /** Pixels per second, across and down, at which the last finger lifted. */
    public static float[] liftedTouchVelocity()
    {
        return liftedTouch;
    }

    /** Qt is told of one move a frame; here is where the finger really went. */
    @Override public boolean dispatchTouchEvent(MotionEvent event)
    {
        if (touchTracker == null)
            touchTracker = VelocityTracker.obtain();
        if (event.getActionMasked() == MotionEvent.ACTION_DOWN)
            touchTracker.clear();
        touchTracker.addMovement(event);
        if (event.getActionMasked() == MotionEvent.ACTION_UP) {
            touchTracker.computeCurrentVelocity(1000);
            liftedTouch = new float[] { touchTracker.getXVelocity(), touchTracker.getYVelocity() };
        }
        return super.dispatchTouchEvent(event);
    }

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

    @Override public void onCreate(Bundle savedInstanceState)
    {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.S) {
            // Registered before the base class starts anything, so the platform
            // never gets as far as playing its own exit.
            getSplashScreen().setOnExitAnimationListener(view -> view.remove());
        }
        super.onCreate(savedInstanceState);
    }

    /** The way back into the app that belongs to this kind of device. */
    static Intent launchIntent(Context context)
    {
        PackageManager packages = context.getPackageManager();
        UiModeManager modes = context.getSystemService(UiModeManager.class);
        boolean television = packages.hasSystemFeature(PackageManager.FEATURE_LEANBACK)
            || (modes != null && modes.getCurrentModeType() == Configuration.UI_MODE_TYPE_TELEVISION);
        Intent launch = television ? packages.getLeanbackLaunchIntentForPackage(context.getPackageName()) : null;
        return launch != null ? launch : packages.getLaunchIntentForPackage(context.getPackageName());
    }

    // Qt keeps a Back callback registered for as long as the activity is up,
    // and while there is one the system cannot show where Back leads. Where it
    // leads out of the app, Qt's is taken away and the system does it all: the
    // preview of the home screen under the finger, and the leaving.
    private OnBackInvokedCallback qtBack;
    private boolean takingQtBack;
    private boolean backLeavesApp;

    @Override public OnBackInvokedDispatcher getOnBackInvokedDispatcher()
    {
        OnBackInvokedDispatcher system = super.getOnBackInvokedDispatcher();
        if (!takingQtBack)
            return system;
        return new OnBackInvokedDispatcher() {
            @Override public void registerOnBackInvokedCallback(int priority, OnBackInvokedCallback callback)
            {
                qtBack = callback;
            }

            @Override public void unregisterOnBackInvokedCallback(OnBackInvokedCallback callback)
            {
                system.unregisterOnBackInvokedCallback(callback);
            }
        };
    }

    @Override protected void onResume()
    {
        takingQtBack = Build.VERSION.SDK_INT >= 33;
        super.onResume();
        takingQtBack = false;
        applyBack();
    }

    private void applyBack()
    {
        if (Build.VERSION.SDK_INT < 33 || qtBack == null)
            return;
        OnBackInvokedDispatcher system = super.getOnBackInvokedDispatcher();
        system.unregisterOnBackInvokedCallback(qtBack);
        if (!backLeavesApp)
            system.registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT, qtBack);
    }

    public void setBackLeavesApp(boolean leaves)
    {
        runOnUiThread(() -> {
            backLeavesApp = leaves;
            applyBack();
        });
    }

    // Back from a navigation button or a keyboard is a key as well. Once the
    // system has answered it through the callback it passes the key on anyway,
    // marked as cancelled, which Qt does not read: one Back would close two
    // things. So the press waits for its release to say which it was.
    private KeyEvent heldBack;

    protected boolean backMayBeAnswered()
    {
        return true;
    }

    @Override public boolean dispatchKeyEvent(KeyEvent event)
    {
        if (event.getKeyCode() != KeyEvent.KEYCODE_BACK || !backMayBeAnswered())
            return super.dispatchKeyEvent(event);
        if (event.getAction() == KeyEvent.ACTION_DOWN) {
            if (event.getRepeatCount() == 0)
                heldBack = new KeyEvent(event);
            return true;
        }
        KeyEvent press = heldBack;
        heldBack = null;
        if (!event.isCanceled() && press != null) {
            super.dispatchKeyEvent(press);
            super.dispatchKeyEvent(event);
        }
        return true;
    }

    // The system keeps an app that was opened from the home screen and finishes
    // one that was not, such as from the installer. Music and the viewer's
    // place should outlast Back either way.
    @Override public void finishAfterTransition()
    {
        if (!backLeavesApp || !moveTaskToBack(true))
            super.finishAfterTransition();
    }

    public void hapticLongPress()
    {
        runOnUiThread(() -> getWindow().getDecorView().performHapticFeedback(HapticFeedbackConstants.LONG_PRESS));
    }

    public float screenBrightness()
    {
        float own = getWindow().getAttributes().screenBrightness;
        if (own >= 0)
            return own;
        // What the slider in the shade says, close enough to start a drag from.
        return Settings.System.getInt(getContentResolver(), Settings.System.SCREEN_BRIGHTNESS, 128) / 255f;
    }

    public void setScreenBrightness(float level)
    {
        runOnUiThread(() -> {
            WindowManager.LayoutParams attributes = getWindow().getAttributes();
            // Zero is a black panel on some handsets.
            attributes.screenBrightness = level < 0 ? WindowManager.LayoutParams.BRIGHTNESS_OVERRIDE_NONE
                                                    : Math.max(0.01f, Math.min(1f, level));
            getWindow().setAttributes(attributes);
        });
    }

    public float mediaVolume()
    {
        AudioManager manager = getSystemService(AudioManager.class);
        int loudest = manager == null ? 0 : manager.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
        return loudest > 0 ? manager.getStreamVolume(AudioManager.STREAM_MUSIC) / (float)loudest : 0;
    }

    public void setMediaVolume(float level)
    {
        AudioManager manager = getSystemService(AudioManager.class);
        if (manager == null || manager.isVolumeFixed())
            return;
        int loudest = manager.getStreamMaxVolume(AudioManager.STREAM_MUSIC);
        int step = Math.round(Math.max(0f, Math.min(1f, level)) * loudest);
        if (step == manager.getStreamVolume(AudioManager.STREAM_MUSIC))
            return;
        try {
            manager.setStreamVolume(AudioManager.STREAM_MUSIC, step, 0);
        } catch (SecurityException doNotDisturb) {
            // Do Not Disturb may forbid it; the picture's own feedback stays.
        }
    }
}
