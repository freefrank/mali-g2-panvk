/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * The settings of one game, or of every game. A change is saved at once. What is inherited is grey, what is set here is
 * hot and can be taken back.
 */
package io.github.freefrank.g2fg;

import android.view.View;
import android.view.ViewGroup;
import android.widget.LinearLayout;
import android.widget.PopupMenu;
import android.widget.SeekBar;
import android.widget.TextView;

import java.util.ArrayList;
import java.util.Arrays;
import java.util.LinkedHashMap;
import java.util.List;
import java.util.Map;

final class GamePane {
    private final MainActivity a;
    private final String pkg;
    private final boolean all;
    private final Map<String, Integer> conf;
    private int room; // px for a row

    GamePane(MainActivity a, String pkg) {
        this.a = a;
        this.pkg = pkg;
        all = Store.ALL.equals(pkg);
        conf = Store.load(pkg);
    }

    void fill() {
        Status last = all || !Store.access() ? null : new Status(pkg);
        String about = "对所有游戏生效，单独设过的除外";
        if (!all) {
            about = last == null || !last.found ? "还没有运行记录" : "上次运行 " + last.when();
            if (last != null && last.rate() > 0) about += " · " + last.rate() + " fps" + (last.generated() ? "（补帧前 " + last.fps + "）" : "");
        }
        LinearLayout top = a.top(a.icon(pkg), a.label(pkg), about);
        if (!all) top.addView(a.button("启动", R.drawable.ic_play_dark, true, () -> a.launch(pkg)));
        boolean own = !conf.isEmpty() || Root.prefs(a).contains("big." + pkg) || Root.lock(a, pkg) > 0;
        boolean added = !all && !MainActivity.KNOWN.contains(pkg);
        if (own || added) {
            View[] menu = new View[1];
            menu[0] = a.round(R.drawable.ic_menu, "更多操作", 0, () -> {
                PopupMenu m = new PopupMenu(a, menu[0]);
                if (own) m.getMenu().add("恢复默认").setOnMenuItemClickListener(i -> reset());
                if (added) m.getMenu().add("从列表移除").setOnMenuItemClickListener(i -> remove());
                m.show();
            });
            ((LinearLayout.LayoutParams) menu[0].getLayoutParams()).setMarginEnd(a.dp(-10));
            top.addView(menu[0]);
        }

        LinearLayout page = a.detail();
        Ui.Access access = all ? Ui.Access.YES : a.gameAccess(pkg);
        if (!Store.access()) page.addView(a.notice("先开启文件权限", "没有它存不了设置", "开启", () -> a.allFilesSettings(a.getPackageName())));
        else if (access == Ui.Access.CAN_ASK)
            page.addView(a.notice("这个游戏还读不到设置", "给它开启「所有文件访问」后才生效", "开启", () -> a.allFilesSettings(pkg)));
        else if (access == Ui.Access.NEVER)
            page.addView(a.notice("这个应用读不到设置", "它不支持「所有文件访问」，只有「高级」里的项有效", null, null));

        LinearLayout[] half = a.halves();
        room = half[0] == half[1] ? a.room() : (a.room() - a.dp(20)) / 2;
        if (Store.access()) options(half, last);
        advanced(half[1]);
        if (last != null) {
            LinearLayout g = a.group(half[1], null);
            if (a.fold(g, "诊断信息", null)) g.addView(a.block("包名：" + pkg + "\n" + last.details()));
        }
        TextView note = a.text((all ? "橙色是你改过的，点旁边的箭头还原。" : "灰色跟随「所有游戏」，橙色是单独设置，点旁边的箭头还原。") + "改动立即保存，重开游戏后生效。", 12, R.color.ink2);
        note.setPadding(a.dp(4), a.dp(16), a.dp(4), 0);
        note.setLineSpacing(a.dp(3), 1);
        page.addView(note);
    }

    private void options(LinearLayout[] half, Status last) {
        int mode = Store.effective(pkg, Store.MODE);
        LinearLayout g = a.group(half[0], "流畅度");
        option(g, Store.MODE);
        if (conf.containsKey(Store.KEY_FLOW)) flow(g);
        if (mode != 0 || conf.containsKey(Store.REFRESH.key)) option(g, Store.REFRESH);
        option(g, Store.LIMIT);
        if (mode == Store.LSFG && !Store.dll().isFile())
            half[0].addView(a.notice("LSFG 还缺 Lossless.dll", "现在会改用驱动补帧", "导入", () -> a.pickDll(true)));
        else if (mode == Store.LSFG && last != null && last.driver != null && !last.lsfg)
            half[0].addView(a.notice("上次运行的驱动不带 LSFG", "会改用驱动补帧", null, null));

        g = a.group(half[0], "帧率显示");
        option(g, Store.HUD);
        boolean hud = Store.effective(pkg, Store.HUD) != 0;
        if (hud || conf.containsKey(Store.HUD_POS.key)) option(g, Store.HUD_POS);
        if (hud || conf.containsKey(Store.HUD_SIZE.key)) option(g, Store.HUD_SIZE);

        g = a.group(half[1], "画质与性能");
        option(g, Store.EARLY_ZS);
        option(g, Store.ANISO);
        if (last != null && last.driver != null && last.earlyZs == null)
            half[1].addView(a.notice("上次运行的驱动没有提前深度测试", "换成更新的驱动才生效", null, null));
    }

