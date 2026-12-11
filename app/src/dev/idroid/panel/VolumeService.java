// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.Service;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.media.AudioDeviceCallback;
import android.media.AudioDeviceInfo;
import android.media.AudioManager;
import android.os.Handler;
import android.os.IBinder;
import android.os.Looper;
import android.os.SystemClock;

import java.io.File;

/**
 * The speaker's volume, for as long as iOS runs: iOS's to the phone's media stream, and the
 * phone's to iOS (ikernel's volume link). A foreground service, because a cached process is
 * frozen — its poll does not run, and Android can defer the volume broadcast until the app is
 * active again — while the guest keeps playing in the background, and the two volumes are
 * meant to stay the same.
 */
public final class VolumeService extends Service {
    private static final String CHANNEL = "volume";
    private static final int NOTIFICATION = 1;
    private static final String VOLUME_CHANGED = "android.media.VOLUME_CHANGED_ACTION";
    private static final String EXTRA_STREAM_TYPE = "android.media.EXTRA_VOLUME_STREAM_TYPE";
    /** The activity came to the front, or went behind: the phone's volume is iOS's only there. */
    static final String ACTION_VISIBLE = "dev.idroid.panel.volume.VISIBLE";
    static final String ACTION_HIDDEN = "dev.idroid.panel.volume.HIDDEN";

    private AudioManager audio;
    private int max;
    private VolumeLink link;
    private float guestVolume = -1;  // iOS's, the last said
    private float sentVolume = -1;   // what the phone last told iOS
    private volatile long guestAt;   // when iOS's last came
    private volatile long sentAt;    // when the phone's last went
    private volatile boolean visible;  // iDroid in front: iOS's volume is the phone's
    private final Handler handler = new Handler(Looper.getMainLooper());

    /** The phone's own volume, to iOS: only a change, and not while iOS's is landing. */
    private final Runnable poll = new Runnable() {
        @Override
        public void run() {
            sendPhoneVolume();
            handler.postDelayed(this, 1000);
        }
    };

    /** An output came or went: the new one may have a step of its own, so the latest word —
     *  the phone's if it moved last, iOS's otherwise — is applied again. */
    private final AudioDeviceCallback devices = new AudioDeviceCallback() {
        @Override public void onAudioDevicesAdded(AudioDeviceInfo[] added) { afterRouteChange(); }
        @Override public void onAudioDevicesRemoved(AudioDeviceInfo[] removed) { afterRouteChange(); }
    };

    private void afterRouteChange() {
        if (sentAt > guestAt) {
            sentVolume = -1;  // the phone's level is the latest: it goes out again
            sendPhoneVolume();
        } else {
            applyGuestVolume();
        }
    }

    /** A change made while this app is not in front: the broadcast brings the process back. */
    private final BroadcastReceiver receiver = new BroadcastReceiver() {
        @Override
        public void onReceive(Context c, Intent i) {
            if (i.getIntExtra(EXTRA_STREAM_TYPE, -1) != AudioManager.STREAM_MUSIC) return;
            sendPhoneVolume();
        }
    };

    @Override
    public void onCreate() {
        super.onCreate();
        audio = getSystemService(AudioManager.class);
        max = Math.max(1, audio.getStreamMaxVolume(AudioManager.STREAM_MUSIC));
        NotificationManager nm = getSystemService(NotificationManager.class);
        if (nm.getNotificationChannel(CHANNEL) == null) {
            nm.createNotificationChannel(
                    new NotificationChannel(CHANNEL, getString(R.string.volume_service), NotificationManager.IMPORTANCE_MIN));
        }
        startForeground(NOTIFICATION, new Notification.Builder(this, CHANNEL)
                .setSmallIcon(android.R.drawable.ic_lock_silent_mode)
                .setContentTitle(getString(R.string.volume_service))
                .setOngoing(true)
                .build());
        link = new VolumeLink(new File(getFilesDir(), "volume.sock").getPath(), this::onGuestVolume);
        link.start();
        audio.registerAudioDeviceCallback(devices, handler);
        registerReceiver(receiver, new IntentFilter(VOLUME_CHANGED));
        handler.postDelayed(poll, 1000);
    }

    @Override
    public void onDestroy() {
        handler.removeCallbacks(poll);
        try { unregisterReceiver(receiver); } catch (IllegalArgumentException ignored) { }
        audio.unregisterAudioDeviceCallback(devices);
        if (link != null) link.stop();
        super.onDestroy();
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int startId) {
        if (intent == null) {
            // A sticky restart: no one said where the panel is; it is not this service's to
            // assume it is in front.
            visible = false;
            return START_STICKY;
        }
        if (ACTION_HIDDEN.equals(intent.getAction())) {
            visible = false;  // another app's volume is its own from here
        } else {
            visible = true;
            // The phone's volume as it is now is the latest the user set (perhaps while this
            // app was not running): it goes to iOS, rather than iOS's older one coming back.
            sentVolume = -1;
            sendPhoneVolume();
        }
        return START_STICKY;
    }

    @Override
    public IBinder onBind(Intent intent) {
        return null;
    }

    /** iOS's volume: the phone's media volume follows it. */
    private void onGuestVolume(float v) {
        guestVolume = v;
        guestAt = SystemClock.uptimeMillis();
        sentVolume = v;  // what the phone has now came from iOS
        applyGuestVolume();
    }

    /** iOS's volume on the media stream, applied again as the output changes. */
    private void applyGuestVolume() {
        if (!visible) return;  // another Android app plays: its volume is not ours to change
        float v = guestVolume;
        if (v < 0) return;
        int step = Math.round(v * max);
        if (step < 0) step = 0;
        if (step > max) step = max;
        if (audio.getStreamVolume(AudioManager.STREAM_MUSIC) != step)
            audio.setStreamVolume(AudioManager.STREAM_MUSIC, step, 0);
    }

    /** The phone's, to iOS: a change, and not one that arrived from iOS a moment ago. */
    private void sendPhoneVolume() {
        float v = audio.getStreamVolume(AudioManager.STREAM_MUSIC) / (float) max;
        boolean landing = SystemClock.uptimeMillis() - guestAt < 1500;
        if (landing) return;
        if (sentVolume >= 0 && Math.abs(v - sentVolume) <= 0.5f / max) return;
        sentVolume = v;
        sentAt = SystemClock.uptimeMillis();
        if (link != null) link.set(v);
    }
}
