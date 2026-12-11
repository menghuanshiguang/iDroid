// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.net.LocalSocket;
import android.net.LocalSocketAddress;

import java.io.DataInputStream;
import java.io.IOException;

/**
 * The speaker's volume, from the driver in the guest: 8-byte records, u32 'IDVL' and f32,
 * 0..1, one when iOS's volume changes (ikernel's volume link, a socket in this app's files
 * directory). The app sets the phone's media volume to it, so the sound heard is the volume
 * iOS shows — the keys go to iOS, so its HUD is the one that appears.
 */
final class VolumeLink {
    private static final int MAGIC = 0x4C564449;  // 'IDVL'

    interface Listener {
        /** iOS's volume, 0..1. */
        void onVolume(float volume);
    }

    private final String path;  // ikernel's socket, in this app's files directory
    private final Listener listener;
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

    private void run() {
        byte[] record = new byte[8];
        while (running) {
            LocalSocket s = new LocalSocket();
            try {
                s.connect(new LocalSocketAddress(path, LocalSocketAddress.Namespace.FILESYSTEM));
                socket = s;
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
}
