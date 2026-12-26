/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * O3 驱动助手 (G2 补帧 up to 0.5): settings of the mali-g2 panvk driver for every game or one game (Store), and what the
 * driver writes back (Status). No root: this app needs all files access to write the shared folder, and the game needs
 * it to read there. Nothing of Lossless Scaling is in this app. With root (KernelSU) only: Root.
 *
 * One page with two layouts, by whether it is wider than high: the games on the left and the chosen one's settings on
 * the right, or one of the two at a time. The tablet and both screens of a wide foldable (Xiaomi 18 Fold: 1712x1168 and
 * 2364x1672) have nearly the same shape, so these two are enough; what is chosen stays when the device folds or turns.
 */
package io.github.freefrank.g2fg;

import android.app.AlertDialog;
import android.content.Intent;
import android.content.pm.ApplicationInfo;
import android.content.pm.PackageManager;
import android.content.res.Configuration;
import android.graphics.Insets;
import android.graphics.drawable.Drawable;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.Editable;
import android.text.SpannableString;
import android.text.TextWatcher;
import android.text.style.ForegroundColorSpan;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.ArrayAdapter;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ScrollView;
import android.widget.TextView;

import java.text.Collator;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.LinkedHashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Objects;
import java.util.Set;

public class MainActivity extends Ui {
    static final List<String> KNOWN = Arrays.asList(Store.TOTK, "io.github.freefrank.lostodyssey",
            "com.miHoYo.Yuanshen.nightly" /* Eden */);
    static final String MORE = "more"; // chosen instead of a game
    private static final int PICK_DLL = 1;
    private static final int EVERY = 2500; // ms between looks at the GPU, while this page is in front

    private final Handler clock = new Handler(Looper.getMainLooper());
    private final ArrayList<String> open = new ArrayList<>(); // the folded parts that are open
    private String chosen;
    private boolean front, wide, low, dllForGame, byItself; // byItself: chosen by the wide layout, not by the user
    private int listAt; // where the list was when a game was opened from it, px
    private Root.State root;
    private boolean rooted; // there is root, as far as is known: the strip has its place before the first numbers come

