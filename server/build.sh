#!/bin/sh
# MagicPower 检查服务（C++17）构建脚本
#
#   ./build.sh host                 宿主机构建（本机调试；读本机 /proc、/sys）
#   ./build.sh android [NDK 路径]   交叉构建 aarch64 Android 二进制（APK 内置）
#   ./build.sh test                 构建并运行单元测试 + HTTP 集成测试
#
# 环境变量：
#   NDK / ANDROID_NDK_HOME / ANDROID_NDK_ROOT   NDK 路径（android 模式必需）
#   ANDROID_API    目标 API，默认 29
#   CXX            宿主编译器，默认 clang++
#   OUT            产物路径
#
# 前端静态文件在构建期被嵌进二进制，部署时只需要这一个可执行文件。
set -eu

ROOT=$(cd "$(dirname "$0")" && pwd)
BUILD="$ROOT/build"
ANDROID_API=${ANDROID_API:-29}
CXX=${CXX:-clang++}
CXXFLAGS=${CXXFLAGS:--std=c++17 -O2 -Wall -Wextra -Wpedantic}

MODE=${1:-host}
if [ $# -gt 0 ]; then
    shift
fi

find_ndk() {
    if [ -n "${NDK:-}" ]; then echo "$NDK"; return; fi
    if [ -n "${ANDROID_NDK_HOME:-}" ]; then echo "$ANDROID_NDK_HOME"; return; fi
    if [ -n "${ANDROID_NDK_ROOT:-}" ]; then echo "$ANDROID_NDK_ROOT"; return; fi
    for candidate in \
        "$HOME/Android/Sdk/ndk/"* \
        "$HOME/Android/ndk/"* \
        "$HOME/ndk/"* \
        /opt/android-ndk* \
        /usr/local/android-ndk*; do
        if [ -d "$candidate" ]; then
            echo "$candidate"
            return
        fi
    done
}

usage() {
    sed -n '2,15p' "$0" | sed 's/^# \{0,1\}//'
}

# 生成嵌入式静态资源，并编译全部源文件。
compile() {
    output=$1
    shift
    mkdir -p "$(dirname "$output")" "$BUILD"
    python3 "$ROOT/tools/embed_assets.py" "$ROOT/static" "$BUILD/assets_embedded.cpp" >/dev/null
    $TOOL_CXX $CXXFLAGS $TOOL_FLAGS -I"$ROOT/src" -I"$BUILD" "$@" \
        "$BUILD/assets_embedded.cpp" -o "$output"
}

case "$MODE" in
host)
    TOOL_CXX=$CXX
    TOOL_FLAGS="-pthread"
    OUT=${OUT:-$BUILD/host/magicpower-check}
    compile "$OUT" "$ROOT"/src/*.cpp
    echo "构建完成: $OUT"
    ;;
android)
    NDK_DIR=${1:-$(find_ndk)}
    if [ -z "$NDK_DIR" ] || [ ! -d "$NDK_DIR/toolchains/llvm/prebuilt" ]; then
        echo "错误：找不到有效的 Android NDK。" >&2
        echo "      请设置 NDK=... 或传入路径，例如：" >&2
        echo "      ./build.sh android \$ANDROID_NDK_HOME" >&2
        exit 1
    fi

    PREBUILT="$NDK_DIR/toolchains/llvm/prebuilt/linux-x86_64"
    SYSROOT="$PREBUILT/sysroot"
    RT_DIR=$(ls -d "$PREBUILT"/lib/clang/*/lib/linux/aarch64 2>/dev/null | head -n 1)
    if [ -z "$RT_DIR" ]; then
        echo "错误：NDK 里找不到 aarch64 的 compiler-rt 库目录。" >&2
        exit 1
    fi

    # NDK 自带的 clang 有可能存在但不属于当前主机架构（例如在 arm64 上
    # 使用 x86_64 的 NDK），所以必须真的执行一次，而不是只看文件是否存在。
    if "$PREBUILT/bin/clang++" --version >/dev/null 2>&1; then
        TOOL_CXX="$PREBUILT/bin/clang++"
        TOOL_FLAGS="--target=aarch64-linux-android$ANDROID_API"
    else
        # NDK 自带的 clang 是 x86_64 主机的；在 arm64 上构建时用系统 clang
        # 指定 --target 与 NDK 的 sysroot / compiler-rt。
        TOOL_CXX=$CXX
        TOOL_FLAGS="--target=aarch64-linux-android$ANDROID_API --sysroot=$SYSROOT \
            -fuse-ld=lld --rtlib=compiler-rt --unwindlib=libunwind \
            -L$RT_DIR -L$SYSROOT/usr/lib/aarch64-linux-android/$ANDROID_API"
    fi

    # 静态链接 libc++：APK 里只有一个可执行文件，不能依赖设备上的
    # libc++_shared.so（不同 ROM 上不一定有）。bionic 的 libc/libm/libdl 动态链接。
    TOOL_FLAGS="$TOOL_FLAGS -static-libstdc++ -fPIE -pie -Wl,--strip-debug \
        -ffunction-sections -fdata-sections -Wl,--gc-sections"

    OUT=${OUT:-$BUILD/android/magicpower-check}
    SOURCES=$(ls "$ROOT"/src/*.cpp)
    compile "$OUT" $SOURCES
    echo "构建完成: $OUT"
    ;;
test)
    TOOL_CXX=$CXX
    TOOL_FLAGS="-pthread"
    OUT=${OUT:-$BUILD/tests/magicpower-tests}
    SOURCES=$(ls "$ROOT"/src/*.cpp | grep -v '/main\.cpp$')
    compile "$OUT" $SOURCES "$ROOT/tests/test_main.cpp"
    echo "运行测试: $OUT"
    "$OUT"
    ;;
*)
    usage
    exit 2
    ;;
esac
