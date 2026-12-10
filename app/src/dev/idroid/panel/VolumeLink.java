// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import java.io.DataInputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.InetSocketAddress;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.concurrent.LinkedBlockingQueue;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicReference;

/**
 * The speaker's volume, between the driver in the guest and this app (ikernel's volume link,
 * on the panel's port + 2): 8-byte records, u32 'IDVL' and f32, 0..1. One comes in when iOS's
 * volume changes; one goes out when the phone's own media volume changes. The app sets the
 * phone's media volume to the guest's, so the sound heard is the volume iOS shows.
 */
final class VolumeLink {
    static final int PORT = PanelLink.PORT + 2;
    private static final int MAGIC = 0x4C564449;  // 'IDVL'

    interface Listener {
        /** iOS's volume, 0..1. */
        void onVolume(float volume);
    }

    private final Listener listener;
    private final LinkedBlockingQueue<Float> outgoing = new LinkedBlockingQueue<>();
    private final AtomicReference<Float> latest = new AtomicReference<>();
    private volatile boolean running = true;
    private volatile Socket socket;
    private Thread thread;

    VolumeLink(Listener listener) {
        this.listener = listener;
    }

    void start() {
        thread = new Thread(this::run, "volume-link");
        thread.start();
    }

    void stop() {
        running = false;
        Socket s = socket;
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
            try (Socket s = new Socket()) {
                s.connect(new InetSocketAddress("127.0.0.1", PORT), 500);
                s.setTcpNoDelay(true);
                socket = s;
                Float first = latest.get();
                if (first != null) outgoing.offer(first);  // the phone's volume, to a new link
                Thread writer = new Thread(() -> write(s), "volume-link-out");
                writer.start();
                DataInputStream in = new DataInputStream(s.getInputStream());
                while (running) {
                    in.readFully(record);
                    ByteBuffer b = ByteBuffer.wrap(record).order(ByteOrder.LITTLE_ENDIAN);
                    if (b.getInt() == MAGIC) listener.onVolume(b.getFloat());
                }
            } catch (IOException e) {
                // Not up yet, or gone: try again.
            } finally {
                socket = null;
            }
            try {
                Thread.sleep(500);
            } catch (InterruptedException e) {
                return;
            }
        }
    }

    private void write(Socket s) {
        try {
            OutputStream out = s.getOutputStream();
            while (running && socket == s) {
                Float v = outgoing.poll(200, TimeUnit.MILLISECONDS);
                if (v == null) continue;
                ByteBuffer b = ByteBuffer.allocate(8).order(ByteOrder.LITTLE_ENDIAN);
                b.putInt(MAGIC).putFloat(v);
                out.write(b.array());
                out.flush();
            }
        } catch (IOException | InterruptedException e) {
            // The reader notices and reconnects.
        }
    }
}
