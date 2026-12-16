# LX06 配套脚本语义补丁工具（Patchers）

用于将自定义增强模块自动注入官方最新版 LX06 配套脚本，解决作者频繁更新固件/脚本后「手动合并容易漏改、内嵌二进制过旧、升级后失效」的问题。

目前覆盖两个脚本：
- **`online_music_mcp.sh`**：三源独立开关（B站 / 抖音 / 汽水免登录）+ 汽水原生 `bilibili-pcm` 独立音轨（防 TTS 播报后停播、柔和压低、自动连播）+ 歌手/歌名防 Cover 排序。
- **`news_mcp.sh`**（网络搜索 Plus）：和风天气 + 百度千帆搜索 + 多源优先级与自动回退 + 配置页状态与在线测试按钮 + **自动继承新版官方 `mcp-web-tool` 二进制及其 SHA256**。

---

## 目录结构

```text
patchers/
├── patch-all.ps1                  # 统一一键构建入口（默认输出到 <官方脚本目录>\patched-<版本号>\）
├── lib/
│   └── PatcherCommon.ps1          # 共享引擎（UTF-8 无 BOM / LF、严格单次锚点替换、Extension JSON 结构化修改与固件上限校验、sh -n 语法检查）
├── music/
│   ├── patch-online-music.ps1     # 音乐脚本语义补丁器
│   └── modules/
│       └── qishui.sh              # 独立汽水音乐模块（平时优化汽水搜歌/排序只需改这个文件）
├── news/
│   ├── patch-news.ps1             # 网络搜索脚本语义补丁器
│   └── modules/
│       └── plus.sh                # 独立网络搜索 Plus 模块（平时优化和风/百度只需改这个文件）
└── tests/
    └── Test-Patchers.ps1          # 自动化回归测试（含模拟未来版本升级、防重复补丁、锚点失效 Fail-Fast、Shell 单测）
```

---

## 日常使用（作者发新版后 10 秒完成升级）

1. 把作者新发布的压缩包解压到 `releases/` 下（例如 `releases/LX06OTA-and-Scripts-V202612xx-rcXXX/`）。
2. 在仓库根目录运行一键构建：

```powershell
# 自动识别 releases/ 下最新的官方 12个配套脚本 目录，
# 并在该目录内新建 patched-<版本号>/ 子目录输出（例如 ...\12个配套脚本\patched-V20261214-rc136\）
powershell -ExecutionPolicy Bypass -File .\patchers\patch-all.ps1
```

也可以显式指定目录或只构建某一个脚本：

```powershell
# 指定官方脚本目录与自定义输出目录
powershell -ExecutionPolicy Bypass -File .\patchers\patch-all.ps1 `
    -SourceDir "D:\Tools\LX06_WebAdmin_Release\releases\LX06OTA-and-Scripts-V20261214-rc136\固件升级包和脚本\12个配套脚本" `
    -OutputDir "D:\Tools\LX06_WebAdmin_Release\releases\custom-out"

# 只更新音乐或只更新搜索
powershell -ExecutionPolicy Bypass -File .\patchers\patch-all.ps1 -Only music
powershell -ExecutionPolicy Bypass -File .\patchers\patch-all.ps1 -Only news
```

3. 把 `patched-<版本号>\` 下的 `online_music_mcp.sh` 和 `news_mcp.sh` 上传到 LX06 WebAdmin 即可。

> **为什么不在脚本文件名上加后缀？**
> LX06 固件与 WebAdmin 多处硬编码了 `online_music_mcp.sh` 和 `news_mcp.sh`（如 `keeper.c` 文件描述符上限、WebAdmin 专属按钮、`sync.go` 抖音登录同步、`APP=/data/lx06/apps/news_mcp.sh`）。用版本子目录 `patched-<版本号>\` 隔离版本、同时保持脚本原文件名不变，上传覆盖最稳妥。

---

## 运行自动化测试

```powershell
powershell -ExecutionPolicy Bypass -File .\patchers\tests\Test-Patchers.ps1
```

---

## 安全护栏与故障排查

- **不依赖行号**：所有注入点按函数/关键语句匹配，且扩展配置 JSON 采用结构化解析修改，自动保留官方后续新增的配置项和动作按钮。
- **严格 Fail-Fast**：每个锚点必须**恰好匹配 1 次**。若未来某版官方脚本重写了某个函数，Patcher 会立即中止并打印失效的 `[Hook 失效: xxx]` 名称，绝不会产出半残脚本。
- **内嵌二进制零损保护**：
  - `online_music_mcp.sh` 会在 `# LX06-MUSIC-PAYLOAD-BEGIN` 处切分并在写盘后比对尾段字节完全一致。
  - `news_mcp.sh` 会校验 `emit_web_gz()` 与 `emit_calendar_gz()` 一字未动，并自动从官方脚本提取最新的 `mcp-web-tool` SHA256 写入内置回退路径。
- **固件限制自动校验**：检查输出为 UTF-8 无 BOM + 纯 LF、通过 `sh -n` 语法校验，Extension JSON 符合固件 `app-extension.h` 上限（`EXT_CAP <= 16384`、`fields <= 28`、`actions <= 12`），且 `# LX06-SCRIPT-VERSION:` 严格符合 `app-script-version.h`（将官方 `VYYYYMMDD-rcN` 转为固件原生识别的 `VYYYYMMDD-shN` 标识，同时通过 `# LX06-LOG-NAME:` 的 `Plus` 后缀和 `# LX06-PATCH-TAG:` 明确区分官方版，避免 WebAdmin 版本号显示丢失）。
