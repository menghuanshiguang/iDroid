// SPDX-License-Identifier: GPL-3.0-or-later

package dev.idroid.panel;

import android.content.Context;
import android.system.ErrnoException;
import android.system.Os;
import android.util.Log;

import java.io.File;
import java.io.IOException;
import java.net.InetSocketAddress;
import java.net.Socket;

/**
 * iOS on this device: ikernel (the native library libikernel.so of this package, an
 * executable) running the firmware in the app's data directory, launchd first. Its
 * processes are children of the app's process and share its identity and sandbox. So is
 * the GPU's host (Gpu), started before them where the device has a GPU for it.
 */
final class Kernel {
    private static final String TAG = "iDroid";
    private static Process process;  // the first ikernel process (launchd), if this app process started it

    enum State { NO_FIRMWARE, RUNNING, FAILED }

    private Kernel() { }

    static File home(Context c) {
        return c.getFilesDir();
    }

    /** Is the firmware's root file system in place (scripts/demo.sh puts it there)? */
    static boolean hasFirmware(Context c) {
        return new File(home(c), "root/sbin/launchd").exists();
    }

    /** Boots iOS unless it is running already (from this or an earlier app process). */
    static synchronized State boot(Context c) {
        if (!hasFirmware(c)) return State.NO_FIRMWARE;
        if (process != null && process.isAlive()) return State.RUNNING;
        // What an earlier app process left goes first: it may still be ending with the panel's
        // listening socket in it (ikernel runs inside that process), and its guest processes
        // inherit the socket. A probe that connects to either would take an ending boot for a
        // running panel, and skip the boot (a black screen when the app is opened again at
        // once after it is closed).
        killAll();
        if (panelAnswers()) return State.RUNNING;
        File home = home(c);
        HomeReady.forget(c);  // the new system says again when its Home Screen is up
        String ikernel = c.getApplicationInfo().nativeLibraryDir + "/libikernel.so";
        java.util.List<String> cmd = new java.util.ArrayList<>();
        cmd.add(ikernel);
        cmd.add("--root");
        cmd.add(new File(home, "root").getPath());
        cmd.add("--battery-socket");
        cmd.add(BatteryLink.socketPath(c).getPath());
        GuestFiles.install(c, new File(home, "root"));  // the speaker's driver, the app installer, an 8-bit framebuffer
        cmd.addAll(Gpu.start(c, home));  // hardware rendering, where the GPU's host starts
        cmd.addAll(lines(new File(home, "ikernel.args")));
        java.util.List<String> program = lines(new File(home, "ikernel.run"));
        if (program.isEmpty()) cmd.add("/sbin/launchd"); else cmd.addAll(program);
        try {
            process = new ProcessBuilder(cmd)
                    .directory(home)
                    .redirectErrorStream(true)
                    .redirectOutput(new File(home, "ikernel.log"))
                    .start();
            Log.i(TAG, "booted: " + ikernel);
            return State.RUNNING;
        } catch (IOException e) {
            Log.e(TAG, "cannot start ikernel", e);
            return State.FAILED;
        }
    }

    /**
     * For debugging, two files beside the root, absent normally, one argument per line:
     * ikernel.args, options for ikernel (tracing and the like), and ikernel.run, a guest
     * program and its arguments to run instead of launchd (a test, in the app's sandbox).
     * (A third, gpu-host.args, is the GPU's host's: Gpu.)
     */
    static java.util.List<String> lines(File f) {
        java.util.List<String> args = new java.util.ArrayList<>();
        if (!f.exists()) return args;
        try (java.io.BufferedReader r = new java.io.BufferedReader(new java.io.FileReader(f))) {
            for (String line; (line = r.readLine()) != null; )
                if (!line.trim().isEmpty()) args.add(line.trim());
        } catch (IOException e) {
            Log.w(TAG, "cannot read " + f, e);
        }
        return args;
    }

    /** Powers the phone off: ends every guest process. */
    static synchronized void shutdown() {
        killAll();
        process = null;
    }

