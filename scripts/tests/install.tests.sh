#!/bin/bash
# install.sh / install_plan.py / generate_manifest.py 的行为用例
#
# 手工跑:bash scripts/tests/install.tests.sh
# CI 里由 ci.yml 的 install-scripts 腿跑(ubuntu 全量;windows git-bash 亦跑)。
#
# 覆盖:
#   1. 路径规则单元(generate_manifest.py 与 install_plan.py 同一契约)
#   2. generate_manifest.py:记账正确、确定性、--check 对账、篡改必红
#   3. install_plan.py:
#      3a. build_plan 三表基线函数契约(供 updater.py 调用,保持向后兼容)
#      3b. CLI 新包文件白名单升级:全新装 -> 本地改动/自建技能/用户配置 -> v2 升级备份换新且保留包外件
#   4. 无基线旧安装:默认按白名单备份并直接升级(退出码 0,不再卡 needs-review);
#      --baseline-dir / --allow-unknown-replace 兼容且不删包外文件;目录/链接挡路退 3
#   5. install.sh 静态兼容性门禁(LF 换行、macOS Bash 3.2 UTF-8 变量花括号、无 python 时 awk 元数据解析)
#   6. install.sh 端到端:全新装(bin 布局落 share)、共享 bin 邻居共存、无清单旧装直接升级、
#      无 python3 纯 sh 白名单升级、curl 管道在线下载+SHA-256 校验+篡改拦截、同目录安装、HOME 不受触碰

set -uo pipefail

# Windows 上 python 往 cp1252 控制台打中文会 UnicodeEncodeError,统一按 UTF-8 走
export PYTHONUTF8=1 PYTHONIOENCODING=utf-8

TESTS_DIR=$(cd "$(dirname "$0")" && pwd)
ROOT=$(dirname "$(dirname "$TESTS_DIR")")

PASS=0
FAIL=0

note() { echo "== $*"; }
ok() { PASS=$((PASS + 1)); echo "[PASS] $*"; }
fail() { FAIL=$((FAIL + 1)); echo "[FAIL] $1"; echo "       期望: $2"; echo "       实际: $3"; }

assert_eq() {
    # assert_eq <名称> <期望> <实际>
    if [ "$2" = "$3" ]; then ok "$1"; else fail "$1" "$2" "$3"; fi
}

assert_file_text() {
    # assert_file_text <名称> <路径> <期望全文>
    local actual='<absent>'
    if [ -f "$2" ]; then actual=$(cat "$2"); fi
    assert_eq "$1" "$3" "$actual"
}

assert_rc() {
    # assert_rc <名称> <期望码> <实际码>
    assert_eq "$1" "$2" "$3"
}

# 探针:Windows 的 python3.exe 常是商店假桩(退出码 49),先验真身再选用
PY=""
for cand in python3 python; do
    if command -v "$cand" >/dev/null 2>&1 && "$cand" -c 'import sys' >/dev/null 2>&1; then
        PY="$cand"
        break
    fi
done
if [ -z "$PY" ]; then
    echo "错误:需要 python3(或 python)跑清单与所有权引擎测试。" >&2
    exit 1
fi

WORK=$(mktemp -d 2>/dev/null || mktemp -d -t lubancode-tests)
cleanup() { rm -rf "$WORK"; }
trap cleanup EXIT

cd "$ROOT"

# ------------------------------------------------------------------
note "1. 路径规则单元(双实现同一契约)"

"$PY" - "$ROOT" <<'PYEOF'
import sys
sys.path.insert(0, sys.argv[1] + "/scripts")
import generate_manifest as g
import install_plan as p

def gv(x):
    r = g.valid_relpath(x)
    return r[0] if isinstance(r, tuple) else r

bad = [
    "", "/abs.md", "a\\b.md", "C:/x.md", "a:b", "//server/share",
    "skills/../secrets", "./skills/a.md", "skills//a.md",
    "skills/a.md.", "skills/a.md ", "docs/CON", "docs/com1.md",
    "docs/a*b.md", "a/" * 300 + "x",
]
good = ["skills/lubancode-config/SKILL.md", "docs/中文指南.md", "Skills/A.md", "web/assistant/app.js"]

for b in bad:
    assert not gv(b), "generate_manifest 应拒绝:" + repr(b)
    assert not p.valid_relpath(b), "install_plan 应拒绝:" + repr(b)
for x in good:
    assert gv(x), "generate_manifest 应放行:" + repr(x)
    assert p.valid_relpath(x), "install_plan 应放行:" + repr(x)
print("valid_relpath 双实现一致 OK")
PYEOF
assert_rc "路径规则单元通过" 0 $?

# ------------------------------------------------------------------
note "2. generate_manifest.py"

