#!/usr/bin/env bash
set -euo pipefail

PRESET="${1:-}"
REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

if [[ "$PRESET" != "asan" && "$PRESET" != "tidy" && "$PRESET" != "release" ]]; then
    echo "Usage: $0 <asan|tidy|release>" >&2
    exit 2
fi

case "$PRESET" in
    asan)
        BUILD_DIR="$REPO_ROOT/build/asan"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=RelWithDebInfo \
            -DOPENPORT2_ENABLE_ASAN=ON \
            -DOPENPORT2_BUILD_TESTS=ON \
            -DOPENPORT2_BUILD_TOOLS=ON
        cmake --build "$BUILD_DIR"
        ctest --test-dir "$BUILD_DIR" --output-on-failure
        echo "=== ASan+UBSan build & tests PASSED ==="
        ;;

    tidy)
        CLANG_TIDY="${CLANG_TIDY:-}"
        if [[ -z "$CLANG_TIDY" ]]; then
            if command -v clang-tidy >/dev/null 2>&1; then
                CLANG_TIDY="$(command -v clang-tidy)"
            elif [[ -x /opt/homebrew/opt/llvm/bin/clang-tidy ]]; then
                CLANG_TIDY="/opt/homebrew/opt/llvm/bin/clang-tidy"
            elif [[ -x /usr/local/opt/llvm/bin/clang-tidy ]]; then
                CLANG_TIDY="/usr/local/opt/llvm/bin/clang-tidy"
            else
                echo "clang-tidy not found on PATH" >&2
                exit 1
            fi
        fi

        BUILD_DIR="$REPO_ROOT/build/tidy"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
            -DOPENPORT2_ENABLE_ASAN=OFF \
            -DOPENPORT2_BUILD_TESTS=ON \
            -DOPENPORT2_BUILD_TOOLS=ON

        EXTRA_ARGS=()
        if [[ "$(uname -s)" == "Darwin" ]]; then
            SDK_PATH="$(xcrun --show-sdk-path)"
            EXTRA_ARGS+=("--extra-arg=-isysroot" "--extra-arg=$SDK_PATH")
        fi

        FILES="$(python3 -c 'import json, sys; db = json.load(open(sys.argv[1])); print("\n".join(sorted({e["file"] for e in db})))' "$BUILD_DIR/compile_commands.json")"
        COUNT=0
        while IFS= read -r file; do
            [[ -z "$file" ]] && continue
            echo "clang-tidy: $file"
            "$CLANG_TIDY" -p "$BUILD_DIR" "${EXTRA_ARGS[@]}" "$file"
            COUNT=$((COUNT + 1))
        done <<< "$FILES"
        echo "=== clang-tidy PASSED ($COUNT files) ==="
        ;;

    release)
        BUILD_DIR="$REPO_ROOT/build/release"
        cmake -S "$REPO_ROOT" -B "$BUILD_DIR" -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DOPENPORT2_ENABLE_ASAN=OFF \
            -DOPENPORT2_BUILD_TESTS=ON \
            -DOPENPORT2_BUILD_TOOLS=ON
        cmake --build "$BUILD_DIR"
        ctest --test-dir "$BUILD_DIR" --output-on-failure
        echo "=== Release build & tests PASSED ==="
        ;;
esac
