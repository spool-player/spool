package com.sachk.spool;

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioAttributes;
import android.media.AudioFocusRequest;
import android.media.AudioManager;
import android.os.Build;
import android.os.Handler;
import android.os.Looper;

// Owned on the Android main thread, by either the music service or a visible film.
final class PlaybackAudioFocus extends BroadcastReceiver {
    private final Context context;
    private final AudioManager audio;
    private final AudioFocusRequest request;
    private final AudioManager.OnAudioFocusChangeListener listener;
    private boolean listening;

    PlaybackAudioFocus(Context context, AudioAttributes attributes, boolean pauseWhenDucked,
        AudioManager.OnAudioFocusChangeListener listener)
    {
        this.context = context.getApplicationContext();
        this.listener = listener;
        audio = context.getSystemService(AudioManager.class);
        request = new AudioFocusRequest.Builder(AudioManager.AUDIOFOCUS_GAIN)
                      .setAudioAttributes(attributes)
                      .setWillPauseWhenDucked(pauseWhenDucked)
                      .setOnAudioFocusChangeListener(
                          change
                          -> {
                              if (listening)
                                  listener.onAudioFocusChange(change);
                          },
                          new Handler(Looper.getMainLooper()))
                      .build();
    }

    boolean acquire()
    {
        if (audio.requestAudioFocus(request) != AudioManager.AUDIOFOCUS_REQUEST_GRANTED)
            return false;
        watchRoute();
        return true;
    }

    void watchRoute()
    {
        if (listening)
            return;
        IntentFilter noisy = new IntentFilter(AudioManager.ACTION_AUDIO_BECOMING_NOISY);
        if (Build.VERSION.SDK_INT >= 33)
            context.registerReceiver(this, noisy, Context.RECEIVER_NOT_EXPORTED);
        else
            context.registerReceiver(this, noisy);
        listening = true;
    }

    @Override public void onReceive(Context context, Intent intent)
    {
        // Losing the route also cancels a pending resume after a call.
        if (listening && AudioManager.ACTION_AUDIO_BECOMING_NOISY.equals(intent.getAction()))
            listener.onAudioFocusChange(AudioManager.AUDIOFOCUS_LOSS);
    }

    void abandon()
    {
        if (!listening)
            return;
        listening = false;
        context.unregisterReceiver(this);
        audio.abandonAudioFocusRequest(request);
    }
}
