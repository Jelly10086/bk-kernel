#!/usr/bin/env bash

KR_BUILD_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
KERNEL_DIR=$(cd -- "$KR_BUILD_DIR/.." && pwd)
# shellcheck source=pins.env
source "$KR_BUILD_DIR/pins.env"

CLANG_DIR=${CLANG_DIR:-$HOME/project/GoogleClang}
DIST_DIR=${DIST_DIR:-$KR_BUILD_DIR/dist}
DEVICES_DIR="$KR_BUILD_DIR/devices"
ACTIVE_DEVICE_FILE="$KR_BUILD_DIR/.device"

die() { printf '[ERROR] %s\n' "$*" >&2; exit 1; }
log() { printf '[INFO] %s\n' "$*"; }

valid_device_name() {
    [[ "$1" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$ ]]
}

valid_package_version() {
    [[ "$1" =~ ^[A-Za-z0-9][A-Za-z0-9._-]{0,127}$ && "$1" != bkk-* ]]
}

read_package_version() {
    local version
    version=${PACKAGE_VERSION:-}
    if [[ -z "$version" ]]; then
        version=$(cat "$KR_BUILD_DIR/version") || die "无法读取 kr-build/version"
    fi
    valid_package_version "$version" || die "内核版本格式无效"
    python3 "$KR_BUILD_DIR/version.py" "$version"
}

require_commands() {
    local tool
    for tool in "$@"; do
        command -v "$tool" >/dev/null 2>&1 || die "缺少依赖：$tool"
    done
}

check_clang() {
    local tool version
    for tool in clang ld.lld llvm-ar llvm-nm llvm-objcopy llvm-objdump llvm-readelf llvm-strip; do
        [[ -x "$CLANG_DIR/bin/$tool" ]] || die "缺少工具链程序：$CLANG_DIR/bin/$tool"
    done
    version=$("$CLANG_DIR/bin/clang" --version)
    [[ "$version" == *"based on ${CLANG_PACKAGE#clang-}"* ]] || die "需要 Google Clang $CLANG_PACKAGE"
    [[ "$version" == *"clang version $CLANG_RELEASE "* ]] || die "Clang 版本与 pins.env 不符"
}

