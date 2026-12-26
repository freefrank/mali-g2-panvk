/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * O3 驱动助手 (G2 补帧 up to 0.5): settings of the mali-g2 panvk driver for every game or one game (Store), and what the
 * driver writes back (Status). No root: this app needs all files access to write the shared folder, and the game needs
 * it to read there. Nothing of Lossless Scaling is in this app. With root (KernelSU) only: Root.
 * This page: the games. GameActivity: one game's settings. MoreActivity: what is not needed every day.
 */
package io.github.freefrank.g2fg;

import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.graphics.drawable.Drawable;
import android.text.Editable;
import android.text.TextWatcher;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.EditText;
import android.widget.LinearLayout;
import android.widget.ListView;

import java.text.Collator;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;

public class MainActivity extends Page {
    static final List<String> KNOWN = Arrays.asList(Store.TOTK, "io.github.freefrank.lostodyssey",
            "com.miHoYo.Yuanshen.nightly" /* Eden */);

    private Root.State root;

    @Override
    protected void onResume() {
        super.onResume();
        // Also puts back what a script left behind.
        if (Root.known(this)) new Thread(() -> {
            Root.State s = Root.query(this);
            runOnUiThread(() -> show(s));
        }).start();
    }

    private void show(Root.State s) {
        boolean change = active(s) != null || active(root) != null;
        root = s;
        if (change && !isDestroyed()) rebuild();
    }

    /* What the root functions are doing now, or null. */
    private String active(Root.State s) {
        if (s == null) return null;
        String t = s.lockPkg() == null ? "" : label(s.lockPkg()) + "：GPU 锁频 " + s.lockText();
        if (s.bigPkg() != null) t += (t.isEmpty() ? "" : "\n") + label(s.bigPkg()) + "：放大核" + s.bigText();
        return t.isEmpty() ? null : t;
    }

    @Override
    void build() {
        header(getString(R.string.app_name), null, false, button("更多", false, () -> startActivity(new Intent(this, MoreActivity.class))));
        if (!Store.access()) ownAccessNotice();
        String now = active(root);
        if (now != null) notice("性能功能已打开", now, "全部放开", () -> new Thread(() -> {
            boolean ok = Root.release(this);
            Root.State s = Root.query(this);
            runOnUiThread(() -> {
                toast(ok ? "已还给系统" : "没有 root");
                show(s);
            });
        }).start());

        section("通用设置");
        card().addView(row(icon(Store.ALL), "所有游戏", summary(Store.ALL), value("", false), () -> game(Store.ALL)));

        section("我的游戏");
        Set<String> games = packages();
        if (games.isEmpty()) note("还没有游戏。点下面的按钮添加。");
        else {
            LinearLayout c = card();
            for (String pkg : games) {
                String about = summary(pkg);
                Access a = gameAccess(pkg);
                if (a == Access.CAN_ASK) about += "\n需要授权，设置才会生效";
                else if (a == Access.NEVER) about += "\n这个应用读不到设置";
                String last = Store.access() ? new Status(pkg).brief() : null;
                if (last != null) about += "\n" + last;
                View start = button("启动", false, () -> launch(pkg));
                start.setContentDescription("启动 " + label(pkg));
                c.addView(row(icon(pkg), label(pkg), about, start, () -> game(pkg)));
            }
        }
        wide("添加游戏", this::addGame);
        note("点游戏可以单独设置。改完后，完全退出游戏再打开才生效。");
    }

    private void game(String pkg) {
        startActivity(new Intent(this, GameActivity.class).putExtra(GameActivity.PKG, pkg));
    }

    /* The options that are set, in one line. */
    private String summary(String pkg) {
        boolean all = Store.ALL.equals(pkg);
        List<String> s = new ArrayList<>();
        Map<String, Integer> conf = Store.load(pkg);
        for (Store.Option o : Store.OPTIONS) {
            Integer v = conf.get(o.key);
            if (v == null || o == Store.HUD_POS || o == Store.HUD_SIZE) continue;
            s.add(o == Store.MODE && v != 0 ? o.name(v) : o.title + " " + o.name(v));
        }
        String r = Root.describe(this, pkg);
        if (!r.isEmpty()) s.add(r);
        return s.isEmpty() ? all ? "使用驱动默认设置" : "跟随「所有游戏」" : String.join(" · ", s);
    }

    private Set<String> packages() {
        Set<String> all = new LinkedHashSet<>(KNOWN);
        all.addAll(Root.prefs(this).getStringSet("apps", Collections.emptySet()));
        all.removeIf(p -> {
            try {
                getPackageManager().getApplicationInfo(p, 0);
                return false;
            } catch (PackageManager.NameNotFoundException e) {
                return true;
            }
        });
        return all;
    }

    private static final class App {
        final String pkg, label;

        App(String pkg, String label) {
            this.pkg = pkg;
            this.label = label;
        }

        /* What the search looks at. */
        @Override
        public String toString() {
            return label + "\n" + pkg;
        }
    }

    private void addGame() {
        new Thread(() -> {
            PackageManager pm = getPackageManager();
            Set<String> have = packages();
            List<App> apps = new ArrayList<>();
            for (ApplicationInfo a : pm.getInstalledApplications(0))
                if ((a.flags & ApplicationInfo.FLAG_SYSTEM) == 0 && !a.packageName.equals(getPackageName())
                        && !have.contains(a.packageName) && pm.getLaunchIntentForPackage(a.packageName) != null)
                    apps.add(new App(a.packageName, pm.getApplicationLabel(a).toString()));
            Collator order = Collator.getInstance(Locale.CHINA);
            apps.sort((x, y) -> order.compare(x.label, y.label));
            runOnUiThread(() -> {
                if (!isFinishing() && !isDestroyed()) addGame(apps);
            });
        }).start();
    }

    private void addGame(List<App> apps) {
        List<App> shown = new ArrayList<>(apps);
        ArrayAdapter<App> adapter = new ArrayAdapter<App>(this, 0, shown) {
            @Override
            public View getView(int at, View old, ViewGroup parent) {
                App a = getItem(at);
                Drawable i = icon(a.pkg);
                return row(i, a.label, null, null, null);
            }
        };
        LinearLayout box = new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        EditText find = new EditText(this);
        find.setHint("搜索应用");
        find.setSingleLine(true);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, dp(48));
        p.setMargins(dp(20), dp(8), dp(20), 0);
        box.addView(find, p);
        ListView list = new ListView(this);
        list.setDivider(null);
        list.setAdapter(adapter);
        box.addView(list, new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT, 0, 1));
        AlertDialog d = new AlertDialog.Builder(this).setTitle("添加游戏").setView(box).setNegativeButton("取消", null).create();
        find.addTextChangedListener(new TextWatcher() {
            public void beforeTextChanged(CharSequence s, int a, int b, int c) {}
            public void onTextChanged(CharSequence s, int a, int b, int c) {}
            public void afterTextChanged(Editable e) {
                String want = e.toString().trim().toLowerCase(Locale.ROOT);
                shown.clear();
                for (App a : apps)
                    if (a.toString().toLowerCase(Locale.ROOT).contains(want)) shown.add(a);
                adapter.notifyDataSetChanged();
            }
        });
        list.setOnItemClickListener((l, v, at, id) -> {
            Set<String> set = new HashSet<>(Root.prefs(this).getStringSet("apps", Collections.emptySet()));
            set.add(shown.get(at).pkg);
            Root.prefs(this).edit().putStringSet("apps", set).apply();
            d.dismiss();
            rebuild();
        });
        d.show();
    }
}
