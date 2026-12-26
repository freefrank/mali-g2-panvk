/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * The parts the page is made of: groups of rows with a title on the left and a control on the right. All sizes in dp.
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
import android.graphics.drawable.InsetDrawable;
import android.graphics.drawable.LayerDrawable;
import android.graphics.drawable.RippleDrawable;
import android.net.Uri;
import android.os.Bundle;
import android.provider.Settings;
import android.text.TextUtils;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.widget.ArrayAdapter;
import android.widget.Button;
import android.widget.ImageView;
import android.widget.LinearLayout;
import android.widget.ListPopupWindow;
import android.widget.TextView;
import android.widget.Toast;

import java.util.List;

abstract class Ui extends Activity {
    static final int WRAP = ViewGroup.LayoutParams.WRAP_CONTENT, MATCH = ViewGroup.LayoutParams.MATCH_PARENT;

    Typeface digits, medium;

    @Override
    protected void onCreate(Bundle saved) {
        super.onCreate(saved);
        digits = getResources().getFont(R.font.barlow);
        medium = Typeface.create("sans-serif-medium", Typeface.NORMAL);
    }

    final int dp(float v) {
        return Math.round(v * getResources().getDisplayMetrics().density);
    }

    static LinearLayout.LayoutParams size(int w, int h, float weight) {
        return new LinearLayout.LayoutParams(w, h, weight);
    }

    final LinearLayout vertical() {
        LinearLayout l = new LinearLayout(this);
        l.setOrientation(LinearLayout.VERTICAL);
        return l;
    }

    final LinearLayout horizontal() {
        LinearLayout l = new LinearLayout(this);
        l.setGravity(Gravity.CENTER_VERTICAL);
        l.setBaselineAligned(false);
        return l;
    }

