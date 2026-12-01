#!/bin/sh
# lubancode 安装脚本(Linux / macOS,POSIX sh 兼容,不依赖 bash 专属语法)
#
# 用法:
#   curl -fsSL https://raw.githubusercontent.com/relic-yuexi/LubanCode/main/scripts/install.sh | sh
#                                             在线一键安装最新稳定版(自动识别系统架构并校验 SHA-256)
#   curl -fsSL .../install.sh | CHANNEL=prerelease sh
#                                             在线安装最新预发布版(含 beta)
#   curl -fsSL .../install.sh | VERSION=v0.26.283-beta.1 sh
#                                             在线安装指定版本标签
#   ./install.sh                              解压包内本地安装(脚本同目录找可执行文件,找不到则自动转在线下载)
#   PREFIX=/opt/lubancode/bin ./install.sh    指定安装目录(PREFIX 就是可执行文件要落地的目录本身)
#   ./install.sh --scan                       扫描+预演:列出将替换/保留/备份/冲突项,不动安装
#   ./install.sh --backup-only                完整备份现有受管内容+列盘面清单,不安装
#   ./install.sh --baseline /path/to/old-pkg  兼容旧参数;现统一按新包文件白名单覆盖,无需基线
#   ./install.sh --allow-unknown-replace      兼容旧参数;现统一按新包文件白名单逐项覆盖,不整目录删除
#
# 安装目录优先级(没设 PREFIX 时):
#   1. $HOME/.local/bin 已经在当前 $PATH 里 -> 装这儿,不需要 sudo
#   2. 否则退到 /usr/local/bin;有写权限就直接装,没有就提示用 sudo 或指定用户目录重跑
#
# 资源覆盖策略(对齐 Windows install.ps1):以新包清单内的具体文件路径为覆盖白名单。
#   - 程序、README、LICENSE、声明、安装脚本及受管资源树内的包内文件逐项覆盖
#   - 同名普通文件若内容不同,先备份进 backups/ 再原子换新;内容相同则跳过
#   - 目录只递归合并,新包没有的旧文件或用户自建技能一律保留
#   - config.toml、.env、.lubancode/、.agents/ 等用户配置与数据不参与覆盖
#   - 目录或符号链接挡住文件路径时报告冲突并退出 3,绝不跟随链接写到安装目录外
# 无需旧清单。来源与目标同一目录时不搬自己,只补记档。
# 终端用 curl 在线拉包不会打上浏览器下载隔离属性(com.apple.quarantine),且全程强制校验 SHA-256。

set -eu

APP_NAME="lubancode"
REPO="relic-yuexi/LubanCode"

err() {
    printf '错误:%s\n' "$1" >&2
    exit 1
}

info() {
    printf '==> %s\n' "$1"
}

SCAN=0
BACKUP_ONLY=0
ALLOW_UNKNOWN_REPLACE=0
FORCE_REMOTE=0
BASELINE_ARG=""
PREFIX_ARG=""
REQ_VERSION="${VERSION:-}"
REQ_CHANNEL="${CHANNEL:-}"

need_baseline=0
need_version=0
need_channel=0
if [ "$#" -gt 0 ]; then
    for arg in "$@"; do
        if [ "$need_baseline" = 1 ]; then
            BASELINE_ARG="$arg"
            need_baseline=0
            [ -n "$BASELINE_ARG" ] || err "--baseline 需要一个非空目录参数。"
            continue
        fi
        if [ "$need_version" = 1 ]; then
            REQ_VERSION="$arg"
            need_version=0
            [ -n "$REQ_VERSION" ] || err "--version 需要一个非空版本号(如 v0.26.283-beta.1)。"
            continue
        fi
        if [ "$need_channel" = 1 ]; then
            REQ_CHANNEL="$arg"
            need_channel=0
            [ -n "$REQ_CHANNEL" ] || err "--channel 需要 stable 或 prerelease。"
            continue
        fi
        case "$arg" in
            -h|--help)
                cat <<EOF
用法: $0 [选项] [PREFIX=<目录>]
  --scan                     扫描+预演:列出将替换/保留/备份/冲突项,不动安装
  --backup-only              完整备份现有受管内容+列盘面清单,不安装
  --version <标签>           在线下载指定版本(如 v0.26.283-beta.1;也可用环境变量 VERSION)
  --channel <渠道>           在线下载渠道:stable(默认)或 prerelease(也可用环境变量 CHANNEL)
  --prerelease               等同于 --channel prerelease
  --remote                   强制从 GitHub Releases 在线下载(忽略同目录本地可执行文件)
  --baseline <目录>          兼容旧参数;现统一按新包文件白名单覆盖
  --allow-unknown-replace    兼容旧参数;现统一按新包文件白名单逐项覆盖
  PREFIX=<目录>              指定可执行文件落地的安装目录
EOF
                exit 0
                ;;
            --scan) SCAN=1 ;;
            --backup-only) BACKUP_ONLY=1 ;;
            --allow-unknown-replace) ALLOW_UNKNOWN_REPLACE=1 ;;
            --remote) FORCE_REMOTE=1 ;;
            --prerelease) REQ_CHANNEL="prerelease" ;;
            --version) need_version=1 ;;
            --version=*)
                REQ_VERSION="${arg#--version=}"
                [ -n "$REQ_VERSION" ] || err "--version 需要一个非空版本号(如 v0.26.283-beta.1)。"
                ;;
            --channel) need_channel=1 ;;
            --channel=*)
                REQ_CHANNEL="${arg#--channel=}"
                [ -n "$REQ_CHANNEL" ] || err "--channel 需要 stable 或 prerelease。"
                ;;
            --baseline) need_baseline=1 ;;
            --baseline=*)
                BASELINE_ARG="${arg#--baseline=}"
                [ -n "$BASELINE_ARG" ] || err "--baseline 需要一个非空目录参数。"
                ;;
            PREFIX=*) PREFIX_ARG="${arg#PREFIX=}" ;;
            VERSION=*) REQ_VERSION="${arg#VERSION=}" ;;
            CHANNEL=*) REQ_CHANNEL="${arg#CHANNEL=}" ;;
            *) err "不认识的参数:${arg}(可用 --help 查看支持的选项)" ;;
        esac
    done