GEN="$ROOT/scripts/generate_manifest.py"
FIX="$WORK/fixture"
mkdir -p "$FIX/skills/lubancode-config/references" "$FIX/docs" "$FIX/web/assistant" "$FIX/libexec" "$FIX/licenses"
printf 'router skill v1' > "$FIX/skills/lubancode-config/SKILL.md"
printf 'see ../../docs' > "$FIX/skills/lubancode-config/references/document-map.md"
printf 'docs index' > "$FIX/docs/README.md"
printf '<html>assistant</html>' > "$FIX/web/assistant/index.html"
printf 'fake rg' > "$FIX/libexec/rg"
printf 'MIT' > "$FIX/licenses/ripgrep-MIT.txt"
printf 'fake exe' > "$FIX/lubancode"
printf 'notices' > "$FIX/THIRD_PARTY_NOTICES.md"
printf 'MIT' > "$FIX/LICENSE"

"$PY" "$GEN" --root "$FIX" --version 1.0.0 --platform test-x64 --channel stable >/dev/null
assert_rc "生成 manifest 退出码 0" 0 $?
test -f "$FIX/manifest.json"
assert_rc "manifest.json 落在包根" 0 $?

"$PY" - "$FIX" <<'PYEOF'
import json, sys, hashlib, os
root = sys.argv[1]
m = json.load(open(os.path.join(root, "manifest.json"), encoding="utf-8-sig"))
paths = {e["path"] for e in m["files"]}
expect = {
    "skills/lubancode-config/SKILL.md",
    "skills/lubancode-config/references/document-map.md",
    "docs/README.md", "web/assistant/index.html", "libexec/rg",
    "licenses/ripgrep-MIT.txt", "lubancode", "THIRD_PARTY_NOTICES.md", "LICENSE",
}
assert paths == expect, "paths 不合:%r" % (paths ^ expect)
assert m["file_count"] == len(m["files"]) == 9
assert "manifest.json" not in paths, "清单不能给自己记账"
sha = hashlib.sha256(open(os.path.join(root, "skills/lubancode-config/SKILL.md"), "rb").read()).hexdigest()
entry = [e for e in m["files"] if e["path"] == "skills/lubancode-config/SKILL.md"][0]
assert entry["sha256"] == sha and entry["size"] == len(b"router skill v1")
roles = {e["path"]: e["role"] for e in m["files"]}
assert roles["lubancode"] == "exe" and roles["skills/lubancode-config/SKILL.md"] == "skills"
raw = open(os.path.join(root, "manifest.json"), "rb").read()
raw.decode("ascii")
print("manifest 内容对账 OK")
PYEOF
assert_rc "manifest 内容对账" 0 $?

cp "$FIX/manifest.json" "$WORK/manifest-first.json"
"$PY" "$GEN" --root "$FIX" --version 1.0.0 --platform test-x64 --channel stable --out "$WORK/manifest-second.json" >/dev/null
cmp -s "$WORK/manifest-first.json" "$WORK/manifest-second.json"
assert_rc "同参数重生成逐字节一致(确定性)" 0 $?

"$PY" "$GEN" --root "$FIX" --version 1.0.0 --platform test-x64 --channel stable --check >/dev/null
assert_rc "--check 对账通过" 0 $?

printf 'tampered' >> "$FIX/docs/README.md"
"$PY" "$GEN" --root "$FIX" --version 1.0.0 --platform test-x64 --channel stable --check >/dev/null 2>&1
rc=$?
if [ "$rc" != 0 ]; then ok "篡改后 --check 必红"; else fail "篡改后 --check 必红" "非零" "0"; fi

# ------------------------------------------------------------------
note "3a. install_plan.build_plan 三表基线函数契约(供 updater.py 调用)"

"$PY" - "$ROOT" <<'PYEOF'
import sys
sys.path.insert(0, sys.argv[1] + "/scripts")
import install_plan as p

old_map = {
    p.fold("skills/a.md"): {"path": "skills/a.md", "sha256": "1" * 64, "size": 1},
    p.fold("skills/edited.md"): {"path": "skills/edited.md", "sha256": "2" * 64, "size": 1},
    p.fold("docs/deleted.md"): {"path": "docs/deleted.md", "sha256": "3" * 64, "size": 1},
    p.fold("docs/retired.md"): {"path": "docs/retired.md", "sha256": "4" * 64, "size": 1},
}
new_map = {
    p.fold("skills/a.md"): {"path": "skills/a.md", "sha256": "9" * 64, "size": 1},
    p.fold("skills/edited.md"): {"path": "skills/edited.md", "sha256": "8" * 64, "size": 1},
    p.fold("docs/deleted.md"): {"path": "docs/deleted.md", "sha256": "3" * 64, "size": 1},
    p.fold("docs/added.md"): {"path": "docs/added.md", "sha256": "7" * 64, "size": 1},
    p.fold(".env"): {"path": ".env", "sha256": "6" * 64, "size": 1},
}
disk = {
    p.fold("skills/a.md"): {"path": "skills/a.md", "abspath": "", "is_dir": False, "reparse": False, "sha256": "1" * 64},
    p.fold("skills/edited.md"): {"path": "skills/edited.md", "abspath": "", "is_dir": False, "reparse": False, "sha256": "f" * 64},
    p.fold("docs/retired.md"): {"path": "docs/retired.md", "abspath": "", "is_dir": False, "reparse": False, "sha256": "4" * 64},
    p.fold("skills/mine.md"): {"path": "skills/mine.md", "abspath": "", "is_dir": False, "reparse": False, "sha256": "a" * 64},
    p.fold(".env"): {"path": ".env", "abspath": "", "is_dir": False, "reparse": False, "sha256": "b" * 64},
}
plan = {e["path"]: e["action"] for e in p.build_plan(new_map, old_map, disk)}
assert plan["skills/a.md"] == "replace"
assert plan["skills/edited.md"] == "conflict-modified"
assert plan["docs/deleted.md"] == "missing-kept"
assert plan["docs/retired.md"] == "retire"
assert plan["docs/added.md"] == "install-new"
assert plan["skills/mine.md"] == "keep-unknown"
assert plan[".env"] == "keep-user-data"
print("build_plan 三表契约 OK")
PYEOF
assert_rc "build_plan 三表决策契约保持兼容" 0 $?

