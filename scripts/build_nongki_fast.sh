#!/bin/bash

set -euo pipefail

BUILD_ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(dirname -- "$BUILD_ROOT")"

if [[ -n "${GITHUB_WORKSPACE:-}" ]]; then
    KERNELS_ROOT="${KERNELS_ROOT:-$GITHUB_WORKSPACE/kernels}"
    DRIVER_SRC="$GITHUB_WORKSPACE/modules"
else
    KERNELS_ROOT="${KERNELS_ROOT:-$REPO_ROOT/android-kernel}"
    DRIVER_SRC="$REPO_ROOT/modules"
fi

DIST_ROOT="${GITHUB_WORKSPACE:+$GITHUB_WORKSPACE/out}"
DIST_ROOT="${DIST_ROOT:-$REPO_ROOT/out}"

GREEN='\e[32m'; RED='\e[31m'; YELLOW='\e[33m'; CYAN='\e[36m'; BLUE='\e[34m'; NC='\e[0m'
declare -a BUILD_RESULTS=()

log_info()  { echo -e "  ${GREEN}✔${NC} $*"; }
log_warn()  { echo -e "  ${YELLOW}⚠${NC} $*"; }
log_error() { echo -e "  ${RED}✘${NC} $*"; }
log_step()  { echo -e "\n${CYAN}[$1]${NC} $2"; }
log_title() { echo -e "\n${BLUE}============================================================${NC}"; }

clean_driver_build() {
    [[ -d "$DRIVER_SRC" ]] || return 0
    find "$DRIVER_SRC" -type f \( \
        -name '*.o' -o -name '*.o.d' -o -name '*.mod' -o -name '*.mod.c' -o \
        -name '*.order' -o -name '*.symvers' -o -name '*.cmd' -o -name '*.usyms' -o \
        -name '*.lds' -o -name '*.ko' -o -name '*.mod.o' -o -name '*.lto.o' -o -name '*.ko.lds' \
    \) -delete 2>/dev/null || true
    find "$DRIVER_SRC" -type d -name '.tmp_versions' -prune -exec rm -rf -- {} + 2>/dev/null || true
}

handle_output() {
    local version="$1"

    local source_ko
    source_ko=$(find "$DRIVER_SRC" -maxdepth 1 -name "*.ko" | head -n 1)
    if [[ -z "$source_ko" || ! -f "$source_ko" ]]; then
        log_error "编译失败: 未找到 .ko"
        BUILD_RESULTS+=("$version: 编译失败")
        return 1
    fi

    local mod_name
    mod_name=$(basename "${source_ko%.ko}")
    local target_dir="$DIST_ROOT/$version"
    mkdir -p "$target_dir"
    local target_ko="$target_dir/${mod_name}-${version}.ko"

    cp -f "$source_ko" "$target_ko"
    rm -f "$source_ko"

    if command -v aarch64-linux-gnu-strip >/dev/null 2>&1; then
        aarch64-linux-gnu-strip --strip-debug "$target_ko" || true
    else
        strip --strip-debug "$target_ko" 2>/dev/null || true
    fi

    BUILD_RESULTS+=("$version: 成功")
    log_info "产物: out/$version/${mod_name}-${version}.ko"
}

