# kr-build

内核构建与 AnyKernel3 打包脚本，通过 `kr-build/devices/<设备名>.env` 切换设备配置。

## 依赖

工具链为 Google Clang 23.0.1（`r614150`），版本与 AnyKernel3 提交固定在 `pins.env`。

Debian / Ubuntu：

```bash
sudo apt-get update
sudo apt-get install -y bc bison build-essential ca-certificates cpio curl dwarves flex git kmod libdw-dev libelf-dev libssl-dev openssl pkg-config python3 rsync zlib1g-dev
```

若目标配置启用了 `CONFIG_RUST=y`，还需满足 `scripts/min-tool-version.sh` 要求的 `rustc` 与 `bindgen`。

## 用法

在内核仓库根目录执行：

```bash
bash kr-build/fetch-clang.sh          # 已有对应 Clang 时可跳过，用 CLANG_DIR 指定
bash kr-build/set-device.sh --init <设备名>
bash kr-build/build.sh --check
bash kr-build/build.sh --config-only
bash kr-build/build.sh
```

设备切换与查看：

```bash
bash kr-build/set-device.sh --list
bash kr-build/set-device.sh <设备名>
bash kr-build/set-device.sh --show
bash kr-build/set-device.sh --clear
```

临时指定设备或参数（默认 `OUT_DIR=kr-build/out/<设备名>`、`DIST_DIR=kr-build/dist`）：

```bash
bash kr-build/build.sh --device <设备名>
CLANG_DIR=/path/to/clang-r614150 JOBS=8 CCACHE=ccache bash kr-build/build.sh
OUT_DIR=/path/to/out bash kr-build/pack.sh
```

## 设备配置

参考 `kr-build/devices/example.env`，按需配置以下字段：

- `DEVICE_NAME`：设备标识（用于默认输出目录与产物命名）
- `ARCH`：架构（默认 `arm64`）
- `BASE_DEFCONFIG`：基础配置（位于 `arch/<ARCH>/configs/`，默认 `gki_defconfig`）
- `CONFIG_FRAGMENTS`：附加片段列表（空格分隔，位于 `arch/<ARCH>/configs/`）
- `KERNEL_IMAGE`：`Image.gz` 或 `Image`
- `BUILD_MODULES` / `PACK_AK3`：`1` 启用，`0` 关闭
- `AK3_DEVICE_NAMES` / `AK3_BLOCK` / `AK3_DO_DEVICECHECK`：AnyKernel3 安装参数
- `EXTRA_REQUIRED_CONFIGS`：可选的必选配置校验（空格分隔）

当前选中的设备保存在未跟踪的 `kr-build/.device`。

## 版本

```bash
bash kr-build/set-version.sh
```

模板默认读取 `Makefile` 主次版本号（如 `7.3.xxx_bkk-uni_pre1`），构建时自动替换真实版本号并追加短提交号（未提交改动追加 `-dirty`）。

## 产物

位于 `kr-build/dist/bkk-<设备名>-<版本>-AK3-<时间戳>/`：AnyKernel3 安装包、`kernel.config`、`Module.symvers`、`kernel.release`、`build-info.txt` 与 `SHA256SUMS`。
