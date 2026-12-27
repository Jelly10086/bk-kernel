#!/usr/bin/env bash
set -Eeuo pipefail

source "$(dirname -- "${BASH_SOURCE[0]}")/common.sh"

usage() {
    cat <<'EOF'
用法：bash kr-build/build.sh [--device <设备名|路径>] [--check | --config-only]
环境变量：DEVICE、CLANG_DIR、OUT_DIR、DIST_DIR、JOBS、CCACHE、PACKAGE_VERSION
EOF
}

mode=build
while [[ $# -gt 0 ]]; do
    case "$1" in
        -h|--help) usage; exit 0 ;;
        --check) [[ "$mode" == build ]] || die "不能同时指定多个模式"; mode=check; shift ;;
        --config-only) [[ "$mode" == build ]] || die "不能同时指定多个模式"; mode=config-only; shift ;;
        --device) [[ $# -ge 2 ]] || die "--device 需要一个参数"; DEVICE=$2; shift 2 ;;
        *) die "未知参数：$1" ;;
    esac
done

started_at=$SECONDS
package_date=$(TZ=Asia/Shanghai date +%y%m%d)
phase=依赖检查
build_succeeded=0
log_ready=0
result_ready=0
failure_line=
run_id=$(date -u +%Y%m%dT%H%M%S)-$$

write_result() {
    printf '%s %s %s\n' "$run_id" "$1" "$2" > "$OUT_DIR/.kr-build-result.tmp"
    mv -f -- "$OUT_DIR/.kr-build-result.tmp" "$OUT_DIR/.kr-build-result"
}

finish_build() {
    local rc=$? elapsed state hint=
    trap - EXIT ERR INT TERM
    set +e
    elapsed=$(( SECONDS - started_at ))
    if (( log_ready )); then
        hint=" - 日志：$OUT_DIR/build.log"
    fi
    if (( rc == 0 && build_succeeded == 1 )); then
        state=SUCCESS
        printf '[OK] 构建完成 - 用时 %s秒%s\n' "$elapsed" "$hint"
    elif (( rc == 130 || rc == 143 )); then
        state=INTERRUPTED
        printf '[WARN] 构建已中断 - 阶段：%s - 退出码：%s - 用时 %s秒%s\n' "$phase" "$rc" "$elapsed" "$hint" >&2
    else
        state=FAILED
        (( rc != 0 )) || rc=1
        printf '[FAILED] 构建失败 - 阶段：%s - 退出码：%s - 行：%s - 用时 %s秒%s\n' \
            "$phase" "$rc" "${failure_line:-未知}" "$elapsed" "$hint" >&2
    fi
    if (( result_ready )); then
        write_result "$state" "$rc"
    fi
    if (( log_ready )); then
        exec 1>&3 2>&4
        exec 3>&- 4>&-
        wait "$tee_pid"
    fi
    exit "$rc"
}

build_failed() {
    local rc=$?
    failure_line=${BASH_LINENO[0]}
    exit "$rc"
}

check_min_tool_version() {
    local tool=$1 actual=$2 required
    required=$("$KERNEL_DIR/scripts/min-tool-version.sh" "$tool")
    python3 - "$tool" "$actual" "$required" <<'PY'
import re
import sys

tool, actual, required = sys.argv[1:]
def parse(v: str) -> tuple[int, ...]:
    m = re.search(r"(\d+)\.(\d+)(?:\.(\d+))?", v)
    if not m:
        raise SystemExit(f"[ERROR] 无法解析 {tool} 版本：{v}")
    return tuple(int(x) for x in m.groups(default="0"))

if parse(actual) < parse(required):
    raise SystemExit(f"[ERROR] {tool} 版本过低：{actual}，至少需要 {required}")
PY
}

check_rust_if_enabled() {
    grep -qx 'CONFIG_RUST=y' "$OUT_DIR/.config" || return 0
    command -v rustc >/dev/null 2>&1 || die "当前配置启用了 CONFIG_RUST=y，但缺少 rustc（请在设备 fragment 中关闭 Rust 或安装工具链）"
    command -v bindgen >/dev/null 2>&1 || die "当前配置启用了 CONFIG_RUST=y，但缺少 bindgen（请在设备 fragment 中关闭 Rust 或安装工具链）"
    check_min_tool_version rustc "$(rustc --version)"
    check_min_tool_version bindgen "$(bindgen --version)"
}

load_device_config

config_dir="$KERNEL_DIR/arch/$ARCH/configs"
[[ -f "$config_dir/$BASE_DEFCONFIG" ]] || die "找不到基础 defconfig：$config_dir/$BASE_DEFCONFIG"
for frag in $CONFIG_FRAGMENTS; do
    [[ -f "$config_dir/$frag" ]] || die "找不到 config fragment：$config_dir/$frag"
done

PACKAGE_VERSION=$(read_package_version)
source_commit=$(git -C "$KERNEL_DIR" rev-parse --short=12 HEAD)
if [[ -n $(git -C "$KERNEL_DIR" status --porcelain) ]]; then
    source_commit+="-dirty"
fi
kernel_release=$(python3 "$KR_BUILD_DIR/version.py" --release "$PACKAGE_VERSION" --commit "$source_commit")

require_commands make gcc g++ bc bison flex perl python3 openssl pkg-config pahole \
    git gzip cpio rsync flock sha256sum modinfo
check_clang
kernel_cc=clang
if [[ -n "${CCACHE:-}" ]]; then
    require_commands "$CCACHE"
    kernel_cc="$CCACHE clang"
fi
pkg-config --exists libelf libdw openssl || die "缺少 libelf-dev、libdw-dev 或 libssl-dev"
[[ $(uname -m) == x86_64 ]] || die "此 GoogleClang 包需要 x86_64 Linux"

if [[ "$mode" == check ]]; then
    log "依赖与工具链检查通过 - $CLANG_PACKAGE"
    print_device_config
    if grep -qx 'CONFIG_RUST=y' "$config_dir/$BASE_DEFCONFIG"; then
        if ! command -v rustc >/dev/null 2>&1 || ! command -v bindgen >/dev/null 2>&1; then
            log "提示：基础配置含 CONFIG_RUST=y，当前缺少 rustc/bindgen；若设备未关闭 Rust，编译前请先安装"
        fi
    fi
    exit 0
fi

trap finish_build EXIT
trap build_failed ERR
trap 'exit 130' INT
trap 'exit 143' TERM

CLANG_DIR=$(realpath -- "$CLANG_DIR")
OUT_DIR=$(realpath -m -- "$OUT_DIR")
DIST_DIR=$(realpath -m -- "$DIST_DIR")
[[ "$OUT_DIR" != "$KERNEL_DIR" && "$OUT_DIR" != / ]] || die "OUT_DIR 不能是源码根目录或 /"
[[ "$KERNEL_DIR$CLANG_DIR$OUT_DIR" != *[[:space:]]* ]] || die "Kbuild 路径不能包含空白字符"

if [[ -z "${JOBS:-}" ]]; then
    available_kib=$(awk '/^MemAvailable:/ {print $2}' /proc/meminfo)
    JOBS=$(( (available_kib - 2097152) / 1572864 ))
    (( JOBS > 0 )) || JOBS=1
    cpus=$(nproc)
    (( JOBS <= cpus )) || JOBS=$cpus
fi
[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "JOBS 必须是正整数"

mkdir -p -- "$OUT_DIR"
exec 9>"$OUT_DIR/.kr-build.lock"
flock -n 9 || die "另一个构建正在使用 $OUT_DIR"
result_ready=1
write_result RUNNING 0
exec 3>&1 4>&2
exec > >(tee -a "$OUT_DIR/build.log") 2>&1
tee_pid=$!
log_ready=1

fingerprint="$KERNEL_DIR|$CLANG_DIR|$CLANG_COMMIT|$ARCH|$DEVICE_NAME|$BASE_DEFCONFIG|$CONFIG_FRAGMENTS"
if [[ -f "$OUT_DIR/.kr-build-toolchain" ]]; then
    [[ $(cat "$OUT_DIR/.kr-build-toolchain") == "$fingerprint" ]] || \
        die "输出目录使用了另一工具链或设备配置，请指定新的 OUT_DIR"
elif [[ -f "$OUT_DIR/.config" ]]; then
    die "现有输出目录的来源未知，请指定新的 OUT_DIR"
fi
printf '%s\n' "$fingerprint" > "$OUT_DIR/.kr-build-toolchain"

export PATH="$CLANG_DIR/bin:$PATH"
export KBUILD_BUILD_USER=${KBUILD_BUILD_USER:-Jelly10086}
export KBUILD_BUILD_HOST=${KBUILD_BUILD_HOST:-kr-build}
export KBUILD_BUILD_TIMESTAMP=${KBUILD_BUILD_TIMESTAMP:-$(git -C "$KERNEL_DIR" show -s --format=%cD HEAD)}
export KBUILD_BUILD_VERSION=${KBUILD_BUILD_VERSION:-1}

extra_make_args=()
if [[ -f "$KERNEL_DIR/build.config.constants" ]]; then
    branch=$(sed -n 's/^BRANCH=//p' "$KERNEL_DIR/build.config.constants")
    [[ -n "$branch" ]] && extra_make_args+=("BRANCH=$branch")
fi
if [[ -f "$KERNEL_DIR/build.config.common" ]]; then
    kmi_gen=$(sed -n 's/^KMI_GENERATION=//p' "$KERNEL_DIR/build.config.common")
    [[ -n "$kmi_gen" ]] && extra_make_args+=("KMI_GENERATION=$kmi_gen")
fi

make_kernel() {
    make -C "$KERNEL_DIR" O="$OUT_DIR" ARCH="$ARCH" LLVM=1 LLVM_IAS=1 \
        CC="$kernel_cc" HOSTCC=gcc HOSTCXX=g++ \
        KERNELRELEASE="$kernel_release" \
        KCFLAGS=-D__ANDROID_COMMON_KERNEL__ \
        "${extra_make_args[@]}" "$@"
}

log "设备：$DEVICE_NAME（$BASE_DEFCONFIG${CONFIG_FRAGMENTS:+ + $CONFIG_FRAGMENTS}）"
log "Google Clang $CLANG_RELEASE - $CLANG_PACKAGE - JOBS=$JOBS"
log "内核名称：$kernel_release"
log "编译缓存：${CCACHE:-disabled}"

phase=生成配置
make_kernel "$BASE_DEFCONFIG"
for frag in $CONFIG_FRAGMENTS; do
    make_kernel "$frag"
done

if (( BUILD_MODULES )); then
    grep -qx 'CONFIG_MODULES=y' "$OUT_DIR/.config" || die "BUILD_MODULES=1 但未启用 CONFIG_MODULES"
fi
for entry in $EXTRA_REQUIRED_CONFIGS; do
    [[ "$entry" == CONFIG_* ]] || entry="CONFIG_$entry"
    grep -qx "$entry" "$OUT_DIR/.config" || die "缺少设备必选配置：$entry"
done
check_rust_if_enabled

make_kernel -s include/config/kernel.release
[[ $(cat "$OUT_DIR/include/config/kernel.release") == "$kernel_release" ]] || \
    die "生成的内核版本与 kr-build/version 不符"

if [[ "$mode" == config-only ]]; then
    log "配置生成与校验通过：$OUT_DIR/.config"
    build_succeeded=1
    exit 0
fi

targets=("$KERNEL_IMAGE")
(( BUILD_MODULES )) && targets+=("modules")
log "编译目标：${targets[*]}"
phase=编译和链接
make_kernel -j"$JOBS" "${targets[@]}"

phase=校验产物
if [[ "$KERNEL_IMAGE" == Image.gz ]]; then
    gzip -t "$OUT_DIR/arch/$ARCH/boot/Image.gz"
fi
if grep -qx 'CONFIG_DEBUG_INFO_BTF=y' "$OUT_DIR/.config"; then
    "$CLANG_DIR/bin/llvm-readelf" -S "$OUT_DIR/vmlinux" > "$OUT_DIR/vmlinux-sections.txt"
    grep -q '\.BTF[[:space:]]' "$OUT_DIR/vmlinux-sections.txt" || die "vmlinux 缺少 BTF"
fi

{
    printf 'DEVICE_NAME=%s\n' "$DEVICE_NAME"
    printf 'ARCH=%s\n' "$ARCH"
    printf 'BASE_DEFCONFIG=%s\n' "$BASE_DEFCONFIG"
    printf 'CONFIG_FRAGMENTS=%s\n' "$CONFIG_FRAGMENTS"
    printf 'KERNEL_IMAGE=%s\n' "$KERNEL_IMAGE"
    printf 'KERNEL_COMMIT=%s\n' "$(git -C "$KERNEL_DIR" rev-parse HEAD)"
    printf 'CLANG_COMMIT=%s\nCLANG_PACKAGE=%s\n' "$CLANG_COMMIT" "$CLANG_PACKAGE"
    printf 'ANYKERNEL_COMMIT=%s\nJOBS=%s\n' "$ANYKERNEL_COMMIT" "$JOBS"
    printf 'KERNEL_RELEASE=%s\n' "$(cat "$OUT_DIR/include/config/kernel.release")"
    printf 'PACKAGE_DATE=%s\n' "$package_date"
    printf 'CCACHE=%s\n' "${CCACHE:-disabled}"
    "$CLANG_DIR/bin/clang" --version
    pahole --version
    git -C "$KERNEL_DIR" status --short
} > "$OUT_DIR/build-info.txt"

if (( PACK_AK3 )); then
    phase=AK3打包
    DEVICE="$DEVICE_PROFILE" PACKAGE_VERSION="$PACKAGE_VERSION" \
        OUT_DIR="$OUT_DIR" DIST_DIR="$DIST_DIR" bash "$KR_BUILD_DIR/pack.sh"
fi

build_succeeded=1
