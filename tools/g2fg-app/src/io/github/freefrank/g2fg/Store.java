/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * The files in /storage/emulated/0/panvk, where the mali-g2 panvk driver reads them inside the game (PANVK_SHARED_DIR in
 * panvk_physical_device.h): the user's own Lossless.dll, a <package>.conf per game and all.conf for every game.
 */
package io.github.freefrank.g2fg;

import android.content.Context;
import android.net.Uri;
import android.os.Environment;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.util.LinkedHashMap;
import java.util.Map;

final class Store {
    private Store() {}

    /* The file for every game. */
    static final String ALL = "all";
    static final String TOTK = "com.totkrecompandroid";

    /* One driver option this app sets: the names and values it offers, and what the driver does without it. An option
     * that is left out of a game's file follows all.conf, and one left out there too is the driver's default. */
    static final class Option {
        final String key, title, about;
        final String[] names;
        final int[] values;
        final int standard;

        Option(String key, String title, String about, int standard, String[] names, int[] values) {
            this.key = key;
            this.title = title;
            this.about = about;
            this.standard = standard;
            this.names = names;
            this.values = values;
        }

        String name(int value) {
            for (int i = 0; i < values.length; i++)
                if (values[i] == value) return names[i];
            return String.valueOf(value);
        }

        /* A setting in a few letters, for the list. */
        String brief(int value) {
            if (this == MODE) return value == 0 ? "不补帧" : value == 3 ? "驱动补帧" : name(value);
            if (this == HUD) return value == 0 ? "无浮层" : "浮层";
            if (this == ANISO) return "各向异性 " + name(value);
            if (this == REFRESH) return name(value) + " Hz";
            if (this == LIMIT) return value == 0 ? "不限帧" : "限 " + name(value);
            return this == EARLY_ZS ? (value == 0 ? "无" : "") + title : null; // where the overlay is does not matter there
        }

        int standard(String pkg) {
            return this == MODE && TOTK.equals(pkg) ? 3 : standard;
        }
    }

    static final int LSFG = 5;
    static final Option MODE = new Option("PANVK_G2_FRAMEGEN", "补帧", "插入中间帧，更流畅，更耗电", 0,
            new String[] {"关闭", "驱动", "LSFG"}, new int[] {0, 3, LSFG});
    static final Option REFRESH = new Option("PANVK_G2_REFRESH", "补帧刷新率", "向系统请求的 Hz", 120,
            new String[] {"90", "120", "144"}, new int[] {90, 120, 144});
    static final Option LIMIT = new Option("PANVK_G2_FPS_LIMIT", "限帧", "更省电", 0,
            new String[] {"不限", "30", "40", "45", "60", "72", "90", "120"}, new int[] {0, 30, 40, 45, 60, 72, 90, 120});
    static final Option HUD = new Option("PANVK_G2_HUD", "性能浮层", null, 0,
            new String[] {"关闭", "帧率", "详细"}, new int[] {0, 1, 2});
    static final Option HUD_POS = new Option("PANVK_G2_HUD_POS", "位置", null, 0,
            new String[] {"左上", "右上", "左下", "右下"}, new int[] {0, 1, 2, 3});
    static final Option HUD_SIZE = new Option("PANVK_G2_HUD_SIZE", "大小", null, 2,
            new String[] {"小", "中", "大", "特大"}, new int[] {1, 2, 3, 4});
    static final Option ANISO = new Option("PANVK_G2_ANISO", "各向异性过滤", "斜看的地面和墙更清楚", 0,
            new String[] {"自动", "2x", "4x", "8x", "16x"}, new int[] {0, 2, 4, 8, 16});
    static final Option EARLY_ZS = new Option("PANVK_G2_EARLY_ZS", "提前深度测试", "少画被挡住的东西。个别游戏会稍慢，变慢就关掉", 1,
            new String[] {"关闭", "开启"}, new int[] {0, 1});
    static final Option[] OPTIONS = {MODE, REFRESH, LIMIT, HUD, HUD_POS, HUD_SIZE, ANISO, EARLY_ZS};

    /* The LSFG motion search's resolution in percent, only in a file that sets LSFG. */
    static final String KEY_FLOW = "PANVK_G2_LSFG_FLOW";
    static final int FLOW = 50;

    static Option option(String key) {
        for (Option o : OPTIONS)
            if (o.key.equals(key)) return o;
        return null;
    }

    static boolean access() {
        return Environment.isExternalStorageManager();
    }

    static File shared() {
        return new File(Environment.getExternalStorageDirectory(), "panvk");
    }

    static File dll() {
        return new File(shared(), "Lossless.dll");
    }

    private static File conf(String pkg) {
        return new File(shared(), pkg + ".conf");
    }

    /* The options set in a conf file, flow included. */
    static Map<String, Integer> load(String pkg) {
        Map<String, Integer> m = new LinkedHashMap<>();
        String c = read(conf(pkg));
        for (Option o : OPTIONS) {
            Integer v = value(c, o.key);
            if (v != null) m.put(o.key, v);
        }
        Integer f = value(c, KEY_FLOW);
        if (f != null) m.put(KEY_FLOW, f);
        return m;
    }

