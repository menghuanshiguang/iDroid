// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.app.Activity;
import android.os.Bundle;
import android.view.KeyEvent;
import android.view.WindowInsets;
import android.view.WindowInsetsController;
import android.view.WindowManager;
import android.window.BackEvent;
import android.window.OnBackAnimationCallback;
import android.window.OnBackInvokedDispatcher;

/**
 * The iPhone that runs on this device: boots it (Kernel) and shows its screen, on the whole
 * of this one's, with its sound. The Android volume keys are the phone's volume keys; there
 * is no side button (iOS is set not to lock: tools/fwprep/data.go).
 */
public final class MainActivity extends Activity {
    private PanelLink link;
    private AudioLink sound;
    private VolumeLink volume;          // iOS's volume, and the phone's media volume for it
    private android.media.AudioManager audio;
    private int maxVolume;
    private volatile int volumeFromGuestStep = -1;  // what this app set for the guest
    private volatile long volumeFromGuestAt;
    private PanelView panel;
    private HomeReady homeReady;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if (Setup.needed(this)) {  // a device not set up yet: the guide first
            startActivity(new android.content.Intent(this, SetupActivity.class));
            finish();
            return;
        }
        BatteryLink.start(this);  // the phone's battery, for the iOS running here
        getWindow().addFlags(WindowManager.LayoutParams.FLAG_KEEP_SCREEN_ON);
        // The whole screen, under the system bars (hidden, onWindowFocusChanged) and around
        // a camera cutout, as the phone's own panel goes around its.
        WindowManager.LayoutParams attrs = getWindow().getAttributes();
        attrs.layoutInDisplayCutoutMode = WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        getWindow().setAttributes(attrs);
        if (android.os.Build.VERSION.SDK_INT >= 30) getWindow().setDecorFitsSystemWindows(false);

