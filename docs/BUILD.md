# LX06 编译与打包完整指南（V20261208.1-rc105）

以下说明均以仓库根目录为起点。下载包、设备配置和编译产物建议使用本地独立输出目录，不要将个人凭据或私有数据提交至 Git。

> 本版构建食谱与脚本归档：[rc105 源码与打包说明](../kws/lx06-installer/scripts/archived-release-recipes/rc105/README.md)

## 一、Windows 一键刷机工具与提权助手

环境要求：Windows 10/11 x64、Go 1.25+、Git（图标重新生成还需 Python、Pillow 与 `rsrc`）。页面、图标与 WebView2 加载器随源码提供。

```powershell
Set-Location kws/lx06-installer
go vet ./...
go build -trimpath "-ldflags=-s -w -H=windowsgui -X main.version=V20261208.1-rc105 -X main.buildDate=2026-12-08" -o build/LX06Installer.exe .
go build -trimpath "-ldflags=-s -w -H=windowsgui" -o build/elevhelper.exe ./elevhelper
```

核对版本号输出（Windows GUI 程序请重定向标准输出查看）：

```powershell
Start-Process -FilePath build\LX06Installer.exe -ArgumentList '-version' -Wait -NoNewWindow -RedirectStandardOutput build\version-check.txt
Get-Content build\version-check.txt
```

将新生成的 `LX06Installer.exe`、`elevhelper.exe` 与新构建的 `official-ssh/root.squashfs` 放入完整刷机包目录（保留 `flash-tool/`、`tools/`、`official/`、`official-hooked/` 与校验清单），并同步更新 `official-ssh/firmware.json`、`official-ssh/image-audit.json`、`official-ssh/SHA256SUMS.txt`、`official-ssh/version.txt`、`installer-release.json` 与 `文件校验.json`。

## 二、Windows rc54 保留 DATA 兼容升级工具（`LX06-Upgrade.exe`）

源码位于 `kws/lx06-installer/scripts/archived-release-recipes/rc105/rc54-migration/`。修改 `main.go` 中的 `newVersion`、`otaSHA`、`otaSize` 为目标版本后执行：

```powershell
Set-Location kws/lx06-installer/scripts/archived-release-recipes/rc105/rc54-migration
go test ./...
go build -trimpath "-ldflags=-s -w" -o LX06-Upgrade.exe .
```

## 三、Linux / WSL 与 ARM 设备端组件交叉编译

安装依赖：Python 3.11+、`make`、`arm-linux-gnueabihf-gcc`、binutils、`squashfs-tools`、`qemu-user-static`、Node.js（用于 Web88 页面语法与前端单测）。

从经过校验的增强版根文件系统提取设备运行库（ARM hard-float、glibc 2.25、OpenSSL 1.0）：

```bash
python3 kws/lx06-installer/scripts/extract_release_libraries.py \
  --image /path/to/official-ssh/root.squashfs \
  --output "$PWD/build/lx06-arm-libs"
export LX06_LIB="$PWD/build/lx06-arm-libs"
export LX06_SYSROOT_LIB="$LX06_LIB" LX06_LEGACY_LIB="$LX06_LIB" LEGACY_LIB_DIR="$LX06_LIB"
export OPUS_LIBRARY="$LX06_LIB/libopus.so.0.6.1"
```

### 1. 音乐推流与全助手统一压低（`bilibili-pcm`）与内存优化（`lx06-zram`）

```bash
cd kws/lx06-installer
# 音乐推流播放器（rc104 方案 B：6 大语音助手统一 13 ms 柔和斜坡静音压低）
arm-linux-gnueabihf-gcc -O2 -Wall -Wextra \
  -o build/bilibili-pcm runtime/music-provider/bili-lite/bilibili-pcm.c -lpthread -lm
# zram 内存配置工具（rc102：48 MiB / mem_limit=16 MiB / vm.swappiness=30）
arm-linux-gnueabihf-gcc -O2 -Wall -Wextra -static \
  -o build/lx06-zram hooks/robust/lx06-zram.c
```

### 2. Web88、会话管理与守护组件

