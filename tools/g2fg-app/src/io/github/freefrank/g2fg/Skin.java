/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * What the app draws itself: the switch, the row of choices, the line of the last minutes, and the light behind a game.
 * Nothing moves on its own: the app is there to save the GPU's time.
 */
package io.github.freefrank.g2fg;

import android.animation.ValueAnimator;
import android.content.Context;
import android.graphics.Bitmap;
import android.graphics.Canvas;
import android.graphics.Color;
import android.graphics.ColorFilter;
import android.graphics.LinearGradient;
import android.graphics.Paint;
import android.graphics.Path;
import android.graphics.PixelFormat;
import android.graphics.RadialGradient;
import android.graphics.Rect;
import android.graphics.Shader;
import android.graphics.drawable.Drawable;
import android.view.Gravity;
import android.view.HapticFeedbackConstants;
import android.view.View;
import android.view.accessibility.AccessibilityNodeInfo;
import android.view.animation.DecelerateInterpolator;
import android.widget.LinearLayout;
import android.widget.Switch;
import android.widget.TextView;

import java.util.List;

final class Skin {
    private Skin() {}

    static final int MOVE = 150; // ms a control takes to its new place

    interface Picked { void at(int i); }

    static int alpha(int color, float a) {
        return Color.argb((int) (a * 255), Color.red(color), Color.green(color), Color.blue(color));
    }

    /* The page with a soft light from its top right corner. */
    static final class Light extends Drawable {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.DITHER_FLAG);
        private final int color;

        Light(int color) {
            this.color = color;
        }

        @Override
        protected void onBoundsChange(Rect b) {
            float r = Math.max(1, Math.min(b.width(), b.height()) * .8f);
            paint.setShader(new RadialGradient(b.right - r * .15f, b.top - r * .25f, r,
                    new int[] {alpha(color, .26f), alpha(color, .09f), alpha(color, 0)}, new float[] {0, .5f, 1}, Shader.TileMode.CLAMP));
        }