fi
if [ "$need_baseline" = 1 ]; then
    err "--baseline 需要一个目录参数。"
fi
if [ "$need_version" = 1 ]; then
    err "--version 需要一个版本号参数(如 v0.26.283-beta.1)。"
fi
if [ "$need_channel" = 1 ]; then
    err "--channel 需要 stable 或 prerelease。"
fi
if [ -n "$REQ_CHANNEL" ] && [ "$REQ_CHANNEL" != "stable" ] && [ "$REQ_CHANNEL" != "prerelease" ]; then
    err "不支持的渠道:${REQ_CHANNEL}(仅支持 stable 或 prerelease)。"
fi
if [ -n "$BASELINE_ARG" ] && [ ! -d "$BASELINE_ARG" ]; then
    err "--baseline 指定的目录不存在:${BASELINE_ARG}(zip/tar 请先解压成目录再给)。"
fi

if [ -n "$PREFIX_ARG" ] && [ -z "${PREFIX:-}" ]; then
    PREFIX="$PREFIX_ARG"
fi

HOST_UNAME=$(uname -s 2>/dev/null || echo "")

# 探针:Windows 的 python3.exe 常是商店假桩(退出码 49),macOS 未装 Command Line Tools 时
# /usr/bin/python3 是 xcrun 桩(直接跑会弹 GUI 安装框),先筛掉假桩再验真身
PY3=""
for _pycand in python3 python; do
    _pypath=$(command -v "$_pycand" 2>/dev/null || true)
    [ -n "$_pypath" ] || continue
    if [ "$HOST_UNAME" = "Darwin" ] && [ "$_pypath" = "/usr/bin/${_pycand}" ] && ! xcode-select -p >/dev/null 2>&1; then
        continue
    fi
    if "$_pycand" -c 'import sys' >/dev/null 2>&1; then
        PY3="$_pycand"
        break
    fi
done
# Windows 控制台默认 cp1252/GBK,中文输出会 UnicodeEncodeError,统一按 UTF-8 走
PYTHONUTF8=1
export PYTHONUTF8

# 确定安装目录(macOS /bin/sh 即 Bash 3.2 在 UTF-8 locale 下会把紧邻的中文标点首字节
# 当成标识符一部分,导致 $INSTALL_DIR。 报 unbound variable;全脚本字符串内一律用 ${VAR})
if [ -n "${PREFIX:-}" ]; then
    INSTALL_DIR="$PREFIX"
    info "使用指定安装目录(PREFIX):${INSTALL_DIR}"
else
    LOCAL_BIN="${HOME:-}/.local/bin"
    case ":${PATH:-}:" in
        *":${LOCAL_BIN}:"*)
            if [ -n "${HOME:-}" ]; then
                INSTALL_DIR="$LOCAL_BIN"
                info "检测到 ${LOCAL_BIN} 已经在 PATH 里,装这儿(不用 sudo)。"
            else
                INSTALL_DIR="/usr/local/bin"
                info "未设置 HOME,退到 ${INSTALL_DIR}。"
            fi
            ;;
        *)
            INSTALL_DIR="/usr/local/bin"
            info "${LOCAL_BIN} 不在 PATH 里,退到 ${INSTALL_DIR}。"
            ;;
    esac
fi

# 受管树落点:bin 布局把 skills/docs 放 ../share/lubancode,其余贴着 exe
IS_BIN_LAYOUT=0
SHARE_ROOT=""
if [ "$(basename -- "$INSTALL_DIR")" = "bin" ]; then
    IS_BIN_LAYOUT=1
    SHARE_ROOT="$(dirname -- "$INSTALL_DIR")/share/lubancode"
    TREE_SKILLS="${SHARE_ROOT}/skills"
    TREE_DOCS="${SHARE_ROOT}/docs"
else
    TREE_SKILLS="${INSTALL_DIR}/skills"
    TREE_DOCS="${INSTALL_DIR}/docs"
fi
TREE_WEB="${INSTALL_DIR}/web"
TREE_LIBEXEC="${INSTALL_DIR}/libexec"
TREE_LICENSES="${INSTALL_DIR}/licenses"
TREE_UPDATER="${INSTALL_DIR}/updater"

# 记录件(manifest.json / install-state.json)都落在可执行文件旁边
RECORD_DIR="$INSTALL_DIR"
STATE_FILE="${RECORD_DIR}/install-state.json"
EXE_BASENAME="$APP_NAME"

# 已有受管内容?任一树目录非空、或 exe/记录件已在位,都算"装过"
has_existing_content() {
    [ -f "${INSTALL_DIR}/${EXE_BASENAME}" ] && return 0
    [ -L "${INSTALL_DIR}/${EXE_BASENAME}" ] && return 0
    [ -f "${INSTALL_DIR}/${APP_NAME}.exe" ] && return 0
    [ -f "$STATE_FILE" ] && return 0
    [ -f "${RECORD_DIR}/manifest.json" ] && return 0
    for d in "$TREE_SKILLS" "$TREE_DOCS" "$TREE_WEB" "$TREE_LIBEXEC" "$TREE_LICENSES" "$TREE_UPDATER"; do
        if [ -d "$d" ] && [ -n "$(ls -A "$d" 2>/dev/null)" ]; then
            return 0
        fi
    done
    return 1
}

# 判断根级文件名是否归 LubanCode 管(bin 布局与系统/用户其它工具共住一个目录时,
# 备份与盘点只认自家根级文件,绝不把 /usr/local/bin 里的无关二进制整筐端走)
is_managed_root_file() {
    case "$1" in
        "${EXE_BASENAME}"|lubancode|lubancode.exe|LICENSE|THIRD_PARTY_NOTICES.md|README.md|README.zh-CN.md|install.ps1|uninstall.ps1|install.sh|install_plan.py)
            return 0
            ;;
        *)
            return 1
            ;;
    esac
}

