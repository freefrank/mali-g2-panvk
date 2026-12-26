/*
 * Copyright 2026 mali-g2-project
 * SPDX-License-Identifier: MIT
 *
 * What the driver wrote back in <package>.status the last time the game ran (panvk_app_status in panvk_physical_device.c).
 */
package io.github.freefrank.g2fg;

import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

final class Status {
    final boolean found;
    String driver, fps, shown, generate, refresh, earlyZs;
    boolean lsfg, ignoredEarlyZs;
    long time;
    final List<String> set = new ArrayList<>(), ignored = new ArrayList<>();

    Status(String pkg) {
        String text = Store.read(new File(Store.shared(), pkg + ".status"));
        found = !text.isEmpty();
        for (String line : text.split("\n")) {
            String[] w = line.trim().split(" ");
            if (w[0].startsWith("early_zs=")) {
                earlyZs = w[0].substring("early_zs=".length());
                continue;
            }
            if (w.length < 2) continue;
            switch (w[0]) {
            case "driver": {
                Matcher g = Pattern.compile("git-([0-9a-f]+)").matcher(line);
                driver = g.find() ? g.group(1) : "?";
                lsfg = line.endsWith("lsfg 1");
                break;
            }
            case "time": time = Store.parseLong(w[1]); break;
            case "fps": fps = w[1]; break;
            case "shown": shown = w[1]; break;
            case "generate":
                generate = w.length < 3 ? null : (w[1].equals("INTERP") ? "驱动补帧" : w[1].equals("REPEAT") ? "重复帧" : w[1])
                        + " " + w[2] + " ms";
                break;
            case "refresh": refresh = w[1] + " Hz"; break;
            case "early_zs": earlyZs = w[1]; break;
            case "set": {
                int eq = w[1].indexOf('=');
                if (eq <= 0) break;
                String k = w[1].substring(0, eq), v = w[1].substring(eq + 1);
                Store.Option o = Store.option(k);
                if (o == Store.EARLY_ZS) {
                    if (earlyZs == null) earlyZs = v;
                } else {
                    set.add((o != null ? o.title : k.equals(Store.KEY_FLOW) ? "LSFG 精细度" : k) + " " + v);
                }
                break;
            }
            case "ignored":
                if (w[1].equals(Store.EARLY_ZS.key)) ignoredEarlyZs = true;
                else ignored.add(w[1]);
                break;
            default: break;
            }
        }
    }

    /* When it ran last, or null. */
    String when() {
        return found ? ago(time) : null;
    }

    /* The frame rate on the screen the last time, rounded; 0 without one. */
    int rate() {
        try {
            return fps == null ? 0 : Math.round(Float.parseFloat(shown != null ? shown : fps));
        } catch (NumberFormatException e) {
            return 0;
        }
    }

    /* Whether some of these frames were generated. */
    boolean generated() {
        return fps != null && shown != null && !shown.equals(fps);
    }

    /* Everything, for the diagnostics. */
    String details() {
        if (!found) return "没有运行记录。游戏要用这个项目的驱动，并且允许「所有文件访问」，运行后才有记录。";
        StringBuilder s = new StringBuilder("上次运行：").append(ago(time));
        if (fps != null) s.append("\n游戏帧率：").append(fps).append(" fps");
        else s.append("\n游戏帧率：没有记录（补帧和性能浮层都没开时不统计）");
        if (fps != null && shown != null) s.append("\n屏幕帧率：").append(shown).append(" fps");
        if (generate != null) s.append("\n生成一帧：").append(generate);
        if (refresh != null) s.append("\n刷新率：").append(refresh);
        if (driver != null) s.append("\n驱动版本：").append(driver).append(lsfg ? "（带 LSFG）" : "（不带 LSFG）");
        if ("0".equals(earlyZs) || "1".equals(earlyZs))
            s.append("\n提前深度测试：").append(Store.EARLY_ZS.name(Integer.parseInt(earlyZs)));
        else if (ignoredEarlyZs) s.append("\n提前深度测试：这个驱动版本不支持");
        if (!set.isEmpty()) s.append("\n读到的设置：").append(String.join("、", set));
        if (!ignored.isEmpty()) s.append("\n没用的设置：").append(String.join("、", ignored));
        return s.toString();
    }

    private static String ago(long time) {
        if (time <= 0) return "时间不明";
        long s = System.currentTimeMillis() / 1000 - time;
        if (s < 60) return "刚刚";
        if (s < 3600) return s / 60 + " 分钟前";
        if (s < 86400) return s / 3600 + " 小时前";
        return s / 86400 + " 天前";
    }
}