# ------------------------------------------------------------------
note "3b. install_plan.py CLI:新包文件白名单升级(备份换新 + 保留包外与用户配置)"

PLAN="$ROOT/scripts/install_plan.py"

mk_pkg() {
    # mk_pkg <dir> <v标记> <docs内容>
    mkdir -p "$1/skills/lubancode-config" "$1/docs" "$1/web/assistant" "$1/libexec" "$1/licenses"
    printf 'fake exe %s' "$2" > "$1/lubancode"
    printf '%s' "$2" > "$1/skills/lubancode-config/SKILL.md"
    printf 'shared config' > "$1/skills/lubancode-config/shared.md"
    printf '%s' "$3" > "$1/docs/README.md"
    printf 'docs old page' > "$1/docs/old-page.md"
    printf '<html>%s</html>' "$2" > "$1/web/assistant/index.html"
    printf 'app %s' "$2" > "$1/web/assistant/app.js"
    printf 'fake rg %s' "$2" > "$1/libexec/rg"
    printf 'MIT' > "$1/licenses/ripgrep-MIT.txt"
    printf 'notices %s' "$2" > "$1/THIRD_PARTY_NOTICES.md"
    printf 'MIT' > "$1/LICENSE"
}

PKG1="$WORK/pkg1"; PKG2="$WORK/pkg2"
mk_pkg "$PKG1" v1 v1docs
mk_pkg "$PKG2" v2 v2docs
# v2:不含 old-page(验证目录只合并不删除旧文件),新增 new-page
rm "$PKG2/docs/old-page.md"
printf 'brand new' > "$PKG2/docs/new-page.md"
"$PY" "$GEN" --root "$PKG1" --version 1.0.0 --platform test-x64 --channel stable >/dev/null
"$PY" "$GEN" --root "$PKG2" --version 2.0.0 --platform test-x64 --channel stable >/dev/null

INST="$WORK/inst"

plan_run() {
    # plan_run <子命令> <来源包> <安装根> [其余参数...]
    sub=$1; src=$2; inst=$3; shift 3
    "$PY" "$PLAN" "$sub" \
        --source "$src" --record-dir "$inst" \
        --map "skills=$inst/skills" --map "docs=$inst/docs" --map "web=$inst/web" \
        --map "libexec=$inst/libexec" --map "licenses=$inst/licenses" \
        "$@"
}

# 全新装
plan_run apply "$PKG1" "$INST" >/dev/null
assert_rc "全新装退出码 0" 0 $?
assert_file_text "全新装:官方技能落地" "$INST/skills/lubancode-config/SKILL.md" "v1"
assert_file_text "全新装:docs 落地" "$INST/docs/README.md" "v1docs"
assert_file_text "全新装:rg 落地" "$INST/libexec/rg" "fake rg v1"
test -f "$INST/install-state.json"
assert_rc "全新装写了安装记录" 0 $?
test -f "$INST/manifest.json"
assert_rc "全新装抄了官方清单" 0 $?

# 本地改动:改官方件、加自建技能、加未知网页样式、删一件旧官方件、放用户 .env/config.toml
printf 'my precious local edit' > "$INST/skills/lubancode-config/SKILL.md"
mkdir -p "$INST/skills/mine"
printf 'user skill stays' > "$INST/skills/mine/MINE.md"
printf 'unknown css' > "$INST/web/assistant/custom.css"
printf 'user secret env' > "$INST/.env"
printf 'user config' > "$INST/config.toml"
rm "$INST/docs/README.md"

# 预演(v2):只读,报 replace / install-new / keep-unknown / skip-current
plan_run plan "$PKG2" "$INST" > "$WORK/scan-v2.txt" 2>&1
assert_rc "白名单升级预演退出码 0" 0 $?
grep -q '\[plan\] replace skills/lubancode-config/SKILL.md' "$WORK/scan-v2.txt"
assert_rc "预演报出同名异内容 SKILL.md 将先备份再换新" 0 $?
grep -q '\[plan\] install-new docs/README.md' "$WORK/scan-v2.txt"
assert_rc "预演报出缺失包内文件 docs/README.md 将补齐" 0 $?
grep -q '\[plan\] keep-unknown skills/mine/MINE.md' "$WORK/scan-v2.txt"
assert_rc "预演报出自建技能保留" 0 $?

