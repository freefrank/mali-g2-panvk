/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * What needs root (KernelSU): the GPU clock and load, and for a game started from this app a GPU clock lock
 * (assets/gpulock.sh, run with su) and one busy thread placed on the largest cores (assets/bigcore.sh).
 */
package io.github.freefrank.g2fg;

import android.content.Context;
import android.content.SharedPreferences;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.util.ArrayList;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.concurrent.TimeUnit;

final class Root {
    private Root() {}

    /* Where the board sensor makes the lock let go, millidegrees; Xiaomi caps the frame rate from 43.5 C on. */
    static final int HOT = 42000;
    private static final String LOCK_LOG = "/data/local/tmp/g2fg-gpulock.log";
    private static final String BIG_LOG = "/data/local/tmp/g2fg-bigcore.log";
    private static final String LOCK = "gpulock.sh", BIG = "bigcore.sh";

    static SharedPreferences prefs(Context c) {
        return c.getSharedPreferences("g2fg", Context.MODE_PRIVATE);
    }

    /* Whether root worked the last time. */
    static boolean known(Context c) {
        return prefs(c).getBoolean("root", false);
    }

    static long lock(Context c, String pkg) {
        return prefs(c).getLong("gpu." + pkg, 0);
    }

    /* The clocks to choose from, as the system listed them the last time. */
    static List<Long> clocks(Context c) {
        List<Long> l = new ArrayList<>();
        for (String f : prefs(c).getString("freqs", "").split(","))
            if (Store.parseLong(f) > 0) l.add(Store.parseLong(f));
        return l;
    }

    /* Whether the big core function is on for a game: its own setting, else the one for every game. */
    static boolean big(Context c, String pkg) {
        return prefs(c).getInt("big." + pkg, prefs(c).getInt("big." + Store.ALL, 0)) == 1;
    }

    /* What is set for a game, for its line in the list; empty without anything. */
    static String describe(Context c, String pkg) {
        long hz = Store.ALL.equals(pkg) ? 0 : lock(c, pkg);
        String s = big(c, pkg) ? "放大核" : "";
        if (hz > 0) s += (s.isEmpty() ? "" : " · ") + "GPU 锁 " + hz / 1000000 + " MHz";
        return s;
    }

    /* The last numbers read, oldest first: clock in MHz, load in percent, board in degrees. On the main thread. */
    static final int KEEP = 24;
    private static final List<float[]> past = new ArrayList<>();

    static void keep(State s) {
        past.add(new float[] {s.clock() / 1e6f, s.load(), s.board()});
        if (past.size() > KEEP) past.remove(0);
    }

    static float[] past(int which) {
        float[] v = new float[past.size()];
        for (int i = 0; i < v.length; i++) v[i] = past.get(i)[which];
        return v;
    }

    /* The state of the two scripts and of the GPU. */
    static final class State {
        private final Map<String, String> v = new LinkedHashMap<>();
        private String[] lock = {""}, big = {""};

        /* The game whose GPU clock is locked, or null. */
        String lockPkg() {
            return lock[0].equals("locked") && lock.length >= 3 ? lock[1] : null;
        }

        /* The game the big core function runs for, or null. */
        String bigPkg() {
            return big[0].equals("on") && big.length >= 3 ? big[1] : null;
        }

        /* The GPU's clock now and the highest it has, Hz; its load in percent; the board in degrees. */
        long clock() {
            return Store.parseLong(v.get("cur"));
        }

        long top() {
            long top = 1;
            for (String f : v.getOrDefault("freqs", "").split(",")) top = Math.max(top, Store.parseLong(f));
            return top;
        }

        long load() {
            return Store.parseLong(v.get("util"));
        }

        float board() {
            return Store.parseLong(v.get("board")) / 1000f;
        }

        String range() {
            return "系统给的 GPU 范围：" + mhz(v.get("min")) + "–" + mhz(v.get("max")) + " MHz";
        }

        String lockText() {
            if (lockPkg() == null) return "没有生效";
            String phase = lock.length >= 4 ? lock[3] : "";
            return mhz(lock[2]) + " MHz，" + (phase.equals("holding") ? "正在锁" : phase.equals("waiting") ? "等游戏启动"
                    : phase.equals("hot") ? "太热，已放开" : phase.equals("away") ? "游戏不在前台，已放开" : phase);
        }

