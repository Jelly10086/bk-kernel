#!/usr/bin/env bash
set -Eeuo pipefail

source "$(dirname -- "${BASH_SOURCE[0]}")/common.sh"

usage() {
    cat <<'EOF'
用法：
  bash kr-build/set-device.sh                  交互式选择或新建设备配置
  bash kr-build/set-device.sh <设备名|路径>    设置当前目标设备
  bash kr-build/set-device.sh --list           列出可用设备配置
  bash kr-build/set-device.sh --show           查看当前目标设备配置
  bash kr-build/set-device.sh --init <设备名>  新建设备配置模板并按需激活
  bash kr-build/set-device.sh --clear          清除当前目标设备选择
EOF
}

list_profiles() {
    local active= found=0 file name mark
    [[ -s "$ACTIVE_DEVICE_FILE" ]] && active=$(tr -d '\r\n' < "$ACTIVE_DEVICE_FILE")
    shopt -s nullglob
    for file in "$DEVICES_DIR"/*.env; do
        name=$(basename -- "$file" .env)
        [[ "$name" == example ]] && continue
        found=1
        mark=' '
        [[ "$active" == "$name" || "$active" == "$file" ]] && mark='*'
        printf '%s %s (%s)\n' "$mark" "$name" "$file"
    done
    shopt -u nullglob
    if (( ! found )); then
        log "尚未创建设备配置，运行 bash kr-build/set-device.sh --init <设备名> 创建"
    fi
}

activate_profile() {
    local selector=$1 profile name
    profile=$(resolve_device_profile "$selector")
    DEVICE="$profile" load_device_config
    name=$(basename -- "$profile" .env)
    if [[ "$(dirname -- "$profile")" == "$(realpath -- "$DEVICES_DIR")" ]]; then
        printf '%s\n' "$name" > "$ACTIVE_DEVICE_FILE"
    else
        printf '%s\n' "$profile" > "$ACTIVE_DEVICE_FILE"
    fi
    log "已设置目标设备：$DEVICE_NAME"
    print_device_config
}

init_profile() {
    local name=$1 arch base frags img mods pack ak3_names ak3_block ak3_check extra target answer
    valid_device_name "$name" || die "设备名格式无效：$name"
    [[ "$name" != example ]] || die "不能使用保留名称 example"
    target="$DEVICES_DIR/${name}.env"
    [[ ! -e "$target" ]] || die "设备配置已存在：$target"

    IFS= read -r -p "架构 [arm64]: " arch || exit 1
    arch=${arch:-arm64}
    IFS= read -r -p "基础 defconfig [gki_defconfig]: " base || exit 1
    base=${base:-gki_defconfig}
    IFS= read -r -p "设备 config fragment（空格分隔，位于 arch/${arch}/configs/，可留空）: " frags || exit 1
    IFS= read -r -p "内核镜像 [Image.gz]: " img || exit 1
    img=${img:-Image.gz}
    IFS= read -r -p "构建模块 (1/0) [1]: " mods || exit 1
    mods=${mods:-1}
    IFS= read -r -p "打包 AnyKernel3 (1/0) [1]: " pack || exit 1
    pack=${pack:-1}
    IFS= read -r -p "AK3 device.name 列表（空格分隔）[$name]: " ak3_names || exit 1
    ak3_names=${ak3_names:-$name}
    IFS= read -r -p "AK3 目标分区 BLOCK [boot]: " ak3_block || exit 1
    ak3_block=${ak3_block:-boot}
    IFS= read -r -p "AK3 启用设备校验 do.devicecheck (1/0) [1]: " ak3_check || exit 1
    ak3_check=${ak3_check:-1}
    IFS= read -r -p "附加必选 CONFIG 校验（如 CONFIG_ZRAM=y，可留空）: " extra || exit 1

    mkdir -p -- "$DEVICES_DIR"
    cat > "$target" <<EOF
DEVICE_NAME=$name
ARCH=$arch
BASE_DEFCONFIG=$base
CONFIG_FRAGMENTS=$frags
KERNEL_IMAGE=$img
BUILD_MODULES=$mods
PACK_AK3=$pack
AK3_DEVICE_NAMES=$ak3_names
AK3_BLOCK=$ak3_block
AK3_DO_DEVICECHECK=$ak3_check
EXTRA_REQUIRED_CONFIGS=$extra
EOF
    DEVICE="$target" load_device_config || { rm -f -- "$target"; exit 1; }
    log "已创建设备配置：$target"
    IFS= read -r -p "立即设为当前目标设备？[Y/n]: " answer || exit 1
    if [[ -z "$answer" || "$answer" =~ ^[Yy]$ ]]; then
        activate_profile "$name"
    fi
}

interactive_select() {
    local -a profiles=()
    local file name choice new_name
    shopt -s nullglob
    for file in "$DEVICES_DIR"/*.env; do
        name=$(basename -- "$file" .env)
        [[ "$name" == example ]] && continue
        profiles+=("$name")
    done
    shopt -u nullglob

    if (( ${#profiles[@]} == 0 )); then
        log "当前没有设备配置，进入新建向导"
        IFS= read -r -p "输入新设备名: " new_name || exit 1
        init_profile "$new_name"
        return 0
    fi

    printf '可用设备配置：\n'
    local i
    for i in "${!profiles[@]}"; do
        printf '  %d) %s\n' "$((i + 1))" "${profiles[$i]}"
    done
    printf '  n) 新建设备配置\n'
    IFS= read -r -p "选择编号或输入 n: " choice || exit 1
    if [[ "$choice" == n || "$choice" == N ]]; then
        IFS= read -r -p "输入新设备名: " new_name || exit 1
        init_profile "$new_name"
        return 0
    fi
    [[ "$choice" =~ ^[1-9][0-9]*$ ]] && (( choice <= ${#profiles[@]} )) || die "无效选择：$choice"
    activate_profile "${profiles[$((choice - 1))]}"
}

case "${1:-}" in
    -h|--help) usage ;;
    --list) [[ $# == 1 ]] || die "参数过多"; list_profiles ;;
    --show) [[ $# == 1 ]] || die "参数过多"; load_device_config; print_device_config ;;
    --clear) [[ $# == 1 ]] || die "参数过多"; rm -f -- "$ACTIVE_DEVICE_FILE"; log "已清除当前目标设备选择" ;;
    --init) [[ $# == 2 ]] || die "--init 需要一个设备名"; init_profile "$2" ;;
    '') interactive_select ;;
    --*) die "未知参数：$1" ;;
    *) [[ $# == 1 ]] || die "参数过多"; activate_profile "$1" ;;
esac
