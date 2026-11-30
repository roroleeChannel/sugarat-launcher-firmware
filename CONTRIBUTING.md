# 启动器固件协作指南

本仓库只维护 Sugarat ESP32-S3 圆屏启动器固件。先请维护者开通 GitHub 访问权限。每项任务从最新的 `main` 新建分支，不直接推送 `main`。

## 拉取与开分支

```sh
git clone https://github.com/suoyousheng-bot/sugarat-launcher-firmware.git
cd sugarat-launcher-firmware
git switch main
git pull --ff-only origin main
git switch -c ui/clock-layout
```

把 `ui/clock-layout` 换成当前任务的分支名。已有本地仓库可跳过克隆。

## 修改、验证与提交

UI 入口通常在 `main/launcher_ui.c`、`main/launcher_theme.c`、`main/launcher_clock.c` 和 `main/assets/`。UI 任务不顺手改分区、OTA、Wi-Fi 或发布配置。不要提交密钥、本机生成的配置、构建目录或烧录镜像。

按 [构建说明](README.zh.md#构建) 用 ESP-IDF 5.5.4 编译。编译通过不代表界面已真机验收。没有设备就写明未测，不要把预览当实测；连接或烧录设备前先获得设备负责人的同意。

先看 `git diff`，只暂存本任务的文件。例如仅修改 `main/launcher_ui.c` 时：

```sh
git add main/launcher_ui.c
git diff --cached --check
git diff --cached --stat
git commit -m "调整启动器界面布局"
git push -u origin HEAD
```

在 GitHub 发起 PR，目标分支选 `main`，来源分支选你的任务分支。填清改动范围、截图或视频、编译结果和真机验证情况。维护者审批后再合并；需要返工时继续推送同一分支更新 PR，不自行合并或发布。

## 给人或 Agent 的任务提示词

> 请修改 Sugarat 启动器 UI：【填写目标、参考图和验收要求】。按本文从最新的 `main` 创建独立的 `ui/` 分支，先阅读相关 UI 源码，只改本任务涉及的代码。使用 ESP-IDF 5.5.4 编译，并在 PR 里说明改动、验证结果及未测试项；有界面对比就附上。只提交本任务文件，把分支推到 GitHub，向 `main` 开 PR 并把链接发回来，等待维护者审核。不要直接推送 `main`、自行合并、发布固件或未经同意烧录设备。
