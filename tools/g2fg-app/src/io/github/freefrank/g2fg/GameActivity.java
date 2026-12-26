/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * The settings of one game, or of every game. A change is saved at once.
 */
package io.github.freefrank.g2fg;

import android.app.AlertDialog;
import android.os.Bundle;
import android.widget.LinearLayout;
import android.widget.SeekBar;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;
import java.util.Set;

public class GameActivity extends Page {
    static final String PKG = "pkg";

    private String pkg;
    private boolean all;
    private Map<String, Integer> conf;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        pkg = getIntent().getStringExtra(PKG);
        if (pkg == null) pkg = Store.ALL;
        all = Store.ALL.equals(pkg);
    }

    @Override
    void build() {
        conf = Store.load(pkg);
        header(label(pkg), all ? null : icon(pkg), true, all ? null : button("启动", true, () -> launch(pkg)));
        if (!Store.access()) {
            ownAccessNotice();
        } else {
            Access a = all ? Access.YES : gameAccess(pkg);
            if (a == Access.CAN_ASK)
                notice("这个游戏还读不到设置", "给它打开「所有文件访问」，下面的设置才会生效。", "去开启", () -> allFilesSettings(pkg));
            else if (a == Access.NEVER)
                notice("这个应用读不到设置", "它不支持「所有文件访问」，除了「高级」里的项，下面的设置对它无效。", null, null);
            note(all ? "对所有游戏生效。某个游戏单独设过的项，以那个游戏的为准。" : "没有单独设的项跟随「所有游戏」。改完后重新打开游戏生效。");
            options();
        }
        advanced();
        if (!all && Store.access()) {
            LinearLayout c = card();
            if (fold(c, "诊断信息", "上次运行的帧率、驱动版本和读到的设置"))
                c.addView(block("包名：" + pkg + "\n" + new Status(pkg).details()));
        }
        if (!conf.isEmpty() || own()) wide("恢复默认", this::reset);
        if (!all && !MainActivity.KNOWN.contains(pkg)) wide("从列表移除", this::remove);
    }

    private void options() {
        Status last = all ? null : new Status(pkg);
        section("流畅度");
        LinearLayout c = card();
        option(c, Store.MODE);
        int mode = Store.effective(pkg, Store.MODE);
        if (conf.containsKey(Store.KEY_FLOW)) flow(c);
        if (mode != 0 || conf.containsKey(Store.REFRESH.key)) option(c, Store.REFRESH);
        option(c, Store.LIMIT);
        if (mode == Store.LSFG && !Store.dll().isFile())
            notice("还缺 Lossless.dll", "没有它时会改用驱动补帧。", "导入", this::pickDll);
        else if (mode == Store.LSFG && last != null && last.driver != null && !last.lsfg)
            notice("上次运行的驱动不带 LSFG", "这时会改用驱动补帧。", null, null);

        section("画质与性能");
        c = card();
        option(c, Store.EARLY_ZS);
        option(c, Store.ANISO);
        if (last != null && last.driver != null && last.earlyZs == null)
            notice("上次运行的驱动不支持提前深度测试", "这一项要换成更新的驱动才会生效。", null, null);

        section("帧率显示");
        c = card();
        option(c, Store.HUD);
        boolean hud = Store.effective(pkg, Store.HUD) != 0;
        if (hud || conf.containsKey(Store.HUD_POS.key)) option(c, Store.HUD_POS);
        if (hud || conf.containsKey(Store.HUD_SIZE.key)) option(c, Store.HUD_SIZE);
    }

    private void option(LinearLayout card, Store.Option o) {
        Integer v = conf.get(o.key);
        int without = Store.inherited(pkg, o);
        String now = v != null ? o.name(v) : (all ? "默认 · " : "跟随 · ") + o.name(without);
        card.addView(row(null, o.title, o.about, value(now, v != null), () -> {
            List<String> names = new ArrayList<>();
            names.add((all ? "驱动默认（" : "跟随「所有游戏」（") + o.name(without) + "）");
            Collections.addAll(names, o.names);
            int at = v == null ? 0 : -1;
            for (int i = 0; v != null && i < o.values.length; i++)
                if (o.values[i] == v) at = i + 1;
            choose(o.title, names, at, i -> pick(o, i == 0 ? null : o.values[i - 1]));
        }));
    }

    private void pick(Store.Option o, Integer value) {
        if (o == Store.MODE && value != null && value == Store.LSFG && !Store.dll().isFile()) {
            new AlertDialog.Builder(this).setTitle("需要 Lossless.dll")
                    .setMessage("LSFG 来自 Lossless Scaling。请选你自己购买的那份里的 Lossless.dll，它只存在这台设备上。")
                    .setPositiveButton("选择文件", (d, w) -> pickDll())
                    .setNegativeButton("取消", null).show();
            return;
        }
        set(o.key, value);
    }

    /* The user came for LSFG: choose it now that it can work, unless it is the one in use already. */
    @Override
    void dllImported() {
        if (Store.effective(pkg, Store.MODE) != Store.LSFG) set(Store.MODE.key, Store.LSFG);
    }

    private void set(String key, Integer value) {
        String why = Store.set(pkg, key, value);
        if (why != null) toast("保存失败：" + why);
        rebuild();
    }

    /* The LSFG motion search's resolution: 25..100 in steps of 5. */
    private void flow(LinearLayout card) {
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        box.setPadding(dp(16), dp(12), dp(16), dp(12));
        TextView title = text("", 16, R.color.ink);
        box.addView(title);
        TextView about = text("越低越省 GPU，画面越糊", 13, R.color.ink2);
        about.setPadding(0, dp(2), 0, dp(8));
        box.addView(about);
        SeekBar bar = new SeekBar(this);
        bar.setMax(15);
        bar.setProgress(Math.max(0, Math.min(15, (conf.get(Store.KEY_FLOW) - 25) / 5)));
        title.setText("LSFG 精细度  " + conf.get(Store.KEY_FLOW) + "%");
        bar.setContentDescription("LSFG 精细度");
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            private boolean held;

            public void onProgressChanged(SeekBar s, int p, boolean user) {
                title.setText("LSFG 精细度  " + (25 + 5 * p) + "%");
                if (user && !held) save(p); // by key, not by finger
            }
            public void onStartTrackingTouch(SeekBar s) {
                held = true;
            }
            public void onStopTrackingTouch(SeekBar s) {
                held = false;
                save(s.getProgress());
            }
            private void save(int p) {
                String why = Store.set(pkg, Store.KEY_FLOW, 25 + 5 * p);
                if (why != null) toast("保存失败：" + why);
            }
        });
        box.addView(bar);
        card.addView(box);
    }

    /* With root only. What is set shows while the part is closed too. */
    private void advanced() {
        LinearLayout c = card();
        ((LinearLayout.LayoutParams) c.getLayoutParams()).topMargin = dp(20);
        String on = Root.describe(this, pkg);
        if (!fold(c, "高级", on.isEmpty() ? "放大核、GPU 锁频，需要 root" : on)) return;
        String key = "big." + pkg;
        int big = Root.prefs(this).getInt(key, all ? 0 : 2);
        boolean every = Root.prefs(this).getInt("big." + Store.ALL, 0) == 1;
        c.addView(row(null, "放大核", "平板发热降频、游戏变卡时，把一个忙的线程移到最大的核上。没有改善会自动还原。生效时整机多耗约 0.5 W，平时不卡就不用开",
                value(big == 2 ? "跟随 · " + (every ? "开启" : "关闭") : big == 1 ? "开启" : "关闭", big == 1), () -> {
            List<String> names = new ArrayList<>();
            if (!all) names.add("跟随「所有游戏」（" + (every ? "开启" : "关闭") + "）");
            names.add("关闭");
            names.add("开启");
            int skip = all ? 0 : 1;
            choose("放大核", names, big == 2 ? 0 : big + skip, i -> {
                if (i < skip || (all && i == 0)) Root.prefs(this).edit().remove(key).apply();
                else Root.prefs(this).edit().putInt(key, i - skip).apply();
                rebuild();
            });
        }));
        if (!all) {
            long hz = Root.lock(this, pkg);
            c.addView(row(null, "GPU 锁频", "固定 GPU 频率：锁低省电，锁高更热。机身到 " + Root.HOT / 1000 + " °C 会自动放开",
                    value(hz > 0 ? hz / 1000000 + " MHz" : "不锁", hz > 0), this::chooseClock));
        }
        c.addView(block("只有从这个 APP 里点「启动」打开游戏时才生效。切到别的应用或退出游戏，会自动还给系统。"));
    }

    private void chooseClock() {
        List<Long> clocks = Root.clocks(this);
        if (clocks.isEmpty()) {
            toast("正在检查 root…");
            new Thread(() -> {
                boolean ok = Root.query(this) != null;
                runOnUiThread(() -> {
                    if (isFinishing() || isDestroyed()) return;
                    if (ok && !Root.clocks(this).isEmpty()) chooseClock();
                    else toast("没有 root：先在 KernelSU 管理器里允许「" + getString(R.string.app_name) + "」");
                });
            }).start();
            return;
        }
        List<String> names = new ArrayList<>();
        names.add("不锁");
        for (long hz : clocks) names.add(hz / 1000000 + " MHz");
        clocks.add(0, 0L);
        choose("GPU 锁频", names, clocks.indexOf(Root.lock(this, pkg)), i -> {
            Root.prefs(this).edit().putLong("gpu." + pkg, clocks.get(i)).apply();
            rebuild();
        });
    }

    /* Whether the game has a root setting of its own. */
    private boolean own() {
        return Root.prefs(this).contains("big." + pkg) || Root.lock(this, pkg) > 0;
    }

    private void reset() {
        new AlertDialog.Builder(this).setTitle("恢复默认？")
                .setMessage(all ? "清除「所有游戏」的设置。各个游戏单独设的不变。" : "清除「" + label(pkg) + "」单独设的项，改为跟随「所有游戏」。")
                .setPositiveButton("恢复默认", (d, w) -> {
                    clear();
                    rebuild();
                })
                .setNegativeButton("取消", null).show();
    }

    private boolean clear() {
        String why = Store.access() ? Store.save(pkg, new LinkedHashMap<>()) : null;
        if (why != null) toast("保存失败：" + why);
        else Root.prefs(this).edit().remove("gpu." + pkg).remove("big." + pkg).apply();
        return why == null;
    }

    private void remove() {
        new AlertDialog.Builder(this).setTitle("从列表移除？")
                .setMessage("「" + label(pkg) + "」单独设的项也会清除。不会卸载游戏。")
                .setPositiveButton("移除", (d, w) -> {
                    if (!clear()) return;
                    Set<String> set = new HashSet<>(Root.prefs(this).getStringSet("apps", Collections.emptySet()));
                    set.remove(pkg);
                    Root.prefs(this).edit().putStringSet("apps", set).apply();
                    finish();
                })
                .setNegativeButton("取消", null).show();
    }
}