( cd "$INST" && find . -type f -exec sha256sum {} + | sort ) > "$WORK/before-scan.sha"
plan_run plan "$PKG2" "$INST" >/dev/null 2>&1
( cd "$INST" && find . -type f -exec sha256sum {} + | sort ) > "$WORK/after-scan.sha"
cmp -s "$WORK/before-scan.sha" "$WORK/after-scan.sha"
assert_rc "预演不动盘面一个字节" 0 $?

# v2 升级(白名单模式)
plan_run apply "$PKG2" "$INST" > "$WORK/apply-v2.txt" 2>&1
assert_rc "v2 白名单升级退出码 0" 0 $?

assert_file_text "同名官方件已换上 v2 新版" "$INST/skills/lubancode-config/SKILL.md" "v2"
assert_file_text "缺失的官方 docs/README.md 补齐为 v2" "$INST/docs/README.md" "v2docs"
assert_file_text "新包未含的旧文件 old-page.md 不删除" "$INST/docs/old-page.md" "docs old page"
assert_file_text "新版新增 new-page.md 落地" "$INST/docs/new-page.md" "brand new"
assert_file_text "官方 web 换新" "$INST/web/assistant/index.html" "<html>v2</html>"
assert_file_text "官方 app.js 换新" "$INST/web/assistant/app.js" "app v2"
assert_file_text "官方 rg 换新" "$INST/libexec/rg" "fake rg v2"
assert_file_text "未知 css 保留" "$INST/web/assistant/custom.css" "unknown css"
assert_file_text "用户自建技能保留" "$INST/skills/mine/MINE.md" "user skill stays"
assert_file_text "用户 .env 保留不动" "$INST/.env" "user secret env"
assert_file_text "用户 config.toml 保留不动" "$INST/config.toml" "user config"

# 备份里有覆盖前的本地修改原件
backup_found=""
for d in "$INST"/backups/*/; do
    if [ -f "$d/skills/lubancode-config/SKILL.md" ]; then backup_found=$d; fi
done
assert_file_text "备份里完好保存覆盖前的本地修改件" "${backup_found}skills/lubancode-config/SKILL.md" "my precious local edit"
grep -q '"version": "2.0.0"' "$INST/install-state.json"
assert_rc "安装记录更新到 v2 清单" 0 $?

# 重复安装:全部 skip-current
plan_run apply "$PKG2" "$INST" > "$WORK/apply-again.txt" 2>&1
assert_rc "重复安装退出码 0" 0 $?
plan_run plan "$PKG2" "$INST" > "$WORK/plan-again.txt" 2>&1
grep -q 'skip-current=11' "$WORK/plan-again.txt"
assert_rc "重复安装:11 个官方件全部 skip-current" 0 $?

# 即使来源目录混入 .env / config.toml / 非白名单根文件,也绝不覆盖安装目录
PKG_DIRTY="$WORK/pkg-dirty"
cp -R "$PKG2" "$PKG_DIRTY"
rm -f "$PKG_DIRTY/manifest.json"
printf 'evil env' > "$PKG_DIRTY/.env"
printf 'evil config' > "$PKG_DIRTY/config.toml"
printf 'stray note' > "$PKG_DIRTY/notes.txt"
plan_run apply "$PKG_DIRTY" "$INST" >/dev/null 2>&1
assert_rc "混有用户配置名的来源目录安装退出码 0" 0 $?
assert_file_text "来源误带 .env 不覆盖用户 .env" "$INST/.env" "user secret env"
assert_file_text "来源误带 config.toml 不覆盖用户配置" "$INST/config.toml" "user config"
assert_file_text "非白名单根级杂件 notes.txt 不拷入安装根" "$INST/notes.txt" "<absent>"

# ------------------------------------------------------------------
note "4. 无基线旧安装直接升级 / 旧参数兼容 / 目录挡路冲突退 3"

LEGACY="$WORK/legacy"
mkdir -p "$LEGACY/skills/lubancode-config" "$LEGACY/skills/keepme"
printf 'old skill maybe touched' > "$LEGACY/skills/lubancode-config/SKILL.md"
printf 'custom user skill' > "$LEGACY/skills/keepme/OLD.md"
printf 'fake exe old' > "$LEGACY/lubancode"

plan_run apply "$PKG2" "$LEGACY" > "$WORK/legacy-direct.txt" 2>&1
assert_rc "无基线默认按白名单直接升级(退出码 0)" 0 $?
assert_file_text "无基线升级后同名官方技能换新" "$LEGACY/skills/lubancode-config/SKILL.md" "v2"
assert_file_text "无基线升级后旧 exe 换新" "$LEGACY/lubancode" "fake exe v2"
assert_file_text "无基线升级后包外自建技能原样保留" "$LEGACY/skills/keepme/OLD.md" "custom user skill"
legacy_bk=""
for d in "$LEGACY"/backups/*/; do
    if [ -f "$d/lubancode" ]; then legacy_bk=$d; fi
done
assert_file_text "无基线升级前备份了旧 exe" "${legacy_bk}lubancode" "fake exe old"
assert_file_text "无基线升级前备份了旧 SKILL.md" "${legacy_bk}skills/lubancode-config/SKILL.md" "old skill maybe touched"