    /**
     * Whether a panel answers at the port. A panel says its power state as soon as it is
     * connected (kernel/hostlink.cpp); a socket that accepts and stays silent is not one.
     */
    private static boolean panelAnswers() {
        try (Socket s = new Socket()) {
            s.connect(new InetSocketAddress("127.0.0.1", PanelLink.PORT), 300);
            s.setSoTimeout(300);
            byte[] h = new byte[16];
            new java.io.DataInputStream(s.getInputStream()).readFully(h);
            int magic = java.nio.ByteBuffer.wrap(h).order(java.nio.ByteOrder.LITTLE_ENDIAN).getInt();
            return magic == 0x57504449  /* 'IDPW' */ || magic == 0x42464449  /* 'IDFB' */;
        } catch (IOException e) {
            return false;
        }
    }

    /** A process's name as the kernel has it (/proc/PID/cmdline, up to its first NUL). */
    private static String cmdline(int pid) {
        try (java.io.FileInputStream in = new java.io.FileInputStream("/proc/" + pid + "/cmdline")) {
            byte[] b = new byte[256];
            int n = in.read(b);
            int end = 0;
            while (end < n && b[end] != 0) ++end;
            return end > 0 ? new String(b, 0, end, "UTF-8") : "";
        } catch (IOException e) {
            return "";
        }
    }

    /**
     * Every guest process is an ikernel process of this app (others are not visible in
     * /proc); the GPU's host and its helpers go with them.
     */
    /**
     * Ends what a boot left: iOS's processes at once, then the GPU's host with SIGTERM, which it
     * takes as a quiesce, writing its pipeline cache, so the next boot does not compile again what
     * this one did (seconds of stalls on a driver whose creates are slow). A host that has not
     * ended in HOST_EXIT_MS is killed. Not on the main thread: boot's callers run it on their own.
     */
    private static void killAll() {
        File[] entries = new File("/proc").listFiles();
        if (entries == null) return;
        int self = android.os.Process.myPid();
        String selfName = cmdline(self);
        java.util.List<Integer> guests = new java.util.ArrayList<>();
        java.util.List<Integer> hosts = new java.util.ArrayList<>();
        for (File e : entries) {
            int pid;
            try {
                pid = Integer.parseInt(e.getName());
            } catch (NumberFormatException x) {
                continue;
            }
            if (pid == self) continue;
            // Another process of this app: the one an earlier boot ran in, still ending, with
            // the panel's listening socket in it.
            if (!selfName.isEmpty() && selfName.equals(cmdline(pid))) {
                guests.add(pid);
                android.os.Process.killProcess(pid);
                continue;
            }
            try {
                String exe = Os.readlink("/proc/" + pid + "/exe");
                if (exe.endsWith("/libikernel.so")) {
                    guests.add(pid);
                    android.os.Process.killProcess(pid);
                } else if (exe.endsWith("/" + Gpu.HOST)) {
                    hosts.add(pid);
                } else {
                    for (String program : Gpu.PROGRAMS)
                        if (exe.endsWith("/" + program)) android.os.Process.killProcess(pid);
                }
            } catch (ErrnoException x) {
                // not ours, or gone
            }
        }
        // They are gone quickly, and until they are they hold the panel's port.
        long guestDeadline = android.os.SystemClock.uptimeMillis() + GUEST_EXIT_MS;
        for (int pid : guests) {
            while (new File("/proc/" + pid).exists() && android.os.SystemClock.uptimeMillis() < guestDeadline) {
                try {
                    Thread.sleep(10);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
        }
        for (int pid : hosts) {
            try {
                Os.kill(pid, android.system.OsConstants.SIGTERM);
            } catch (ErrnoException x) {
                // gone
            }
        }
        long deadline = android.os.SystemClock.uptimeMillis() + HOST_EXIT_MS;
        for (int pid : hosts) {
            while (new File("/proc/" + pid).exists() && android.os.SystemClock.uptimeMillis() < deadline) {
                try {
                    Thread.sleep(50);
                } catch (InterruptedException x) {
                    Thread.currentThread().interrupt();
                    break;
                }
            }
            if (new File("/proc/" + pid).exists()) android.os.Process.killProcess(pid);
        }
    }

    /**
     * How long the GPU's host may take to write its caches and end (killAll): past its own quiesce
     * deadline (2.5 s, gpu-host.cpp's exit_on_sigterm), so that a quiesce that takes its whole
     * time still reaches the last write.
     */
    private static final long HOST_EXIT_MS = 3000;

    /** How long an ended boot's processes may take to be gone (killAll). */
    private static final long GUEST_EXIT_MS = 1500;
}
