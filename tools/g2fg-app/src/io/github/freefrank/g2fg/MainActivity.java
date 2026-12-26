/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * G2 补帧: puts the user's own Lossless.dll, a <package>.conf per game and all.conf for every game into
 * /storage/emulated/0/panvk, where the mali-g2 panvk driver reads them inside the game (PANVK_SHARED_DIR in
 * panvk_physical_device.h), and shows the <package>.status the driver writes back. No root: this app needs all files
 * access to write there, and the game needs it to read there. Nothing of Lossless Scaling is in this app.
 * With root (KernelSU) only: the GPU clock and load, and for a game started from here a GPU clock lock (assets/gpulock.sh,
 * run with su) and one busy thread placed on the largest cores (assets/bigcore.sh).
 */
package io.github.freefrank.g2fg;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.AppOpsManager;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Bundle;
import android.os.Environment;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.SeekBar;
import android.widget.Spinner;
import android.widget.TextView;
import android.widget.Toast;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.InputStream;
import java.io.OutputStream;
import java.security.MessageDigest;
import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Map;
import java.util.Set;
import java.util.concurrent.TimeUnit;

public class MainActivity extends Activity {
    private static final int PICK_DLL = 1;
    private static final String[] KNOWN = {"com.totkrecompandroid", "io.github.freefrank.lostodyssey",
            "com.miHoYo.Yuanshen.nightly" /* Eden */};
    /* The file for every game. */
    private static final String ALL = "all";
    private static final int DEFAULT = Integer.MIN_VALUE;

    /* One driver option this app sets: the names and values it offers. DEFAULT leaves the option out of the file. */
    private static final class Option {
        final String key, title;
        final String[] names;
        final int[] values;

        Option(String key, String title, String[] names, int[] values) {
            this.key = key;
            this.title = title;
            this.names = names;
            this.values = values;
        }

        String name(int value) {
            for (int i = 0; i < values.length; i++)
                if (values[i] == value) return names[i];
            return String.valueOf(value);
        }
    }

    private static final Option MODE = new Option("PANVK_G2_FRAMEGEN", "补帧",
            new String[] {"默认", "关闭", "驱动补帧", "LSFG"}, new int[] {DEFAULT, 0, 3, 5});
    private static final String KEY_FLOW = "PANVK_G2_LSFG_FLOW";
    private static final Option REFRESH = new Option("PANVK_G2_REFRESH", "补帧时请求的刷新率",
            new String[] {"默认（120 Hz）", "90 Hz", "120 Hz", "144 Hz"}, new int[] {DEFAULT, 90, 120, 144});
    private static final Option LIMIT = new Option("PANVK_G2_FPS_LIMIT", "限帧（游戏自己的帧率）",
            new String[] {"默认", "不限", "30", "40", "45", "60", "72", "90", "120"},
            new int[] {DEFAULT, 0, 30, 40, 45, 60, 72, 90, 120});
    private static final Option HUD = new Option("PANVK_G2_HUD", "性能浮层",
            new String[] {"默认", "关", "帧率", "详细"}, new int[] {DEFAULT, 0, 1, 2});
    private static final Option HUD_POS = new Option("PANVK_G2_HUD_POS", "浮层位置",
            new String[] {"默认（左上）", "左上", "右上", "左下", "右下"}, new int[] {DEFAULT, 0, 1, 2, 3});
    private static final Option HUD_SIZE = new Option("PANVK_G2_HUD_SIZE", "浮层大小",
            new String[] {"默认（中）", "小", "中", "大", "特大"}, new int[] {DEFAULT, 1, 2, 3, 4});
    private static final Option ANISO = new Option("PANVK_G2_ANISO", "各向异性过滤（至少）",
            new String[] {"默认", "关", "2x", "4x", "8x", "16x"}, new int[] {DEFAULT, 0, 2, 4, 8, 16});
    private static final Option EARLY_ZS = new Option("PANVK_G2_EARLY_ZS", "提前深度测试",
            new String[] {"使用驱动默认值（开）", "关", "开"}, new int[] {DEFAULT, 0, 1});
    private static final Option[] OPTIONS = {MODE, REFRESH, LIMIT, HUD, HUD_POS, HUD_SIZE, ANISO, EARLY_ZS};

    private static final Map<String, String> SHORT = new LinkedHashMap<>();
    static {
        SHORT.put(MODE.key, "补帧");
        SHORT.put(KEY_FLOW, "运动搜索");
        SHORT.put(REFRESH.key, "刷新率");
        SHORT.put(LIMIT.key, "限帧");
        SHORT.put(HUD.key, "浮层");
        SHORT.put(HUD_POS.key, "浮层位置");
        SHORT.put(HUD_SIZE.key, "浮层大小");
        SHORT.put(ANISO.key, "各向异性");
        SHORT.put(EARLY_ZS.key, EARLY_ZS.title);
    }

