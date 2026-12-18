#!/usr/bin/env bash
# ============================================================
# sync_public.sh — 把 master(全量) 的开源部分同步到 public 分支并推送 qinnai-qwq
#
# 用法:  bash sync_public.sh
#
# 前提:
#   - 已在本地仓库目录（master 工作区干净，改动需先提交）
#   - gh CLI 已登录 qinnai-qwq 账号（gh auth switch --user qinnai-qwq）
#
# 安全设计:
#   ★ 绝不 merge master —— 那会把 app/ 等私有源码带进 public 分支的历史。
#     改用「只复制公开路径」：git checkout master -- <公开路径> 逐个覆盖，
#     public 分支的历史永远只包含公开内容。
# ============================================================
set -e

GH_ACCOUNT="qinnai-qwq"
TOKEN=""
if command -v gh >/dev/null 2>&1; then
  TOKEN="$(gh auth token -u "$GH_ACCOUNT" 2>/dev/null || true)"
fi
if [ -n "$TOKEN" ]; then
  PUSH_URL="https://${GH_ACCOUNT}:${TOKEN}@github.com/qinnai-qwq/yunyi.git"
else
  echo "[warn] 未获取到 qinnai-qwq 的 gh token，使用 release remote 默认凭据"
  PUSH_URL="release"
fi

# 公开路径白名单：只同步这些（master 的 app/frontend/dist/webview2-sdk 永不进入）
PUBLIC_PATHS=(
  ".gitattributes"
  ".gitignore"
  "engine"
  "Engine.vcxproj"
  "Engine.vcxproj.filters"
  "LICENSE"
  "NOTICE"
  "README.md"
  "SVG"
  "tools"
  # docs 只公开引擎向文档；CHANGELOG/Document/TROUBLESHOOTING 仅 master 保留
  "docs/DESIGN.md"
  "docs/protocol.md"
  "docs/rest-api.md"
  "icon.ico"
  "resource.rc"
  "sync_public.sh"
  # Engine 编译需要的 OpenSSL 头文件 / 导入库 / 运行时 DLL
  "third_party/openssl"
)

echo "[1/4] 切到 public 分支..."
git checkout public

echo "[2/4] 从 master 复制公开路径（选择性，不 merge）..."
for p in "${PUBLIC_PATHS[@]}"; do
  git checkout master -- "$p" 2>/dev/null || echo "  (跳过不存在: $p)"
done

# 移除 public 分支上已废弃的路径（旧结构 / 闭源工程 / 误入产物）
# 必须连工作区一起删（-f），否则后面的 git add 会把残留文件又加回去
STALE_PATHS=(
  "NetEngine"
  "core"
  "framework"
  "Core.vcxproj"
  "Framework.vcxproj"
  "云驿.slnx"
  "云驿.vcxproj"
  "云驿.vcxproj.filters"
  "云驿GUI.vcxproj"
  "app"
  "frontend"
  "dist"
  "webview2-sdk"
  "webview2"
  "third_party/httplib"
  "third_party/nlohmann_json"
  "third_party/vcpkg_tmp"
  "third_party/openssl/openssl.nupkg"
)
for stale in "${STALE_PATHS[@]}"; do
  if git ls-files --error-unmatch "$stale" >/dev/null 2>&1; then
    echo "  移除废弃路径: $stale"
    git rm -r -f --quiet --ignore-unmatch -- "$stale" 2>/dev/null || true
  fi
done

# 移除 public 分支上不公开的文档（含闭源 app 层内部细节，仅 master 保留）
for stale in docs/CHANGELOG.md docs/Document.md docs/TROUBLESHOOTING.md; do
  if git ls-files --error-unmatch "$stale" >/dev/null 2>&1; then
    echo "  移除不公开文档: $stale"
    git rm -f --quiet -- "$stale" 2>/dev/null || true
  fi
done

echo "[3/4] 提交并推送 qinnai-qwq..."
git add -A -- "${PUBLIC_PATHS[@]}" .gitignore
if git diff --cached --quiet; then
  echo "  无变更，跳过提交"
else
  git commit -m "sync: 同步 master 开源部分到 public"
fi
# 先 fetch release 更新期望 SHA（上次推送后远程可能已变）
git fetch release 2>/dev/null || true
# 显式给出期望的远程 SHA：$PUSH_URL 是 URL 没有跟踪分支，裸 --force-with-lease 会报 stale info
LEASE_BASE="$(git rev-parse --verify refs/remotes/release/master)"
git push --force-with-lease="master:${LEASE_BASE}" "$PUSH_URL" public:master

echo "[4/4] 切回 master..."
git checkout master

echo "✅ 同步完成"
