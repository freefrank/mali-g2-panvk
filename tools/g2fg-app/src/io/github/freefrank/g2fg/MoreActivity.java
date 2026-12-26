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

import java.io.File;

public class MoreActivity extends Page {
    private Root.State root;
    private boolean asking;

    @Override
    protected void onResume() {
        super.onResume();
        if (Root.known(this)) ask(false);
    }

    /* Reads the root state again; says so when there is none and the user asked. */
    private void ask(boolean asked) {
        if (asking) return;
        asking = true;
        new Thread(() -> {
            Root.State s = Root.query(this);
            runOnUiThread(() -> {
                asking = false;
                root = s;
                if (isDestroyed()) return;
                if (s == null && asked) toast("没有 root：先在 KernelSU 管理器里允许「" + getString(R.string.app_name) + "」");
                rebuild();
            });
        }).start();
    }

    @Override
    void build() {
        header("更多", null, true, null);
        if (!Store.access()) ownAccessNotice();

        section("补帧");
        File dll = Store.dll();
        boolean have = Store.access() && dll.isFile();
        card().addView(row(null, "Lossless.dll", "只有 LSFG 补帧需要。用你自己购买的 Lossless Scaling 里的那份，不会上传",
                value(have ? "已导入" : "未导入", have), () -> {
            if (Store.access()) pickDll();
            else toast("先允许「所有文件访问」");
        }));

        section("DroidDeck");
        card().addView(row(null, "在 DroidDeck 里设置", "Proton 游戏不读这里的设置，要在 DroidDeck 里手动填", value("", false), this::droidDeck));

        section("性能功能（需要 root）");
        LinearLayout c = card();
        if (root == null) {
            c.addView(row(null, "root", "放大核和 GPU 锁频需要它，其他设置都不需要", button("检查", false, () -> ask(true)), null));
        } else {
            c.addView(row(null, "GPU 状态", root.gpu(), button("刷新", false, () -> ask(true)), null));
            c.addView(row(null, "放大核", who(root.bigPkg()) + root.bigText(), null, null));
            c.addView(row(null, "GPU 锁频", who(root.lockPkg()) + root.lockText(), null, null));
            if (root.bigPkg() != null || root.lockPkg() != null) wide("全部放开", this::release);
        }

        c = card();
        ((LinearLayout.LayoutParams) c.getLayoutParams()).topMargin = dp(20);
        if (fold(c, "诊断信息", "排查问题时用")) c.addView(block(details(have)));
    }

    private String who(String pkg) {
        return pkg == null ? "" : label(pkg) + "，";
    }

    private void release() {
        new Thread(() -> {
            boolean ok = Root.release(this);
            runOnUiThread(() -> {
                toast(ok ? "已还给系统" : "没有 root");
                ask(false);
            });
        }).start();
    }

    private String details(boolean dll) {
        String version = "?";
        try {
            version = getPackageManager().getPackageInfo(getPackageName(), 0).versionName;
        } catch (PackageManager.NameNotFoundException e) {
            // this app
        }
        String s = "APP 版本：" + version + "\n设置文件夹：" + Store.shared();
        if (dll) s += "\nLossless.dll：" + Store.dll().length() / 1024 + " KB，SHA-256 " + Store.sha256(Store.dll());
        if (root != null) {
            s += "\n" + root.range();
            if (root.bigDetails() != null) s += "\n" + root.bigDetails();
        }
        return s + "\n\n哪个设置优先：调试属性 debug.mesa.panvk.g2.*，单个游戏，所有游戏，游戏自己目录里的 panvk.conf，驱动默认。"
                + "\n\n驱动要求：补帧、限帧和浮层要 exp289 或更新，提前深度测试要 exp570 或更新。LSFG 还要编译时加了 -Dpanvk-g2-lsfg。"
                + "\n\nGPU 锁频：机身到 " + Root.HOT / 1000 + " °C 放开下限，降到 " + (Root.HOT - 3000) / 1000
                + " °C 再锁。小米到 43.5 °C 会把游戏限到 60 帧。";
    }

    private void droidDeck() {
        new AlertDialog.Builder(this).setTitle("在 DroidDeck 里设置")
                .setMessage("以「提前深度测试」为例：\n\n"
                        + "1. 打开 Steam 设置 → Games → Game environment。\n"
                        + "2. 选全部 Proton 游戏或单个游戏，添加环境变量，选 Custom。\n"
                        + "3. 填好名称和值，保存后完全退出游戏再打开。\n\n"
                        + "名称  " + Store.EARLY_ZS.key + "\n值  0 关闭，1 开启\n\n"
                        + "要还原，请选 Restore inherited settings，不要选 Remove。")
                .setPositiveButton("复制变量名", (d, w) -> {
                    getSystemService(ClipboardManager.class).setPrimaryClip(
                            ClipData.newPlainText(Store.EARLY_ZS.title, Store.EARLY_ZS.key));
                    if (Build.VERSION.SDK_INT < 33) toast("已复制变量名");
                })
                .setNegativeButton("关闭", null).show();
    }
}
