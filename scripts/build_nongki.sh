#!/bin/bash
# 非 GKI (4.x) 内核驱动编译脚本
# 用法: scripts/build_nongki.sh --repo <内核仓库URL|本地目录> --ref <分支/tag/commit> [可选参数]

set -euo pipefail

BUILD_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(dirname -- "$BUILD_ROOT")"

DRIVER_SRC="${DRIVER_SRC:-$REPO_ROOT/modules}"
if [[ -n "${GITHUB_WORKSPACE:-}" ]]; then
    WORK_ROOT="$GITHUB_WORKSPACE"
    DIST_ROOT="${DIST_ROOT:-$GITHUB_WORKSPACE/out}"
else
    WORK_ROOT="$REPO_ROOT"
    DIST_ROOT="${DIST_ROOT:-$REPO_ROOT/out}"
fi
TOOLS_ROOT="${TOOLS_ROOT:-$WORK_ROOT/tools}"

GREEN='\e[32m'; RED='\e[31m'; YELLOW='\e[33m'; CYAN='\e[36m'; BLUE='\e[34m'; NC='\e[0m'
log_info()  { echo -e "  ${GREEN}✔${NC} $*"; }
log_warn()  { echo -e "  ${YELLOW}⚠${NC} $*"; }
log_error() { echo -e "  ${RED}✘${NC} $*"; }
log_step()  { echo -e "\n${CYAN}[$1]${NC} $2"; }
log_title() { echo -e "\n${BLUE}============================================================${NC}"; }

REPO=""
REF=""
DEFCONFIG=""
CONFIG_FILE=""
COMPILER="auto"
CLANG_OPT=""
FULL_OPT="auto"
KERNEL_RELEASE=""
JOBS="$(nproc 2>/dev/null || echo 4)"

usage() {
    cat <<EOF
用法: $0 --repo <url|本地目录> --ref <分支/tag/commit> [选项]

必填:
  --repo <url|path>        内核源码仓库 URL 或本地源码目录
  --ref  <branch/tag/sha>  分支、tag 或 commit（本地目录可省略）

可选:
  --defconfig <name>       指定 defconfig（默认自动探测）
  --config <file>          直接使用已有 .config（优先于 defconfig）
  --compiler <clang|gcc>   编译器（默认按内核版本自动选择）
  --clang <path|version>   指定 clang 目录或版本（如 r383902）
  --full <auto|yes|no>     是否全量编译内核（默认 auto：CONFIG_MODVERSIONS=y 才全量）
  --kernel-release <str>   期望的 uname -r，编完校验 vermagic
  --out <dir>              产物输出目录（默认 $DIST_ROOT）
  --jobs <n>               并行数（默认 $JOBS）
  -h, --help               显示帮助
EOF
}

while [[ $# -gt 0 ]]; do
    case "$1" in
        --repo) REPO="$2"; shift 2 ;;
        --ref) REF="$2"; shift 2 ;;
        --defconfig) DEFCONFIG="$2"; shift 2 ;;
        --config) CONFIG_FILE="$2"; shift 2 ;;
        --compiler) COMPILER="$2"; shift 2 ;;
        --clang) CLANG_OPT="$2"; shift 2 ;;
        --full) FULL_OPT="$2"; shift 2 ;;
        --kernel-release) KERNEL_RELEASE="$2"; shift 2 ;;
        --out) DIST_ROOT="$2"; shift 2 ;;
        --jobs) JOBS="$2"; shift 2 ;;
        -h|--help) usage; exit 0 ;;
        *) log_error "未知参数: $1"; usage; exit 2 ;;
    esac
done

[[ -n "$REPO" ]] || { log_error "缺少 --repo"; usage; exit 2; }

clean_driver_build() {
    [[ -d "$DRIVER_SRC" ]] || return 0
    find "$DRIVER_SRC" -type f \( \
        -name '*.o' -o -name '*.o.d' -o -name '*.mod' -o -name '*.mod.c' -o \
        -name '*.order' -o -name '*.symvers' -o -name '*.cmd' -o -name '*.usyms' -o \
        -name '*.lds' -o -name '*.ko' -o -name '*.mod.o' -o -name '*.lto.o' -o -name '*.ko.lds' \
    \) -delete 2>/dev/null || true
    find "$DRIVER_SRC" -type d -name '.tmp_versions' -prune -exec rm -rf -- {} + 2>/dev/null || true
}

cleanup_on_exit() {
    local status=$?
    trap - EXIT
    clean_driver_build || true
    exit "$status"
}

