// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * The speaker's volume, between the driver in the guest and this app (ikernel's volume link,
 * a Unix socket in this app's files directory): 8-byte records, u32 'IDVL' and f32, 0..1. One comes in when iOS's
 * volume changes; one goes out when the phone's own media volume changes. The app sets the
 * phone's media volume to the guest's, so the sound heard is the volume iOS shows.
 */
final class VolumeLink {
    private static final int MAGIC = 0x4C564449;  // 'IDVL'

    interface Listener {
        /** iOS's volume, 0..1. */
        void onVolume(float volume);

        /** A link came up: the phone's volume can go to it now. */
        default void onConnected() { }
    }

    private final String path;  // ikernel's socket, in this app's files directory
    private final Listener listener;
    private final LinkedBlockingQueue<Float> outgoing = new LinkedBlockingQueue<>();
    private final AtomicReference<Float> latest = new AtomicReference<>();
    private volatile boolean running = true;
    private volatile LocalSocket socket;
    private Thread thread;

    VolumeLink(String socketPath, Listener listener) {
        this.path = socketPath;
        this.listener = listener;
    }

    void start() {
        thread = new Thread(this::run, "volume-link");
        thread.start();
    }

    void stop() {
        running = false;
        LocalSocket s = socket;
        if (s != null) {
            try { s.close(); } catch (IOException ignored) { }
        }
        thread.interrupt();
    }

    /** The phone's media volume, 0..1: taken to the guest (and sent as soon as it is up). */
    void set(float volume) {
        latest.set(volume);
        outgoing.offer(volume);
    }

    private void run() {
        byte[] record = new byte[8];
        while (running) {
            LocalSocket s = new LocalSocket();
            try {
                s.connect(new LocalSocketAddress(path, LocalSocketAddress.Namespace.FILESYSTEM));
                socket = s;
                listener.onConnected();
                Thread writer = new Thread(() -> write(s), "volume-link-out");
                writer.start();
                DataInputStream in = new DataInputStream(s.getInputStream());
                while (running) {
                    in.readFully(record);
                    java.nio.ByteBuffer b = java.nio.ByteBuffer.wrap(record).order(java.nio.ByteOrder.LITTLE_ENDIAN);
                    if (b.getInt() == MAGIC) listener.onVolume(b.getFloat());
                }
            } catch (IOException e) {
                // Not up yet, or gone: try again.
            } finally {
                socket = null;
                try { s.close(); } catch (IOException ignored) { }
            }
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private void write(LocalSocket s) {
        try {
            OutputStream out = s.getOutputStream();
            while (running && socket == s) {
                // The latest is sent by the app's poll, not replayed here: a value kept from
                // before a reconnect can be older than the one the phone has now.
                Float v = outgoing.poll(200, TimeUnit.MILLISECONDS);
                if (v == null) continue;
                java.nio.ByteBuffer b = java.nio.ByteBuffer.allocate(8).order(java.nio.ByteOrder.LITTLE_ENDIAN);
                b.putInt(MAGIC).putFloat(v);
                out.write(b.array());
                out.flush();
            }
        } catch (IOException | InterruptedException e) {
            // The reader notices and reconnects.
        }
    }
}