```bash
cd kws/lx06-installer
mkdir -p build
bash scripts/build_ota_verify.sh build/lx06-ota-verify
bash scripts/build_keeper.sh build/lx06-keeper
bash scripts/build_script_settings.sh build/script-settings
bash scripts/build_processed_mic.sh
LX06_TLS_PREFIX=/path/to/arm-openssl-1.0 LX06_FW_VERSION=V20261208.1-rc105 \
  bash scripts/build_webd_standalone.sh build/lx06webd
bash scripts/build_model_adapter.sh build/model-adapter
```

### 3. 小智、豆包与 AX5 级联桥接客户端（嵌入配套脚本）

```bash
(cd kws/scratch/xz-client-rewrite && make test && bash scripts/build-armhf.sh)
(cd kws/lx06-installer/runtime/doubao && bash build.sh host && bash build.sh)
# AX5 局域网流式级联桥接插件（需设置 LX06_LEGACY_LIB 动态链接 glibc 2.25，默认强制 <=1 MiB）
python3 kws/lx06-installer/tests/test_cascade_bridge.py
bash kws/lx06-installer/scripts/build_cascade_bridge.sh
```

重新编译 ARM 客户端后，使用 `scripts/build_xz_pause_update.py`（小智）、`scripts/replace_script_payload.py`（豆包）替换对应 `.sh` 中的内嵌 `.gz` 载荷，并以 `sh -n` 与解压 SHA-256 验证；`build_cascade_bridge.sh` 会自动调用 `scripts/pack_cascade_watch.py --strict-size` 输出单文件 `kws/lx06-installer/build/cascade_watch.sh` 并完成 `sh -n` 校验。

## 四、SquashFS 根文件系统与 `.lx06ota` 在线升级包打包

1. 解包基线 SquashFS 时排除 `/dev`，在 `mksquashfs` 阶段显式重建 `/dev` 与 `/dev/console`（`5,1`），防止缺失控制台节点导致无法启动：

```bash
mksquashfs "$ROOT" "$PACKED" -noappend -comp xz -b 524288 \
  -Xbcj arm,armthumb -tailends -no-xattrs -no-exports -all-root \
  -p "dev d 755 0 0" -p "dev/console c 600 0 0 5 1"
```

2. 替换文件后，必须同步更新：
   - `/lx06-firmware-version`
   - `/usr/lib/lx06/native-audio.sha256`（固件完整性校验表）
   - `/usr/lib/lx06/wake-stack.json`（版本与组件哈希清单）
3. 使用 `scripts/online_upgrade_package.py` 生成并校验 `LX06OTA1` 在线升级包（4096 B ASCII 头 + 6 MiB Android `boot.img` + `root.squashfs`）：

```bash
python3 kws/lx06-installer/scripts/online_upgrade_package.py build \
  --kernel /path/to/stock-boot.img \
  --rootfs /path/to/root.squashfs \
  --version V20261208.1-rc105 \
  --output build/V20261208.1-rc105.lx06ota
python3 kws/lx06-installer/scripts/online_upgrade_package.py verify build/V20261208.1-rc105.lx06ota
```

4. 从已校验的 `V20261208.1-rc104.lx06ota` 快速复现 `V20261208.1-rc105.lx06ota`：

```bash
cd kws/lx06-installer/scripts/archived-release-recipes/rc105
sudo python3 rebuild-ota.py /path/to/V20261208.1-rc104.lx06ota ./V20261208.1-rc105.lx06ota
```

## 五、发布包组装与隐私安全审计

最终交付结构包含：
- `LX06Installer-V20261208.1-rc105/` 与 `LX06Installer-V20261208.1-rc105.zip`：完整 Windows 一键线刷包；
- `固件升级包和脚本/` 与 `LX06OTA-and-Scripts-V20261208.1-rc105.zip`：同目录合放 `.lx06ota`、rc54 兼容升级工具与最新 9 个配套脚本；
- `LX06Scripts-V20261208.1-rc105.zip`：9 个配套脚本独立压缩包；
- `SHA256SUMS.txt` 与各目录 `文件校验.json`。

公开推送前必须确认：
1. 所有 9 个脚本纯 LF 行尾，且 `# LX06-SCRIPT-VERSION:` 符合 `VYYYYMMDD-rcN` 格式；
2. 源码、ZIP 成员、脚本内嵌 `.gz` 载荷与解包后的 SquashFS 中不包含任何个人凭据、密钥、私有服务器地址或用户数据。