# 获取源码：URL 则 clone，本地目录直接用
prepare_source() {
    local name
    name=$(basename "${REPO%/}" | sed 's/\.git$//')
    if [[ -d "$REPO" ]]; then
        SRC_DIR="$(cd -- "$REPO" && pwd)"
        log_info "使用本地源码目录: $SRC_DIR"
        return 0
    fi
    [[ -n "$REF" ]] || { log_error "远程仓库必须提供 --ref"; exit 2; }
    SRC_DIR="$WORK_ROOT/kernels/$name"
    mkdir -p "$WORK_ROOT/kernels"
    log_info "拉取源码: $REPO @ $REF"
    rm -rf "$SRC_DIR"
    if git clone --depth 1 -b "$REF" "$REPO" "$SRC_DIR" 2>/dev/null; then
        log_info "clone 完成 (branch/tag): $REF"
    else
        log_warn "按分支 clone 失败，改用完整拉取后 checkout $REF"
        git init -q "$SRC_DIR"
        git -C "$SRC_DIR" remote add origin "$REPO"
        git -C "$SRC_DIR" fetch --depth 1 origin "$REF" || git -C "$SRC_DIR" fetch origin
        git -C "$SRC_DIR" checkout -q FETCH_HEAD
    fi
}

# 判断内核树结构：单树还是 common/ 子目录
detect_kdir() {
    if [[ -f "$SRC_DIR/Makefile" && -d "$SRC_DIR/arch/arm64" ]]; then
        KDIR="$SRC_DIR"
    elif [[ -f "$SRC_DIR/common/Makefile" && -d "$SRC_DIR/common/arch/arm64" ]]; then
        KDIR="$SRC_DIR/common"
    else
        log_error "源码中找不到内核 Makefile: $SRC_DIR"
        exit 3
    fi
    log_info "KDIR=$KDIR"
}

read_kernel_version() {
    local mk="$KDIR/Makefile"
    local v p s
    v=$(grep -E '^VERSION[[:space:]]*=' "$mk" | head -n1 | sed 's/[^0-9]//g')
    p=$(grep -E '^PATCHLEVEL[[:space:]]*=' "$mk" | head -n1 | sed 's/[^0-9]//g')
    s=$(grep -E '^SUBLEVEL[[:space:]]*=' "$mk" | head -n1 | sed 's/[^0-9]//g')
    KVER_MAJOR="${v:-0}.${p:-0}"
    KVERSION="${v:-0}.${p:-0}.${s:-0}"
    log_info "内核源码版本: $KVERSION"
}