    final TextView text(CharSequence s, float sp, int color) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(sp);
        t.setTextColor(getColor(color));
        t.setIncludeFontPadding(false);
        return t;
    }

    final TextView line(CharSequence s, float sp, int color) {
        TextView t = text(s, sp, color);
        t.setSingleLine(true);
        t.setEllipsize(TextUtils.TruncateAt.END);
        return t;
    }

    final GradientDrawable round(int color, float radius) {
        GradientDrawable d = new GradientDrawable();
        d.setColor(getColor(color));
        d.setCornerRadius(dp(radius));
        return d;
    }

    /* What a group lies on, with a thin edge. */
    final GradientDrawable panel(int edge, float strength) {
        GradientDrawable d = round(R.color.card, 14);
        int c = getColor(edge);
        d.setStroke(1, strength < 1 ? Skin.alpha(c, strength) : c);
        return d;
    }

    /* Something to press: its look (or none), and the wave of a press inside radius. */
    final Drawable press(Drawable look, float radius) {
        return new RippleDrawable(ColorStateList.valueOf(getColor(R.color.ripple)), look, round(R.color.ink, radius));
    }

    final ImageView picture(Drawable d) {
        ImageView i = new ImageView(this);
        i.setImageDrawable(d);
        i.setImportantForAccessibility(View.IMPORTANT_FOR_ACCESSIBILITY_NO);
        return i;
    }

    /* A round button with a picture. */
    final ImageView round(int picture, String name, int look, Runnable run) {
        ImageView b = new ImageView(this);
        b.setImageResource(picture);
        b.setScaleType(ImageView.ScaleType.CENTER_INSIDE);
        b.setContentDescription(name);
        b.setBackground(new InsetDrawable(press(look == 0 ? null : round(look, 18), 18), dp(4)));
        b.setPadding(dp(11), dp(11), dp(11), dp(11)); // after the background, which brings its own
        b.setOnClickListener(v -> run.run());
        b.setLayoutParams(size(dp(44), dp(44), 0));
        return b;
    }

    /* A button with words: hot is the one thing to press on a page. */
    final Button button(String s, int picture, boolean hot, Runnable run) {
        Button b = new Button(this, null, android.R.attr.borderlessButtonStyle);
        b.setAllCaps(false);
        b.setText(s);
        b.setTextSize(14);
        b.setTypeface(medium);
        b.setTextColor(getColor(hot ? R.color.on_hot : R.color.ink));
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setMinHeight(dp(44));
        b.setMinimumHeight(dp(44));
        if (picture != 0) {
            Drawable d = getDrawable(picture);
            d.setBounds(0, 0, dp(18), dp(18));
            b.setCompoundDrawablesRelative(d, null, null, null);
            b.setCompoundDrawablePadding(dp(4));
        }
        b.setBackground(new InsetDrawable(press(round(hot ? R.color.hot : R.color.raised, 10), 10), 0, dp(4), 0, dp(4)));
        b.setPadding(dp(picture == 0 ? 16 : 12), 0, dp(16), 0);
        b.setStateListAnimator(null);
        b.setOnClickListener(v -> run.run());
        return b;
    }

    /* The name of a group, small, and the group: rows with hairlines between them. */
    final LinearLayout group(LinearLayout into, String title) {
        if (title != null) {
            TextView t = text(title, 12, R.color.ink2);
            t.setTypeface(medium);
            t.setLetterSpacing(.04f);
            t.setPadding(dp(4), dp(18), 0, dp(8));
            t.setAccessibilityHeading(true);
            into.addView(t);
        }
        LinearLayout g = vertical();
        g.setBackground(panel(R.color.line, 1));
        g.setClipToOutline(true);
        hairlines(g, 16);
        LinearLayout.LayoutParams p = size(MATCH, WRAP, 0);
        if (title == null) p.topMargin = dp(12);
        into.addView(g, p);
        return g;
    }

    final void hairlines(LinearLayout l, int start) {
        GradientDrawable line = round(R.color.line, 0);
        line.setSize(1, 1);
        LayerDrawable in = new LayerDrawable(new Drawable[] {line}) {
            @Override public int getIntrinsicHeight() { return 1; }
        };
        in.setLayerInsetStart(0, dp(start));
        l.setDividerDrawable(in);
        l.setShowDividers(LinearLayout.SHOW_DIVIDER_MIDDLE);
    }

    /* A row: a title, a line below it, and what is on the right; reset takes a setting back when it has one. */
    final LinearLayout row(String title, String about, View end, Runnable reset, Runnable run) {
        LinearLayout r = horizontal();
        r.setMinimumHeight(dp(52));
        r.setPadding(dp(16), dp(4), dp(12), dp(4));
        LinearLayout words = vertical();
        words.setPadding(0, dp(6), dp(12), dp(6));
        words.addView(text(title, 15, R.color.ink));
        if (about != null) {
            TextView a = text(about, 12, R.color.ink2);
            a.setPadding(0, dp(4), 0, 0);
            a.setLineSpacing(dp(2), 1);
            words.addView(a);
        }
        r.addView(words, size(0, WRAP, 1));
        if (reset != null) {
            ImageView b = round(R.drawable.ic_reset, "还原 " + title, 0, reset);
            b.setPadding(dp(13), dp(13), dp(13), dp(13));
            r.addView(b);
        }
        if (end != null) r.addView(end);
        if (run != null) {
            r.setBackground(press(null, 0));
            r.setOnClickListener(v -> run.run());
        }
        return r;
    }

    /* The words on the right of a row that leads somewhere. */
    final View leads(String s, int picture) {
        LinearLayout l = horizontal();
        l.addView(line(s, 13, R.color.ink2));
        LinearLayout.LayoutParams p = size(dp(18), dp(18), 0);
        p.setMarginStart(dp(4));
        l.addView(picture(getDrawable(picture)), p);
        return l;
    }

    /* A list that drops down from its value, for what does not fit next to each other. */
    final View drop(String title, List<String> names, int at, String now, boolean own, Skin.Picked picked) {
        LinearLayout l = horizontal();
        TextView t = line(now, 13, own ? R.color.hot : R.color.ink);
        l.addView(t);
        LinearLayout.LayoutParams p = size(dp(16), dp(16), 0);
        p.setMarginStart(dp(4));
        l.addView(picture(getDrawable(R.drawable.ic_down)), p);
        l.setBackground(new InsetDrawable(press(round(R.color.raised, 9), 9), 0, dp(6), 0, dp(6)));
        l.setPadding(dp(12), 0, dp(8), 0);
        l.setContentDescription(title + "：" + now);
        l.setLayoutParams(size(WRAP, dp(44), 0));
        l.setOnClickListener(v -> {
            ListPopupWindow w = new ListPopupWindow(this);
            w.setAnchorView(l);
            w.setModal(true);
            w.setAdapter(new ArrayAdapter<String>(this, 0, names) {
                @Override
                public View getView(int i, View old, ViewGroup parent) {
                    TextView n = text(getItem(i), 14, i == at ? R.color.hot : R.color.ink);
                    n.setGravity(Gravity.CENTER_VERTICAL);
                    n.setPadding(dp(16), 0, dp(16), 0);
                    n.setMinHeight(dp(44));
                    return n;
                }
            });
            GradientDrawable look = round(R.color.raised, 12);
            look.setStroke(1, getColor(R.color.line));
            w.setBackgroundDrawable(look);
            w.setContentWidth(Math.max(dp(150), l.getWidth()));
            w.setDropDownGravity(Gravity.END);
            if (names.size() > 8) w.setHeight(dp(352));
            w.setOnItemClickListener((list, item, i, id) -> {
                w.dismiss();
                picked.at(i);
            });
            w.show();
            if (at >= 0) w.setSelection(at);
        });
        return l;
    }

    /* Words to be selected and copied. */
    final TextView block(String s) {
        TextView t = text(s, 12, R.color.ink2);
        t.setPadding(dp(16), dp(12), dp(16), dp(14));
        t.setLineSpacing(dp(5), 1);
        t.setTextIsSelectable(true);
        return t;
    }

    /* Something the user should know or do. */
    final View notice(String title, String about, String action, Runnable run) {
        LinearLayout l = horizontal();
        l.setPadding(dp(14), dp(6), dp(8), dp(6));
        l.setMinimumHeight(dp(52));
        l.setBackground(panel(R.color.warm, .35f));
        View dot = new View(this);
        dot.setBackground(round(R.color.warm, 3));
        LinearLayout.LayoutParams p = size(dp(6), dp(6), 0);
        p.setMarginEnd(dp(12));
        l.addView(dot, p);
        LinearLayout words = vertical();
        words.setPadding(0, dp(6), dp(8), dp(6));
        words.addView(text(title, 14, R.color.warm));
        if (about != null) {
            TextView a = text(about, 12, R.color.ink2);
            a.setPadding(0, dp(4), 0, 0);
            a.setLineSpacing(dp(2), 1);
            words.addView(a);
        }
        l.addView(words, size(0, WRAP, 1));
        if (action != null) l.addView(button(action, 0, false, run));
        p = size(MATCH, WRAP, 0);
        p.topMargin = dp(12);
        l.setLayoutParams(p);
        return l;
    }

    final void ask(String title, String about, String yes, Runnable run) {
        new AlertDialog.Builder(this).setTitle(title).setMessage(about).setPositiveButton(yes, (d, w) -> run.run())
                .setNegativeButton("取消", null).show();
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
        if (Store.ALL.equals(pkg)) {
            LayerDrawable d = new LayerDrawable(new Drawable[] {round(R.color.raised, 10), getDrawable(R.drawable.ic_all)});
            d.setLayerInset(1, dp(9), dp(9), dp(9), dp(9));
            return d;
        }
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
}
