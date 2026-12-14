#!/usr/bin/env bash
# 下载预编译 LLVM/Clang 静态工具链 release asset 并解压到目标目录。
# 用法: tools/fetch_llvm.sh [version] [dest_dir] [build_type]
#   version    LLVM 版本，默认 23.1.3
#   dest_dir   解压目录，默认 .toolchain（debug 时 .toolchain-debug）
#   build_type release|debug，默认 release
# 环境变量: LOGC_LLVM_VERSION / LOGC_LLVM_DEST / LOGC_LLVM_BUILD_TYPE / LOGC_DISABLE_SSL / GH_TOKEN
# 产出: <dest>/lib/cmake/{llvm,clang} 等，供 find_package 复用；
#       debug 另下载 LLVM 源码树到 <dest>/llvm-src（供调试器源码映射）。
set -euo pipefail

VER="${1:-${LOGC_LLVM_VERSION:-23.1.3}}"
BUILD="${3:-${LOGC_LLVM_BUILD_TYPE:-release}}"
case "$BUILD" in
  release) ;;
  debug)   ;;
  *) echo "unknown build_type: $BUILD (use release|debug)" >&2; exit 1 ;;
esac
DEST="${2:-${LOGC_LLVM_DEST:-}}"
if [ -z "$DEST" ]; then
  [ "$BUILD" = "debug" ] && DEST=".toolchain-debug" || DEST=".toolchain"
fi

case "$(uname -s)" in
  Linux*)  PLAT=linux;  ARCH=x86_64 ;;
  MINGW*|MSYS*|CYGWIN*) PLAT=windows; ARCH=x86_64 ;;
  Darwin*) PLAT=macos
           # macos-latest runner 是 arm64（Apple Silicon）；Intel Mac 仍按 x86_64 取
           case "$(uname -m)" in
             arm64|aarch64) ARCH=arm64 ;;
             *)             ARCH=x86_64 ;;
           esac ;;
  *) echo "unsupported platform: $(uname -s)" >&2; exit 1 ;;
esac
# 调试/特殊场景可显式覆盖架构（资产名按平台+架构区分）
ARCH="${LOGC_LLVM_ARCH:-$ARCH}"

TAG="toolchain-llvm-${VER}"
REPO="${GITHUB_REPOSITORY:-javenleeCH/logcommenter}"
mkdir -p "$DEST"

download_and_extract() {
  local asset="$1" dest="$2"
  local TMP ZIP URL
  TMP="$(mktemp -d)"; ZIP="$TMP/$asset"
  echo "[fetch_llvm] downloading $asset (build=$BUILD) ..."
  # 优先用 gh（GitHub runner 自带，自动处理 release asset 重定向与鉴权）；
  # 否则 curl，并对所有错误（含连接重置）重试。
  if command -v gh >/dev/null 2>&1 && [ -n "${GH_TOKEN:-${GITHUB_TOKEN:-}}" ]; then
    (cd "$TMP" && gh release download "$TAG" --repo "$REPO" --pattern "$asset" --clobber)
  else
    # 单一 SSL 开关：LOGC_DISABLE_SSL=1 时跳过证书校验
    INSECURE=()
    if [ "${LOGC_DISABLE_SSL:-0}" = "1" ]; then INSECURE=(-k); fi
    AUTH=()
    if [ -n "${GH_TOKEN:-${GITHUB_TOKEN:-}}" ]; then
      AUTH=(-H "Authorization: Bearer ${GH_TOKEN:-${GITHUB_TOKEN}}")
    fi
    URL="https://github.com/${REPO}/releases/download/${TAG}/${asset}"
    curl -fL --retry 5 --retry-all-errors --retry-delay 5 --connect-timeout 30 \
      "${INSECURE[@]}" "${AUTH[@]}" "$URL" -o "$ZIP"
  fi
  [ -f "$ZIP" ] || ZIP="$(find "$TMP" -name '*.zip' -print -quit)"
  [ -n "$ZIP" ] && [ -f "$ZIP" ] || { echo "[fetch_llvm] download failed: $asset" >&2; exit 1; }
  echo "[fetch_llvm] downloaded $(du -h "$ZIP" | cut -f1)"
  # Windows: 必须用 PowerShell 解压（toolchain 用 Compress-Archive 打包，zip 条目
  # 用反斜杠作路径分隔符，Git-bash 的 unzip/bsdtar 不认）。
  # 优先 pwsh + ZipFile API：Windows PowerShell 5.1 的 Expand-Archive 模块在
  # runner 上会调 .NET Framework 不存在的 3 参 ExtractToDirectory 重载，
  # 报错但退出码 0（非终止错误），解压空目录却"成功"——configure 才炸。
  if [ "$PLAT" = "windows" ]; then
    local WINZIP WINDEST PS
    WINZIP=$(cygpath -w "$ZIP"); WINDEST=$(cygpath -w "$dest")
    if command -v pwsh >/dev/null 2>&1; then
      pwsh -NoProfile -Command "\$ErrorActionPreference='Stop'; Add-Type -AssemblyName System.IO.Compression.FileSystem; [System.IO.Compression.ZipFile]::ExtractToDirectory('$WINZIP','$WINDEST',\$true)"
    else
      powershell -NoProfile -Command "\$ErrorActionPreference='Stop'; Expand-Archive -LiteralPath '$WINZIP' -DestinationPath '$WINDEST' -Force"
    fi
    # 解压必须真正产出文件：空目录视为失败（防"报错但退出码 0"再次漏网）
    if [ -z "$(ls -A "$dest" 2>/dev/null)" ]; then
      echo "[fetch_llvm] extraction produced no files: $dest" >&2; exit 1
    fi
  elif command -v unzip >/dev/null 2>&1; then
    unzip -q "$ZIP" -d "$dest"
  else
    echo "no extraction tool available (need unzip)" >&2; exit 1
  fi
  rm -rf "$TMP"
}

if [ "$BUILD" = "debug" ]; then
  # debug：三份 asset —— libs（.a/.lib+config）、headers（include+clang 内置头）、src（源码树）
  download_and_extract "llvm-clang-${PLAT}-${ARCH}-${VER}-debug-libs.zip" "$DEST"
  download_and_extract "llvm-clang-${PLAT}-${ARCH}-${VER}-debug-headers.zip" "$DEST"
  mkdir -p "$DEST/llvm-src"
  download_and_extract "llvm-clang-${VER}-src.zip" "$DEST/llvm-src"
else
  # release：单 asset（库 + 头 + config + clang 内置头）
  download_and_extract "llvm-clang-${PLAT}-${ARCH}-${VER}.zip" "$DEST"
fi

echo "[fetch_llvm] installed to $DEST"
echo "LLVM_DIR=$DEST/lib/cmake/llvm"
echo "Clang_DIR=$DEST/lib/cmake/clang"
if [ "$BUILD" = "debug" ]; then
  echo "[fetch_llvm] LLVM source tree at: $DEST/llvm-src (for debugger source mapping)"
fi