detect_defconfig() {
    local cfgdir="$KDIR/arch/arm64/configs"
    local cands=()
    if [[ -d "$cfgdir" ]]; then
        while IFS= read -r f; do
            cands+=("$(basename "$f" _defconfig)")
        done < <(find "$cfgdir" -maxdepth 2 -name '*_defconfig' | sort)
    fi

    if [[ ${#cands[@]} -eq 0 ]]; then
        log_error "找不到 defconfig，请用 --defconfig 或 --config 指定"
        exit 3
    fi
    if [[ ${#cands[@]} -eq 1 ]]; then
        DEFCONFIG="${cands[0]}"
        return
    fi

    # 多个候选：尝试从仓库构建脚本里找被引用的 defconfig
    local referenced
    referenced=$(grep -rhoE '[A-Za-z0-9_.-]+_defconfig' \
        "$KDIR"/build.config* "$SRC_DIR"/build.config* "$SRC_DIR"/*.sh "$SRC_DIR"/scripts/*.sh \
        2>/dev/null | sed 's/_defconfig$//' | sort -u || true)
    local matched=()
    for c in "${cands[@]}"; do
        if echo "$referenced" | grep -qx "$c"; then
            matched+=("$c")
        fi
    done
    if [[ ${#matched[@]} -eq 1 ]]; then
        DEFCONFIG="${matched[0]}"
        log_info "从构建脚本中识别到 defconfig: $DEFCONFIG"
        return
    fi

    log_error "存在多个 defconfig，请用 --defconfig 指定其中之一:"
    printf '    %s\n' "${cands[@]}" | head -40
    exit 3
}

install_clang() {
    local ver="$1"
    local branch="android12-release"
    case "$ver" in
        clang-r416183b|clang-r433403|clang-r450784e|clang-r487747c|clang-r510928) branch="android14-release" ;;
        clang-r487747c|clang-r510928|clang-r522817|clang-r530567) branch="android15-release" ;;
    esac
    local dir="$TOOLS_ROOT/$ver"
    if [[ -x "$dir/bin/clang" ]]; then
        CLANG_DIR="$dir"
        return
    fi
    mkdir -p "$TOOLS_ROOT"
    log_info "下载 AOSP clang ($ver, $branch) -> $dir"
    local url="https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+archive/refs/heads/${branch}/${ver}.tar.gz"
    mkdir -p "$dir"
    if ! curl -fsSL --retry 3 --connect-timeout 30 "$url" | tar xz -C "$dir"; then
        rm -rf "$dir"
        log_error "clang 下载失败: $url"
        exit 4
    fi
    [[ -x "$dir/bin/clang" ]] || { log_error "clang 解压后找不到 bin/clang"; exit 4; }
    CLANG_DIR="$dir"
}

prepare_toolchain() {
    local compiler="$COMPILER"
    if [[ "$compiler" == "auto" ]]; then
        case "$KVER_MAJOR" in
            4.14|4.19|5.*) compiler="clang" ;;
            *) compiler="gcc" ;;
        esac
    fi
    COMPILER="$compiler"

    if [[ "$COMPILER" == "clang" ]]; then
        if [[ -n "$CLANG_OPT" ]]; then
            if [[ -x "$CLANG_OPT/bin/clang" ]]; then
                CLANG_DIR="$(cd -- "$CLANG_OPT" && pwd)"
            elif [[ -x "$CLANG_OPT" ]]; then
                CLANG_DIR="$(dirname "$CLANG_OPT")"
            elif [[ "$CLANG_OPT" == clang-r* ]]; then
                install_clang "$CLANG_OPT"
            else
                install_clang "clang-$CLANG_OPT"
            fi
        else
            local found=""
            for base in "$SRC_DIR/prebuilts/clang/host/linux-x86" "$SRC_DIR/prebuilts-master/clang/host/linux-x86" "$KDIR/prebuilts/clang/host/linux-x86"; do
                [[ -d "$base" ]] || continue
                local c
                c=$(find "$base" -maxdepth 3 -path '*/bin/clang' -type f 2>/dev/null | head -n1)
                if [[ -n "$c" ]]; then
                    found="$(dirname "$(dirname "$c")")"
                    break
                fi
            done
            if [[ -n "$found" ]]; then
                CLANG_DIR="$found"
            else
                case "$KVER_MAJOR" in
                    4.19) install_clang "clang-r416183b" ;;
                    *) install_clang "clang-r383902" ;;
                esac
            fi
        fi
        log_info "Clang: $CLANG_DIR ($("$CLANG_DIR/bin/clang" --version | head -n1))"
    else
        if ! command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
            log_error "找不到 aarch64-linux-gnu-gcc（Ubuntu: apt install gcc-aarch64-linux-gnu）"
            exit 4
        fi
        log_info "GCC: $(command -v aarch64-linux-gnu-gcc) ($(aarch64-linux-gnu-gcc --version | head -n1))"
    fi
}

build_make_args() {
    MAKE_ARGS=(
        ARCH=arm64
        SUBARCH=arm64
        CROSS_COMPILE=aarch64-linux-gnu-
        O="$OUT_DIR"
    )
    if [[ "$COMPILER" == "clang" ]]; then
        local cdir="$CLANG_DIR/bin"
        export PATH="$cdir:$PATH"
        local cc="$cdir/clang"
        local ld="$cdir/ld.lld"
        local ar="$cdir/llvm-ar"
        local nm="$cdir/llvm-nm"
        local objcopy="$cdir/llvm-objcopy"
        local objdump="$cdir/llvm-objdump"
        local strip_bin="$cdir/llvm-strip"
        for t in "$ld" "$ar" "$nm" "$objcopy" "$objdump" "$strip_bin"; do
            [[ -x "$t" ]] || { log_error "clang 工具链缺少: $t"; exit 4; }
        done
        MAKE_ARGS+=(
            CC="$cc"
            LD="$ld"
            AR="$ar"
            NM="$nm"
            OBJCOPY="$objcopy"
            OBJDUMP="$objdump"
            STRIP="$strip_bin"
            CLANG_TRIPLE=aarch64-linux-gnu-
            HOSTCC="$cc"
            HOSTCXX="$cdir/clang++"
            HOSTLD="$ld"
            HOSTAR="$ar"
        )
    else
        MAKE_ARGS+=(
            CC=aarch64-linux-gnu-gcc
            LD=aarch64-linux-gnu-ld
            AR=aarch64-linux-gnu-ar
            NM=aarch64-linux-gnu-nm
            HOSTCC=gcc
            HOSTCXX=g++
        )
    fi
}

run_make() {
    make -C "$KDIR" "${MAKE_ARGS[@]}" "$@"
}

detect_full_build() {
    local cfg="$OUT_DIR/.config"
    local has_modv=0
    if grep -q '^CONFIG_MODVERSIONS=y' "$cfg" 2>/dev/null; then
        has_modv=1
    fi
    case "$FULL_OPT" in
        yes) NEED_FULL=1 ;;
        no) NEED_FULL=0 ;;
        auto)
            if [[ $has_modv -eq 1 ]]; then
                NEED_FULL=1
            elif [[ -f "$KDIR/Module.symvers" ]]; then
                NEED_FULL=0
            elif [[ -f "$SRC_DIR/Module.symvers" ]]; then
                NEED_FULL=0
            else
                NEED_FULL=0
            fi
            ;;
        *) log_error "--full 只支持 auto/yes/no"; exit 2 ;;
    esac
    if [[ $NEED_FULL -eq 1 ]]; then
        log_info "CONFIG_MODVERSIONS=y，将全量编译内核以生成 Module.symvers"
    else
        log_info "无需全量编译，直接 modules_prepare + 编模块"
    fi
}

handle_output() {
    local source_ko
    source_ko=$(find "$DRIVER_SRC" -maxdepth 1 -name '*.ko' | head -n 1)
    if [[ -z "$source_ko" || ! -f "$source_ko" ]]; then
        log_error "编译失败: 未找到 .ko"
        exit 1
    fi
    local mod_name
    mod_name=$(basename "${source_ko%.ko}")
    local target_dir="$DIST_ROOT/$KREL"
    mkdir -p "$target_dir"
    local target_ko="$target_dir/${mod_name}-${KREL}.ko"
    cp -f "$source_ko" "$target_ko"
    rm -f "$source_ko"
    if command -v aarch64-linux-gnu-strip >/dev/null 2>&1; then
        aarch64-linux-gnu-strip --strip-debug "$target_ko" || true
    fi
    log_info "产物: ${target_ko#$DIST_ROOT/}"
    if [[ -n "$KERNEL_RELEASE" ]]; then
        local vm
        vm=$(modinfo -F vermagic "$target_ko" 2>/dev/null || true)
        log_info "vermagic: ${vm:-未知}"
        if [[ -n "$vm" && "$vm" != "$KERNEL_RELEASE"* ]]; then
            log_warn "vermagic 与 --kernel-release ($KERNEL_RELEASE) 不一致"
        fi
    fi
}

main() {
    trap cleanup_on_exit EXIT

    log_title
    log_step "1/6" "准备内核源码"
    prepare_source
    detect_kdir
    read_kernel_version
    prepare_toolchain

    OUT_DIR="$SRC_DIR/out"
    if [[ -d "$OUT_DIR" ]]; then
        rm -rf "$OUT_DIR"
    fi
    mkdir -p "$OUT_DIR"
    build_make_args

    log_step "2/6" "配置内核"
    if [[ -n "$CONFIG_FILE" ]]; then
        [[ -f "$CONFIG_FILE" ]] || { log_error "找不到配置文件: $CONFIG_FILE"; exit 3; }
        cp -f "$CONFIG_FILE" "$OUT_DIR/.config"
        log_info "使用配置文件: $CONFIG_FILE"
        run_make olddefconfig >/dev/null
    else
        [[ -n "$DEFCONFIG" ]] || detect_defconfig
        log_info "使用 defconfig: $DEFCONFIG"
        run_make "${DEFCONFIG}_defconfig" >/dev/null
        run_make olddefconfig >/dev/null
    fi

    log_step "3/6" "准备模块构建环境"
    detect_full_build
    run_make modules_prepare -j"$JOBS"

    if [[ $NEED_FULL -eq 1 ]]; then
        log_step "4/6" "全量编译内核（生成 Module.symvers）"
        run_make -j"$JOBS"
    else
        log_step "4/6" "跳过全量编译"
    fi

    if [[ -f "$SRC_DIR/Module.symvers" && ! -f "$OUT_DIR/Module.symvers" ]]; then
        cp -f "$SRC_DIR/Module.symvers" "$OUT_DIR/Module.symvers"
        log_info "使用仓库自带 Module.symvers"
    fi

    KREL=$(run_make -s kernelrelease 2>/dev/null | tail -n1 | tr -d '\r')
    if [[ -z "$KREL" ]]; then
        KREL="$KVERSION"
    fi
    log_info "kernelrelease: $KREL"

    log_step "5/6" "编译驱动模块"
    clean_driver_build
    local mod_extra=()
    if [[ $NEED_FULL -eq 0 && ! -f "$OUT_DIR/Module.symvers" ]]; then
        mod_extra+=(KBUILD_MODPOST_WARN=1)
    fi
    if ! run_make "${mod_extra[@]}" M="$DRIVER_SRC" modules -j"$JOBS"; then
        log_error "驱动编译失败"
        exit 1
    fi

    log_step "6/6" "收集产物"
    handle_output
    clean_driver_build

    log_title
    log_info "完成: $KREL"
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    main "$@"
fi