    private FrameLayout frame;
    private Insets bars = Insets.NONE;
    private LinearLayout list, detail; // what is in the two columns; in one column the same
    private ScrollView detailScroll;
    private int listWidth, detailWidth; // px
    private final TextView[] numbers = new TextView[3];
    private final Skin.Spark[] sparks = new Skin.Spark[3];

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        rooted = Root.known(this);
        if (saved != null) {
            chosen = saved.getString("chosen");
            dllForGame = saved.getBoolean("dll");
            byItself = saved.getBoolean("byItself");
            open.addAll(saved.getStringArrayList("open"));
        }
        frame = new FrameLayout(this);
        getWindow().setDecorFitsSystemWindows(false);
        frame.setOnApplyWindowInsetsListener((v, in) -> {
            Insets i = in.getInsets(WindowInsets.Type.systemBars() | WindowInsets.Type.displayCutout() | WindowInsets.Type.ime());
            if (!i.equals(bars)) {
                bars = i;
                arrange(where());
            }
            return WindowInsets.CONSUMED;
        });
        setContentView(frame);
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putString("chosen", chosen);
        out.putBoolean("dll", dllForGame);
        out.putBoolean("byItself", byItself);
        out.putStringArrayList("open", open);
    }

    @Override
    protected void onResume() {
        super.onResume();
        front = true;
        arrange(where());
        if (Root.known(this)) look(true); // the first look also puts back what a script left behind
    }

    @Override
    protected void onPause() {
        super.onPause();
        front = false;
        clock.removeCallbacksAndMessages(null);
    }

    @Override
    public void onConfigurationChanged(Configuration c) {
        super.onConfigurationChanged(c);
        arrange(where());
    }

    @Override
    public void onBackPressed() {
        if (!wide && chosen != null) choose(null);
        else super.onBackPressed();
    }

    private int where() {
        return detailScroll == null ? 0 : detailScroll.getScrollY();
    }

    /* Sets the page up for the room there is, scrolled to where. */
    private void arrange(int scrolled) {
        android.graphics.Rect b = getWindowManager().getCurrentWindowMetrics().getBounds();
        int w = b.width() - bars.left - bars.right, h = b.height();
        wide = b.width() > h;
        low = h < dp(480); // a phone or a folded one on its side: the numbers without their lines
        frame.removeAllViews();
        list = vertical();
        detail = vertical();
        listWidth = wide ? Math.max(dp(212), Math.min(dp(348), w * 36 / 100)) : w;
        detailWidth = wide ? w - listWidth - 1 : w;
        list.setPadding(dp(wide ? 12 : 16), bars.top + dp(4), dp(wide ? 12 : 16), bars.bottom + dp(16));
        detail.setPadding(dp(wide ? 20 : 16), bars.top + dp(4), dp(wide ? 20 : 16), bars.bottom + dp(20));
        LinearLayout both = new LinearLayout(this);
        both.setPadding(bars.left, 0, bars.right, 0);
        detailScroll = new ScrollView(this);
        detailScroll.addView(detail);
        if (wide) {
            ScrollView s = new ScrollView(this);
            s.addView(list);
            both.addView(s, size(listWidth, MATCH, 0));
            View line = new View(this);
            line.setBackgroundColor(getColor(R.color.line));
            both.addView(line, size(1, MATCH, 0));
            both.addView(detailScroll, size(0, MATCH, 1));
            if (chosen == null) {
                chosen = Store.ALL;
                byItself = true;
            }
        } else {
            if (byItself) chosen = null;
            byItself = false;
            if (chosen == null) {
                detailScroll.removeAllViews();
                detailScroll.addView(list);
            }
            both.addView(detailScroll, size(MATCH, MATCH, 0));
        }
        frame.addView(both);
        fill();
        detailScroll.post(() -> detailScroll.scrollTo(0, scrolled));
    }

    /* Fills the columns from the files; where they are scrolled to stays. */
    final void fill() {
        if (isDestroyed()) return;
        if (wide || chosen == null) fillList();
        if (chosen == null) {
            detailScroll.setBackground(null);
            return;
        }
        detail.removeAllViews();
        detailScroll.setBackground(MORE.equals(chosen) || Store.ALL.equals(chosen) ? null
                : new Skin.Light(Skin.color(icon(chosen), getColor(R.color.thumb))));
        if (MORE.equals(chosen)) new MorePane(this).fill();
        else new GamePane(this, chosen).fill();
    }

    /* After a control has moved to its new place. */
    final void fillSoon() {
        clock.postDelayed(this::fill, Skin.MOVE + 20);
    }

    final void choose(String what) {
        if (Objects.equals(what, chosen)) return;
        if (chosen == null) listAt = where();
        chosen = what;
        byItself = false;
        if (!wide) arrange(what == null ? listAt : 0);
        else {
            fill();
            detailScroll.scrollTo(0, 0);
        }
        View shown = detailScroll.getChildAt(0);
        shown.setAlpha(0);
        shown.animate().alpha(1).setDuration(140);
    }

    final LinearLayout detail() { return detail; }

    final Root.State root() { return root; }

    final boolean isWide() { return wide; }

    final int room() { return detailWidth - detail.getPaddingLeft() - detail.getPaddingRight(); }

    /* Two halves next to each other if there is room for the rows in both, else twice the same one. */
    final LinearLayout[] halves() {
        if (room() < dp(760)) return new LinearLayout[] {detail, detail};
        LinearLayout both = new LinearLayout(this);
        both.setBaselineAligned(false);
        LinearLayout l = vertical(), r = vertical();
        both.addView(l, size(0, WRAP, 1));
        LinearLayout.LayoutParams p = size(0, WRAP, 1);
        p.setMarginStart(dp(20));
        both.addView(r, p);
        detail.addView(both);
        return new LinearLayout[] {l, r};
    }

    /* The top of the right side: a way back in one column, a picture, a name with a line below it; more is added to it. */
    final LinearLayout top(Drawable icon, String name, String about) {
        LinearLayout t = horizontal();
        t.setMinimumHeight(dp(64));
        if (!wide) {
            View back = round(R.drawable.ic_back, "返回", 0, () -> choose(null));
            ((LinearLayout.LayoutParams) back.getLayoutParams()).setMarginStart(dp(-10));
            t.addView(back);
        }
        if (icon != null) {
            LinearLayout.LayoutParams p = size(dp(40), dp(40), 0);
            p.setMarginEnd(dp(12));
            t.addView(picture(icon), p);
        }
        LinearLayout words = vertical();
        TextView n = line(name, 19, R.color.ink);
        n.setTypeface(medium);
        n.setAccessibilityHeading(true);
        words.addView(n);
        if (about != null) {
            TextView a = line(about, 12, R.color.ink2);
            a.setPadding(0, dp(5), 0, 0);
            words.addView(a);
        }
        t.addView(words, size(0, WRAP, 1));
        detail.addView(t);
        return t;
    }

    /* A row that opens and closes the rows after it; whether it is open. */
    final boolean fold(LinearLayout group, String title, String about) {
        String key = chosen + title;
        boolean is = open.contains(key);
        LinearLayout r = row(title, about, leads("", is ? R.drawable.ic_up : R.drawable.ic_down), null, () -> {
            if (!open.remove(key)) open.add(key);
            fill();
        });
        r.setStateDescription(is ? "已展开" : "已收起");
        group.addView(r);
        return is;
    }

    private void fillList() {
        list.removeAllViews();
        LinearLayout bar = horizontal();
        bar.setMinimumHeight(dp(52));
        SpannableString name = new SpannableString(getString(R.string.app_name));
        name.setSpan(new ForegroundColorSpan(getColor(R.color.hot)), 0, 2, 0);
        TextView n = line(name, 18, R.color.ink);
        n.setTypeface(medium);
        n.setPadding(dp(4), 0, 0, 0);
        bar.addView(n, size(0, WRAP, 1));
        bar.addView(round(R.drawable.ic_more, "更多", wide && MORE.equals(chosen) ? R.color.raised : 0, () -> choose(MORE)));
        list.addView(bar);

        meters();
        if (!Store.access()) list.addView(notice("需要文件权限", "设置要存进共享文件夹", "开启", () -> allFilesSettings(getPackageName())));
        String now = active(root);
        if (now != null) list.addView(notice(now, null, "放开", this::release));

        LinearLayout head = horizontal();
        head.setPadding(dp(4), dp(10), 0, 0);
        TextView t = text("我的游戏", 12, R.color.ink2);
        t.setTypeface(medium);
        t.setLetterSpacing(.04f);
        t.setAccessibilityHeading(true);
        head.addView(t, size(0, WRAP, 1));
        head.addView(round(R.drawable.ic_add, "添加游戏", 0, this::addGame));
        list.addView(head);
        LinearLayout rows = vertical();
        if (!wide) hairlines(rows, 54);
        rows.addView(gameRow(Store.ALL));
        for (String pkg : packages()) rows.addView(gameRow(pkg));
        list.addView(rows);
    }

    private View gameRow(String pkg) {
        boolean all = Store.ALL.equals(pkg), roomy = listWidth >= dp(300);
        LinearLayout r = horizontal();
        r.setMinimumHeight(dp(60));
        r.setPadding(dp(wide ? 8 : 4), 0, dp(wide ? 2 : 0), 0);
        r.setBackground(press(wide && pkg.equals(chosen) ? round(R.color.chosen, 12) : null, 12));
        r.setSelected(wide && pkg.equals(chosen));
        r.setOnClickListener(v -> choose(pkg));
        LinearLayout.LayoutParams p = size(dp(38), dp(38), 0);
        p.setMarginEnd(dp(12));
        r.addView(picture(icon(pkg)), p);

        Status last = all || !Store.access() ? null : new Status(pkg);
        LinearLayout words = vertical();
        words.addView(line(label(pkg), 15, R.color.ink));
        Access a = all ? Access.YES : gameAccess(pkg);
        String set = summary(pkg), when = last == null ? null : last.when();
        String about = a == Access.CAN_ASK ? "需要授权" : a == Access.NEVER ? "读不到设置" : set != null ? set : all ? "驱动默认" : "跟随默认";
        if (roomy && a == Access.YES && when != null) about += " · " + when;
        TextView s = line(about, 12, a == Access.CAN_ASK || a == Access.NEVER ? R.color.warm : R.color.ink2);
        s.setPadding(0, dp(5), 0, 0);
        words.addView(s);
        r.addView(words, size(0, WRAP, 1));
        if (all) return r;
        if (roomy && last != null && last.rate() > 0) {
            TextView f = text(String.valueOf(last.rate()), 20, R.color.ink);
            f.setTypeface(digits);
            p = size(WRAP, WRAP, 0);
            p.setMarginStart(dp(8));
            r.addView(f, p);
            TextView u = text("fps", 11, R.color.ink2);
            u.setTypeface(digits);
            u.setPadding(dp(3), dp(6), dp(4), 0);
            r.addView(u);
        }
        r.addView(round(R.drawable.ic_play, "启动 " + label(pkg), R.color.raised, () -> launch(pkg)));
        return r;
    }

    /* The options that are set, in one line; null without any. */
    private String summary(String pkg) {
        List<String> s = new ArrayList<>();
        for (Map.Entry<String, Integer> e : Store.load(pkg).entrySet()) {
            Store.Option o = Store.option(e.getKey());
            String b = o == null ? null : o.brief(e.getValue());
            if (b != null) s.add(b);
        }
        String r = Root.describe(this, pkg);
        if (!r.isEmpty()) s.add(r);
        return s.isEmpty() ? null : String.join(" · ", s);
    }

    /* The GPU's clock, its load and the board's temperature, with their last minutes; with root only. */
    private void meters() {
        numbers[0] = null;
        if (!rooted) return;
        LinearLayout m = new LinearLayout(this);
        m.setBaselineAligned(false);
        m.setBackground(panel(R.color.line, 1));
        m.setPadding(0, dp(12), 0, dp(10));
        String[] name = {"GPU MHz", "负载 %", "温度 °C"};
        int[] color = {R.color.hot, R.color.cold, R.color.warm};
        for (int i = 0; i < 3; i++) {
            LinearLayout c = vertical();
            c.setPadding(dp(12), 0, dp(i == 2 ? 12 : 0), 0);
            c.addView(line(name[i], 11, R.color.ink2));
            numbers[i] = line("–", 24, R.color.ink);
            numbers[i].setTypeface(digits);
            numbers[i].setPadding(0, dp(5), 0, dp(4));
            c.addView(numbers[i]);
            sparks[i] = new Skin.Spark(this, getColor(color[i]));
            if (!low) c.addView(sparks[i], size(MATCH, dp(24), 0));
            m.addView(c, size(0, WRAP, 1));
        }
        LinearLayout.LayoutParams p = size(MATCH, WRAP, 0);
        p.topMargin = dp(4);
        list.addView(m, p);
        showNumbers();
    }

    private void showNumbers() {
        if (root == null || numbers[0] == null) return;
        numbers[0].setText(String.valueOf(root.clock() / 1000000));
        numbers[1].setText(String.valueOf(root.load()));
        numbers[2].setText(String.format(Locale.ROOT, "%.1f", root.board()));
        sparks[0].set(Root.past(0), 0, root.top() / 1e6f);
        sparks[1].set(Root.past(1), 0, 100);
        sparks[2].set(Root.past(2), 25, 50);
    }

    private void look(boolean first) {
        new Thread(() -> {
            Root.State s = first ? Root.query(this) : Root.look(this);
            runOnUiThread(() -> {
                if (!front) return;
                show(s);
                if (s != null) clock.postDelayed(() -> look(false), EVERY);
            });
        }).start();
    }

    /* The page is filled again only when more than the numbers has changed. */
    private void show(Root.State s) {
        boolean same = (s != null) == rooted && Objects.equals(active(s), active(root)) && !(root == null && MORE.equals(chosen));
        root = s;
        rooted = s != null;
        if (s != null) Root.keep(s);
        if (same) showNumbers();
        else fill();
    }

    /* Asks for the root state now; says so when there is none. */
    final void askRoot(Runnable then) {
        new Thread(() -> {
            Root.State s = Root.query(this);
            runOnUiThread(() -> {
                if (isDestroyed()) return;
                boolean had = root != null;
                show(s);
                if (s == null) toast("没有 root：先在 KernelSU 管理器里允许「" + getString(R.string.app_name) + "」");
                else {
                    if (!had && front) clock.postDelayed(() -> look(false), EVERY);
                    then.run();
                }
            });
        }).start();
    }

    final void release() {
        new Thread(() -> {
            boolean ok = Root.release(this);
            Root.State s = Root.query(this);
            runOnUiThread(() -> {
                toast(ok ? "已还给系统" : "没有 root");
                if (!isDestroyed()) show(s);
            });
        }).start();
    }

    /* What the root functions are doing now, or null. */
    private String active(Root.State s) {
        if (s == null) return null;
        String t = s.lockPkg() == null ? "" : "GPU 锁频 " + s.lockText();
        if (s.bigPkg() != null) t += (t.isEmpty() ? "" : "\n") + "放大核 " + s.bigText();
        return t.isEmpty() ? null : t;
    }

    /* Starts the game, with its GPU clock lock and the big core function first when they are set. */
    final void launch(String pkg) {
        Intent i = getPackageManager().getLaunchIntentForPackage(pkg);
        if (i == null) {
            toast("这个应用没有启动入口");
            return;
        }
        String what = Root.describe(this, pkg);
        if (what.isEmpty()) {
            startActivity(i);
            return;
        }
        new Thread(() -> {
            boolean ok = Root.start(this, pkg);
            runOnUiThread(() -> {
                toast(ok ? "游戏在前台时生效：" + what : "没有 root，这次不用" + what);
                startActivity(i);
            });
        }).start();
    }

    /* The user's own DLL; for a game: chosen for LSFG, which is then set. */
    final void pickDll(boolean forGame) {
        dllForGame = forGame;
        Intent i = new Intent(Intent.ACTION_OPEN_DOCUMENT);
        i.addCategory(Intent.CATEGORY_OPENABLE);
        i.setType("*/*");
        startActivityForResult(i, PICK_DLL);
    }

    @Override
    protected void onActivityResult(int request, int result, Intent data) {
        super.onActivityResult(request, result, data);
        if (request != PICK_DLL || result != RESULT_OK || data == null || data.getData() == null) return;
        String why = Store.importDll(this, data.getData());
        toast(why == null ? "已导入 Lossless.dll" : why);
        if (why == null && dllForGame && chosen != null && !MORE.equals(chosen) && Store.effective(chosen, Store.MODE) != Store.LSFG) {
            why = Store.set(chosen, Store.MODE.key, Store.LSFG);
            if (why != null) toast("保存失败：" + why);
        }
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

    /* Takes a game the user added off the list. */
    final void forget(String pkg) {
        Set<String> set = new HashSet<>(Root.prefs(this).getStringSet("apps", Collections.emptySet()));
        set.remove(pkg);
        Root.prefs(this).edit().putStringSet("apps", set).apply();
        choose(wide ? Store.ALL : null);
    }

    private static final class App {
        final String pkg, label;
        final boolean game; // as its maker or the system calls it

        App(String pkg, String label, boolean game) {
            this.game = game;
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
                    apps.add(new App(a.packageName, pm.getApplicationLabel(a).toString(),
                            a.category == ApplicationInfo.CATEGORY_GAME));
            Collator order = Collator.getInstance(Locale.CHINA);
            apps.sort((x, y) -> x.game != y.game ? (x.game ? -1 : 1) : order.compare(x.label, y.label));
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
                LinearLayout r = horizontal();
                r.setMinimumHeight(dp(52));
                r.setPadding(dp(24), 0, dp(24), 0);
                LinearLayout.LayoutParams p = size(dp(32), dp(32), 0);
                p.setMarginEnd(dp(12));
                r.addView(picture(icon(getItem(at).pkg)), p);
                r.addView(line(getItem(at).label, 15, R.color.ink), size(0, WRAP, 1));
                return r;
            }
        };
        LinearLayout box = vertical();
        EditText find = new EditText(this);
        find.setHint("搜索应用");
        find.setTextSize(15);
        find.setSingleLine(true);
        find.setBackground(round(R.color.thumb, 10));
        find.setPadding(dp(14), 0, dp(14), 0);
        find.setGravity(Gravity.CENTER_VERTICAL);
        LinearLayout.LayoutParams p = size(MATCH, dp(44), 0);
        p.setMargins(dp(24), dp(12), dp(24), dp(8));
        box.addView(find, p);
        ListView view = new ListView(this);
        view.setDivider(null);
        view.setAdapter(adapter);
        box.addView(view, size(MATCH, 0, 1));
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
        view.setOnItemClickListener((l, v, at, id) -> {
            String pkg = shown.get(at).pkg;
            Set<String> set = new HashSet<>(Root.prefs(this).getStringSet("apps", Collections.emptySet()));
            set.add(pkg);
            Root.prefs(this).edit().putStringSet("apps", set).apply();
            d.dismiss();
            fill();
            choose(pkg);
        });
        d.show();
    }
}