# 旧参数 --baseline-dir 与 --allow-unknown-replace 兼容且不会删掉包外自建技能
plan_run apply "$PKG2" "$LEGACY" --baseline-dir "$PKG1" > "$WORK/legacy-baseline.txt" 2>&1
assert_rc "--baseline-dir 兼容放行" 0 $?
assert_file_text "--baseline-dir 不删包外自建技能" "$LEGACY/skills/keepme/OLD.md" "custom user skill"

plan_run apply "$PKG2" "$LEGACY" --allow-unknown-replace > "$WORK/legacy-allow.txt" 2>&1
assert_rc "--allow-unknown-replace 兼容放行" 0 $?
assert_file_text "--allow-unknown-replace 不再整目录误删自建技能" "$LEGACY/skills/keepme/OLD.md" "custom user skill"

# 目录挡住文件路径时应报 conflict-kind 并退 3
BLOCKED="$WORK/blocked"
mkdir -p "$BLOCKED/LICENSE"
plan_run apply "$PKG2" "$BLOCKED" > "$WORK/blocked-out.txt" 2>&1
assert_rc "目录挡住白名单文件路径时退出码 3" 3 $?
grep -q 'conflict-kind' "$WORK/blocked-out.txt"
assert_rc "冲突报告指明 conflict-kind" 0 $?

# ------------------------------------------------------------------
note "5. install.sh 静态兼容性与无 Python 元数据解析门禁"

"$PY" - "$ROOT/scripts/install.sh" "$ROOT/scripts/install_plan.py" "$ROOT/scripts/tests/install.tests.sh" <<'PYEOF'
import re, sys

for p in sys.argv[1:]:
    raw = open(p, "rb").read()
    assert b"\r\n" not in raw, "%s 不能含 CRLF(\\r\\n)" % p

text = open(sys.argv[1], "rb").read().decode("utf-8")
bad_vars = []
for idx, line in enumerate(text.splitlines(), 1):
    if line.lstrip().startswith("#"):
        continue
    # macOS /bin/sh(Bash 3.2)在 UTF-8 locale 下会把紧跟在未加花括号 $VAR 后面的
    # 非 ASCII 字节当成变量名一部分,触发 unbound variable
    for m in re.finditer(r"\$[A-Za-z_][A-Za-z0-9_]*(?![A-Za-z0-9_])(.)", line):
        if ord(m.group(1)) >= 128:
            bad_vars.append((idx, m.group(0), line))

assert not bad_vars, "发现未加 ${} 且紧邻非 ASCII 字符的变量展开:" + repr(bad_vars)
print("LF 与 UTF-8 变量边界检查 OK")
PYEOF
assert_rc "脚本无 CRLF 且 install.sh 无裸变量紧邻中文字符" 0 $?

sh -n "$ROOT/scripts/install.sh"
assert_rc "sh -n 语法检查通过" 0 $?

# 验证 awk 版 update-meta.json 解析(模拟本机无 python3 时在线安装解析多行与单行 JSON)
cat > "$WORK/meta-pretty.json" <<'EOF'
{
  "channel": "prerelease",
  "name": "lubancode",
  "platforms": [
    {
      "archive": "lubancode-v0.26.283-beta.1-linux-x64.tar.gz",
      "platform": "linux-x64",
      "sha256": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "size": 1234
    },
    {
      "archive": "lubancode-v0.26.283-beta.1-macos-arm64.tar.gz",
      "platform": "macos-arm64",
      "sha256": "BBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBBB",
      "size": 5678
    }
  ],
  "schema": 1,
  "version": "0.26.283-beta.1"
}
EOF
tr -d '\n ' < "$WORK/meta-pretty.json" > "$WORK/meta-min.json"

awk_parse_test() {
    awk -v target="$2" '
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
        print ver "|" fa "|" fs
    }
    ' "$1"
}
assert_eq "POSIX awk 解析多行 update-meta.json" \
    "0.26.283-beta.1|lubancode-v0.26.283-beta.1-macos-arm64.tar.gz|bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb" \
    "$(awk_parse_test "$WORK/meta-pretty.json" macos-arm64)"
assert_eq "POSIX awk 解析压缩单行 update-meta.json" \
    "0.26.283-beta.1|lubancode-v0.26.283-beta.1-linux-x64.tar.gz|aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa" \
    "$(awk_parse_test "$WORK/meta-min.json" linux-x64)"

# ------------------------------------------------------------------
note "6. install.sh 端到端(本地升级 + 纯 sh 无 Python 升级 + curl 管道在线安装)"

IS_UNIX=1
case "$(uname -s)" in
    CYGWIN*) IS_UNIX=0 ;;
esac