    private SharedPreferences prefs;
    private LinearLayout games;
    private TextView accessState, dllState, gpuState;
    private Button grant;
    /* Where the board sensor makes the lock let go, millidegrees; Xiaomi caps the frame rate from 43.5 C on. */
    private static final int HOT = 42000;
    private static final String LOCK_LOG = "/data/local/tmp/g2fg-gpulock.log";
    private static final String BIG_LOG = "/data/local/tmp/g2fg-bigcore.log";
    private static final String LOCK = "gpulock.sh", BIG = "bigcore.sh";

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        prefs = getSharedPreferences("g2fg", MODE_PRIVATE);
        int pad = dp(16);
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setPadding(pad, pad, pad, pad);

        root.addView(text("G2 补帧", 22, true));
        root.addView(text("mali-g2 panvk 驱动的设置：补帧（驱动自己的，或 Lossless Scaling 的 LSFG）、性能浮层、限帧、刷新率、"
                + "各向异性过滤、提前深度测试。不需要 root：设置和 Lossless.dll 放在 " + shared() + "，驱动在游戏里直接读，"
                + "游戏跑起来后驱动把帧率写回来，这里能看到。补帧、浮层和限帧要 exp289 起的驱动；LSFG 还要驱动编译时开了 "
                + "-Dpanvk-g2-lsfg，否则改用驱动补帧。Lossless.dll 用你自己买的 Lossless Scaling 里的那份，这个 APP "
                + "不带、也不上传。", 14, false));
        accessState = text("", 14, false);
        root.addView(accessState);
        grant = new Button(this);
        grant.setText("允许「所有文件访问」");
        grant.setOnClickListener(v -> allFilesSettings(getPackageName()));
        root.addView(grant);
        dllState = text("", 14, false);
        root.addView(dllState);
        Button pick = new Button(this);
        pick.setText("导入 Lossless.dll");
        pick.setOnClickListener(v -> {
            if (!Environment.isExternalStorageManager()) {
                toast("先允许「所有文件访问」");
                return;
            }
            Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
            i.addCategory(Intent.CATEGORY_OPENABLE);
            i.setType("*/*");
            startActivityForResult(i, PICK_DLL);
        });
        root.addView(pick);

        root.addView(text("GPU 频率和放大核（要 root）", 18, true));
        gpuState = text("", 14, false);
        root.addView(gpuState);
        LinearLayout gpuButtons = new LinearLayout(this);
        Button check = new Button(this);
        check.setText("检查 root / 刷新");
        check.setOnClickListener(v -> gpuRefresh(true));
        gpuButtons.addView(check);
        Button unlock = new Button(this);
        unlock.setText("全部放开");
        unlock.setOnClickListener(v -> new Thread(() -> {
            String r = su("sh " + script(LOCK) + " stop; sh " + script(BIG) + " stop");
            runOnUiThread(() -> {
                toast(r == null ? "没有 root" : "已放开：GPU 的上下限和游戏的线程都还给系统了");
                gpuRefresh(false);
            });
        }).start());
        gpuButtons.addView(unlock);
        root.addView(gpuButtons);
        root.addView(text("锁频只在从这里点「启动游戏」时生效，而且只在游戏在前台时锁：回到桌面、切到别的应用或游戏退出时放开；板温到 " + HOT / 1000 + " °C 时放开下限"
                + "（上限不会超过锁的频率，锁低时照样省电），降到 " + (HOT - 3000) / 1000 + " °C 再锁。锁在比系统给的更高的频率上会更热，小米到 43.5 °C 会把游戏限到 60 帧。"
                + "LOR 被系统限在 979 MHz，锁 1593 MHz 时大约 33 秒后就会被限到 60。TOTK 在系统调频下已经跑到 1593 MHz，"
                + "锁高没有用；锁低可以省电。", 13, false));
        root.addView(text("放大核：系统常把游戏的几个忙线程挤在 cpu4–7 上互相排队，最大的两个核（cpu8–9）却闲着。打开后，画面有迟到帧、"
                + "忙线程又在排队时，把其中一个移到 cpu8–9，再比较前后的迟到帧：没变好就还回去，换一个试。画面本来就稳时什么都不动，"
                + "游戏不在前台或退出时还给系统。不改系统的 CPU 频率上限。平板热、CPU 被降频时才看得出作用；移着的时候整机多耗约 0.5 W，会更热一点，平时不卡就不用开。也只在从这里点「启动游戏」时生效。", 13, false));