    /* What an option comes to for a game: its own setting, else the one for every game, else the driver's default. */
    static int effective(String pkg, Option o) {
        Integer v = load(pkg).get(o.key);
        return v != null ? v : inherited(pkg, o);
    }

    /* The same without the game's own setting. */
    static int inherited(String pkg, Option o) {
        Integer v = ALL.equals(pkg) ? null : load(ALL).get(o.key);
        return v != null ? v : o.standard(pkg);
    }

    /* Sets one option, or takes it out of the file with null; what went wrong, or null. */
    static String set(String pkg, String key, Integer value) {
        Map<String, Integer> m = load(pkg);
        if (value == null) m.remove(key);
        else m.put(key, value);
        Integer mode = m.get(MODE.key);
        if (mode == null || mode != LSFG) m.remove(KEY_FLOW);
        else if (!m.containsKey(KEY_FLOW)) m.put(KEY_FLOW, FLOW);
        return save(pkg, m);
    }

    /* Writes this app's options; other lines in the file stay, and a file with nothing in it goes. */
    static String save(String pkg, Map<String, Integer> m) {
        try {
            File f = conf(pkg);
            StringBuilder c = new StringBuilder();
            for (String line : read(f).split("\n")) {
                String l = line.trim();
                if (l.isEmpty() || l.startsWith(KEY_FLOW + "=")) continue;
                boolean ours = false;
                for (Option o : OPTIONS)
                    ours |= l.startsWith(o.key + "=");
                if (!ours) c.append(l).append('\n');
            }
            for (Option o : OPTIONS)
                if (m.containsKey(o.key)) c.append(o.key).append('=').append(m.get(o.key)).append('\n');
            if (m.containsKey(KEY_FLOW)) c.append(KEY_FLOW).append('=').append(m.get(KEY_FLOW)).append('\n');
            if (c.length() == 0) {
                if (f.exists() && !f.delete()) return "删不掉 " + f;
                return null;
            }
            if (!shared().isDirectory() && !shared().mkdirs()) return "建不了 " + shared();
            File tmp = new File(shared(), pkg + ".conf.tmp");
            try (OutputStream o = new FileOutputStream(tmp)) {
                o.write(c.toString().getBytes("UTF-8"));
            }
            return tmp.renameTo(f) ? null : "写不了 " + f;
        } catch (Exception e) {
            return e.getMessage();
        }
    }

    /* Copies the DLL the user chose into the shared folder; what went wrong, or null. */
    static String importDll(Context c, Uri uri) {
        if (!shared().isDirectory() && !shared().mkdirs()) return "建不了 " + shared();
        File tmp = new File(shared(), "Lossless.dll.tmp");
        String why;
        try (InputStream in = c.getContentResolver().openInputStream(uri); OutputStream out = new FileOutputStream(tmp)) {
            copy(in, out);
            why = null;
        } catch (Exception e) {
            why = "读不了这个文件：" + e.getMessage();
        }
        if (why == null) why = checkPe(tmp);
        if (why == null && !tmp.renameTo(dll())) why = "保存失败";
        if (why != null) tmp.delete();
        return why;
    }

    /* A Windows DLL at all: the driver checks the shaders in it when it loads it. */
    private static String checkPe(File f) {
        if (f.length() < (1 << 20)) return "这个文件太小，不像 Lossless Scaling 的 Lossless.dll";
        try (FileInputStream in = new FileInputStream(f)) {
            byte[] head = new byte[4096];
            int n = in.read(head);
            if (n < 64 || head[0] != 'M' || head[1] != 'Z') return "不是 Windows DLL";
            int pe = (head[60] & 0xff) | (head[61] & 0xff) << 8 | (head[62] & 0xff) << 16 | (head[63] & 0xff) << 24;
            if (pe < 0 || pe + 4 > n || head[pe] != 'P' || head[pe + 1] != 'E' || head[pe + 2] != 0 || head[pe + 3] != 0)
                return "不是 Windows DLL";
        } catch (Exception e) {
            return "读不了这个文件：" + e.getMessage();
        }
        return null;
    }

    /* The first six bytes, to tell one DLL from another. */
    static String sha256(File f) {
        try (FileInputStream in = new FileInputStream(f)) {
            MessageDigest md = MessageDigest.getInstance("SHA-256");
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) md.update(buf, 0, n);
            StringBuilder s = new StringBuilder();
            byte[] d = md.digest();
            for (int i = 0; i < 6; i++) s.append(String.format("%02x", d[i]));
            return s.toString();
        } catch (Exception e) {
            return "?";
        }
    }

    static void copy(InputStream in, OutputStream out) throws java.io.IOException {
        byte[] buf = new byte[1 << 16];
        int n;
        while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
    }

    static String read(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            copy(in, out);
            return out.toString("UTF-8");
        } catch (Exception e) {
            return "";
        }
    }

    private static Integer value(String conf, String key) {
        Integer v = null;
        for (String line : conf.split("\n")) {
            if (!line.trim().startsWith(key + "=")) continue;
            try {
                v = Integer.parseInt(line.trim().substring(key.length() + 1).trim());
            } catch (NumberFormatException e) {
                v = null;
            }
        }
        return v;
    }

    static long parseLong(String s) {
        try {
            return s == null ? 0 : Long.parseLong(s.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }
}