# ---- 完整备份(纯 sh,不依赖 python) ----
full_backup_sh() {
    stamp=$(date -u '+%Y%m%dT%H%M%SZ' 2>/dev/null || date '+%Y%m%dT%H%M%SZ')
    backup_root="${RECORD_DIR}/backups/${stamp}-sh$$"
    mkdir -p "$backup_root"
    for spec in "skills=${TREE_SKILLS}" "docs=${TREE_DOCS}" "web=${TREE_WEB}" "libexec=${TREE_LIBEXEC}" "licenses=${TREE_LICENSES}" "updater=${TREE_UPDATER}"; do
        tree=${spec%%=*}
        dir=${spec#*=}
        if [ -d "$dir" ] && [ ! -L "$dir" ] && [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
            mkdir -p "${backup_root}/${tree}"
            cp -R "${dir}/." "${backup_root}/${tree}/"
        fi
    done
    for f in "${RECORD_DIR}"/*; do
        [ -f "$f" ] || continue
        [ ! -L "$f" ] || continue
        base=$(basename -- "$f")
        case "$base" in
            manifest.json|install-state.json) continue ;;
        esac
        if [ "$IS_BIN_LAYOUT" = 1 ] && ! is_managed_root_file "$base"; then
            continue
        fi
        cp "$f" "${backup_root}/${base}"
    done
    printf '%s\n' "$backup_root"
}

# ===================== --backup-only:纯本地动作,无需来源包或联网 =====================
if [ "$BACKUP_ONLY" = 1 ]; then
    if [ ! -d "$INSTALL_DIR" ]; then
        info "安装目录不存在,无事可备份。"
        exit 0
    fi
    if ! has_existing_content; then
        info "安装目录没有受管内容,无需备份。"
        exit 0
    fi
    backup_root=$(full_backup_sh)
    info "完整备份完成:${backup_root}"
    echo "[backup-only] 盘面文件清单:"
    for d in "$TREE_SKILLS" "$TREE_DOCS" "$TREE_WEB" "$TREE_LIBEXEC" "$TREE_LICENSES" "$TREE_UPDATER"; do
        [ -d "$d" ] && [ ! -L "$d" ] && find "$d" -type f | sort
    done
    for f in "${RECORD_DIR}"/*; do
        [ -f "$f" ] || continue
        [ ! -L "$f" ] || continue
        base=$(basename -- "$f")
        case "$base" in
            manifest.json|install-state.json) continue ;;
        esac
        if [ "$IS_BIN_LAYOUT" = 1 ] && ! is_managed_root_file "$base"; then
            continue
        fi
        printf '%s\n' "$f"
    done | sort
    exit 0
fi

# ===================== 来源探测:本地解压包 vs GitHub Releases 在线下载 =====================

TMP_DL=""
cleanup_tmp() {
    if [ -n "${TMP_DL:-}" ] && [ -d "${TMP_DL}" ]; then
        rm -rf "${TMP_DL}"
    fi
}
trap cleanup_tmp EXIT INT TERM HUP

# 通过管道(curl ... | sh)执行时,$0 是 sh/-sh/bash 等壳名而非真实脚本路径;
# 此时绝不能把当前工作目录当成脚本目录(防止用户在旧的 Downloads/lubancode 里执行一键命令时误装旧文件)
SCRIPT_DIR=""
IS_PIPED_OR_REMOTE=0
_prog_base=$(basename -- "$0" 2>/dev/null || echo "sh")
case "$_prog_base" in
    sh|-sh|bash|-bash|dash|-dash|zsh|-zsh|ksh|-ksh)
        IS_PIPED_OR_REMOTE=1
        ;;
    *)
        if [ -f "$0" ]; then
            SCRIPT_DIR=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
        else
            IS_PIPED_OR_REMOTE=1
        fi
        ;;
esac

SRC_EXE=""
if [ "$FORCE_REMOTE" = 0 ] && [ -z "$REQ_VERSION" ] && [ -z "$REQ_CHANNEL" ] && [ -n "$SCRIPT_DIR" ]; then
    if [ -x "${SCRIPT_DIR}/${APP_NAME}" ] && [ ! -d "${SCRIPT_DIR}/${APP_NAME}" ]; then
        SRC_EXE="${SCRIPT_DIR}/${APP_NAME}"
    elif [ -x "${SCRIPT_DIR}/${APP_NAME}.exe" ] && [ ! -d "${SCRIPT_DIR}/${APP_NAME}.exe" ]; then
        SRC_EXE="${SCRIPT_DIR}/${APP_NAME}.exe"
    fi
fi

resolve_target_platform() {
    if [ -n "${LUBANCODE_TEST_PLATFORM:-}" ]; then
        printf '%s\n' "${LUBANCODE_TEST_PLATFORM}"
        return 0
    fi
    _os="$HOST_UNAME"
    _arch=$(uname -m 2>/dev/null || echo "")
    case "$_os" in
        Linux)
            case "$_arch" in
                x86_64|amd64) printf '%s\n' "linux-x64"; return 0 ;;
                *) err "暂未提供 Linux ${_arch} 的预编译发行包(当前支持 linux-x64 与 macos-arm64)。" ;;
            esac
            ;;
        Darwin)
            case "$_arch" in
                arm64|aarch64) printf '%s\n' "macos-arm64"; return 0 ;;
                x86_64)
                    # Apple Silicon 上若终端跑在 Rosetta 2 转译模式下,uname -m 会报 x86_64,但硬件实为 arm64
                    if [ "$(sysctl -in hw.optional.arm64 2>/dev/null || echo 0)" = "1" ]; then
                        printf '%s\n' "macos-arm64"
                        return 0
                    fi
                    err "暂未提供 Intel Mac(macos-x64)的预编译发行包(当前 macOS 仅提供 Apple Silicon 的 macos-arm64)。"
                    ;;
                *) err "暂未提供 macOS ${_arch} 的预编译发行包(当前支持 macos-arm64)。" ;;
            esac
            ;;
        *)
            err "当前系统(${_os}/${_arch})不支持用 install.sh 在线下载预编译包(支持 Linux x64 与 macOS arm64;Windows 请用 install.ps1)。"
            ;;
    esac
}

curl_fetch() {
    _url=$1
    _out=$2
    _max_attempts="${LUBANCODE_CURL_RETRIES:-4}"
    _attempt=1
    _delay=1
    while [ "$_attempt" -le "$_max_attempts" ]; do
        rm -f "$_out"
        if curl -fsSL --connect-timeout 15 --max-time 300 -H "User-Agent: lubancode-installer" -o "$_out" "$_url" 2>/dev/null \
            && [ -s "$_out" ]; then
            return 0
        fi
        if [ "$_attempt" -lt "$_max_attempts" ]; then
            sleep "$_delay"
            _delay=$((_delay * 2))
        fi
        _attempt=$((_attempt + 1))
    done
    return 1
}

calc_sha256() {
    _file=$1
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum "$_file" | awk '{print tolower($1)}'
        return 0
    fi
    if command -v shasum >/dev/null 2>&1; then
        shasum -a 256 "$_file" | awk '{print tolower($1)}'
        return 0
    fi
    if command -v openssl >/dev/null 2>&1; then
        openssl dgst -sha256 "$_file" | awk '{print tolower($NF)}'
        return 0
    fi
    if [ -n "$PY3" ]; then
        "$PY3" - "$_file" <<'PYEOF'
import hashlib, sys
h = hashlib.sha256()
with open(sys.argv[1], "rb") as f:
    for chunk in iter(lambda: f.read(1 << 20), b""):
        h.update(chunk)
print(h.hexdigest().lower())
PYEOF
        return 0
    fi
    err "本机缺少 sha256sum / shasum / openssl,无法校验下载包 SHA-256 摘要,拒绝安装。"
}

# 解析 update-meta.json,输出三行:version / archive / sha256
parse_update_meta() {
    _meta_file=$1
    _plat=$2
    if [ -n "$PY3" ]; then
        "$PY3" - "$_meta_file" "$_plat" <<'PYEOF'
import json, sys
meta = json.load(open(sys.argv[1], "r", encoding="utf-8-sig"))
plat = sys.argv[2]
ver = str(meta.get("version") or "").strip()
for item in meta.get("platforms") or []:
    if isinstance(item, dict) and item.get("platform") == plat:
        print(ver)
        print(str(item.get("archive") or "").strip())
        print(str(item.get("sha256") or "").strip().lower())
        sys.exit(0)
sys.exit(2)
PYEOF
        return $?
    fi
    awk -v target="$_plat" '
    BEGIN { RS = "}"; ver = ""; found = 0; fa = ""; fs = "" }
    {
        rec = $0
        outer = rec
        if (index(outer, "[") > 0) {
            sub(/\[.*/, "", outer)
        }
        if (ver == "" && match(outer, /"version"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
            v = substr(outer, RSTART, RLENGTH)
            sub(/^.*"version"[[:space:]]*:[[:space:]]*"/, "", v)
            sub(/"$/, "", v)
            ver = v
        }
        if (index(rec, "{") == 0) next
        sub(/^.*\{/, "", rec)
        p = ""; a = ""; s = ""
        if (match(rec, /"platform"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
            p = substr(rec, RSTART, RLENGTH)
            sub(/^.*"platform"[[:space:]]*:[[:space:]]*"/, "", p)
            sub(/"$/, "", p)
        }
        if (match(rec, /"archive"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
            a = substr(rec, RSTART, RLENGTH)
            sub(/^.*"archive"[[:space:]]*:[[:space:]]*"/, "", a)
            sub(/"$/, "", a)
        }
        if (match(rec, /"sha256"[[:space:]]*:[[:space:]]*"[^"]+"/)) {
            s = substr(rec, RSTART, RLENGTH)
            sub(/^.*"sha256"[[:space:]]*:[[:space:]]*"/, "", s)
            sub(/"$/, "", s)
        }
        if (!found && p == target && a != "" && s != "") {
            fa = a
            fs = tolower(s)
            found = 1
        }
    }
    END {
        if (!found) exit 2
        print ver
        print fa
        print fs
    }
    ' "$_meta_file"
}

parse_first_release_tag() {
    _rel_file=$1
    if [ -n "$PY3" ]; then
        "$PY3" - "$_rel_file" <<'PYEOF'
import json, sys
items = json.load(open(sys.argv[1], "r", encoding="utf-8-sig"))
if isinstance(items, dict):
    items = [items]
for item in items or []:
    if isinstance(item, dict) and not item.get("draft") and item.get("tag_name"):
        print(str(item["tag_name"]).strip())
        sys.exit(0)
sys.exit(2)
PYEOF
        return $?
    fi
    awk '
    match($0, /"tag_name"[[:space:]]*:[[:space:]]*"[^"]+"/) {
        t = substr($0, RSTART, RLENGTH)
        sub(/^.*"tag_name"[[:space:]]*:[[:space:]]*"/, "", t)
        sub(/"$/, "", t)
        if (t != "") { print t; exit 0 }
    }
    END { exit 2 }
    ' "$_rel_file"
}

SOURCE_META_REPO="$REPO"
SOURCE_META_TAG=""
SOURCE_META_ASSET=""
SOURCE_META_URL=""
INSTALL_SOURCE_MODE="local-dir"

if [ -n "$SRC_EXE" ]; then
    info "找到本地可执行文件:${SRC_EXE}"
else
    IS_PIPED_OR_REMOTE=1
    command -v curl >/dev/null 2>&1 || err "在线下载安装需要 curl,请先安装 curl 后重试。"
    command -v tar >/dev/null 2>&1 || err "在线下载安装需要 tar 解压 .tar.gz 发行包。"

    TARGET_PLATFORM=$(resolve_target_platform)
    TMP_DL=$(mktemp -d 2>/dev/null || mktemp -d -t lubancode-install)
    [ -n "$TMP_DL" ] && [ -d "$TMP_DL" ] || err "无法创建临时下载目录。"

    RELEASE_BASE="${LUBANCODE_RELEASE_BASE_URL:-https://github.com/${REPO}/releases}"
    API_BASE="${LUBANCODE_API_BASE_URL:-https://api.github.com/repos/${REPO}}"
    EFFECTIVE_CHANNEL="${REQ_CHANNEL:-stable}"
    TARGET_TAG=""

    if [ -n "$REQ_VERSION" ]; then
        case "$REQ_VERSION" in
            [0-9]*) TARGET_TAG="v${REQ_VERSION}" ;;
            *) TARGET_TAG="$REQ_VERSION" ;;
        esac
        case "$TARGET_TAG" in
            *[!A-Za-z0-9._+-]*|"") err "非法的版本标签:${REQ_VERSION}" ;;
        esac
        META_URL="${RELEASE_BASE}/download/${TARGET_TAG}/update-meta.json"
        info "正在查询指定版本 ${TARGET_TAG}(${TARGET_PLATFORM})的发行元数据..."
    elif [ "$EFFECTIVE_CHANNEL" = "prerelease" ]; then
        RELEASES_JSON="${TMP_DL}/releases.json"
        RELEASES_API_URL="${API_BASE}/releases?per_page=15"
        info "正在查询最新预发布版本(${TARGET_PLATFORM})..."
        if ! curl_fetch "$RELEASES_API_URL" "$RELEASES_JSON"; then
            err "查询 GitHub Releases 列表失败(${RELEASES_API_URL}),请检查网络或指定 VERSION=vX.Y.Z 重试。"
        fi
        TARGET_TAG=$(parse_first_release_tag "$RELEASES_JSON" 2>/dev/null || true)
        [ -n "$TARGET_TAG" ] || err "未能从 GitHub Releases 列表解析出可用版本标签。"
        META_URL="${RELEASE_BASE}/download/${TARGET_TAG}/update-meta.json"
    else
        META_URL="${RELEASE_BASE}/latest/download/update-meta.json"
        info "本地未指定安装包,正在查询 GitHub 最新稳定版(${TARGET_PLATFORM})..."
    fi

    META_FILE="${TMP_DL}/update-meta.json"
    if ! curl_fetch "$META_URL" "$META_FILE"; then
        err "获取发行版校验元数据失败(${META_URL})。请检查网络或确认该版本已发布 update-meta.json。"
    fi

    META_PARSED=$(parse_update_meta "$META_FILE" "$TARGET_PLATFORM" 2>/dev/null || true)
    [ -n "$META_PARSED" ] || err "update-meta.json 中未找到平台 ${TARGET_PLATFORM} 的发行包条目。"

    META_VERSION=$(printf '%s\n' "$META_PARSED" | sed -n '1p')
    META_ARCHIVE=$(printf '%s\n' "$META_PARSED" | sed -n '2p')
    META_SHA256=$(printf '%s\n' "$META_PARSED" | sed -n '3p')

    case "$META_ARCHIVE" in
        ""|*/*|*".."*|*[!A-Za-z0-9._+-]*)
            err "update-meta.json 返回的归档文件名不安全:${META_ARCHIVE}"
            ;;
    esac
    case "$META_SHA256" in
        [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f])
            ;;
        *)
            err "update-meta.json 中的 SHA-256 摘要格式无效:${META_SHA256}"
            ;;
    esac

    if [ -n "$TARGET_TAG" ]; then
        RESOLVED_TAG="$TARGET_TAG"
    else
        case "$META_VERSION" in
            v*) RESOLVED_TAG="$META_VERSION" ;;
            ?*) RESOLVED_TAG="v${META_VERSION}" ;;
            *) err "update-meta.json 缺少有效的 version 字段。" ;;
        esac
    fi

    ARCHIVE_URL="${RELEASE_BASE}/download/${RESOLVED_TAG}/${META_ARCHIVE}"

    if [ "$SCAN" = 1 ]; then
        info "在线预演:目标版本 ${RESOLVED_TAG},平台 ${TARGET_PLATFORM}"
        info "将下载:${ARCHIVE_URL}"
        info "期望 SHA-256:${META_SHA256}"
        info "预演到此为止(未下载归档包,未改动任何本地文件)。"
        exit 0
    fi

    ARCHIVE_PATH="${TMP_DL}/${META_ARCHIVE}"
    info "正在下载 ${META_ARCHIVE}(${RESOLVED_TAG})..."
    if ! curl_fetch "$ARCHIVE_URL" "$ARCHIVE_PATH"; then
        err "下载发行包失败:${ARCHIVE_URL}"
    fi

    ACTUAL_SHA256=$(calc_sha256 "$ARCHIVE_PATH")
    if [ "$ACTUAL_SHA256" != "$META_SHA256" ]; then
        err "下载包 SHA-256 校验不匹配(期望:${META_SHA256},实际:${ACTUAL_SHA256}),已丢弃临时文件并中止安装。"
    fi
    info "SHA-256 校验通过:${ACTUAL_SHA256}"

    UNPACK_DIR="${TMP_DL}/unpack"
    mkdir -p "$UNPACK_DIR"
    if ! tar -xzf "$ARCHIVE_PATH" -C "$UNPACK_DIR"; then
        err "解压发行包 ${META_ARCHIVE} 失败。"
    fi

    if [ -x "${UNPACK_DIR}/${APP_NAME}/${APP_NAME}" ] && [ ! -d "${UNPACK_DIR}/${APP_NAME}/${APP_NAME}" ]; then
        SCRIPT_DIR="${UNPACK_DIR}/${APP_NAME}"
        SRC_EXE="${SCRIPT_DIR}/${APP_NAME}"
    elif [ -x "${UNPACK_DIR}/${APP_NAME}" ] && [ ! -d "${UNPACK_DIR}/${APP_NAME}" ]; then
        SCRIPT_DIR="$UNPACK_DIR"
        SRC_EXE="${SCRIPT_DIR}/${APP_NAME}"
    else
        for _cand_dir in "${UNPACK_DIR}"/*; do
            if [ -d "$_cand_dir" ] && [ -x "${_cand_dir}/${APP_NAME}" ] && [ ! -d "${_cand_dir}/${APP_NAME}" ]; then
                SCRIPT_DIR="$_cand_dir"
                SRC_EXE="${SCRIPT_DIR}/${APP_NAME}"
                break
            fi
        done
    fi
    [ -n "$SRC_EXE" ] || err "解压后的发行包内没找到可执行文件 ${APP_NAME}。"

    SOURCE_META_TAG="$RESOLVED_TAG"
    SOURCE_META_ASSET="$META_ARCHIVE"
    SOURCE_META_URL="$ARCHIVE_URL"
    INSTALL_SOURCE_MODE="github-latest"
fi

# 目标文件名跟源文件名一致,自然处理 .exe 有无的情况
EXE_BASENAME=$(basename -- "$SRC_EXE")
PLAN_PY="${SCRIPT_DIR}/install_plan.py"

# 调 install_plan.py:参数走位置参数,不经未加引号的命令替换,路径带空格也稳。
# 注意:macOS /bin/sh(Bash 3.2)在 set -u 下对空 "$@" 展开会报 $@: unbound variable,
# 故 shift 后必须先判 $# 再决定是否拼 "$@"。
run_plan() {
    mode=$1
    shift
    if [ "$#" -gt 0 ]; then
        set -- "$mode" --source "$SCRIPT_DIR" --record-dir "$RECORD_DIR" \
            --map "skills=${TREE_SKILLS}" --map "docs=${TREE_DOCS}" --map "web=${TREE_WEB}" \
            --map "libexec=${TREE_LIBEXEC}" --map "licenses=${TREE_LICENSES}" \
            --map "updater=${TREE_UPDATER}" \
            --source-repo "$SOURCE_META_REPO" "$@"
    else
        set -- "$mode" --source "$SCRIPT_DIR" --record-dir "$RECORD_DIR" \
            --map "skills=${TREE_SKILLS}" --map "docs=${TREE_DOCS}" --map "web=${TREE_WEB}" \
            --map "libexec=${TREE_LIBEXEC}" --map "licenses=${TREE_LICENSES}" \
            --map "updater=${TREE_UPDATER}" \
            --source-repo "$SOURCE_META_REPO"
    fi
    if [ -n "$SOURCE_META_TAG" ]; then
        set -- "$@" --release-tag "$SOURCE_META_TAG"
    fi
    if [ -n "$SOURCE_META_ASSET" ]; then
        set -- "$@" --asset-name "$SOURCE_META_ASSET"
    fi
    if [ -n "$SOURCE_META_URL" ]; then
        set -- "$@" --download-url "$SOURCE_META_URL"
    fi
    if [ -n "$BASELINE_ARG" ]; then
        set -- "$@" --baseline-dir "$BASELINE_ARG"
    fi
    "$PY3" "$PLAN_PY" "$@"
}

same_file() {
    [ "$1" = "$2" ]
}

detect_version() {
    "$1" --version 2>/dev/null | awk '{for(i=1;i<=NF;i++) if ($i ~ /^[0-9]/) {print $i; exit}}' || true
}

# 纯 sh 记档:来源带官方清单就逐字节照抄;state 走极简字段。
write_minimal_records() {
    _rec_mode=${1:-fresh}
    if [ -f "${SCRIPT_DIR}/manifest.json" ] && ! same_file "${SCRIPT_DIR}/manifest.json" "${RECORD_DIR}/manifest.json"; then
        cp "${SCRIPT_DIR}/manifest.json" "${RECORD_DIR}/manifest.json"
    fi
    ver=$(detect_version "${INSTALL_DIR}/${EXE_BASENAME}" 2>/dev/null || true)
    [ -n "$ver" ] || ver=""
    now=$(date -u '+%Y-%m-%dT%H:%M:%SZ' 2>/dev/null || echo "")
    {
        printf '{\n'
        printf '  "schema": 1,\n'
        printf '  "installed_at_utc": "%s",\n' "$now"
        printf '  "version": "%s",\n' "$ver"
        printf '  "install_mode": "%s",\n' "$_rec_mode"
        printf '  "manifest_provenance": "official-package",\n'
        printf '  "installer": "install.sh",\n'
        printf '  "manifest": null,\n'
        printf '  "pending_conflicts": []\n'
        printf '}\n'
    } > "$STATE_FILE"
}

# 原子复制单个普通文件(先写同目录临时文件再 mv -f,避开 Linux ETXTBSY 与 macOS 签名缓存 SIGKILL)
atomic_copy_file() {
    _src=$1
    _dst=$2
    _exec=${3:-0}
    if same_file "$_src" "$_dst"; then
        return 0
    fi
    _parent=$(dirname -- "$_dst")
    mkdir -p "$_parent" || err "创建目录 ${_parent} 失败。"
    _base=$(basename -- "$_dst")
    _tmp="${_parent}/.${_base}.new.$$"
    rm -f "$_tmp"
    if ! cp "$_src" "$_tmp"; then
        rm -f "$_tmp"
        err "复制 ${_dst} 失败。"
    fi
    if [ "$_exec" = 1 ]; then
        if ! chmod +x "$_tmp"; then
            rm -f "$_tmp"
            err "chmod +x ${_dst} 失败。"
        fi
    fi
    if ! mv -f "$_tmp" "$_dst"; then
        rm -f "$_tmp"
        err "替换 ${_dst} 失败。"
    fi
}

# 纯 sh 白名单逐文件合并(本机无 python3 时升级也能平滑覆盖包内文件,保留用户自建技能)
apply_whitelist_sh() {
    # 先预检:目标文件路径不能被目录或符号链接占用,受管树根也不能是符号链接
    _blocked=0
    for _root_f in "$EXE_BASENAME" LICENSE THIRD_PARTY_NOTICES.md README.md README.zh-CN.md install.sh install_plan.py; do
        [ -f "${SCRIPT_DIR}/${_root_f}" ] || continue
        _dst="${RECORD_DIR}/${_root_f}"
        if [ -L "$_dst" ]; then
            printf '路径冲突,未覆盖:%s (conflict-reparse)\n' "$_root_f"
            _blocked=1
        elif [ -d "$_dst" ]; then
            printf '路径冲突,未覆盖:%s (conflict-kind)\n' "$_root_f"
            _blocked=1
        fi
    done
    for _spec in "skills=${TREE_SKILLS}" "docs=${TREE_DOCS}" "web=${TREE_WEB}" "libexec=${TREE_LIBEXEC}" "licenses=${TREE_LICENSES}" "updater=${TREE_UPDATER}"; do
        _tree=${_spec%%=*}
        _dest_root=${_spec#*=}
        _src_root="${SCRIPT_DIR}/${_tree}"
        [ -d "$_src_root" ] || continue
        if [ -L "$_dest_root" ]; then
            printf '路径冲突,未覆盖:%s (conflict-reparse)\n' "$_tree"
            _blocked=1
            continue
        elif [ -e "$_dest_root" ] && [ ! -d "$_dest_root" ]; then
            printf '路径冲突,未覆盖:%s (conflict-kind)\n' "$_tree"
            _blocked=1
            continue
        fi
        while IFS= read -r _rel; do
            [ -n "$_rel" ] || continue
            _rel=${_rel#./}
            _dst="${_dest_root}/${_rel}"
            _anc_bad=0
            _cur_parent=$(dirname -- "$_dst")
            while [ "$_cur_parent" != "$_dest_root" ] && [ "$_cur_parent" != "/" ] && [ "$_cur_parent" != "." ]; do
                if [ -L "$_cur_parent" ]; then
                    printf '路径冲突,未覆盖:%s/%s (conflict-reparse)\n' "$_tree" "$_rel"
                    _blocked=1
                    _anc_bad=1
                    break
                elif [ -e "$_cur_parent" ] && [ ! -d "$_cur_parent" ]; then
                    printf '路径冲突,未覆盖:%s/%s (conflict-kind)\n' "$_tree" "$_rel"
                    _blocked=1
                    _anc_bad=1
                    break
                fi
                _cur_parent=$(dirname -- "$_cur_parent")
            done
            [ "$_anc_bad" = 0 ] || continue
            if [ -L "$_dst" ]; then
                printf '路径冲突,未覆盖:%s/%s (conflict-reparse)\n' "$_tree" "$_rel"
                _blocked=1
            elif [ -d "$_dst" ]; then
                printf '路径冲突,未覆盖:%s/%s (conflict-kind)\n' "$_tree" "$_rel"
                _blocked=1
            fi
        done <<EOF
$(cd "$_src_root" && find . -type f)
EOF
    done
    if [ "$_blocked" = 1 ]; then
        printf '错误:部分路径被目录或链接占用,安装未完成;请处理冲突后重试。\n' >&2
        exit 3
    fi

    _bk=$(full_backup_sh)
    atomic_copy_file "$SRC_EXE" "${INSTALL_DIR}/${EXE_BASENAME}" 1
    for _spec in "skills=${TREE_SKILLS}" "docs=${TREE_DOCS}" "web=${TREE_WEB}" "libexec=${TREE_LIBEXEC}" "licenses=${TREE_LICENSES}" "updater=${TREE_UPDATER}"; do
        _tree=${_spec%%=*}
        _dest_root=${_spec#*=}
        _src_root="${SCRIPT_DIR}/${_tree}"
        [ -d "$_src_root" ] || continue
        mkdir -p "$_dest_root" || err "创建目录 ${_dest_root} 失败。"
        while IFS= read -r _rel; do
            [ -n "$_rel" ] || continue
            _rel=${_rel#./}
            _is_exec=0
            if [ "$_tree" = "libexec" ] && [ "$_rel" = "rg" ]; then
                _is_exec=1
            fi
            atomic_copy_file "${_src_root}/${_rel}" "${_dest_root}/${_rel}" "$_is_exec"
        done <<EOF
$(cd "$_src_root" && find . -type f)
EOF
    done
    for _root_f in LICENSE THIRD_PARTY_NOTICES.md README.md README.zh-CN.md install.sh install_plan.py; do
        [ -f "${SCRIPT_DIR}/${_root_f}" ] || continue
        _is_exec=0
        [ "$_root_f" = "install.sh" ] && _is_exec=1
        atomic_copy_file "${SCRIPT_DIR}/${_root_f}" "${RECORD_DIR}/${_root_f}" "$_is_exec"
    done
    _mode="package-whitelist"
    [ "$INSTALL_SOURCE_MODE" = "github-latest" ] && _mode="github-latest"
    write_minimal_records "$_mode"
    info "白名单文件已应用,包外文件保留。备份根:${_bk}"
}

# ===================== --scan:只读预演 =====================
if [ "$SCAN" = 1 ]; then
    if [ ! -d "$INSTALL_DIR" ] || ! has_existing_content; then
        count=$(find "$SCRIPT_DIR" -type f ! -name manifest.json | wc -l | tr -d ' ')
        info "全新安装预演:将从 ${SCRIPT_DIR} 拷入 ${count} 个文件到 ${INSTALL_DIR}(bin 布局时 skills/docs 落 ../share/lubancode)。"
        exit 0
    fi
    if [ -z "$PY3" ] || [ ! -f "$PLAN_PY" ]; then
        count=$(find "$SCRIPT_DIR" -type f ! -name manifest.json | wc -l | tr -d ' ')
        info "白名单升级预演(无 python3 简报):将按新包 ${count} 个文件路径备份后逐项覆盖,保留包外文件。"
        exit 0
    fi
    rc=0
    run_plan plan || rc=$?
    exit "$rc"
fi

# ===================== 正常安装 =====================

retry_perm_hint() {
    _target_dir=$1
    if [ "$IS_PIPED_OR_REMOTE" = 1 ]; then
        printf '试试:curl -fsSL https://raw.githubusercontent.com/%s/main/scripts/install.sh | sudo sh (或免 sudo 装到用户目录:curl -fsSL https://raw.githubusercontent.com/%s/main/scripts/install.sh | PREFIX="${HOME}/.local/bin" sh)' "$REPO" "$REPO"
    else
        printf '试试:sudo env PREFIX="%s" sh "%s"(不想用 sudo 可指定用户目录:PREFIX="${HOME}/.local/bin" sh "%s")' "$_target_dir" "$0" "$0"
    fi
}

# 目录不存在就建;建不了多半是权限问题。bin 布局还要提前校验 ../share/lubancode,
# 避免 /usr/local/bin 可写但 /usr/local/share 不可写时落成半套无清单安装。
if [ ! -d "$INSTALL_DIR" ]; then
    if ! mkdir -p "$INSTALL_DIR" 2>/dev/null; then
        err "创建安装目录 ${INSTALL_DIR} 失败,像是权限不够。$(retry_perm_hint "$INSTALL_DIR")"
    fi
fi

if [ ! -w "$INSTALL_DIR" ]; then
    err "${INSTALL_DIR} 没有写权限。$(retry_perm_hint "$INSTALL_DIR")"
fi

if [ "$IS_BIN_LAYOUT" = 1 ] && [ -n "$SHARE_ROOT" ]; then
    if [ ! -d "$SHARE_ROOT" ]; then
        if ! mkdir -p "$SHARE_ROOT" 2>/dev/null; then
            err "创建资源目录 ${SHARE_ROOT} 失败,像是权限不够。$(retry_perm_hint "$INSTALL_DIR")"
        fi
    fi
    if [ ! -w "$SHARE_ROOT" ]; then
        err "${SHARE_ROOT} 没有写权限。$(retry_perm_hint "$INSTALL_DIR")"
    fi
fi

DEST="${INSTALL_DIR}/${EXE_BASENAME}"

if [ "$SRC_EXE" != "$DEST" ] && has_existing_content; then
    # ---- 已有内容:按新包文件白名单逐项覆盖(同名先备份再换新,包外文件保留) ----
    if [ -n "$PY3" ] && [ -f "$PLAN_PY" ]; then
        _apply_mode="package-whitelist"
        [ "$INSTALL_SOURCE_MODE" = "github-latest" ] && _apply_mode="github-latest"
        rc=0
        if [ "$ALLOW_UNKNOWN_REPLACE" = 1 ]; then
            run_plan apply --install-mode "$_apply_mode" --allow-unknown-replace || rc=$?
        else
            run_plan apply --install-mode "$_apply_mode" || rc=$?
        fi
        [ "$rc" = 0 ] || exit "$rc"
    else
        if [ -n "$BASELINE_ARG" ] || [ "$ALLOW_UNKNOWN_REPLACE" = 1 ]; then
            info "现在统一按新包文件白名单覆盖;旧参数无需再传,包外文件一律保留。"
        fi
        apply_whitelist_sh
    fi
elif [ "$SRC_EXE" != "$DEST" ]; then
    # ---- 全新安装:纯 sh 直拷(不依赖 python) ----
    atomic_copy_file "$SRC_EXE" "$DEST" 1

    sync_official_tree() {
        tree_name=$1
        display_name=$2
        destination=$3
        source_tree="${SCRIPT_DIR}/${tree_name}"

        if [ ! -d "$source_tree" ]; then
            info "安装包里没有 ${tree_name} 目录,保留已有${display_name} 不动。"
            return
        fi

        parent=$(dirname -- "$destination")
        stage="${parent}/.${tree_name}-new-$$"
        if ! mkdir -p "$parent"; then
            err "创建${display_name} 目录 ${parent} 失败。"
        fi
        rm -rf "$stage"
        if ! cp -R "$source_tree" "$stage"; then
            rm -rf "$stage"
            err "复制${display_name} 失败。"
        fi
        rm -rf "$destination"
        if ! mv "$stage" "$destination"; then
            rm -rf "$stage"
            err "替换${display_name} 目录 ${destination} 失败。"
        fi
        info "已同步${display_name}:${destination}"
    }

    sync_official_tree skills "官方技能" "$TREE_SKILLS"
    sync_official_tree docs "官方文档" "$TREE_DOCS"
    sync_official_tree web "助理网页" "$TREE_WEB"
    sync_official_tree libexec "随包 ripgrep(libexec)" "$TREE_LIBEXEC"
    sync_official_tree licenses "第三方许可证(licenses)" "$TREE_LICENSES"
    sync_official_tree updater "受管更新助手(updater)" "$TREE_UPDATER"
    if [ -f "${TREE_LIBEXEC}/rg" ]; then
        chmod +x "${TREE_LIBEXEC}/rg" 2>/dev/null || true
    fi

    # 根级文件(EXE 上面已拷;这里:声明/许可证/README/脚本)
    for f in LICENSE THIRD_PARTY_NOTICES.md README.md README.zh-CN.md install.sh install_plan.py; do
        if [ -f "${SCRIPT_DIR}/${f}" ]; then
            _is_exec=0
            [ "$f" = "install.sh" ] && _is_exec=1
            atomic_copy_file "${SCRIPT_DIR}/${f}" "${RECORD_DIR}/${f}" "$_is_exec"
        fi
    done

    _fresh_mode="fresh"
    [ "$INSTALL_SOURCE_MODE" = "github-latest" ] && _fresh_mode="github-latest"

    # 记档:有 python 走完整记档(嵌入 manifest);没有走极简记档
    rc=0
    if [ -n "$PY3" ] && [ -f "$PLAN_PY" ]; then
        run_plan write-state --install-mode "$_fresh_mode" || rc=$?
    else
        rc=1
    fi
    [ "$rc" = 0 ] || write_minimal_records "$_fresh_mode"
else
    # ---- 来源与目标同一目录:文件已在位,不搬自己,只补记档 ----
    info "同目录安装,文件已在位,不重复搬动,只补记档。"
    if [ -n "$PY3" ] && [ -f "$PLAN_PY" ]; then
        rc=0
        run_plan write-state --install-mode same-dir || rc=$?
        [ "$rc" = 0 ] || write_minimal_records "same-dir"
    else
        write_minimal_records "same-dir"
    fi
fi

info "安装完成:${DEST}"

if ! "$DEST" --version; then
    if [ "$HOST_UNAME" = "Darwin" ] && command -v xattr >/dev/null 2>&1 && xattr -p com.apple.quarantine "$DEST" >/dev/null 2>&1; then
        err "跑 ${DEST} --version 失败:macOS Gatekeeper 拦截了带下载隔离属性(com.apple.quarantine)的未公证二进制。推荐改用 curl 在线一键安装,或在「系统设置 -> 隐私与安全性」放行后再试。"
    fi
    err "跑 ${DEST} --version 失败,安装可能有问题,自己检查一下。"
fi

case ":${PATH:-}:" in
    *":${INSTALL_DIR}:"*)
        info "${INSTALL_DIR} 已经在 PATH 里,直接就能用 ${APP_NAME} 命令。"
        ;;
    *)
        echo "提示:${INSTALL_DIR} 不在当前 PATH 里,把下面这行加进 shell 配置(~/.bashrc、~/.zshrc 之类),再开个新终端:"
        echo "  export PATH=\"${INSTALL_DIR}:\$PATH\""
        ;;
esac