        audio = getSystemService(android.media.AudioManager.class);
        maxVolume = Math.max(1, audio.getStreamMaxVolume(android.media.AudioManager.STREAM_MUSIC));
        panel = new PanelView(this);
        link = new PanelLink(panel);
        panel.setLink(link);
        homeReady = new HomeReady(this, panel);
        setContentView(panel);
        if (android.os.Build.VERSION.SDK_INT >= 34) followBackGestures();
        else if (android.os.Build.VERSION.SDK_INT >= 33) takeBack();
        if (savedInstanceState == null) Installer.handle(this, getIntent());  // IPA files (InstallActivity)
        UpdateCheck.onLaunch(this);  // a newer release on GitHub: offered in a dialog
    }

    @Override
    protected void onNewIntent(android.content.Intent intent) {
        super.onNewIntent(intent);
        Installer.handle(this, intent);
    }

    /** A back with no gesture to follow: nothing on iOS; with no iOS on the panel, out of the app. */
    private void backWithoutGesture() {
        if (!panel.showsIos()) moveTaskToBack(true);
    }

    /**
     * Android's back gesture from the left edge is iOS's, as it happens: the system tells how
     * the finger moves from the moment it takes the gesture, and the panel's finger moves with
     * it (PanelView.backStart). One from the right edge (iOS has none there) and a back with
     * no gesture (the button, which gets onBackInvoked alone) are backWithoutGesture: nothing,
     * or with no iOS on the panel, out of the app.
     */
    @android.annotation.TargetApi(34)
    private void followBackGestures() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                new OnBackAnimationCallback() {
                    private boolean following;  // a gesture under way, which iOS takes

                    @Override
                    public void onBackStarted(BackEvent e) {
                        // iOS has no back from the right edge: that one ends in backWithoutGesture.
                        following = e.getSwipeEdge() != BackEvent.EDGE_RIGHT && panel.backStart(e.getTouchX(), e.getTouchY());
                    }

                    @Override
                    public void onBackProgressed(BackEvent e) {
                        if (following) panel.backMove(e.getTouchX(), e.getTouchY());
                    }

                    @Override
                    public void onBackCancelled() {
                        if (following) panel.backEnd(false);
                        following = false;
                    }

                    @Override
                    public void onBackInvoked() {
                        boolean wasFollowing = following;
                        following = false;
                        if (wasFollowing) panel.backEnd(true);
                        else backWithoutGesture();
                    }
                });
    }

    /** Android 13: back is a callback, with nothing of the gesture before its end. */
    @android.annotation.TargetApi(33)
    private void takeBack() {
        getOnBackInvokedDispatcher().registerOnBackInvokedCallback(OnBackInvokedDispatcher.PRIORITY_DEFAULT,
                this::backWithoutGesture);
    }

    @Override
    public boolean dispatchKeyEvent(KeyEvent e) {
        // Before Android 13 back is a key (from 13 on, onCreate's callback has it), with nothing
        // of the gesture before its end.
        if (e.getKeyCode() == KeyEvent.KEYCODE_BACK) {
            if (e.getAction() == KeyEvent.ACTION_UP && !e.isCanceled()) backWithoutGesture();
            return true;
        }
        int usage;
        switch (e.getKeyCode()) {
            case KeyEvent.KEYCODE_VOLUME_UP: usage = PanelLink.USAGE_VOLUME_UP; break;
            case KeyEvent.KEYCODE_VOLUME_DOWN: usage = PanelLink.USAGE_VOLUME_DOWN; break;
            default: return super.dispatchKeyEvent(e);
        }
        if (e.getRepeatCount() == 0 && (e.getAction() == KeyEvent.ACTION_DOWN || e.getAction() == KeyEvent.ACTION_UP))
            link.key(usage, e.getAction() == KeyEvent.ACTION_DOWN);
        return true;
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus) {
        super.onWindowFocusChanged(hasFocus);
        if (!hasFocus) return;
        WindowInsetsController c = getWindow().getInsetsController();
        if (c != null) {
            c.hide(WindowInsets.Type.systemBars());
            c.setSystemBarsBehavior(WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        final android.content.Context app = getApplicationContext();
        new Thread(() -> {  // (it looks for a running system over the network first)
            boolean first = Setup.firstBoot(app);  // before the boot: it makes what tells
            Kernel.State state = Kernel.boot(app);
            homeReady.start();  // after the boot: a new one has removed what the last said
            if (state == Kernel.State.FAILED)
                panel.setStatus(app.getString(R.string.status_failed), app.getString(R.string.status_failed_detail));
            else if (first)
                panel.setStatus(app.getString(R.string.status_first_boot), app.getString(R.string.status_first_boot_detail));
        }, "boot").start();
        link.start();
        sound = new AudioLink();
        sound.start();
        volume = new VolumeLink(new java.io.File(getFilesDir(), "volume.sock").getPath(), this::onGuestVolume);
        volume.start();
        polling = true;
        sendPhoneVolume(true);  // the phone's volume now, before the first second passes
        volumeHandler.postDelayed(volumePoll, 1000);
    }

    /**
     * iOS's volume: the phone's media volume follows it, and is the only gain the sound gets
     * (the driver in the guest lets the mix through as it is). The keys go to iOS, so the
     * volume it shows is the one heard.
     */
    private void onGuestVolume(float v) {
        int step = Math.round(v * maxVolume);
        if (step < 0) step = 0;
        if (step > maxVolume) step = maxVolume;
        if (audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC) == step) return;
        audio.setStreamVolume(android.media.AudioManager.STREAM_MUSIC, step, 0);
        // What the phone now has came from the guest: it is what the guest knows, so a later
        // change back to the old step is a change and goes out.
        volumeSent = v;
        // The guard covers the moment the change lands; once the stream shows it, a change
        // from Android is the user's and goes back at the next poll.
        volumeFromGuestStep = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC) == step ? step : -1;
        volumeFromGuestAt = android.os.SystemClock.uptimeMillis();
    }

    private final android.os.Handler volumeHandler = new android.os.Handler(android.os.Looper.getMainLooper());
    private boolean polling;
    private float volumeSent = -1;

    /** The phone's media volume, taken to iOS when it changes. The stream is read a second:
     *  from Android 10 the volume is kept per output device, and no public callback or
     *  setting reports every change (the stream's own callback is a system API). */
    private final Runnable volumePoll = new Runnable() {
        @Override
        public void run() {
            sendPhoneVolume(false);
            if (polling) volumeHandler.postDelayed(this, 1000);
        }
    };

    private void sendPhoneVolume(boolean force) {
        int step = audio.getStreamVolume(android.media.AudioManager.STREAM_MUSIC);
        // Just after a change from the guest, the stream may still read the old value: send
        // nothing then, or the old one would go back and undo the guest's change.
        if (volumeFromGuestStep >= 0 && android.os.SystemClock.uptimeMillis() - volumeFromGuestAt < 1500) {
            // A change from the guest is landing: nothing goes out meanwhile, and a change of
            // the phone's that happened in it goes out once it passes (volumeSent still holds
            // the guest's step, so it reads as a change).
            return;
        }
        volumeFromGuestStep = -1;
        float v = step / (float) maxVolume;
        // Only a change goes out (a link that comes up is told the current value by
        // onConnected): a sample read every second must not undo a change from the guest.
        if (!force && volumeSent >= 0 && Math.abs(v - volumeSent) <= 0.5f / maxVolume) return;
        volumeSent = v;
        VolumeLink l = volume;
        if (l != null) l.set(v);
    }

    @Override
    protected void onStop() {
        polling = false;
        volumeHandler.removeCallbacks(volumePoll);
        if (volume != null) volume.stop();
        sound.stop();
        link.stop();
        homeReady.stop();
        link = new PanelLink(panel);
        panel.setLink(link);
        super.onStop();
    }
}