    private void option(LinearLayout group, Store.Option o) {
        Integer v = conf.get(o.key);
        int now = v != null ? v : Store.inherited(pkg, o);
        View control;
        if (o.values.length == 2) {
            control = new Skin.Toggle(a, o.title, now != 0, v != null, i -> pick(o, i));
        } else {
            List<String> names = Arrays.asList(o.names);
            int at = -1; // a value written by hand need not be one of those offered
            for (int i = 0; i < o.values.length; i++) if (o.values[i] == now) at = i;
            control = new Skin.Choices(a, o.title, names, at, v != null, i -> pick(o, o.values[i]));
            control.measure(0, 0);
            TextView t = a.text(o.title, 15, R.color.ink);
            t.measure(0, 0);
            int left = room - a.dp(40) - t.getMeasuredWidth() - a.dp(44); // the way back takes its room when it is not there too
            if (control.getMeasuredWidth() > left || at < 0)
                control = a.drop(o.title, names, at, o.name(now), v != null, i -> pick(o, o.values[i]));
        }
        View end = control;
        group.addView(a.row(o.title, o.about, end, v == null ? null : () -> set(o.key, null),
                end instanceof Skin.Choices ? null : end::performClick));
    }

    private void pick(Store.Option o, int value) {
        if (o == Store.MODE && value == Store.LSFG && !Store.dll().isFile()) {
            a.fillSoon();
            a.ask("需要 Lossless.dll", "LSFG 来自 Lossless Scaling。请选你自己购买的那份里的 Lossless.dll，它只存在这台设备上。",
                    "选择文件", () -> a.pickDll(true));
            return;
        }
        set(o.key, value);
    }

    private void set(String key, Integer value) {
        String why = Store.set(pkg, key, value);
        if (why != null) a.toast("保存失败：" + why);
        a.fillSoon();
    }

    /* The LSFG motion search's resolution: 25..100 in steps of 5. */
    private void flow(LinearLayout group) {
        SeekBar bar = new SeekBar(a);
        bar.setMax(15);
        bar.setProgress(Math.max(0, Math.min(15, (conf.get(Store.KEY_FLOW) - 25) / 5)));
        bar.setContentDescription("LSFG 精细度");
        TextView now = a.text(conf.get(Store.KEY_FLOW) + "%", 17, R.color.hot);
        now.setTypeface(a.digits);
        now.setMinWidth(a.dp(44));
        now.setGravity(android.view.Gravity.END);
        LinearLayout end = a.horizontal();
        end.addView(bar, Ui.size(Math.min(a.dp(200), room * 2 / 5), a.dp(44), 0));
        end.addView(now);
        bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
            private boolean held;

            public void onProgressChanged(SeekBar s, int p, boolean user) {
                now.setText(25 + 5 * p + "%");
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
                if (why != null) a.toast("保存失败：" + why);
            }
        });
        group.addView(a.row("精细度", "越低越省电，画面越糊", end, null, null));
    }

    /* With root only. What is set shows while the part is closed too. */
    private void advanced(ViewGroup into) {
        LinearLayout g = a.group((LinearLayout) into, null);
        String on = Root.describe(a, pkg);
        if (!a.fold(g, "高级", on.isEmpty() ? "放大核、GPU 锁频，需要 root" : on)) return;
        String key = "big." + pkg;
        boolean own = Root.prefs(a).contains(key);
        g.addView(a.row("放大核", "发热降频变卡时，把一个忙的线程移到最大的核；没改善会自动还原。多耗约 0.5 W",
                new Skin.Toggle(a, "放大核", Root.big(a, pkg), own, i -> {
                    Root.prefs(a).edit().putInt(key, i).apply();
                    a.fillSoon();
                }), !own ? null : () -> {
                    Root.prefs(a).edit().remove(key).apply();
                    a.fill();
                }, null));
        if (!all) clock(g);
        g.addView(a.block("只在从这里点「启动」打开游戏时生效；离开游戏会自动还给系统。"));
    }

    private void clock(LinearLayout g) {
        long hz = Root.lock(a, pkg);
        List<Long> clocks = new ArrayList<>(Root.clocks(a));
        String about = "锁低省电，锁高更热。" + Root.HOT / 1000 + " °C 自动放开";
        if (clocks.isEmpty()) {
            g.addView(a.row("GPU 锁频", about, a.button("检查 root", 0, false, () -> a.askRoot(a::fill)), null, null));
            return;
        }
        clocks.add(0, 0L);
        List<String> names = new ArrayList<>();
        for (long c : clocks) names.add(c == 0 ? "不锁" : c / 1000000 + " MHz");
        g.addView(a.row("GPU 锁频", about, a.drop("GPU 锁频", names, clocks.indexOf(hz), hz == 0 ? "不锁" : hz / 1000000 + " MHz", hz > 0, i -> {
            Root.prefs(a).edit().putLong("gpu." + pkg, clocks.get(i)).apply();
            a.fill();
        }), null, null));
    }

    private boolean reset() {
        a.ask("恢复默认？", all ? "清除「所有游戏」的设置。各个游戏单独设的不变。" : "清除「" + a.label(pkg) + "」单独设的项，改为跟随「所有游戏」。",
                "恢复默认", () -> {
                    clear();
                    a.fill();
                });
        return true;
    }

    private boolean clear() {
        String why = Store.access() ? Store.save(pkg, new LinkedHashMap<>()) : null;
        if (why != null) a.toast("保存失败：" + why);
        else Root.prefs(a).edit().remove("gpu." + pkg).remove("big." + pkg).apply();
        return why == null;
    }

    private boolean remove() {
        a.ask("从列表移除？", "「" + a.label(pkg) + "」单独设的项也会清除。不会卸载游戏。", "移除", () -> {
            if (clear()) a.forget(pkg);
        });
        return true;
    }
}
