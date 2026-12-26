/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * What is not needed every day: the user's Lossless.dll, DroidDeck, root, and how things stand.
 */
package io.github.freefrank.g2fg;

import android.app.AlertDialog;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.pm.PackageManager;
import android.os.Build;
import android.widget.LinearLayout;

final class MorePane {
    private final MainActivity a;

    MorePane(MainActivity a) {
        this.a = a;
    }

    void fill() {
        a.top(null, "更多", null);
        LinearLayout[] half = a.halves();
        boolean have = Store.access() && Store.dll().isFile();
        LinearLayout g = a.group(half[0], "补帧");
        g.addView(a.row("Lossless.dll", "只有 LSFG 需要，用你自己购买的 Lossless Scaling 里的那份", a.leads(have ? "已导入" : "导入", R.drawable.ic_next), null, () -> {
            if (Store.access()) a.pickDll(false);
            else a.toast("先开启文件权限");
        }));
        g = a.group(half[0], "DroidDeck");
        g.addView(a.row("Proton 游戏怎么设置", "它们不读这里的设置，要在 DroidDeck 里填", a.leads("", R.drawable.ic_next), null, this::droidDeck));

        g = a.group(half[1], "性能功能");
        Root.State root = a.root();
        if (root == null) {
            g.addView(a.row("root", "放大核和 GPU 锁频需要，其他设置都不需要", a.button("检查", 0, false, () -> a.askRoot(a::fill)), null, null));
        } else {
            g.addView(a.row("放大核", root.bigPkg() == null ? null : a.label(root.bigPkg()), a.line(root.bigText(), 13, R.color.ink2), null, null));
            g.addView(a.row("GPU 锁频", root.lockPkg() == null ? null : a.label(root.lockPkg()), a.line(root.lockText(), 13, R.color.ink2), null, null));
            if (root.bigPkg() != null || root.lockPkg() != null)
                g.addView(a.row("全部放开", "把 GPU 频率和线程还给系统", a.leads("", R.drawable.ic_next), null, a::release));
        }
        g = a.group(half[1], null);
        if (a.fold(g, "诊断信息", null)) g.addView(a.block(details(have, root)));
    }

    private String details(boolean dll, Root.State root) {
        String version = "?";
        try {
            version = a.getPackageManager().getPackageInfo(a.getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException e) {
            // this app
        }
        String s = "APP 版本：" + version + "\n设置文件夹：" + Store.shared();
        if (dll) s += "\nLossless.dll：" + Store.dll().length() / 1024 + " KB，SHA-256 " + Store.sha256(Store.dll());
        if (root != null) {
            s += "\n" + root.range();
            if (root.bigDetails() != null) s += "\n" + root.bigDetails();
        }
        return s + "\n设置的先后：调试属性 debug.mesa.panvk.g2.*，单个游戏，所有游戏，游戏目录里的 panvk.conf，驱动默认"
                + "\n驱动要求：补帧、限帧和浮层 exp289 起，提前深度测试 exp570 起；LSFG 要带 -Dpanvk-g2-lsfg 编译"
                + "\nGPU 锁频：" + Root.HOT / 1000 + " °C 放开下限，降到 " + (Root.HOT - 3000) / 1000 + " °C 再锁；小米到 43.5 °C 会限到 60 帧";
    }

    private void droidDeck() {
        new AlertDialog.Builder(a).setTitle("Proton 游戏怎么设置")
                .setMessage("以「提前深度测试」为例：\n\n"
                        + "1. 打开 Steam 设置 → Games → Game environment。\n"
                        + "2. 选全部 Proton 游戏或单个游戏，添加环境变量，选 Custom。\n"
                        + "3. 填好名称和值，保存后完全退出游戏再打开。\n\n"
                        + "名称  " + Store.EARLY_ZS.key + "\n值  0 关闭，1 开启\n\n"
                        + "要还原，请选 Restore inherited settings，不要选 Remove。")
                .setPositiveButton("复制变量名", (d, w) -> {
                    a.getSystemService(ClipboardManager.class).setPrimaryClip(
                            ClipData.newPlainText(Store.EARLY_ZS.title, Store.EARLY_ZS.key));
                    if (Build.VERSION.SDK_INT < 33) a.toast("已复制变量名");
                })
                .setNegativeButton("关闭", null).show();
    }
}
