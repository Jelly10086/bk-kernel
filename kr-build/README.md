# kr-build

`sheng`（Android 13 5.15 GKI）的构建与打包脚本，使用 `gki_defconfig` + `sheng.config`。内核不内置 SU，需要 Root 时通过 BakaSU 安装对应 LKM。

## 依赖

工具链为 Google Clang 23.0.1（`r614150`），版本与 AnyKernel3 提交固定在 `pins.env`。

Debian / Ubuntu：

```bash
sudo apt-get update
sudo apt-get install -y bc bison build-essential ca-certificates cpio curl dwarves flex git kmod libelf-dev libssl-dev openssl pkg-config python3 rsync zlib1g-dev
```

## 构建

在内核仓库根目录执行：

```bash
bash kr-build/fetch-clang.sh
bash kr-build/build.sh --check
bash kr-build/build.sh
```

常用变量与单独步骤（默认 `CLANG_DIR=~/project/GoogleClang`、`OUT_DIR=kr-build/out`、`DIST_DIR=kr-build/dist`）：

```bash
JOBS=8 bash kr-build/build.sh
OUT_DIR=/path/to/out bash kr-build/pack.sh
OUT_DIR=/path/to/out bash kr-build/build-module.sh
```

修改 `kr-build/webui` 后，使用 JDK 21 和 Gradle 9 运行 `bash kr-build/build-webui.sh` 重新生成前端资源。

## 版本

```bash
bash kr-build/set-version.sh
```

格式示例：`5.15.xxx_bkk-CaT_b6`，构建时自动替换真实内核版本并追加短提交号（未提交改动追加 `-dirty`）。GitHub Actions 的 `build bkk` 可通过 `version_name` 临时覆盖。

## 产物

- **AK3 内核包**：内建 CaT `zram` / `zsmalloc`，默认启用压缩回写、`zstd` 二次压缩后端与息屏温控自动冷页二次压缩，无需 Root，回退刷回对应原厂 `boot`。
- **`bkk-control` 模块与 `bkk-ash-mode` LKM**：提供灰烬模式（默认关闭，带温控与息屏撤销）、冷页二次压缩开关与手动触发、性能采样与日志导出，以及 `bkctl memory status|inspect`。
