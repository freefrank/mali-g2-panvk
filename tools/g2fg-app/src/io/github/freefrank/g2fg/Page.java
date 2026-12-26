/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * What the pages share: a header, one centred column of cards, and the rows in them. A page is built again from the
 * files after every change (build), so that it always shows what is saved.
 */
package io.github.freefrank.g2fg;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.AppOpsManager;
import android.content.Intent;
import android.content.pm.PackageInfo;
import android.content.pm.PackageManager;
import android.content.res.ColorStateList;
import android.graphics.Typeface;
import android.graphics.drawable.Drawable;
import android.graphics.drawable.GradientDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.provider.Settings;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;

abstract class Page extends Activity {
    static final int PICK_DLL = 1;
    private static final int WIDTH = 720; // dp, the most the column takes on a tablet
    private static final int WRAP = ViewGroup.LayoutParams.WRAP_CONTENT, MATCH = ViewGroup.LayoutParams.MATCH_PARENT;

    private LinearLayout column;
    private final ArrayList<String> open = new ArrayList<>(); // the folded parts that are open

    /* Fills the page from the files. */
    abstract void build();

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        if (saved != null && saved.getStringArrayList("open") != null) open.addAll(saved.getStringArrayList("open"));
        column = new LinearLayout(this) {
            @Override
            protected void onMeasure(int w, int h) {
                int width = Math.min(MeasureSpec.getSize(w), dp(WIDTH));
                super.onMeasure(MeasureSpec.makeMeasureSpec(width, MeasureSpec.EXACTLY), h);
            }
        };
        column.setOrientation(LinearLayout.VERTICAL);
        column.setPadding(dp(16), dp(8), dp(16), dp(32));
        ScrollView scroll = new ScrollView(this);
        scroll.addView(column, new FrameLayout.LayoutParams(MATCH, WRAP, Gravity.CENTER_HORIZONTAL));
        setContentView(scroll);
    }

    @Override
    protected void onSaveInstanceState(Bundle out) {
        super.onSaveInstanceState(out);
        out.putStringArrayList("open", open);
    }

    @Override
    protected void onResume() {
        super.onResume();
        rebuild();
    }

    final void rebuild() {
        column.removeAllViews();
        build();
    }

    /* The top of the page: a way back except on the first page, a title, and a button on the right if there is one. */
    final void header(String title, Drawable icon, boolean back, View action) {
        LinearLayout h = new LinearLayout(this);
        h.setGravity(Gravity.CENTER_VERTICAL);
        h.setMinimumHeight(dp(64));
        h.setPadding(0, 0, 0, dp(8));
        if (back) {
            ImageView b = new ImageView(this);
            b.setImageResource(R.drawable.ic_back);
            b.setScaleType(ImageView.ScaleType.CENTER);
            b.setContentDescription("返回");
            b.setBackground(new RippleDrawable(ColorStateList.valueOf(getColor(R.color.ripple)), null, round(R.color.card, 24)));
            b.setOnClickListener(v -> finish());
            h.addView(b, new LinearLayout.LayoutParams(dp(48), dp(48)));
        }
        if (icon != null) h.addView(image(icon, 36), iconParams(36, back ? 4 : 0));
        TextView t = text(title, back ? 22 : 28, R.color.ink);
        t.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        t.setAccessibilityHeading(true);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(0, WRAP, 1);
        p.setMarginStart(dp(back && icon == null ? 4 : icon != null ? 0 : 8));
        h.addView(t, p);
        if (action != null) h.addView(action);
        column.addView(h);
    }

    final void section(String title) {
        TextView t = text(title, 14, R.color.accent);
        t.setTypeface(Typeface.create("sans-serif-medium", Typeface.NORMAL));
        t.setAccessibilityHeading(true);
        t.setPadding(dp(8), dp(20), dp(8), dp(8));
        column.addView(t);
    }

    final void note(String s) {
        TextView t = text(s, 13, R.color.ink2);
        t.setPadding(dp(8), dp(12), dp(8), 0);
        column.addView(t);
    }

    final void add(View v) {
        column.addView(v);
    }

    /* A card of rows, with lines between them. */
    final LinearLayout card() {
        LinearLayout c = new LinearLayout(this);
        c.setOrientation(LinearLayout.VERTICAL);
        c.setBackground(round(R.color.card, 20));
        c.setClipToOutline(true);
        GradientDrawable line = new GradientDrawable();
        line.setColor(getColor(R.color.line));
        line.setSize(1, Math.max(1, dp(1) / 2));
        c.setDividerDrawable(line);
        c.setDividerPadding(dp(16));
        c.setShowDividers(LinearLayout.SHOW_DIVIDER_MIDDLE);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(MATCH, WRAP);
        p.bottomMargin = dp(8);
        c.setLayoutParams(p);
        column.addView(c);
        return c;
    }

    /* A card that asks for something, with a button (none without a name). */
    final void notice(String title, String about, String button, Runnable run) {
        LinearLayout c = new LinearLayout(this);
        c.setGravity(Gravity.CENTER_VERTICAL);
        c.setPadding(dp(16), dp(14), dp(12), dp(14));
        c.setBackground(round(R.color.notice, 20));
        LinearLayout words = new LinearLayout(this);
        words.setOrientation(LinearLayout.VERTICAL);
        words.addView(text(title, 16, R.color.on_notice));
        TextView a = text(about, 13, R.color.on_notice);
        a.setPadding(0, dp(2), 0, 0);
        words.addView(a);
        c.addView(words, new LinearLayout.LayoutParams(0, WRAP, 1));
        if (button != null) {
            LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(WRAP, WRAP);
            p.setMarginStart(dp(12));
            c.addView(button(button, true, run), p);
        }
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(MATCH, WRAP);
        p.bottomMargin = dp(8);
        column.addView(c, p);
    }

    /* A row: an icon, a title with lines below it, and what is on the right (any of them null). */
    final LinearLayout row(Drawable icon, String title, CharSequence about, View end, Runnable run) {
        LinearLayout r = new LinearLayout(this);
        r.setGravity(Gravity.CENTER_VERTICAL);
        r.setMinimumHeight(dp(64));
        r.setPadding(dp(16), dp(12), dp(16), dp(12));
        if (icon != null) r.addView(image(icon, 44), iconParams(44, 0));
        LinearLayout words = new LinearLayout(this);
        words.setOrientation(LinearLayout.VERTICAL);
        words.addView(text(title, 16, R.color.ink));
        if (about != null) {
            TextView a = text(about, 13, R.color.ink2);
            a.setPadding(0, dp(2), 0, 0);
            words.addView(a);
        }
        r.addView(words, new LinearLayout.LayoutParams(0, WRAP, 1));
        if (end != null) {
            LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(WRAP, WRAP);
            p.setMarginStart(dp(12));
            r.addView(end, p);
        }
        if (run != null) {
            r.setBackground(new RippleDrawable(ColorStateList.valueOf(getColor(R.color.ripple)), null, round(R.color.card, 0)));
            r.setOnClickListener(v -> run.run());
        }
        return r;
    }

    /* The value a row stands at, with an arrow. */
    final View value(String s, boolean own) {
        LinearLayout l = new LinearLayout(this);
        l.setGravity(Gravity.CENTER_VERTICAL);
        TextView t = text(s, 14, own ? R.color.accent : R.color.ink2);
        t.setMaxWidth(dp(150));
        t.setGravity(Gravity.END);
        l.addView(t);
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(dp(18), dp(18));
        p.setMarginStart(dp(6));
        ImageView next = new ImageView(this);
        next.setImageResource(R.drawable.ic_next);
        l.addView(next, p);
        return l;
    }

    /* A row that opens and closes a part of the page; whether it is open. */
    final boolean fold(LinearLayout card, String title, String about) {
        boolean is = open.contains(title);
        ImageView arrow = new ImageView(this);
        arrow.setImageResource(is ? R.drawable.ic_up : R.drawable.ic_down);
        arrow.setLayoutParams(new LinearLayout.LayoutParams(dp(18), dp(18)));
        LinearLayout end = new LinearLayout(this);
        end.addView(arrow);
        LinearLayout r = row(null, title, about, end, () -> {
            if (!open.remove(title)) open.add(title);
            rebuild();
        });
        r.setStateDescription(is ? "已展开" : "已收起");
        card.addView(r);
        return is;
    }

    /* Words in a card that can be selected and copied. */
    final TextView block(String s) {
        TextView t = text(s, 13, R.color.ink2);
        t.setPadding(dp(16), dp(12), dp(16), dp(12));
        t.setLineSpacing(0, 1.2f);
        t.setTextIsSelectable(true);
        return t;
    }

    final Button button(String s, boolean strong, Runnable run) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setAllCaps(false);
        b.setText(s);
        b.setTextSize(14);
        b.setTextColor(getColor(strong ? R.color.on_accent : R.color.accent));
        b.setMinWidth(dp(72));
        b.setMinimumWidth(dp(72));
        b.setMinHeight(dp(48));
        b.setMinimumHeight(dp(48));
        b.setPadding(dp(18), 0, dp(18), 0);
        b.setBackground(new RippleDrawable(ColorStateList.valueOf(getColor(R.color.ripple)),
                round(strong ? R.color.accent : R.color.tonal, 24), null));
        b.setOnClickListener(v -> run.run());
        return b;
    }

    /* A button as wide as the column. */
    final void wide(String s, Runnable run) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(MATCH, WRAP);
        p.topMargin = dp(8);
        column.addView(button(s, false, run), p);
    }

    interface Picked { void at(int i); }

    /* One of a few; a choice takes effect at once. */
    final void choose(String title, List<String> names, int at, Picked picked) {
        new AlertDialog.Builder(this).setTitle(title)
                .setSingleChoiceItems(names.toArray(new String[0]), at, (d, i) -> {
                    d.dismiss();
                    picked.at(i);
                })
                .setNegativeButton("取消", null).show();
    }

    final TextView text(CharSequence s, int sp, int color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(sp);
        t.setTextColor(getColor(color));
        return t;
    }

    private ImageView image(Drawable d, int size) {
        ImageView i = new ImageView(this);
        i.setImageDrawable(d);
        i.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return i;
    }

    private LinearLayout.LayoutParams iconParams(int size, int start) {
        LinearLayout.LayoutParams p = new LinearLayout.LayoutParams(dp(size), dp(size));
        p.setMarginStart(dp(start));
        p.setMarginEnd(dp(14));
        return p;
    }

    private GradientDrawable round(int color, int radius) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(getColor(color));
        d.setCornerRadius(dp(radius));
        return d;
    }

    final int dp(int v) {
        return (int) (v * getResources().getDisplayMetrics().density + 0.5f);
    }

    final void toast(String s) {
        Toast.makeText(this, s, Toast.LENGTH_LONG).show();
    }

    final String label(String pkg) {
        if (Store.ALL.equals(pkg)) return "所有游戏";
        try {
            return getPackageManager().getApplicationLabel(getPackageManager().getApplicationInfo(pkg, 0)).toString();
        } catch (PackageManager.NameNotFoundException e) {
            return pkg;
        }
    }

    final Drawable icon(String pkg) {
        if (Store.ALL.equals(pkg)) return getDrawable(R.drawable.ic_all);
        try {
            return getPackageManager().getApplicationIcon(pkg);
        } catch (PackageManager.NameNotFoundException e) {
            return getPackageManager().getDefaultActivityIcon();
        }
    }

    /* Whether the driver inside a game can read the shared folder. */
    enum Access { YES, CAN_ASK, NEVER, UNKNOWN }

    final Access gameAccess(String pkg) {
        String perm = "android.permission.MANAGE_EXTERNAL_STORAGE";
        try {
            PackageInfo p = getPackageManager().getPackageInfo(pkg, PackageManager.GET_PERMISSIONS);
            int m = getSystemService(AppOpsManager.class).unsafeCheckOpNoThrow("android:manage_external_storage",
                    p.applicationInfo.uid, pkg);
            if (m == AppOpsManager.MODE_ALLOWED) return Access.YES;
            if (m == AppOpsManager.MODE_DEFAULT && getPackageManager().checkPermission(perm, pkg) == PackageManager.PERMISSION_GRANTED)
                return Access.YES;
            if (p.requestedPermissions != null)
                for (String r : p.requestedPermissions)
                    if (r.equals(perm)) return Access.CAN_ASK;
            return Access.NEVER;
        } catch (Exception e) {
            return Access.UNKNOWN;
        }
    }

    final void allFilesSettings(String pkg) {
        try {
            startActivity(new Intent(Settings.ACTION_MANAGE_APP_ALL_FILES_ACCESS_PERMISSION, Uri.parse("package:" + pkg)));
        } catch (Exception e) {
            startActivity(new Intent(Settings.ACTION_MANAGE_ALL_FILES_ACCESS_PERMISSION));
        }
    }

    final void ownAccessNotice() {
        notice("先允许「所有文件访问」", "设置要写进共享文件夹，游戏里的驱动从那里读。", "去开启", () -> allFilesSettings(getPackageName()));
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

    final void pickDll() {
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
        if (why == null) dllImported();
    }

    /* After the user's DLL has been copied. */
    void dllImported() {}
}