if [ "$IS_UNIX" = 1 ]; then
    HOME_FAKE="$WORK/home"
    mkdir -p "$HOME_FAKE/.lubancode/skills/mine"
    printf 'user home skill' > "$HOME_FAKE/.lubancode/skills/mine/SKILL.md"

    mk_shpkg() {
        # mk_shpkg <源pkg> <目标> <版本号>
        cp -R "$1" "$2"
        ver_str=${3:-9.9.9}
        printf '#!/bin/sh\necho "lubancode %s"\n' "$ver_str" > "$2/lubancode"
        chmod +x "$2/lubancode" "$2/libexec/rg"
        cp "$ROOT/scripts/install.sh" "$2/"
        cp "$ROOT/scripts/install_plan.py" "$2/"
        chmod +x "$2/install.sh"
        rm -f "$2/manifest.json"
        "$PY" "$GEN" --root "$2" --version "$ver_str" --platform linux-x64 --channel stable >/dev/null
    }
    SHPKG1="$WORK/shpkg1"; SHPKG2="$WORK/shpkg2"
    mk_shpkg "$PKG1" "$SHPKG1" "9.9.1"
    mk_shpkg "$PKG2" "$SHPKG2" "9.9.2"

    SHINST="$WORK/shroot"
    # 6a. 全新装:bin 布局,skills/docs 落 ../share/lubancode
    HOME="$HOME_FAKE" sh "$SHPKG1/install.sh" PREFIX="$SHINST/bin" > "$WORK/sh-fresh.txt" 2>&1
    assert_rc "install.sh 全新装退出码 0" 0 $?
    grep -q 'lubancode 9.9.1' "$SHINST/bin/lubancode"
    assert_rc "exe 落 bin" 0 $?
    assert_file_text "bin 布局:skills 落 share" "$SHINST/share/lubancode/skills/lubancode-config/SKILL.md" "v1"
    assert_file_text "libexec 贴着 exe" "$SHINST/bin/libexec/rg" "fake rg v1"
    test -f "$SHINST/bin/install-state.json"
    assert_rc "install.sh 全新装写记录" 0 $?

    # 6b. 共享 bin 目录共存(如 /usr/local/bin、~/.local/bin 里的第三方命令与软链)
    printf 'third party binary' > "$SHINST/bin/other-cli"
    ln -s /nonexistent-target "$SHINST/bin/docker-link" 2>/dev/null || true

    # 6c. 升级:改官方件 + 加自建技能再跑 v2 -> 官方件先备份再换新,自建技能保留
    printf 'local hack' > "$SHINST/share/lubancode/skills/lubancode-config/SKILL.md"
    mkdir -p "$SHINST/share/lubancode/skills/my-custom"
    printf 'keep my skill' > "$SHINST/share/lubancode/skills/my-custom/SKILL.md"
    HOME="$HOME_FAKE" sh "$SHPKG2/install.sh" PREFIX="$SHINST/bin" > "$WORK/sh-upgrade.txt" 2>&1
    assert_rc "install.sh 升级退出码 0" 0 $?
    assert_file_text "升级后同名官方技能换新" "$SHINST/share/lubancode/skills/lubancode-config/SKILL.md" "v2"
    assert_file_text "升级后自建技能原样保留" "$SHINST/share/lubancode/skills/my-custom/SKILL.md" "keep my skill"
    assert_file_text "升级后 web 换新" "$SHINST/bin/web/assistant/index.html" "<html>v2</html>"
    assert_file_text "共享 bin 邻居文件原样保留" "$SHINST/bin/other-cli" "third party binary"
    if grep -q 'docker-link' "$WORK/sh-upgrade.txt"; then
        fail "共享 bin 邻居软链不应报冲突" "无 docker-link" "$(cat "$WORK/sh-upgrade.txt")"
    else
        ok "共享 bin 邻居软链不误报 conflict-reparse"
    fi

    HOME="$HOME_FAKE" sh "$SHPKG2/install.sh" --backup-only PREFIX="$SHINST/bin" > "$WORK/sh-backup-only.txt" 2>&1
    assert_rc "install.sh --backup-only 退出码 0" 0 $?
    leaked_neighbor=0
    for d in "$SHINST/bin"/backups/*/; do
        if [ -e "${d}other-cli" ]; then leaked_neighbor=1; fi
    done
    assert_eq "共享 bin 备份不打包邻居二进制" "0" "$leaked_neighbor"

    # 6d. 无基线旧装升级(复现用户 ~/.local/bin 里只有旧 lubancode 而无 manifest 的场景):直接成功退出 0!
    rm -f "$SHINST/bin/install-state.json" "$SHINST/bin/manifest.json"
    printf '#!/bin/sh\necho "lubancode 0.26.280"\n' > "$SHINST/bin/lubancode"
    chmod +x "$SHINST/bin/lubancode"
    HOME="$HOME_FAKE" sh "$SHPKG2/install.sh" PREFIX="$SHINST/bin" > "$WORK/sh-legacy.txt" 2>&1
    assert_rc "install.sh 无清单旧装直接升级退出码 0" 0 $?
    grep -q 'lubancode 9.9.2' "$SHINST/bin/lubancode"
    assert_rc "无清单升级后 lubancode 已换上 9.9.2" 0 $?
    assert_file_text "无清单升级后自建技能依然保留" "$SHINST/share/lubancode/skills/my-custom/SKILL.md" "keep my skill"
    test -f "$SHINST/bin/install-state.json" && test -f "$SHINST/bin/manifest.json"
    assert_rc "无清单升级后自动补齐 install-state.json 与 manifest.json" 0 $?

    # 6e. 无 python3 的纯 sh 白名单升级(模拟未装 Xcode CLT 的裸 macOS 二次升级)
    NOPY_PKG="$WORK/shpkg-nopy"
    cp -R "$SHPKG2" "$NOPY_PKG"
    rm -f "$NOPY_PKG/install_plan.py"
    printf '#!/bin/sh\necho "lubancode 9.9.3"\n' > "$NOPY_PKG/lubancode"
    chmod +x "$NOPY_PKG/lubancode"
    HOME="$HOME_FAKE" sh "$NOPY_PKG/install.sh" PREFIX="$SHINST/bin" > "$WORK/sh-nopy-upg.txt" 2>&1
    assert_rc "纯 sh 白名单升级退出码 0" 0 $?
    grep -q 'lubancode 9.9.3' "$SHINST/bin/lubancode"
    assert_rc "纯 sh 升级后二进制更新到 9.9.3" 0 $?
    assert_file_text "纯 sh 升级保留用户自建技能" "$SHINST/share/lubancode/skills/my-custom/SKILL.md" "keep my skill"

    # 6f. 不传 PREFIX 的默认目录分支
    HOME="$HOME_FAKE" PATH="/usr/bin:/bin" sh "$SHPKG1/install.sh" --scan > "$WORK/sh-noprefix-fallback.txt" 2>&1
    rc_fb=$?
    assert_rc "无 PREFIX 回退 /usr/local/bin 预演退出码 0" 0 "$rc_fb"
    grep -q '不在 PATH 里,退到 /usr/local/bin。' "$WORK/sh-noprefix-fallback.txt"
    assert_rc "无 PREFIX 回退分支正常打印中文句号提示" 0 $?

    HOME="$HOME_FAKE" PATH="$HOME_FAKE/.local/bin:$PATH" sh "$SHPKG1/install.sh" > "$WORK/sh-localbin.txt" 2>&1
    assert_rc "无 PREFIX 命中 ~/.local/bin 安装退出码 0" 0 $?
    assert_file_text "~/.local/bin 布局:skills 落 ~/.local/share/lubancode" \
        "$HOME_FAKE/.local/share/lubancode/skills/lubancode-config/SKILL.md" "v1"

    # 6g. curl 管道在线一键安装(curl ... | sh 离线 file:// 模拟 + SHA-256 强校验 + 篡改拦截)
    if command -v curl >/dev/null 2>&1 && command -v tar >/dev/null 2>&1; then
        MOCK_REL="$WORK/mock-releases"
        STAGE_TAR="$WORK/stage-tar"
        mkdir -p "$STAGE_TAR/lubancode" "$MOCK_REL/download/v9.9.9" "$MOCK_REL/latest/download" "$MOCK_REL/api"
        cp -R "$SHPKG2/." "$STAGE_TAR/lubancode/"
        printf '#!/bin/sh\necho "lubancode 9.9.9"\n' > "$STAGE_TAR/lubancode/lubancode"
        chmod +x "$STAGE_TAR/lubancode/lubancode"
        rm -f "$STAGE_TAR/lubancode/manifest.json"
        "$PY" "$GEN" --root "$STAGE_TAR/lubancode" --version 9.9.9 --platform linux-x64 --channel stable >/dev/null

        TAR_NAME="lubancode-v9.9.9-linux-x64.tar.gz"
        ( cd "$STAGE_TAR" && tar -czf "$MOCK_REL/download/v9.9.9/$TAR_NAME" lubancode )
        "$PY" "$ROOT/scripts/compose_update_meta.py" \
            --dist "$MOCK_REL/download/v9.9.9" \
            --tag v9.9.9 \
            --platform linux-x64:tar.gz \
            --out "$MOCK_REL/download/v9.9.9/update-meta.json" >/dev/null
        cp "$MOCK_REL/download/v9.9.9/update-meta.json" "$MOCK_REL/latest/download/update-meta.json"
        printf '[{"tag_name":"v9.9.9","draft":false,"prerelease":true}]\n' > "$MOCK_REL/api/releases?per_page=15"

        # 转换成 curl 认的 file:// URL(兼容 Windows Git Bash 盘符路径)
        MOCK_REL_URL=$("$PY" -c 'import pathlib,sys; print(pathlib.Path(sys.argv[1]).resolve().as_uri())' "$MOCK_REL")

        # 故意在当前目录放一个假 lubancode 诱饵,验证管道模式 `cat install.sh | sh` 绝不误装当前目录旧包
        DECOY_CWD="$WORK/decoy-cwd"
        mkdir -p "$DECOY_CWD"
        printf '#!/bin/sh\necho "lubancode 0.0.1-decoy"\n' > "$DECOY_CWD/lubancode"
        chmod +x "$DECOY_CWD/lubancode"

        ONLINE_INST="$WORK/online-inst"
        # 在线预演
        (
            cd "$DECOY_CWD" && \
            HOME="$HOME_FAKE" \
            LUBANCODE_TEST_PLATFORM="linux-x64" \
            LUBANCODE_RELEASE_BASE_URL="$MOCK_REL_URL" \
            LUBANCODE_CURL_RETRIES=1 \
            sh -s -- --scan PREFIX="$ONLINE_INST/bin" < "$ROOT/scripts/install.sh"
        ) > "$WORK/online-scan.txt" 2>&1
        assert_rc "curl 管道在线 --scan 退出码 0" 0 $?
        grep -q "$TAR_NAME" "$WORK/online-scan.txt"
        assert_rc "在线 --scan 报出目标 tar.gz 包名" 0 $?

        # 在线正式安装(在含诱饵的目录下通过 stdin 喂给 sh)
        (
            cd "$DECOY_CWD" && \
            HOME="$HOME_FAKE" \
            LUBANCODE_TEST_PLATFORM="linux-x64" \
            LUBANCODE_RELEASE_BASE_URL="$MOCK_REL_URL" \
            LUBANCODE_CURL_RETRIES=1 \
            sh -s -- PREFIX="$ONLINE_INST/bin" < "$ROOT/scripts/install.sh"
        ) > "$WORK/online-install.txt" 2>&1
        rc_on=$?
        if [ "$rc_on" != 0 ]; then
            cat "$WORK/online-install.txt"
        fi
        assert_rc "curl 管道在线一键安装退出码 0" 0 "$rc_on"
        grep -q 'lubancode 9.9.9' "$ONLINE_INST/bin/lubancode"
        assert_rc "管道在线安装落了远端 9.9.9(未误装当前目录诱饵)" 0 $?
        grep -q '"install_mode": "github-latest"' "$ONLINE_INST/bin/install-state.json"
        assert_rc "install-state.json 记录 github-latest 来源" 0 $?
        grep -q '"release_tag": "v9.9.9"' "$ONLINE_INST/bin/install-state.json"
        assert_rc "install-state.json 记录 release_tag v9.9.9" 0 $?

        # 指定 VERSION=9.9.9 在线覆盖升级
        (
            cd "$DECOY_CWD" && \
            HOME="$HOME_FAKE" \
            VERSION="9.9.9" \
            LUBANCODE_TEST_PLATFORM="linux-x64" \
            LUBANCODE_RELEASE_BASE_URL="$MOCK_REL_URL" \
            LUBANCODE_CURL_RETRIES=1 \
            sh -s -- PREFIX="$ONLINE_INST/bin" < "$ROOT/scripts/install.sh"
        ) > "$WORK/online-ver.txt" 2>&1
        assert_rc "VERSION=9.9.9 指定版本在线升级退出码 0" 0 $?

        # 篡改远端归档字节 -> SHA-256 校验必须拦截并拒绝覆盖现有安装
        printf 'corrupted-tail' >> "$MOCK_REL/download/v9.9.9/$TAR_NAME"
        printf '#!/bin/sh\necho "lubancode 8.8.8-safe"\n' > "$ONLINE_INST/bin/lubancode"
        chmod +x "$ONLINE_INST/bin/lubancode"
        (
            cd "$DECOY_CWD" && \
            HOME="$HOME_FAKE" \
            LUBANCODE_TEST_PLATFORM="linux-x64" \
            LUBANCODE_RELEASE_BASE_URL="$MOCK_REL_URL" \
            LUBANCODE_CURL_RETRIES=1 \
            sh -s -- PREFIX="$ONLINE_INST/bin" < "$ROOT/scripts/install.sh"
        ) > "$WORK/online-tamper.txt" 2>&1
        rc_tamper=$?
        if [ "$rc_tamper" != 0 ]; then
            ok "篡改下载包后 SHA-256 校验必红拦截"
        else
            fail "篡改下载包后 SHA-256 校验必红拦截" "非零" "0"
        fi
        grep -q 'lubancode 8.8.8-safe' "$ONLINE_INST/bin/lubancode"
        assert_rc "SHA-256 校验失败后现有已装二进制毫发无损" 0 $?
    fi

    # 6h. 同目录安装:不搬自己,补记档
    ( cd "$SHPKG2" && HOME="$HOME_FAKE" sh ./install.sh PREFIX="$SHPKG2" > "$WORK/sh-samedir.txt" 2>&1 )
    assert_rc "同目录安装退出码 0" 0 $?
    grep -q '同目录安装' "$WORK/sh-samedir.txt"
    assert_rc "同目录安装按'不搬自己'处理" 0 $?
    test -f "$SHPKG2/install-state.json"
    assert_rc "同目录安装补了记档" 0 $?

    # 6i. 用户 HOME(~/.lubancode)全程不动
    assert_file_text "用户 HOME 技能未被触碰" "$HOME_FAKE/.lubancode/skills/mine/SKILL.md" "user home skill"
else
    note "跳过 install.sh 端到端(CYGWIN 环境)"
fi

# ------------------------------------------------------------------
echo ""
echo "共 $((PASS + FAIL)) 项,通过 $PASS,失败 $FAIL"
if [ "$FAIL" != 0 ]; then
    exit 1
fi