        @Override public void draw(Canvas c) { c.drawRect(getBounds(), paint); }
        @Override public void setAlpha(int a) {}
        @Override public void setColorFilter(ColorFilter f) {}
        @Override public int getOpacity() { return PixelFormat.TRANSLUCENT; }
    }

    /* The strongest colour in an icon, bright enough for a light on a dark page; other without one. */
    static int color(Drawable icon, int other) {
        int n = 32;
        Bitmap b = Bitmap.createBitmap(n, n, Bitmap.Config.ARGB_8888);
        Rect old = icon.copyBounds();
        icon.setBounds(0, 0, n, n);
        icon.draw(new Canvas(b));
        icon.setBounds(old);
        float[] weight = new float[24], sat = new float[24], hsv = new float[3];
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                int p = b.getPixel(x, y);
                if (Color.alpha(p) < 128) continue;
                Color.colorToHSV(p, hsv);
                int k = (int) (hsv[0] / 15) % 24;
                float w = hsv[1] * hsv[1] * hsv[2];
                weight[k] += w;
                sat[k] += w * hsv[1];
            }
        int best = 0;
        for (int k = 1; k < 24; k++) if (weight[k] > weight[best]) best = k;
        if (weight[best] < 8) return other;
        return Color.HSVToColor(new float[] {best * 15 + 7.5f, Math.min(.8f, Math.max(.45f, sat[best] / weight[best])), .95f});
    }

    /* A few choices next to each other, one of them marked: hot when the user chose it, grey when it is inherited. */
    static final class Choices extends LinearLayout {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float dp;
        private final boolean own;
        private int at;
        private float from, to; // the mark
        private boolean moved;

        Choices(Context c, String title, List<String> names, int at, boolean own, Picked picked) {
            super(c);
            this.at = at;
            this.own = own;
            dp = getResources().getDisplayMetrics().density;
            setWillNotDraw(false);
            setPadding((int) (3 * dp), 0, (int) (3 * dp), 0);
            for (int i = 0; i < names.size(); i++) {
                int k = i;
                TextView t = new TextView(c);
                t.setText(names.get(i));
                t.setTextSize(13);
                t.setGravity(Gravity.CENTER);
                t.setMinWidth((int) (38 * dp));
                t.setPadding((int) (10 * dp), 0, (int) (10 * dp), 0);
                t.setTextColor(ink(i));
                t.setContentDescription(title + "：" + names.get(i));
                t.setSelected(i == at);
                t.setFocusable(true);
                t.setOnClickListener(v -> {
                    if (k == this.at && own) return;
                    v.performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
                    go(k);
                    picked.at(k);
                });
                addView(t, new LayoutParams(LayoutParams.WRAP_CONTENT, (int) (44 * dp)));
            }
        }

        private int ink(int i) {
            return getContext().getColor(i != at ? R.color.ink2 : own || moved ? R.color.on_hot : R.color.ink);
        }

        private void go(int k) {
            float a = from, b = to;
            at = k;
            moved = true;
            View v = getChildAt(k);
            for (int i = 0; i < getChildCount(); i++) ((TextView) getChildAt(i)).setTextColor(ink(i));
            ValueAnimator run = ValueAnimator.ofFloat(0, 1);
            run.setDuration(MOVE);
            run.setInterpolator(new DecelerateInterpolator(1.6f));
            run.addUpdateListener(x -> {
                float t = (float) x.getAnimatedValue();
                from = a + (v.getLeft() - a) * t;
                to = b + (v.getRight() - b) * t;
                invalidate();
            });
            run.start();
        }

        @Override
        protected void onLayout(boolean changed, int l, int t, int r, int b) {
            super.onLayout(changed, l, t, r, b);
            if (moved || at < 0) return;
            from = getChildAt(at).getLeft();
            to = getChildAt(at).getRight();
        }

        @Override
        protected void onDraw(Canvas c) {
            float in = 6 * dp, h = getHeight();
            paint.setColor(getContext().getColor(R.color.raised));
            c.drawRoundRect(0, in, getWidth(), h - in, 9 * dp, 9 * dp, paint);
            if (at < 0) return;
            paint.setColor(getContext().getColor(own || moved ? R.color.hot : R.color.thumb));
            c.drawRoundRect(from, in + 3 * dp, to, h - in - 3 * dp, 6.5f * dp, 6.5f * dp, paint);
        }
    }

    /* On or off, in the same colours. */
    static final class Toggle extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final float dp;
        private boolean on, own;
        private float at;

        Toggle(Context c, String title, boolean on, boolean own, Picked picked) {
            super(c);
            this.on = on;
            this.own = own;
            at = on ? 1 : 0;
            dp = getResources().getDisplayMetrics().density;
            setContentDescription(title + "：" + (on ? "开启" : "关闭"));
            setFocusable(true);
            setOnClickListener(v -> {
                this.on = !this.on;
                this.own = true;
                performHapticFeedback(HapticFeedbackConstants.CLOCK_TICK);
                ValueAnimator run = ValueAnimator.ofFloat(at, this.on ? 1 : 0);
                run.setDuration(MOVE);
                run.addUpdateListener(x -> {
                    at = (float) x.getAnimatedValue();
                    invalidate();
                });
                run.start();
                picked.at(this.on ? 1 : 0);
            });
        }

        @Override
        public void onInitializeAccessibilityNodeInfo(AccessibilityNodeInfo i) {
            super.onInitializeAccessibilityNodeInfo(i);
            i.setClassName(Switch.class.getName());
            i.setCheckable(true);
            i.setChecked(on);
        }

        @Override
        protected void onMeasure(int w, int h) {
            setMeasuredDimension((int) (46 * dp), (int) (44 * dp));
        }

        @Override
        protected void onDraw(Canvas c) {
            float y = getHeight() / 2f, r = 13 * dp;
            paint.setColor(getContext().getColor(!on ? R.color.raised : own ? R.color.hot : R.color.thumb));
            c.drawRoundRect(0, y - r, getWidth(), y + r, r, r, paint);
            paint.setColor(getContext().getColor(on ? R.color.ink : R.color.ink2));
            c.drawCircle(r + at * (getWidth() - 2 * r), y, r - 3.5f * dp, paint);
        }
    }

    /* The last minutes of one number, as a line. */
    static final class Spark extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG | Paint.DITHER_FLAG);
        private final Path line = new Path(), area = new Path();
        private final float dp;
        private final int color;
        private float[] v = new float[0];
        private float low, high;

        Spark(Context c, int color) {
            super(c);
            this.color = color;
            dp = getResources().getDisplayMetrics().density;
            setImportantForAccessibility(IMPORTANT_FOR_ACCESSIBILITY_NO);
        }

        void set(float[] v, float low, float high) {
            this.v = v;
            this.low = low;
            this.high = high;
            invalidate();
        }

        @Override
        protected void onDraw(Canvas c) {
            float w = getWidth(), h = getHeight(), pad = 2 * dp;
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(getContext().getColor(R.color.line));
            c.drawRect(pad, h - 1, w - pad, h, paint);
            if (v.length == 0) return;
            line.reset();
            float x = 0, y = 0;
            int room = Math.max(1, Root.KEEP - 1);
            for (int i = 0; i < v.length; i++) {
                x = w - pad - (v.length - 1 - i) * (w - 2 * pad) / room;
                y = h - pad - Math.max(0, Math.min(1, (v[i] - low) / (high - low))) * (h - 2 * pad);
                if (i == 0) line.moveTo(x, y);
                else line.lineTo(x, y);
            }
            area.set(line);
            area.lineTo(x, h);
            area.lineTo(w - pad - (v.length - 1) * (w - 2 * pad) / room, h);
            area.close();
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(Color.BLACK);
            paint.setShader(new LinearGradient(0, 0, 0, h, alpha(color, .28f), alpha(color, 0), Shader.TileMode.CLAMP));
            c.drawPath(area, paint);
            paint.setShader(null);
            paint.setColor(color);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeWidth(1.4f * dp);
            paint.setStrokeJoin(Paint.Join.ROUND);
            c.drawPath(line, paint);
            paint.setStyle(Paint.Style.FILL);
            c.drawCircle(x, y, 2 * dp, paint);
        }
    }
}
