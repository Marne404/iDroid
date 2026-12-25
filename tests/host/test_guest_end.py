# SPDX-License-Identifier: GPL-3.0-or-later
"""Let real child processes end under Kernel's end watchers and look at who is told of what."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]
PANEL = ROOT / "app/src/dev/idroid/panel"


def block(source, signature):
    start = source.index(signature)
    end = source.index("{", start) + 1
    depth = 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]


REAL = [
    "interface EndListener ",
    "enum End ",
    "static End takeEnd(",
    "private static void watchEnd(",
    "private static synchronized boolean guestEnded(",
    "private static synchronized void guestFailed(",
    "private static void watchReattached(",
]

STUBS = {
    "android/content/Context.java": "package android.content; public class Context {}",
    "android/util/Log.java": """package android.util;
        public class Log {
            public static int i(String t, String m) { return 0; }
            public static int w(String t, String m) { return 0; }
        }""",
    "android/os/SystemClock.java": """package android.os;
        public class SystemClock {
            public static long elapsedRealtime() { return System.nanoTime() / 1000000; }
            public static void sleep(long ms) {
                try { Thread.sleep(Math.min(ms, 5)); } catch (InterruptedException e) { throw new AssertionError(e); }
            }
        }""",
    "dev/idroid/panel/Stubs.java": """package dev.idroid.panel;
        import android.content.Context;
        class BackgroundService { static volatile boolean running; static void stop() { running = false; } }
        class WifiLink { static void stop() {} }
        class NativeStopwatch { static void stop() {} }
        class HomeReady { static volatile boolean marker; static boolean isSince(Context c, long ms) { return marker; } }
        enum Device { PHONE, WATCH; static Device now = PHONE; static Device current(Context c) { return now; } }""",
}

KERNEL = r"""package dev.idroid.panel;
import android.content.Context;
import android.util.Log;
import java.io.File;
import java.nio.file.Files;
import java.util.List;

final class Kernel {
    static final String TAG = "test";
    static final int HALT_STATUS = 'H', RESTART_STATUS = 'R';
    static Process process;
    static volatile int generation;
    static final Object bootLock = new Object(), exitLock = new Object();
    static int analyzedBoot, phantomKilledBoot;
    static volatile BootStats stats;
    static volatile EndListener onEnd;

    // What the watchers do to the system, in order.
    static final List<String> did = java.util.Collections.synchronizedList(new java.util.ArrayList<>());
    static volatile boolean phantomKill, launchd;
    static volatile Runnable meanwhile;
    static void closeVideo() {}
    static void shutdown(Context c) { did.add("shutdown"); BackgroundService.stop(); process = null; }
    static void restart(Context c) { synchronized (bootLock) { ++generation; } shutdown(c); awaitPanelGone(c); }
    static void awaitPanelGone(Context c) { did.add("await"); }
    static void boot(Context c) { did.add("boot"); }
    static void killAll(boolean others, boolean watch) { did.add("kill " + others + " " + watch); }
    static String why(Context c) { return "why"; }
    static boolean inspectUnexpectedExit(Context c, Process p, int boot, int status) {
        if (meanwhile != null) meanwhile.run();
        return phantomKill;
    }
    static boolean panelAnswers(Context c) { throw new AssertionError("launchd is known"); }
    static long[] findInitialIkernelIdentity(Context c) { return new long[]{42, 7}; }
    static boolean initialIkernelAlive(int pid, long start) { return launchd; }

    __REAL__

    static void check(boolean ok, String what) { if (!ok) throw new AssertionError(what + ": " + did); }

    static Process start(String script) throws Exception {
        synchronized (Kernel.class) {
            did.clear();
            BackgroundService.running = true;
            HomeReady.marker = phantomKill = false;
            meanwhile = null;
            stats = new BootStats(1, 0);
            return process = new ProcessBuilder("/bin/sh", "-c", "read line; " + script).start();
        }
    }

    static void end(Process p) throws Exception { p.getOutputStream().write('\n'); p.getOutputStream().close(); }

    // Every watcher publishes that it looked at its boot; what follows needs the class's lock.
    static void settled(int boot) throws Exception {
        synchronized (exitLock) {
            long until = System.nanoTime() + 5_000_000_000L;
            while (analyzedBoot < boot) {
                check(System.nanoTime() < until, "no watcher for boot " + boot);
                exitLock.wait(100);
            }
        }
        for (Thread t : Thread.getAllStackTraces().keySet()) if (t.getName().startsWith("ikernel-")) t.join(5000);
    }

    /** A boot whose first process ends with `script`, after `between` ran beside it. */
    static void run(File marker, String script, Runnable between, String... expected) throws Exception {
        Process p = start(script);
        int boot;
        synchronized (bootLock) { boot = ++generation; }
        watchEnd(new Context(), p, marker, boot);
        between.run();
        end(p);
        settled(boot);
        check(did.equals(java.util.Arrays.asList(expected)), script + ", expected " + java.util.Arrays.asList(expected));
    }

