# `cascade_watch.sh` (WebAdmin rc123/rc134 AX5 Cascade Bridge Plugin)

本目录提供适配 WebAdmin `V20261212-rc123` / `V20261213-rc134` 主干底座的 **`cascade_watch.sh`** 插件源码与打包方式（配套对端：`gofreehj/lx06-xiaomi-doubao` 的 `xiaoai_cascade_server`）。

## 架构定位与核心能力

- **LX06 音箱端（WebAdmin rc123/rc134 对齐）**：
  - 保留内置抗噪本地唤醒、原厂 `processed-mic-read` 降噪拾音、`session-run` 会话与灯光租约、`bilibili-pcm` 对话期间 13 ms 统一压低音乐、`account-wait` 零轮询事件唤醒以及故障语音提示（`speak_cascade_notice`）。
  - **唤醒后问候语（固件原生 `MODEL_GREETING` + `greeting.cache`）**：支持在 Web88 扩展中配置问候语并点击「重新生成问候」预缓存为本机 WAV（`/data/lx06/greetings/cascade_watch.sh/greeting.cache`），常驻启动自动预热；唤醒后本机零延迟起播，播报期间自动静音上行麦流防回声，并自动吸收 AX5 首轮预热唤醒词（`FT_AUDIO_DOWN` 返回 `result=0` 归还流控额度）避免双重问候；问候语留空或未命中缓存时自动回退至 AX5 服务端问候。
  - **动态 MCP 扩展管理与执行引擎**：Web88 `--web-action load` 自动扫描 `/data/lx06/apps/*.sh` 生成 `CS_MCP_CATALOG` 下拉列表，通过 `CS_MCP_SCRIPTS` 可视化增删启用的 MCP 插件（默认含 `time_mcp.sh` / `weather_mcp.sh` / `news_mcp.sh` / `mijia_mcp.sh` / `online_music_mcp.sh` / `kids_story_mcp.sh`）。`FT_LOCAL_RPC_REQ` 支持 `catalog`、`mijia`（完整 `action`/`device`/`value`/`utterance`）、`volume`、`music` 与通用 `mcp`（含 `--mcp-match` 通道词校验、`self.news.search`、`self.story.playback` 及任意 `# LX06-MCP-TOOL:` 自定义脚本）。
  - **原生控制帧支持与音频微调**：异步实现 `FT_VOLUME_CMD`（联动 `mijia_mcp.sh --home-mcp-volume` 实时调节音箱音量）与 `FT_SAY_REPEAT`（联动 `ubus mibrain text_to_speech`）；支持 `CS_INPUT_GAIN_DB`（-12..+12 dB Q12 定点增益）、`CS_PLAYBACK`（播报开关）、`CS_PLAYBACK_TAIL_MUTE_MS`（尾音保护）与 `CS_CONNECT_TIMEOUT_MS`。
- **上传与配置约定**：上传到 Web88「脚本维护」时请保持文件名 **`cascade_watch.sh`** 不变；Web88 采用两步向导（`connect` 连接 AX5 → `configure` 对话与 MCP 设置），「测试 AX5 连接并保存」会先以表单参数在内存探活，通过后才落盘覆盖已有配置。

## 编译与打包

```bash
# 在 Linux / WSL / lx06-arm-builder:16.04 交叉编译 ARMv7（glibc <= 2.25）并打包
bash kws/lx06-installer/scripts/build_cascade_bridge.sh

# 输出：kws/lx06-installer/build/cascade_watch.sh
```

## 验证

```bash
python3 kws/lx06-installer/tests/test_cascade_bridge.py
```

测试覆盖（11 项全量回归）：
1. `cascade_bridge_client.c` 严格 `-Wall -Wextra -Werror -std=gnu99` 编译（零 `-lm` 等外部依赖）；
2. `pack_cascade_watch.py` 打包、`sh -n` 语法检查、`extract_embedded_gzip` 自解压还原 SHA-256 闭环，以及使用真实 `hooks/webd/app-extension.h` 验证 `ext_read()`、`ext_greeting_field()` 与 `ext_public_schema()`；
3. 本地回环全链路验证：`--check` 探活、单通道上行、`FT_AUDIO_DOWN`/`FT_AUDIO_DRAIN` 跨代保序、`FT_AUDIO_INTERRUPT`/`SIGUSR2` 非阻塞打断、`LX06_DIALOG_FD` 灯效、本地 `greeting.cache` 起播与 AX5 重复唤醒词抑制、动态 `CS_MCP_SCRIPTS` 目录与 `catalog`/`mijia`/`volume`/`music`/`kids_story_mcp.sh`/`news_mcp.sh`/禁用脚本拦截、`FT_VOLUME_CMD` 与 `FT_SAY_REPEAT` 异步回执、`CS_INPUT_GAIN_DB` 增益饱和、`CS_PLAYBACK=0` 静音回执、麦克风 EOF/畸形帧/`FT_SESSION_END` 进程组清理，以及 `--web-action load/verify/save` 回归测试。