        LinearLayout gameHeader = new LinearLayout(this);
        gameHeader.setGravity(Gravity.CENTER_VERTICAL);
        gameHeader.addView(text("游戏", 18, true), new LinearLayout.LayoutParams(
                0, LinearLayout.LayoutParams.WRAP_CONTENT, 1));
        Button deck = new Button(this, null, android.R.attr.borderlessButtonStyle);
        deck.setAllCaps(false);
        deck.setText("DroidDeck 设置");
        deck.setOnClickListener(v -> droidDeckSettings());
        gameHeader.addView(deck);
        root.addView(gameHeader);
        games = new LinearLayout(this);
        games.setOrientation(LinearLayout.VERTICAL);
        root.addView(games);
        Button add = new Button(this);
        add.setText("添加应用…");
        add.setOnClickListener(v -> chooseApp());
        root.addView(add);
        root.addView(text("改完要重新启动游戏才生效。每个游戏里设成「默认」的项跟随「所有游戏」，那里也是默认就用驱动自己的："
                + "TOTKDroid 用驱动补帧，其他应用不补帧，没有浮层和限帧。游戏自己目录里的 panvk.conf 和调试属性 "
                + "debug.mesa.panvk.g2.* 也能设，调试属性优先，其次是这里。\n\n"
                + "浮层显示游戏帧率（补帧时还有屏幕上的帧率）、帧时间、生成一帧的 GPU 时间和刷新率。浮层里没有 GPU 占用：系统不让"
                + "游戏读 GPU 负载，只有 root 能读（上面「GPU 频率」一栏）。限帧只会让游戏更慢；和补帧一起用时画面更匀，比如 120 Hz 下限 30，补帧后是均匀的 60 帧（exp290 起的驱动）。", 13, false));