    static void reattached(File marker, Runnable between, String... expected) throws Exception {
        synchronized (Kernel.class) {
            did.clear();
            BackgroundService.running = launchd = true;
            process = null;
            stats = null;
        }
        int boot;
        synchronized (bootLock) { boot = ++generation; }
        watchReattached(new Context(), marker, boot);
        between.run();
        launchd = false;
        for (Thread t : Thread.getAllStackTraces().keySet()) if (t.getName().startsWith("ikernel-")) t.join(5000);
        check(did.equals(java.util.Arrays.asList(expected)), "reattached, expected " + java.util.Arrays.asList(expected));
    }

    static void mark(File marker, String word) {
        try {
            Files.write(marker.toPath(), word.getBytes("US-ASCII"));
        } catch (java.io.IOException e) {
            throw new AssertionError(e);
        }
    }

    public static void main(String[] args) throws Exception {
        File marker = new File(args[0], "ikernel.reboot");
        Runnable nothing = () -> {};
        EndListener activity = new EndListener() {
            @Override public void onEnd(boolean restart) { did.add(restart ? "restarted" : "off"); }
            @Override public void onFailure(boolean ran, boolean phantom, String why) {
                did.add((ran ? "stopped" : "did not start") + (phantom ? ", phantom" : ", " + why));
            }
        };
        onEnd = activity;

        run(marker, "exit 5", nothing, "did not start, why", "kill true false");
        check(!BackgroundService.running && process != null, "the service outlived iOS, or the handle did not");
        run(marker, "exit 0", nothing, "did not start, why", "kill true false");
        run(marker, "kill -9 $$", () -> stats.show(), "stopped, why", "kill true false");
        run(marker, "kill -9 $$", () -> HomeReady.marker = true, "stopped, why", "kill true false");
        run(marker, "exit 5", () -> phantomKill = true, "did not start, phantom", "kill true false");
        Device.now = Device.WATCH;
        run(marker, "exit 5", nothing, "did not start, why", "kill false true");
        Device.now = Device.PHONE;

        // iOS asked for it, in the file or in launchd's status.
        run(marker, "exit 72", nothing, "shutdown", "off");
        run(marker, "exit 82", nothing, "shutdown", "await", "restarted");
        run(marker, "exit 1", () -> mark(marker, "halt\n"), "shutdown", "off");
        check(!marker.exists(), "the marker was left to the next boot");

        // The user asked for it: the system was switched off, or another boot took its place ...
        run(marker, "exit 137", () -> { synchronized (Kernel.class) { process = null; } });
        run(marker, "exit 137", () -> { synchronized (bootLock) { ++generation; } });
        check(BackgroundService.running, "an earlier boot's end stopped the service of this one");
        // ... or did so while the end was still being looked at.
        run(marker, "exit 137", () -> meanwhile = () -> { synchronized (bootLock) { ++generation; } });

        // No activity: nothing to say, and the next one boots. A restart boots here.
        onEnd = null;
        run(marker, "exit 5", nothing, "kill true false");
        check(!BackgroundService.running, "the service outlived iOS in the background");
        run(marker, "exit 82", nothing, "shutdown", "await", "boot");
        onEnd = activity;

        // A system an earlier app process booted has no handle, and had come up.
        reattached(marker, nothing, "stopped, why", "shutdown", "await");
        check(!BackgroundService.running, "the service outlived a reattached iOS");
        reattached(marker, () -> mark(marker, "restart\n"), "shutdown", "await", "restarted");
        reattached(marker, () -> { synchronized (bootLock) { ++generation; } });
        System.out.println("guest end OK");
    }
}
"""


class GuestEndTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("javac") and shutil.which("java"), "requires JDK")
    def test_who_is_told(self):
        source = (PANEL / "Kernel.java").read_text(encoding="utf-8")
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            files = dict(STUBS)
            files["dev/idroid/panel/Kernel.java"] = KERNEL.replace(
                "__REAL__", "\n\n    ".join(block(source, s) for s in REAL))
            for name, text in files.items():
                path = root / "src" / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(text, encoding="utf-8")
            subprocess.run(["javac", "--release", "8", "-Xlint:-options", "-encoding", "UTF-8", "-d", str(root / "classes")]
                           + [str(root / "src" / n) for n in files]
                           + [str(PANEL / n) for n in ("BootStats.java", "BootWait.java")], check=True, timeout=60)
            subprocess.run(["java", "-cp", str(root / "classes"), "dev.idroid.panel.Kernel", d], check=True, timeout=60)


if __name__ == "__main__":
    unittest.main()
