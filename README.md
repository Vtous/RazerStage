# RazerStage

专为 macOS 打造的 **雷蛇双音响 3.1 桌面影院融合控制工具**，由纯输出用户态 CoreAudio HAL 虚拟驱动（`RazerStage.driver`）与原生 Swift 菜单栏控制台（`RazerStage.app`）组成。

针对 **Razer Nommo Pro 2.1（USB）+ Razer Leviathan 利维坦巨兽（Mac 3.5mm 耳机口）** 组合设计，解决 macOS 下双音响只能二选一、系统音量键变灰或调节不细腻的问题。

<p align="center">
  <img src="docs/preview.jpg" alt="RazerStage 界面预览" width="360" />
</p>

## 主要功能

- **原生接管 Mac 系统音量键与控制中心滑块**：平滑立方响度曲线（`s³`）+ 14ms 防拉链过渡，无需关闭 SIP，支持键盘音量键、控制中心滑块与静音键，拥有最高总音量控制权。
- **零麦克风指示灯**：虚拟驱动为纯输出设备（无输入流），通过 CoreAudio 自定义数据通道（`'rsbf'`）无损传输 6 声道 48kHz 32-bit 浮点音频，不触发 macOS 橙色麦克风指示灯，也无需麦克风权限。
- **系统提醒音独立控制**：修复系统提醒音绕过虚拟总音量的问题，支持独立调节系统提示音音量、`试听` 按钮，以及一键将系统提示音改走 **Mac mini 机箱内置小喇叭**。
- **应用独立音量控制（macOS 14.2+）**：基于苹果原生 `CoreAudio Process Tap`（6 声道原流直通捕获），可对 **Chrome、QQ 音乐、Telegram、微信** 等单个应用独立调音量或静音，自动记忆设置；100% 时零额外开销。
- **多种声场模式一键切换**：
  - **3.1 影院模式**：自动兼容 5.1 离散环绕与 2.0 立体声（提取中置人声给屏幕正下方利维坦，左右宽声场与低音炮给天狼星 2.1）。
  - **音乐同步模式**：两台音响同步输出完整立体声。
  - **仅天狼星 / 仅利维坦**：单音响快捷切换。
- **独立增益平衡 + 24 段三色 LED 实时电平表**：分别微调两台音响音量比例（`0%–150%`），配合绿 / 黄 / 红分段 LED 电平表直观查看两路输出动态。
- **空闲自动释放音频流**：连续无声音约 35 分钟后自动暂停硬件输出流，让天狼星专业版能够触发自带硬件待机（无声约 1 小时自动省电关闭）；期间一旦有声音播放毫秒级瞬间恢复。
- **毫秒级声像延迟对齐（`-60 ms ~ +60 ms`）**：支持双硬件时钟漂移自适应同步与手动延迟对齐。
- **内置左 / 中 / 右声道测试音 & 开机自启**：退出时自动恢复默认输出设备与安全硬件音量。

## 系统要求

- macOS 13.0+（Apple Silicon；应用独立音量功能需 macOS 14.2+）
- 主音响：Razer Nommo Pro（USB 直连）
- 中置/副音响：Razer Leviathan 或任意接在 Mac 3.5mm 耳机口的音响

## 快速安装（从 Release 安装）

1. 在右侧 **Releases** 下载最新版 `RazerStage-v1.1.1-macOS-arm64.zip` 并解压。
2. 在解压后的目录打开终端，依次运行：
   ```bash
   xattr -cr .
   bash install_driver.sh   # 安装用户态虚拟驱动到 /Library/Audio/Plug-Ins/HAL/（需输一次管理员密码）
   bash install_app.sh      # 安装 RazerStage.app 到 /Applications、开启开机自启并启动
   ```

## 从源码构建

```bash
bash build.sh
bash install_driver.sh
bash install_app.sh
```

## 完全卸载

```bash
bash uninstall.sh
```

## 开源协议

本项目基于 [GNU General Public License v3.0](LICENSE) 开源。任何基于本项目的修改或衍生作品在发布时均须遵循相同的 GPL-3.0 协议开源。