        String bigText() {
            if (bigPkg() == null) return "没有生效";
            switch (big[2]) {
            case "holding": return "正在生效";
            case "off": return "待命，现在不需要";
            case "waiting": return "等游戏启动";
            case "noframes": return "读不到游戏画面，没有动作";
            case "away": return "游戏不在前台，已放开";
            default: return big[2];
            }
        }

        /* The numbers behind bigText, or null. */
        String bigDetails() {
            if (bigPkg() == null || big.length < 6) return null;
            if (big[2].equals("holding"))
                return "放大核：线程 " + big[3] + " 在最大的核上，" + big[4] + " 个忙线程合计还有 " + big[5] + "% 的时间在排队";
            if (big[2].equals("off") && Store.parseLong(big[3]) > 0)
                return "放大核：每千帧迟到 " + big[5] + " 帧，" + big[3] + " 个忙线程合计 " + big[4] + "% 的时间在排队";
            return null;
        }
    }

    static String mhz(String hz) {
        return hz == null ? "?" : String.valueOf(Store.parseLong(hz) / 1000000);
    }

    /* Reads the state, null without root; first puts back what a script left behind (the app or the script may have been
     * killed). Not on the main thread. */
    static State query(Context c) {
        String path = script(c, LOCK), big = script(c, BIG);
        return read(c, su("sh " + path + " check > /dev/null; sh " + big + " check > /dev/null; sh " + path + " status; sh " + big + " status"));
    }

    /* The same without putting anything back, for the gauges: after a query. */
    static State look(Context c) {
        return read(c, su("sh " + new File(c.getFilesDir(), LOCK) + " status; sh " + new File(c.getFilesDir(), BIG) + " status"));
    }

    private static State read(Context c, String out) {
        String[] lines = out == null ? new String[] {""} : out.split("\n");
        if (!lines[0].contains("|cur=")) {
            prefs(c).edit().putBoolean("root", false).apply();
            return null;
        }
        State s = new State();
        String[] parts = lines[0].split("\\|");
        s.lock = parts[0].split(" ");
        if (lines.length > 1) s.big = lines[1].trim().split(" ");
        for (int i = 1; i < parts.length; i++) {
            int eq = parts[i].indexOf('=');
            if (eq > 0) s.v.put(parts[i].substring(0, eq), parts[i].substring(eq + 1));
        }
        prefs(c).edit().putBoolean("root", true).putString("freqs", s.v.getOrDefault("freqs", "")).apply();
        return s;
    }

    /* Gives the GPU's limits and the game's thread back to the system; false without root. Not on the main thread. */
    static boolean release(Context c) {
        return su("sh " + script(c, LOCK) + " stop; sh " + script(c, BIG) + " stop") != null;
    }

    /* Starts what is set for a game, which then waits for it; false without root. Not on the main thread. */
    static boolean start(Context c, String pkg) {
        long hz = lock(c, pkg);
        String cmd = "";
        if (hz > 0) cmd += "setsid sh " + script(c, LOCK) + " start " + pkg + " " + hz + " " + HOT + " > " + LOCK_LOG + " 2>&1 < /dev/null & ";
        if (big(c, pkg)) cmd += "setsid sh " + script(c, BIG) + " start " + pkg + " > " + BIG_LOG + " 2>&1 < /dev/null & ";
        return su(cmd) != null;
    }

    /* Runs a command as root; null without root (not allowed in KernelSU, or no su). */
    private static String su(String cmd) {
        try {
            Process p = new ProcessBuilder("su", "-c", cmd).redirectErrorStream(true).start();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            try (InputStream in = p.getInputStream()) {
                Store.copy(in, out);
            }
            if (!p.waitFor(20, TimeUnit.SECONDS)) {
                p.destroy();
                return null;
            }
            return p.exitValue() == 0 ? out.toString("UTF-8").trim() : null;
        } catch (Exception e) {
            return null;
        }
    }

    /* One of the scripts in assets, copied to the app's own folder, where su can run it. */
    private static String script(Context c, String name) {
        File f = new File(c.getFilesDir(), name);
        try (InputStream in = c.getAssets().open(name); OutputStream out = new FileOutputStream(f)) {
            Store.copy(in, out);
        } catch (Exception e) {
            // the copy from the last time, if any
        }
        return f.getAbsolutePath();
    }
}
