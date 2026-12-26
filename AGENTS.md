# 工作区约定

用户已明确要求：“记得随时commit push”。

- 每完成一个可独立核对的修复或排查阶段，及时 commit 并 push 到 origin 的当前工作分支，不要累积多个版本后才备份。
- 保留历史，不擅自 force-push、重写已推送提交或推送到上游 Mesa/GitLab。
- 提交说明优先使用用户提供的阶段性结论，并遵守 driver/AGENTS.md 的 AI 标记要求。
- 跟踪源码、必要测试输入、合成回归结果与交接记录；构建产物、符号、原始设备日志、应用私有配置继续按 .gitignore 留在本地。
- 平板由几个会话轮流用（用户 2026-12-26）。要占前台、GPU 或装包之前先 `adb shell sh /data/local/tmp/tablet.sh take <名字> <分钟> <做什么>`，返回 1 就等着，每 15 秒左右再试；每一轮做完马上 `drop <名字>`，不要占着等下一轮。脚本是 [tools/device/tablet.sh](tools/device/tablet.sh)。只读查询不用占。
- 对方做完不会通知你（用户 2026-12-26）。等平板或用平板期间，在后台一直开着 [tools/device/tabletwatch.sh](tools/device/tabletwatch.sh) `<自己的名字>`，占用换人、有人在等你、平板断线时它会报一行；Claude Code 用 Monitor 工具运行，到时限就重开。
- 用户运行游戏并报告整机卡慢时，不再并行运行合成 GPU 回归；观察性采样须与测试负载区分。
- 文档放置：`tools/docs/HANDOFF.md` 只写当前状态和下一步，状态变了就改写，不往里追加实验过程。实验结果追加到最新的 `tools/docs/EXPERIMENTS-*.md`（续编号，不改已有编号），开关变化同步 `KNOBS.md`，流程变化同步 `BUILD_AND_TEST.md`。规则全文见 HANDOFF 的“文档放置”一节。

Policy marker: biblioklept