resolve_device_profile() {
    local selector=$1
    if [[ "$selector" == */* ]]; then
        [[ -f "$selector" ]] || die "找不到设备配置文件：$selector"
        realpath -- "$selector"
        return 0
    fi
    valid_device_name "$selector" || die "设备名格式无效：$selector"
    [[ "$selector" != example ]] || die "example 仅为配置模板，请先执行 bash kr-build/set-device.sh --init <设备名>"
    local profile="$DEVICES_DIR/${selector}.env"
    [[ -f "$profile" ]] || die "找不到设备配置：$profile（可运行 bash kr-build/set-device.sh --list 查看）"
    realpath -- "$profile"
}

load_device_config() {
    local selector=${DEVICE:-}
    if [[ -z "$selector" ]]; then
        if [[ -s "$ACTIVE_DEVICE_FILE" ]]; then
            selector=$(tr -d '\r\n' < "$ACTIVE_DEVICE_FILE")
        else
            die "未设置目标设备，请先运行：bash kr-build/set-device.sh <设备名>（或指定 DEVICE=<设备名>）"
        fi
    fi

    DEVICE_PROFILE=$(resolve_device_profile "$selector")
    DEVICE_NAME=
    ARCH=arm64
    BASE_DEFCONFIG=gki_defconfig
    CONFIG_FRAGMENTS=
    KERNEL_IMAGE=Image.gz
    BUILD_MODULES=1
    PACK_AK3=1
    AK3_DEVICE_NAMES=
    AK3_BLOCK=boot
    AK3_DO_DEVICECHECK=1
    EXTRA_REQUIRED_CONFIGS=

    local line key val lineno=0
    while IFS= read -r line || [[ -n "$line" ]]; do
        lineno=$((lineno + 1))
        line=${line%$'\r'}
        [[ -z "$line" || "$line" =~ ^[[:space:]]*# ]] && continue
        [[ "$line" == *=* ]] || die "$DEVICE_PROFILE:$lineno: 配置行格式无效：$line"
        key=${line%%=*}
        val=${line#*=}
        key=${key#"${key%%[![:space:]]*}"}
        key=${key%"${key##*[![:space:]]}"}
        if [[ "$val" =~ ^\"(.*)\"$ || "$val" =~ ^\'(.*)\'$ ]]; then
            val=${BASH_REMATCH[1]}
        fi
        case "$key" in
            DEVICE_NAME) DEVICE_NAME=$val ;;
            ARCH) ARCH=$val ;;
            BASE_DEFCONFIG) BASE_DEFCONFIG=$val ;;
            CONFIG_FRAGMENTS) CONFIG_FRAGMENTS=$val ;;
            KERNEL_IMAGE) KERNEL_IMAGE=$val ;;
            BUILD_MODULES) BUILD_MODULES=$val ;;
            PACK_AK3) PACK_AK3=$val ;;
            AK3_DEVICE_NAMES) AK3_DEVICE_NAMES=$val ;;
            AK3_BLOCK) AK3_BLOCK=$val ;;
            AK3_DO_DEVICECHECK) AK3_DO_DEVICECHECK=$val ;;
            EXTRA_REQUIRED_CONFIGS) EXTRA_REQUIRED_CONFIGS=$val ;;
            *) die "$DEVICE_PROFILE:$lineno: 未知配置项：$key" ;;
        esac
    done < "$DEVICE_PROFILE"

    [[ -n "$DEVICE_NAME" ]] || die "$DEVICE_PROFILE 缺少 DEVICE_NAME"
    valid_device_name "$DEVICE_NAME" || die "DEVICE_NAME 格式无效：$DEVICE_NAME"
    [[ "$ARCH" =~ ^[a-z0-9_]+$ ]] || die "ARCH 格式无效：$ARCH"
    [[ -n "$BASE_DEFCONFIG" && "$BASE_DEFCONFIG" != */* && "$BASE_DEFCONFIG" != ..* ]] || \
        die "BASE_DEFCONFIG 格式无效：$BASE_DEFCONFIG"
    [[ "$KERNEL_IMAGE" == Image || "$KERNEL_IMAGE" == Image.gz ]] || \
        die "KERNEL_IMAGE 仅支持 Image 或 Image.gz：$KERNEL_IMAGE"
    [[ "$BUILD_MODULES" == 0 || "$BUILD_MODULES" == 1 ]] || \
        die "BUILD_MODULES 仅支持 0 或 1：$BUILD_MODULES"
    [[ "$PACK_AK3" == 0 || "$PACK_AK3" == 1 ]] || \
        die "PACK_AK3 仅支持 0 或 1：$PACK_AK3"
    [[ "$AK3_DO_DEVICECHECK" == 0 || "$AK3_DO_DEVICECHECK" == 1 ]] || \
        die "AK3_DO_DEVICECHECK 仅支持 0 或 1：$AK3_DO_DEVICECHECK"
    [[ -n "$AK3_BLOCK" && "$AK3_BLOCK" != *[[:space:]]* ]] || \
        die "AK3_BLOCK 格式无效：$AK3_BLOCK"
    [[ -n "$AK3_DEVICE_NAMES" ]] || AK3_DEVICE_NAMES=$DEVICE_NAME

    local frag
    for frag in $CONFIG_FRAGMENTS; do
        [[ "$frag" != /* && "$frag" != *..* ]] || die "CONFIG_FRAGMENTS 路径无效：$frag"
    done

    OUT_DIR=${OUT_DIR:-$KR_BUILD_DIR/out/$DEVICE_NAME}
}

print_device_config() {
    printf 'PROFILE=%s\n' "$DEVICE_PROFILE"
    printf 'DEVICE_NAME=%s\n' "$DEVICE_NAME"
    printf 'ARCH=%s\n' "$ARCH"
    printf 'BASE_DEFCONFIG=%s\n' "$BASE_DEFCONFIG"
    printf 'CONFIG_FRAGMENTS=%s\n' "${CONFIG_FRAGMENTS:-<none>}"
    printf 'KERNEL_IMAGE=%s\n' "$KERNEL_IMAGE"
    printf 'BUILD_MODULES=%s\n' "$BUILD_MODULES"
    printf 'PACK_AK3=%s\n' "$PACK_AK3"
    printf 'AK3_DEVICE_NAMES=%s\n' "$AK3_DEVICE_NAMES"
    printf 'AK3_BLOCK=%s\n' "$AK3_BLOCK"
    printf 'AK3_DO_DEVICECHECK=%s\n' "$AK3_DO_DEVICECHECK"
    printf 'EXTRA_REQUIRED_CONFIGS=%s\n' "${EXTRA_REQUIRED_CONFIGS:-<none>}"
    printf 'OUT_DIR=%s\n' "$OUT_DIR"
}