build_one() {
    local repo="$1"
    local ref="$2"

    log_title
    log_step "$ref" "拉取源码"

    local name
    name=$(basename "${repo%/}" | sed 's/\.git$//')
    local src_dir="$KERNELS_ROOT/$name"
    rm -rf "$src_dir"
    mkdir -p "$KERNELS_ROOT"
    if ! git clone --depth 1 -b "$ref" "$repo" "$src_dir" 2>/dev/null; then
        git init -q "$src_dir"
        git -C "$src_dir" remote add origin "$repo"
        git -C "$src_dir" fetch --depth 1 origin "$ref" || git -C "$src_dir" fetch origin
        git -C "$src_dir" checkout -q FETCH_HEAD
    fi
    log_info "源码: $src_dir"

    local kdir
    if [[ -f "$src_dir/Makefile" && -d "$src_dir/arch/arm64" ]]; then
        kdir="$src_dir"
    elif [[ -f "$src_dir/common/Makefile" && -d "$src_dir/common/arch/arm64" ]]; then
        kdir="$src_dir/common"
    else
        log_error "找不到内核 Makefile: $src_dir"
        BUILD_RESULTS+=("$ref: 找不到内核 Makefile")
        return 1
    fi
    log_info "KDIR=$kdir"

    local vcu_mk="$kdir/drivers/media/platform/mtk-vcu/Makefile"
    [[ -f "$vcu_mk" ]] && sed -i 's|^obj-$(CONFIG_VIDEO_MEDIATEK_VCU) += mtk-vcu.o mtk_vcodec_mem.o$|obj-$(CONFIG_VIDEO_MEDIATEK_VCU) += mtk-vcu.o|' "$vcu_mk"
    local ufs_mk="$kdir/drivers/scsi/ufs/Makefile"
    if [[ -f "$ufs_mk" ]] && grep -q '^ufshcd-core-y' "$ufs_mk"; then
        sed -i '/^obj-$(CONFIG_SCSI_UFSHCD) += ufshcd.o$/d' "$ufs_mk"
    fi
    local nfc_mk="$kdir/drivers/nfc/Makefile"
    [[ -f "$nfc_mk" ]] && sed -i 's| /$||' "$nfc_mk"
    local gsi_c="$kdir/drivers/platform/msm/gsi/gsi.c"
    [[ -f "$gsi_c" ]] && sed -i '/^EXPORT_SYMBOL/d' "$gsi_c"
    local vlds="$kdir/arch/arm64/kernel/vmlinux.lds.S"
    if [[ -f "$vlds" ]] && grep -q 'RTIC_BSS' "$vlds"; then
        sed -i '/^	\.bss : {/,/^	}/d' "$vlds"
        sed -i 's/^#define __rticdata  __attribute__((section(".bss.rtic")))$/#define __rticdata/' "$kdir/include/linux/init.h"
    fi
    if ! grep -q 'stpcpy' "$kdir/lib/string.c" 2>/dev/null && ! grep -rq 'stpcpy' "$kdir/arch/arm64" 2>/dev/null; then
        printf '\nchar *stpcpy(char *dest, const char *src)\n{\n\tchar *p;\n\tfor (p = dest; (*p++ = *src++) != 0;)\n\t\t;\n\treturn p - 1;\n}\n' >> "$kdir/lib/string.c"
    fi
    find "$kdir" -path "$kdir/tools" -prune -o \( -name Makefile -o -name Kbuild \) -type f -print0 |
        xargs -0 grep -lI -e '-Werror' 2>/dev/null | while IFS= read -r mk; do
            sed -i 's/-Werror/-Wno-error/g' "$mk"
        done || true
    local crossbin="$KERNELS_ROOT/tools/crossbin"
    mkdir -p "$crossbin"
    ln -sf "$(command -v aarch64-linux-gnu-as)" "$crossbin/as"
    ln -sf "$(command -v aarch64-linux-gnu-as)" "$crossbin/aarch64-linux-gnu-as"
    if grep -q -- '--prefix=$(GCC_TOOLCHAIN_DIR)' "$kdir/Makefile"; then
        sed -i "s|--prefix=\$(GCC_TOOLCHAIN_DIR)|--prefix=$crossbin/|" "$kdir/Makefile"
    else
        sed -i "s|-no-integrated-as|-no-integrated-as --prefix=$crossbin/|" "$kdir/Makefile"
    fi
    if [[ -d "$kdir/drivers/input/touchscreen" ]]; then
        grep -rl 'include/firmware/' "$kdir/drivers/input/touchscreen" 2>/dev/null | while IFS= read -r f; do
            local fdir
            fdir=$(dirname "$f")
            for rel in $(grep -o '"include/firmware/[^"]*\.i"' "$f" | tr -d '"' | sort -u); do
                if [[ ! -f "$fdir/$rel" ]]; then
                    mkdir -p "$fdir/$(dirname "$rel")"
                    printf '0x00,\n' > "$fdir/$rel"
                fi
            done
        done || true
    fi

    local major minor sublevel
    major=$(grep -E '^VERSION[[:space:]]*=' "$kdir/Makefile" | head -n1 | sed 's/[^0-9]//g')
    minor=$(grep -E '^PATCHLEVEL[[:space:]]*=' "$kdir/Makefile" | head -n1 | sed 's/[^0-9]//g')
    sublevel=$(grep -E '^SUBLEVEL[[:space:]]*=' "$kdir/Makefile" | head -n1 | sed 's/[^0-9]//g')
    log_info "内核版本: ${major:-0}.${minor:-0}.${sublevel:-0}"

    local defconfig
    defconfig=$(find "$kdir/arch/arm64/configs" -maxdepth 3 -name '*_defconfig' 2>/dev/null | sort)
    local defcount
    defcount=$(echo "$defconfig" | grep -c . || true)
    if [[ "$defcount" -eq 0 ]]; then
        log_error "找不到 defconfig"
        BUILD_RESULTS+=("$ref: 找不到 defconfig")
        return 1
    fi
    if [[ "$defcount" -eq 1 ]]; then
        defconfig="${defconfig##*/}"
        defconfig="${defconfig%_defconfig}"
    else
        local token="${ref%%-*}"
        local token_cfg
        token_cfg=$(echo "$defconfig" | grep -E "/${token}(_user)?_defconfig$" | head -n 1 || true)
        if [[ -z "$token_cfg" ]]; then
            token_cfg=$(echo "$defconfig" | grep -E "/${token}.*_defconfig$" | grep -v '/.*debug.*_defconfig$' | head -n 1 || true)
        fi
        if [[ -n "$token_cfg" ]]; then
            defconfig="${token_cfg##*/}"
            defconfig="${defconfig%_defconfig}"
            log_info "defconfig: $defconfig"
            defcount=1
        fi
    fi
    if [[ "$defcount" -ne 1 ]]; then
        local referenced
        referenced=$(grep -rhoE '[A-Za-z0-9_.-]+_defconfig' \
            "$kdir"/build.config* "$src_dir"/build.config* "$src_dir"/*.sh "$src_dir"/scripts/*.sh \
            2>/dev/null | sed 's/_defconfig$//' | sort -u || true)
        local matched=""
        local c
        while IFS= read -r c; do
            [[ -z "$c" ]] && continue
            if echo "$referenced" | grep -qx "$c"; then
                matched="$c"
                break
            fi
        done < <(find "$kdir/arch/arm64/configs" -maxdepth 3 -name '*_defconfig' -printf '%f\n' | sed 's/_defconfig$//')
        if [[ -z "$matched" ]]; then
            log_error "存在多个 defconfig，无法自动判断"
            BUILD_RESULTS+=("$ref: 多个 defconfig")
            return 1
        fi
        defconfig="$matched"
    fi
    log_info "defconfig: $defconfig"

    local clang_dir=""
    local base
    for base in "$src_dir/prebuilts/clang/host/linux-x86" "$src_dir/prebuilts-master/clang/host/linux-x86"; do
        [[ -d "$base" ]] || continue
        local c
        c=$(find "$base" -maxdepth 3 -path '*/bin/clang' -type f 2>/dev/null | head -n 1)
        if [[ -n "$c" ]]; then
            clang_dir=$(dirname "$(dirname "$c")")
            break
        fi
    done
    if [[ -z "$clang_dir" ]]; then
        local ver="clang-r383902"
        [[ "${major:-0}.${minor:-0}" == "4.19" ]] && ver="clang-r416183b"
        local branch="android12-release"
        local tools_dir="$KERNELS_ROOT/tools/$ver"
        if [[ ! -x "$tools_dir/bin/clang" ]]; then
            log_step "$ref" "下载 Clang"
            mkdir -p "$tools_dir"
            if ! curl -fsSL --retry 3 "https://android.googlesource.com/platform/prebuilts/clang/host/linux-x86/+archive/refs/heads/${branch}/${ver}.tar.gz" | tar xz -C "$tools_dir"; then
                log_error "Clang 下载失败"
                BUILD_RESULTS+=("$ref: Clang 下载失败")
                return 1
            fi
        fi
        clang_dir="$tools_dir"
    fi
    log_info "Clang: $clang_dir"

    export PATH="$clang_dir/bin:$PATH"

    local out_dir="$src_dir/out"
    rm -rf "$out_dir"
    mkdir -p "$out_dir"

    local ld_bin="$clang_dir/bin/ld.lld"
    if [[ "${major:-0}.${minor:-0}" == "4.9" ]] && command -v aarch64-linux-gnu-ld >/dev/null 2>&1; then
        ld_bin=$(command -v aarch64-linux-gnu-ld)
    fi

    local MAKE_ARGS=(
        ARCH=arm64
        SUBARCH=arm64
        CROSS_COMPILE=aarch64-linux-gnu-
        CC="$clang_dir/bin/clang"
        LD="$ld_bin"
        AR="$clang_dir/bin/llvm-ar"
        NM="$clang_dir/bin/llvm-nm"
        OBJCOPY="$clang_dir/bin/llvm-objcopy"
        OBJDUMP="$clang_dir/bin/llvm-objdump"
        STRIP="$clang_dir/bin/llvm-strip"
        CLANG_TRIPLE=aarch64-linux-gnu-
        HOSTCC="$clang_dir/bin/clang"
        HOSTCXX="$clang_dir/bin/clang++"
        HOSTLD="$clang_dir/bin/ld.lld"
        HOSTAR="$clang_dir/bin/llvm-ar"
        HOSTCFLAGS="-fcommon"
        O="$out_dir"
    )

    log_step "$ref" "配置内核"
    if ! make -C "$kdir" "${MAKE_ARGS[@]}" "${defconfig}_defconfig" >/dev/null; then
        log_error "defconfig 失败"
        BUILD_RESULTS+=("$ref: defconfig 失败")
        return 1
    fi
    make -C "$kdir" "${MAKE_ARGS[@]}" olddefconfig >/dev/null

    local cfg="$out_dir/.config"
    if [[ "${major:-0}.${minor:-0}" == "4.9" ]] && grep -q '^CONFIG_CC_STACKPROTECTOR_STRONG=y' "$cfg"; then
        sed -i 's/^CONFIG_CC_STACKPROTECTOR_STRONG=y/# CONFIG_CC_STACKPROTECTOR_STRONG is not set/' "$cfg"
        sed -i 's/^# CONFIG_CC_STACKPROTECTOR_NONE is not set/CONFIG_CC_STACKPROTECTOR_NONE=y/' "$cfg"
    fi
    if [[ "${major:-0}.${minor:-0}" == "4.9" ]]; then
        local sym
        for sym in IPA3 GSI GSI_REGISTER_VERSION_2; do
            sed -i "s/^CONFIG_${sym}=y/# CONFIG_${sym} is not set/" "$cfg"
        done
    fi
    if grep -q 'dsi_display_get_disp_param' "$kdir/drivers/gpu/drm/drm_sysfs.c" 2>/dev/null &&
        [[ ! -d "$kdir/techpack/display/msm" ]]; then
        sed -i 's/^CONFIG_DRM=y/# CONFIG_DRM is not set/' "$cfg"
        sed -i 's/^CONFIG_TOUCHSCREEN_SYNAPTICS_TCM=y/# CONFIG_TOUCHSCREEN_SYNAPTICS_TCM is not set/' "$cfg"
    fi
    make -C "$kdir" "${MAKE_ARGS[@]}" olddefconfig >/dev/null

    log_step "$ref" "准备模块构建环境"
    if ! make -C "$kdir" "${MAKE_ARGS[@]}" modules_prepare -j"$(nproc)"; then
        log_error "modules_prepare 失败"
        BUILD_RESULTS+=("$ref: modules_prepare 失败")
        return 1
    fi

    local linkv="$kdir/scripts/link-vmlinux.sh"
    if [[ -f "$linkv" ]] && grep -q 'Makefile.modpost" vmlinux.o' "$linkv"; then
        sed -i '/Makefile\.modpost".*vmlinux\.o/a exit 0' "$linkv"
    fi

    if grep -q '^CONFIG_MODVERSIONS=y' "$out_dir/.config" 2>/dev/null; then
        log_step "$ref" "全量编译内核"
        if ! make -C "$kdir" "${MAKE_ARGS[@]}" vmlinux -j"$(nproc)"; then
            local gnu_ld
            gnu_ld=$(command -v aarch64-linux-gnu-ld 2>/dev/null || true)
            if [[ -z "$gnu_ld" ]]; then
                log_error "内核编译失败"
                BUILD_RESULTS+=("$ref: 内核编译失败")
                return 1
            fi
            local i
            for i in "${!MAKE_ARGS[@]}"; do
                [[ "${MAKE_ARGS[$i]}" == LD=* ]] && MAKE_ARGS[$i]="LD=$gnu_ld"
            done
            rm -f "$out_dir/vmlinux.o" "$out_dir"/.tmp_vmlinux* "$out_dir/vmlinux" 2>/dev/null || true
            if ! make -C "$kdir" "${MAKE_ARGS[@]}" vmlinux -j"$(nproc)"; then
                log_error "内核编译失败"
                BUILD_RESULTS+=("$ref: 内核编译失败")
                return 1
            fi
        fi
    fi

    if [[ -f "$src_dir/Module.symvers" && ! -f "$out_dir/Module.symvers" ]]; then
        cp -f "$src_dir/Module.symvers" "$out_dir/Module.symvers"
    fi

    local kernelrelease
    kernelrelease=$(make -C "$kdir" "${MAKE_ARGS[@]}" -s kernelrelease 2>/dev/null | tail -n 1 | tr -d '\r')
    [[ -n "$kernelrelease" ]] || kernelrelease="${major:-0}.${minor:-0}.${sublevel:-0}"

    log_step "$ref" "编译模块"
    clean_driver_build
    local extra=()
    if [[ ! -f "$out_dir/Module.symvers" ]]; then
        extra+=(KBUILD_MODPOST_WARN=1)
    fi
    if ! make -C "$kdir" "${MAKE_ARGS[@]}" "${extra[@]}" M="$DRIVER_SRC" modules -j"$(nproc)"; then
        log_error "编译失败"
        BUILD_RESULTS+=("$ref: 编译失败")
        clean_driver_build
        return 1
    fi

    handle_output "$kernelrelease"
    clean_driver_build
}

main() {
    local repo="${1:-}"
    local ref="${2:-}"

    if [[ -z "$repo" || -z "$ref" ]]; then
        log_error "用法: build_nongki.sh <内核仓库> <内核分支>"
        exit 2
    fi

    build_one "$repo" "$ref" || true

    log_title
    local failed=0 total=0
    for r in "${BUILD_RESULTS[@]}"; do
        total=$((total + 1))
        [[ "$r" == *成功* ]] || failed=$((failed + 1))
        echo -e "  $r"
    done
    log_title
    log_info "汇总: 共 $total 个，成功 $((total - failed)) 个，失败 $failed 个"
    [[ $failed -eq 0 ]]
}

if [[ "${BASH_SOURCE[0]}" == "$0" ]]; then
    main "$@"
fi