        ScrollView scroll = new ScrollView(this);
        scroll.addView(root);
        setContentView(scroll);
    }

    @Override
    protected void onResume() {
        super.onResume();
        refresh();
        if (prefs.getBoolean("root", false)) gpuRefresh(false);
        else gpuState.setText("要 root 才能看 GPU 的频率和负载、锁频、放大核。在 KernelSU 管理器里允许「G2 补帧」使用 root，再点「检查 root」。"
                + "补帧、浮层、限帧这些设置都不需要 root。");
    }

    /* Runs a command as root; null without root (not allowed in KernelSU, or no su). */
    private static String su(String cmd) {
        try {
            Process p = new ProcessBuilder("su", "-c", cmd).redirectErrorStream(true).start();
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            try (InputStream in = p.getInputStream()) {
                byte[] buf = new byte[4096];
                int n;
                while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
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
    private String script(String name) {
        File f = new File(getFilesDir(), name);
        try (InputStream in = getAssets().open(name); OutputStream out = new FileOutputStream(f)) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        } catch (Exception e) {
            // the copy from the last time, if any
        }
        return f.getAbsolutePath();
    }

    /* The GPU and big core lines, with root; first puts back what a script left behind (the app or the script may have been killed). */
    private void gpuRefresh(boolean asked) {
        new Thread(() -> {
            String path = script(LOCK), big = script(BIG);
            String out = su("sh " + path + " check > /dev/null; sh " + big + " check > /dev/null; sh " + path + " status; sh " + big + " status");
            String[] lines = out == null ? new String[0] : out.split("\n");
            String r = lines.length > 0 ? lines[0] : null, b = lines.length > 1 ? lines[1] : "";
            runOnUiThread(() -> {
                if (r == null || !r.contains("|cur=")) {
                    prefs.edit().putBoolean("root", false).apply();
                    gpuState.setText("没有 root：在 KernelSU 管理器里允许「G2 补帧」使用 root 后再点「检查 root」。");
                    if (asked) toast("没有 root");
                    return;
                }
                Map<String, String> v = new LinkedHashMap<>();
                String[] parts = r.split("\\|");
                for (int i = 1; i < parts.length; i++) {
                    int eq = parts[i].indexOf('=');
                    if (eq > 0) v.put(parts[i].substring(0, eq), parts[i].substring(eq + 1));
                }
                prefs.edit().putBoolean("root", true).putString("freqs", v.getOrDefault("freqs", "")).apply();
                StringBuilder s = new StringBuilder("GPU 现在 " + mhz(v.get("cur")) + " MHz，负载 " + v.get("util")
                        + "%（按当前频率算），系统给的范围 " + mhz(v.get("min")) + "–" + mhz(v.get("max")) + " MHz，板温 "
                        + String.format("%.1f", parseLong(v.getOrDefault("board", "0")) / 1000.0) + " °C。");
                String[] lock = parts[0].split(" ");
                if (lock[0].equals("locked") && lock.length >= 3) {
                    String phase = lock.length >= 4 ? lock[3] : "";
                    s.append("\n锁频：").append(label(lock[1])).append(" ").append(mhz(lock[2])).append(" MHz，")
                            .append(phase.equals("holding") ? "正在锁" : phase.equals("waiting") ? "等游戏启动"
                                    : phase.equals("hot") ? "太热，已放开"
                                    : phase.equals("away") ? "游戏不在前台，已放开" : phase);
                } else {
                    s.append("\n锁频：没有");
                }
                s.append("\n放大核：").append(bigState(b));
                gpuState.setText(s);
                refresh();
            });
        }).start();
    }

    /* What bigcore.sh's status line says: "on <package> <phase> ...". */
    private String bigState(String line) {
        String[] w = line.trim().split(" ");
        if (!w[0].equals("on") || w.length < 3) return "没有";
        String s = label(w[1]) + "，";
        switch (w[2]) {
        case "holding":
            return s + (w.length >= 6 ? "线程 " + w[3] + " 在最大的核上，" + w[4] + " 个忙线程合计还有 " + w[5] + "% 的时间在排队" : "生效中");
        case "off":
            return s + (w.length >= 6 && parseLong(w[3]) > 0 ? "没有移动线程：每千帧迟到 " + w[5] + " 帧，" + w[3] + " 个忙线程合计 " + w[4]
                    + "% 的时间在排队" : "没有移动线程：画面没有迟到帧");
        case "waiting": return s + "等游戏启动";
        case "noframes": return s + "读不到游戏的画面（暂停了，或系统不给），没有移动线程";
        case "away": return s + "游戏不在前台，已放开";
        default: return s + w[2];
        }
    }

    /* Whether the big core function is on for a game: its own setting, else the one for every game. */
    private boolean big(String pkg) {
        return prefs.getInt("big." + pkg, prefs.getInt("big." + ALL, 0)) == 1;
    }

    private static String mhz(String hz) {
        return hz == null ? "?" : String.valueOf(parseLong(hz) / 1000000);
    }

    /* Starts the game, with its GPU clock lock and the big core function first when they are set. */
    private void launch(String pkg) {
        Intent i = getPackageManager().getLaunchIntentForPackage(pkg);
        if (i == null) {
            toast("这个应用没有启动入口");
            return;
        }
        long hz = prefs.getLong("gpu." + pkg, 0);
        boolean big = big(pkg);
        if (hz <= 0 && !big) {
            startActivity(i);
            return;
        }
        new Thread(() -> {
            String cmd = "";
            if (hz > 0) cmd += "setsid sh " + script(LOCK) + " start " + pkg + " " + hz + " " + HOT + " > " + LOCK_LOG + " 2>&1 < /dev/null & ";
            if (big) cmd += "setsid sh " + script(BIG) + " start " + pkg + " > " + BIG_LOG + " 2>&1 < /dev/null & ";
            String r = su(cmd);
            runOnUiThread(() -> {
                String what = (hz > 0 ? "GPU 锁在 " + hz / 1000000 + " MHz" : "") + (hz > 0 && big ? "，" : "") + (big ? "放大核" : "");
                toast(r == null ? "没有 root，这次不锁频、不放大核" : "已请求：" + what + "。游戏在前台时生效");
                startActivity(i);
            });
        }).start();
    }

    private void refresh() {
        boolean ok = Environment.isExternalStorageManager();
        accessState.setText(ok ? "所有文件访问：已允许" : "所有文件访问：还没允许。点下面的按钮，在系统设置里打开「G2 补帧」");
        grant.setVisibility(ok ? View.GONE : View.VISIBLE);
        File dll = dll();
        dllState.setText(!ok ? "Lossless.dll：允许后才能看" : dll.isFile() ? "Lossless.dll：已导入，" + dll.length() / 1024
                + " KB，SHA-256 " + sha256(dll) : "Lossless.dll：还没导入（只有 LSFG 需要）");
        games.removeAllViews();
        games.addView(row(ALL));
        for (String pkg : packages())
            games.addView(row(pkg));
    }

    private Set<String> packages() {
        Set<String> all = new LinkedHashSet<>();
        Collections.addAll(all, KNOWN);
        all.addAll(prefs.getStringSet("apps", new HashSet<>()));
        Set<String> installed = new LinkedHashSet<>();
        for (String p : all) {
            try {
                getPackageManager().getApplicationInfo(p, 0);
                installed.add(p);
            } catch (PackageManager.NameNotFoundException e) {
                // not on this device
            }
        }
        return installed;
    }

    private View row(String pkg) {
        boolean all = ALL.equals(pkg);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(0, dp(12), 0, dp(12));
        box.addView(text(all ? "所有游戏" : label(pkg) + "  " + pkg, 16, true));
        if (!Environment.isExternalStorageManager()) {
            box.addView(text("允许「所有文件访问」后才能读写设置", 14, false));
            return box;
        }
        Map<String, Integer> conf = load(pkg);
        box.addView(text("设置：" + describe(conf, all), 14, false));
        if (!all) {
            if (gameAccess(pkg) == Boolean.FALSE) {
                box.addView(text("这个游戏没有「所有文件访问」，驱动在它里面读不到 " + shared() + "。", 14, false));
                Button g = new Button(this);
                g.setText("给这个游戏打开「所有文件访问」");
                g.setOnClickListener(v -> allFilesSettings(pkg));
                box.addView(g);
            }
            box.addView(text(status(pkg), 14, false));
            long hz = prefs.getLong("gpu." + pkg, 0);
            if (hz > 0) box.addView(text("GPU 锁 " + hz / 1000000 + " MHz（从这里点「启动游戏」时，要 root）", 14, false));
            if (big(pkg)) box.addView(text("放大核：开（从这里点「启动游戏」时，要 root）", 14, false));
        } else if (big(ALL)) {
            box.addView(text("放大核：开（从这里点「启动游戏」时，要 root）", 14, false));
        }
        LinearLayout buttons = new LinearLayout(this);
        Button edit = new Button(this);
        edit.setText(all ? "设置所有游戏…" : "设置…");
        edit.setOnClickListener(v -> edit(pkg));
        buttons.addView(edit);
        if (!all) {
            Button start = new Button(this);
            start.setText("启动游戏");
            start.setOnClickListener(v -> launch(pkg));
            buttons.addView(start);
        }
        box.addView(buttons);
        return box;
    }

    /* The options set in a conf file, flow included. */
    private static Map<String, Integer> load(String pkg) {
        Map<String, Integer> m = new LinkedHashMap<>();
        String c = read(conf(pkg));
        for (Option o : OPTIONS) {
            String v = value(c, o.key);
            if (v != null) m.put(o.key, parse(v, DEFAULT));
        }
        String f = value(c, KEY_FLOW);
        if (f != null) m.put(KEY_FLOW, parse(f, 50));
        return m;
    }

    private static String describe(Map<String, Integer> conf, boolean all) {
        if (conf.isEmpty()) return all ? "全部用驱动默认" : "全部跟随「所有游戏」";
        StringBuilder s = new StringBuilder();
        for (Option o : OPTIONS) {
            Integer v = conf.get(o.key);
            if (v == null) continue;
            if (s.length() > 0) s.append("，");
            s.append(SHORT.get(o.key)).append(' ').append(o.name(v));
            if (o == MODE && v == 5 && conf.containsKey(KEY_FLOW)) s.append("（运动搜索 ").append(conf.get(KEY_FLOW)).append("%）");
        }
        return s.toString();
    }

    /* What the driver wrote back in <package>.status the last time the game ran. */
    private static String status(String pkg) {
        String text = read(new File(shared(), pkg + ".status"));
        if (text.isEmpty()) return "上次运行：没有记录（exp289 起的驱动写，游戏要有「所有文件访问」）";
        String driver = null, fps = null, shown = null, gen = null, refresh = null;
        String earlyZs = null;
        boolean ignoredEarlyZs = false;
        long time = 0;
        List<String> set = new ArrayList<>(), ignored = new ArrayList<>();
        for (String line : text.split("\n")) {
            String[] w = line.trim().split(" ");
            if (w[0].startsWith("early_zs=")) {
                earlyZs = w[0].substring("early_zs=".length());
                continue;
            }
            if (w.length < 2) continue;
            switch (w[0]) {
            case "driver": {
                java.util.regex.Matcher g = java.util.regex.Pattern.compile("git-([0-9a-f]+)").matcher(line);
                driver = (g.find() ? g.group(1) : "?") + (line.endsWith("lsfg 1") ? "（带 LSFG）" : "（不带 LSFG）");
                break;
            }
            case "time": time = parseLong(w[1]); break;
            case "fps": fps = w[1]; break;
            case "shown": shown = w[1]; break;
            case "generate":
                gen = w.length < 3 ? null : (w[1].equals("INTERP") ? "驱动补帧" : w[1].equals("REPEAT") ? "重复帧" : w[1])
                        + " " + w[2] + " ms";
                break;
            case "refresh": refresh = w[1] + " Hz"; break;
            case "early_zs": earlyZs = w[1]; break;
            case "set": {
                int eq = w[1].indexOf('=');
                if (eq > 0) {
                    String k = w[1].substring(0, eq), n = SHORT.get(k);
                    String v = w[1].substring(eq + 1);
                    if (k.equals(EARLY_ZS.key)) {
                        if (earlyZs == null) earlyZs = v;
                    } else {
                        set.add((n != null ? n : k) + " " + v);
                    }
                }
                break;
            }
            case "ignored":
                if (w[1].equals(EARLY_ZS.key)) ignoredEarlyZs = true;
                else ignored.add(w[1]);
                break;
            default: break;
            }
        }
        StringBuilder s = new StringBuilder("上次运行：");
        s.append(ago(time));
        if (fps != null) {
            s.append("，游戏 ").append(fps).append(" fps");
            if (shown != null && !shown.equals(fps)) s.append("，屏幕 ").append(shown).append(" fps");
        }
        if (gen != null) s.append("，生成一帧 ").append(gen);
        if (refresh != null) s.append("，").append(refresh);
        if (fps == null) s.append("（补帧和浮层都没开时驱动不数帧）");
        if (driver != null) s.append("\n驱动 ").append(driver);
        if (!set.isEmpty()) s.append("，读到 ").append(String.join("、", set));
        if ("0".equals(earlyZs) || "1".equals(earlyZs))
            s.append("\n提前深度测试：").append(EARLY_ZS.name(Integer.parseInt(earlyZs)));
        else if (ignoredEarlyZs)
            s.append("\n上次运行的驱动未识别「提前深度测试」设置");
        if (!ignored.isEmpty()) s.append("\n没用的设置（共享文件夹里只认这个 APP 的）：").append(String.join("、", ignored));
        return s.toString();
    }

    private static String ago(long time) {
        if (time <= 0) return "时间不明";
        long s = System.currentTimeMillis() / 1000 - time;
        if (s < 60) return Math.max(s, 0) + " 秒前";
        if (s < 3600) return s / 60 + " 分钟前";
        if (s < 86400) return s / 3600 + " 小时前";
        return s / 86400 + " 天前";
    }

    private void edit(String pkg) {
        boolean all = ALL.equals(pkg);
        Map<String, Integer> conf = load(pkg);
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad = dp(20);
        box.setPadding(pad, dp(8), pad, dp(8));
        box.addView(text(all ? "这里的设置用在所有游戏上；某个游戏自己设了的项以那个游戏的为准。「默认」是驱动自己的默认。"
                : "「默认」的项跟随「所有游戏」。", 13, false));
        Map<Option, Spinner> spinners = new LinkedHashMap<>();
        for (Option o : OPTIONS) {
            box.addView(text(o.title, 14, true));
            Spinner sp = new Spinner(this);
            String[] names = o.names;
            if (o == EARLY_ZS && !all) {
                names = names.clone();
                names[0] = "跟随「所有游戏」";
            }
            ArrayAdapter<String> a = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, names);
            a.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
            sp.setAdapter(a);
            Integer v = conf.get(o.key);
            for (int i = 0; i < o.values.length; i++)
                if (o.values[i] == (v == null ? DEFAULT : v)) sp.setSelection(i);
            box.addView(sp);
            spinners.put(o, sp);
            if (o == EARLY_ZS)
                box.addView(text("需要 exp570 或更新的驱动。部分场景能减少被遮挡物体的渲染开销。没有遮挡时可能会稍慢。"
                        + "改完请完全退出游戏，再重新启动。", 13, false));
            if (o == MODE) {
                TextView flowLabel = text("", 14, false);
                SeekBar flow = new SeekBar(this);
                flow.setMax(15); // 25..100 in steps of 5
                flow.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                    public void onProgressChanged(SeekBar s, int p, boolean user) {
                        flowLabel.setText("LSFG 运动搜索分辨率：" + (25 + 5 * p) + "%（只用于 LSFG；越低越省 GPU，画面越糊）");
                    }
                    public void onStartTrackingTouch(SeekBar s) {}
                    public void onStopTrackingTouch(SeekBar s) {}
                });
                Integer f = conf.get(KEY_FLOW);
                int p = Math.max(0, Math.min(15, ((f == null ? 50 : f) - 25) / 5));
                flow.setProgress(p);
                flowLabel.setText("LSFG 运动搜索分辨率：" + (25 + 5 * p) + "%（只用于 LSFG；越低越省 GPU，画面越糊）");
                box.addView(flowLabel);
                box.addView(flow);
                flow.setTag("flow");
            }
        }
        Spinner gpu = null;
        List<Long> gpuValues = new ArrayList<>();
        if (!all) {
            box.addView(text("GPU 锁频（要 root，从这里点「启动游戏」时生效）", 14, true));
            List<String> names = new ArrayList<>();
            names.add("不锁");
            gpuValues.add(0L);
            for (String f : prefs.getString("freqs", "").split(","))
                if (parseLong(f) > 0) {
                    gpuValues.add(parseLong(f));
                    names.add(parseLong(f) / 1000000 + " MHz");
                }
            gpu = new Spinner(this);
            ArrayAdapter<String> a = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item, names);
            a.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
            gpu.setAdapter(a);
            int at = gpuValues.indexOf(prefs.getLong("gpu." + pkg, 0));
            gpu.setSelection(Math.max(at, 0));
            box.addView(gpu);
            if (gpuValues.size() == 1) box.addView(text("先在「GPU 频率」一栏点「检查 root」，这里才有频率可选。", 13, false));
        }
        box.addView(text("放大核（要 root，从这里点「启动游戏」时生效）", 14, true));
        Spinner bigSpinner = new Spinner(this);
        ArrayAdapter<String> bigNames = new ArrayAdapter<>(this, android.R.layout.simple_spinner_item,
                all ? new String[] {"关", "开"} : new String[] {"关", "开", "跟随「所有游戏」"});
        bigNames.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        bigSpinner.setAdapter(bigNames);
        bigSpinner.setSelection(prefs.getInt("big." + pkg, all ? 0 : 2));
        box.addView(bigSpinner);
        box.addView(text("刷新率只在补帧时请求，系统会按温度和省电设置决定给不给。各向异性过滤只加在三线性过滤的贴图上，"
                + "游戏自己要得更高时不动。", 13, false));
        final Spinner gpuSpinner = gpu;
        ScrollView scroll = new ScrollView(this);
        scroll.addView(box);
        new AlertDialog.Builder(this).setTitle(all ? "所有游戏" : label(pkg)).setView(scroll)
                .setPositiveButton("保存", (d, w) -> {
                    Map<String, Integer> m = new LinkedHashMap<>();
                    for (Map.Entry<Option, Spinner> e : spinners.entrySet()) {
                        int v = e.getKey().values[e.getValue().getSelectedItemPosition()];
                        if (v != DEFAULT) m.put(e.getKey().key, v);
                    }
                    SeekBar flow = box.findViewWithTag("flow");
                    Integer mode = m.get(MODE.key);
                    if (mode != null && mode == 5) m.put(KEY_FLOW, 25 + 5 * flow.getProgress());
                    if (gpuSpinner != null)
                        prefs.edit().putLong("gpu." + pkg, gpuValues.get(gpuSpinner.getSelectedItemPosition())).apply();
                    int big = bigSpinner.getSelectedItemPosition();
                    if (big == 2 || (all && big == 0)) prefs.edit().remove("big." + pkg).apply();
                    else prefs.edit().putInt("big." + pkg, big).apply();
                    save(pkg, m);
                })
                .setNeutralButton("全部恢复默认", (d, w) -> {
                    prefs.edit().remove("gpu." + pkg).remove("big." + pkg).apply();
                    save(pkg, new LinkedHashMap<>());
                })
                .setNegativeButton("取消", null).show();
    }

    private void save(String pkg, Map<String, Integer> m) {
        String name = ALL.equals(pkg) ? "所有游戏" : label(pkg);
        Integer mode = m.get(MODE.key);
        if (mode != null && mode == 5 && !dll().isFile()) {
            toast("先导入 Lossless.dll 才能用 LSFG");
            return;
        }
        String msg;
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
            for (Map.Entry<String, Integer> e : m.entrySet())
                c.append(e.getKey()).append('=').append(e.getValue()).append('\n');
            if (c.length() == 0) {
                if (f.exists() && !f.delete()) throw new Exception("删不掉 " + f);
            } else {
                if (!shared().isDirectory() && !shared().mkdirs()) throw new Exception("建不了 " + shared());
                File tmp = new File(shared(), pkg + ".conf.tmp");
                try (OutputStream o = new FileOutputStream(tmp)) {
                    o.write(c.toString().getBytes("UTF-8"));
                }
                if (!tmp.renameTo(f)) throw new Exception("写不了 " + f);
            }
            msg = name + "：已保存，重新启动游戏生效";
        } catch (Exception e) {
            msg = name + "：失败，" + e.getMessage();
        }
        toast(msg);
        refresh();
    }

    /* Whether the game has all files access, null when the system does not say. */
    private Boolean gameAccess(String pkg) {
        try {
            ApplicationInfo a = getPackageManager().getApplicationInfo(pkg, 0);
            AppOpsManager ops = getSystemService(AppOpsManager.class);
            int m = ops.unsafeCheckOpNoThrow("android:manage_external_storage", a.uid, pkg);
            if (m == AppOpsManager.MODE_ALLOWED) return true;
            if (m == AppOpsManager.MODE_DEFAULT)
                return getPackageManager().checkPermission("android.permission.MANAGE_EXTERNAL_STORAGE", pkg)
                        == PackageManager.PERMISSION_GRANTED;
            return false;
        } catch (Exception e) {
            return null;
        }
    }

    private void allFilesSettings(String pkg) {
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + pkg)));
        } catch (Exception e) {
            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    private static File shared() {
        return new File(Environment.getExternalStorageDirectory(), "panvk");
    }

    private static File conf(String pkg) {
        return new File(shared(), pkg + ".conf");
    }

    private static String read(File f) {
        if (!f.isFile()) return "";
        try (FileInputStream in = new FileInputStream(f)) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] buf = new byte[4096];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
            return out.toString("UTF-8");
        } catch (Exception e) {
            return "";
        }
    }

    private static String value(String conf, String key) {
        String v = null;
        for (String line : conf.split("\n"))
            if (line.trim().startsWith(key + "=")) v = line.trim().substring(key.length() + 1).trim();
        return v;
    }

    private static int parse(String s, int def) {
        try {
            return Integer.parseInt(s.trim());
        } catch (NumberFormatException e) {
            return def;
        }
    }

    private static long parseLong(String s) {
        try {
            return Long.parseLong(s.trim());
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    private void droidDeckSettings() {
        new AlertDialog.Builder(this)
                .setTitle("DroidDeck 设置")
                .setMessage("本应用的 .conf 文件不会直接修改 DroidDeck 的设置。Proton 游戏的提前深度测试需要 exp570 或更新的驱动。\n\n"
                        + "1. 在 DroidDeck 中打开 Steam 设置 → Games → Game environment。\n"
                        + "2. 选择全部 Proton 游戏或单个游戏，添加环境变量并选 Custom。\n"
                        + "3. 分别填写名称和值，保存后完全退出并重新启动游戏。\n\n"
                        + "名称  " + EARLY_ZS.key + "\n值  0 关，1 开\n\n"
                        + "要恢复继承，请选 Restore inherited settings 删除覆盖。Remove 会取消该变量。")
                .setPositiveButton("复制变量名", (d, w) -> {
                    getSystemService(ClipboardManager.class).setPrimaryClip(
                            ClipData.newPlainText(EARLY_ZS.title, EARLY_ZS.key));
                    if (android.os.Build.VERSION.SDK_INT < 33) toast("已复制变量名");
                })
                .setNegativeButton("关闭", null).show();
    }

    private void chooseApp() {
        PackageManager pm = getPackageManager();
        List<ApplicationInfo> apps = new ArrayList<>();
        for (ApplicationInfo a : pm.getInstalledApplications(0))
            if ((a.flags & ApplicationInfo.FLAG_SYSTEM) == 0 && !a.packageName.equals(getPackageName())) apps.add(a);
        apps.sort((x, y) -> pm.getApplicationLabel(x).toString().compareToIgnoreCase(pm.getApplicationLabel(y).toString()));
        String[] items = new String[apps.size()];
        for (int i = 0; i < items.length; i++)
            items[i] = pm.getApplicationLabel(apps.get(i)) + "\n" + apps.get(i).packageName;
        new AlertDialog.Builder(this).setTitle("添加应用").setItems(items, (dialog, which) -> {
            Set<String> set = new HashSet<>(prefs.getStringSet("apps", new HashSet<>()));
            set.add(apps.get(which).packageName);
            prefs.edit().putStringSet("apps", set).apply();
            refresh();
        }).show();
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_DLL || result != RESULT_OK || data == null || data.getData() == null) return;
        Uri uri = data.getData();
        if (!shared().isDirectory() && !shared().mkdirs()) {
            toast("建不了 " + shared());
            return;
        }
        File tmp = new File(shared(), "Lossless.dll.tmp");
        try (InputStream in = getContentResolver().openInputStream(uri); OutputStream out = new FileOutputStream(tmp)) {
            byte[] buf = new byte[1 << 16];
            int n;
            while ((n = in.read(buf)) > 0) out.write(buf, 0, n);
        } catch (Exception e) {
            toast("读不了这个文件：" + e.getMessage());
            tmp.delete();
            return;
        }
        String why = checkPe(tmp);
        if (why != null) {
            toast(why);
            tmp.delete();
            return;
        }
        if (!tmp.renameTo(dll())) {
            toast("保存失败");
            tmp.delete();
            return;
        }
        toast("已导入 Lossless.dll");
        refresh();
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

    private static File dll() {
        return new File(shared(), "Lossless.dll");
    }

    private static String sha256(File f) {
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

    private String label(String pkg) {
        try {
            return getPackageManager().getApplicationLabel(getPackageManager().getApplicationInfo(pkg, 0)).toString();
        } catch (PackageManager.NameNotFoundException e) {
            return pkg;
        }
    }

    private TextView text(String s, int sp, boolean bold) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(sp);
        if (bold) t.setTypeface(Typeface.DEFAULT_BOLD);
        t.setPadding(0, dp(4), 0, dp(4));
        return t;
    }

    private int dp(int v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }

    private void toast(String s) {
        Toast.makeText(this, s, Toast.LENGTH_LONG).show();
    }
}
