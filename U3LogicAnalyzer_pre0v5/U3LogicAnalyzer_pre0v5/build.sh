#!/bin/bash
# ============================================================================
# build.sh - CH32H417 LogicAnalyzer Build + Package
# Usage:
#   ./build.sh              # Build only
#   ./build.sh --package    # Build + create dist/LogicAnalyzer/ package
#   ./build.sh --clean      # Clean build
# ============================================================================

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
BUILD_DIR="${SCRIPT_DIR}/build_cmake"
PREFIX="${SCRIPT_DIR}/install"
DIST_DIR="${SCRIPT_DIR}/dist/LogicAnalyzer"
CLEAN=0
PACKAGE=0

# Ensure UCRT64 tools in PATH on MSYS2
export MSYSTEM="${MSYSTEM:-UCRT64}"
if [[ "$OSTYPE" == "msys" ]] || [[ -n "$MSYSTEM" ]]; then
    export PATH="/ucrt64/bin:/ucrt64/qt5-static/bin:/usr/bin:$PATH"
fi

# Auto-detect Ninja generator
CMAKE_GEN=""
if command -v ninja >/dev/null 2>&1; then
    CMAKE_GEN="-G Ninja"
fi

for arg in "$@"; do
    case $arg in
        --clean) CLEAN=1 ;;
        --package) PACKAGE=1 ;;
        --prefix) PREFIX="$2"; shift ;;
    esac
    shift 2>/dev/null || true
done

echo "============================================"
echo " CH32H417 LogicAnalyzer Build"
echo "============================================"
echo "Source:  $SCRIPT_DIR"
echo "Build:   $BUILD_DIR"
echo "Install: $PREFIX"
[ $PACKAGE -eq 1 ] && echo "Package: $DIST_DIR"
echo ""

if [ $CLEAN -eq 1 ]; then
    echo "[CLEAN] Removing build directory..."
    rm -rf "$BUILD_DIR"
fi

mkdir -p "$BUILD_DIR"
cd "$BUILD_DIR"

# MinGW detection
MINGW_EXTRA=""
if [[ "$OSTYPE" == "msys" ]] || [[ "$OSTYPE" == "cygwin" ]] || [[ -n "$MSYSTEM" ]]; then
    echo "Detected Windows/MinGW build environment"
    MINGW_EXTRA="-DWIN32=ON"
fi

# ============================================================================
# Step 1: libsigrok (CH32H417 + Demo)
# ============================================================================
echo ""
echo "===== Step 1/4: libsigrok (CH32H417 + Demo) ====="

mkdir -p libsigrok_build && cd libsigrok_build
cmake $CMAKE_GEN "${SCRIPT_DIR}/libsigrok" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_BUILD_TYPE=Release \
    -DDISABLE_WERROR=ON \
    -DCMAKE_C_FLAGS="-Wno-error" $MINGW_EXTRA
cmake --build . -j$(nproc 2>/dev/null || echo 4)
cmake --install .
echo "[OK] libsigrok"

# ============================================================================
# Step 2: libsigrokcxx (C++ bindings)
# ============================================================================
echo ""
echo "===== Step 2/4: libsigrokcxx ====="

cd "$BUILD_DIR" && mkdir -p libsigrokcxx_build && cd libsigrokcxx_build
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH}"
cmake $CMAKE_GEN "${SCRIPT_DIR}/libsigrok/bindings/cxx" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$PREFIX" $MINGW_EXTRA
cmake --build . -j$(nproc 2>/dev/null || echo 4)
cmake --install .
echo "[OK] libsigrokcxx"

# ============================================================================
# Step 3: libsigrokdecode
# ============================================================================
echo ""
echo "===== Step 3/4: libsigrokdecode ====="

cd "$BUILD_DIR" && mkdir -p libsigrokdecode_build && cd libsigrokdecode_build
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:${PKG_CONFIG_PATH}"
cmake $CMAKE_GEN "${SCRIPT_DIR}/libsigrokdecode" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_BUILD_TYPE=Release \
    -DDISABLE_WERROR=ON \
    -DCMAKE_C_FLAGS="-Wno-error" $MINGW_EXTRA
cmake --build . -j$(nproc 2>/dev/null || echo 4)
cmake --install .
echo "[OK] libsigrokdecode"

# ============================================================================
# Step 4: LogicAnalyzer
# ============================================================================
echo ""
echo "===== Step 4/4: LogicAnalyzer ====="

# Generate .qm translation files from .ts sources
if ls "${SCRIPT_DIR}/pulseview/l10n/"*.ts >/dev/null 2>&1; then
    echo "  Generating translations..."
    export PATH="/ucrt64/qt5-static/bin:$PATH"
    for ts in "${SCRIPT_DIR}/pulseview/l10n/"*.ts; do
        [ -f "$ts" ] && lrelease "$ts" -qm "${ts%.ts}.qm" 2>/dev/null || true
    done
    echo "  [OK] Translations generated"
fi

cd "$BUILD_DIR" && mkdir -p logicanalyzer_build && cd logicanalyzer_build
export PKG_CONFIG_PATH="$PREFIX/lib/pkgconfig:/ucrt64/qt5-static/lib/pkgconfig:/ucrt64/lib/pkgconfig:${PKG_CONFIG_PATH}"
cmake $CMAKE_GEN "${SCRIPT_DIR}/pulseview" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_PREFIX_PATH="$PREFIX;/ucrt64/qt5-static" \
    -DSTATIC_PKGDEPS_LIBS=OFF \
    -DENABLE_DECODE=ON \
    -DENABLE_FLOW=OFF \
    -DENABLE_TESTS=OFF \
    -DENABLE_SIGNALS=OFF \
    -DDISABLE_WERROR=ON $MINGW_EXTRA
cmake --build . -j$(nproc 2>/dev/null || echo 4)

# Deploy DLLs and create run.bat in build dir
echo ""
echo "  Deploying DLLs..."
PVDIR="$BUILD_DIR/logicanalyzer_build"
for dll in libsigrok.dll libsigrokcxx.dll libsigrokdecode.dll; do
    cp "$PREFIX/bin/$dll" "$PVDIR/" 2>/dev/null || true
    cp "$BUILD_DIR/libsigrok_build/$dll" "$PVDIR/" 2>/dev/null || true
    cp "$BUILD_DIR/libsigrokdecode_build/$dll" "$PVDIR/" 2>/dev/null || true
done
for dll in libglib-2.0-0.dll libglibmm-2.4-1.dll libgobject-2.0-0.dll \
    libsigc-2.0-0.dll libstdc++-6.dll libwinpthread-1.dll \
    libgcc_s_seh-1.dll libgmodule-2.0-0.dll libusb-1.0.dll libhidapi-0.dll \
    libintl-8.dll libiconv-2.dll libpcre2-8-0.dll libffi-8.dll \
    libzip.dll libbz2-1.dll liblzma-5.dll zlib1.dll libz-1.dll libzstd.dll libpython3.14.dll; do
    cp "/ucrt64/bin/$dll" "$PVDIR/" 2>/dev/null || true
done

# Create run.bat for build dir
cat > "$PVDIR/run.bat" << 'RBEOF'
@echo off
cd /d "%~dp0"
set "PATH=%~dp0;%PATH%"
set "PYTHONHOME=%~dp0python-portable"
set "SIGROKDECODE_DIR=%~dp0decoders"
if exist "..\..\install\share\libsigrokdecode\decoders" (
    set "SIGROKDECODE_DIR=..\..\install\share\libsigrokdecode\decoders"
    set "PYTHONHOME="
)
start "" "LogicAnalyzer.exe"
RBEOF

echo "  $(ls "$PVDIR"/*.dll 2>/dev/null | wc -l) DLLs, run.bat created"

# Strip debug symbols (cuts exe size ~60%, no runtime impact)
echo "  Stripping debug symbols..."
strip "$PVDIR/LogicAnalyzer.exe" 2>/dev/null || echo "  (strip not available, skipping)"
echo "  $(du -sh "$PVDIR/LogicAnalyzer.exe" | cut -f1) after strip"

echo ""
echo "===== BUILD COMPLETE ====="
echo "  LogicAnalyzer.exe: $BUILD_DIR/logicanalyzer_build/LogicAnalyzer.exe"
echo ""

# ============================================================================
# Package: create self-contained distribution
# ============================================================================
if [ $PACKAGE -eq 1 ]; then
    echo "===== Packaging to $DIST_DIR ====="
    rm -rf "$DIST_DIR"
    mkdir -p "$DIST_DIR"

    # 1. Copy exe
    cp "$BUILD_DIR/logicanalyzer_build/LogicAnalyzer.exe" "$DIST_DIR/"
    echo "  LogicAnalyzer.exe"

    # 2. Copy our DLLs
    for dll in libsigrok.dll libsigrokcxx.dll libsigrokdecode.dll; do
        cp "$PREFIX/bin/$dll" "$DIST_DIR/" 2>/dev/null || \
        cp "$BUILD_DIR/libsigrok_build/$dll" "$DIST_DIR/" 2>/dev/null || \
        cp "$BUILD_DIR/libsigrokdecode_build/$dll" "$DIST_DIR/" 2>/dev/null || true
        [ -f "$DIST_DIR/$dll" ] && echo "  $dll"
    done

    # 3. Copy system DLLs
    echo "  System DLLs..."
    for dll in \
        libglib-2.0-0.dll libglibmm-2.4-1.dll libgobject-2.0-0.dll \
        libsigc-2.0-0.dll libstdc++-6.dll libwinpthread-1.dll \
        libgcc_s_seh-1.dll libgmodule-2.0-0.dll \
        libusb-1.0.dll libhidapi-0.dll \
        libintl-8.dll libiconv-2.dll libpcre2-8-0.dll libffi-8.dll \
        libzip.dll libbz2-1.dll liblzma-5.dll \
        zlib1.dll libz-1.dll libzstd.dll libpython3.14.dll; do
        cp "/ucrt64/bin/$dll" "$DIST_DIR/" 2>/dev/null || true
    done

    # 4. Copy Python standard library (needed for protocol decoders)
    echo "  Python standard library..."
    PYTHON_SRC="/ucrt64/lib/python3.14"
    if [ -d "$PYTHON_SRC" ]; then
        mkdir -p "$DIST_DIR/python-portable/lib/python3.14"
        if [ -d "$PYTHON_SRC/lib-dynload" ]; then
            cp -r "$PYTHON_SRC/lib-dynload" "$DIST_DIR/python-portable/lib/python3.14/"
        fi
        for dir in asyncio collections compression concurrent ctypes distutils email encodings \
                   html http importlib json lib logging multiprocessing pathlib \
                   pydoc_data re sqlite3 string sysconfig tomllib unittest urllib \
                   wsgi xml xmlrpc zipfile zoneinfo \
                   _collections_abc.py _compat_pickle.py _py_abc.py _pydatetime.py \
                   _pydecimal.py _pyio.py _pylong.py _py_warnings.py _sitebuiltins.py \
                   _strptime.py _sysconfigdata__win32_.py _sysconfig_vars__win32_.json \
                   _threading_local.py _weakrefset.py __future__.py site.py \
                   abc.py annotationlib.py argparse.py ast.py base64.py bisect.py bz2.py \
                   calendar.py cgi.py codecs.py configparser.py contextlib.py contextvars.py \
                   copy.py copyreg.py csv.py dataclasses.py datetime.py decimal.py difflib.py \
                   dis.py enum.py fnmatch.py fractions.py functools.py genericpath.py getopt.py \
                   gettext.py glob.py gzip.py hashlib.py heapq.py hmac.py inspect.py io.py \
                   ipaddress.py keyword.py linecache.py locale.py lzma.py math.py mimetypes.py \
                   ntpath.py numbers.py opcode.py operator.py os.py pickle.py pkgutil.py \
                   platform.py plistlib.py posixpath.py pprint.py queue.py random.py reprlib.py \
                   runpy.py secrets.py selectors.py shlex.py shutil.py signal.py socket.py \
                   sre_compile.py sre_constants.py sre_parse.py ssl.py stat.py statistics.py \
                   stringprep.py struct.py subprocess.py tarfile.py tempfile.py textwrap.py \
                   threading.py token.py tokenize.py traceback.py types.py typing.py uuid.py \
                   warnings.py weakref.py zipimport.py; do
            cp -r "$PYTHON_SRC/$dir" "$DIST_DIR/python-portable/lib/python3.14/" 2>/dev/null || true
        done
        echo "    $(find "$DIST_DIR/python-portable" -type f | wc -l) files"
    fi

    # 5. Copy protocol decoders
    echo "  Protocol decoders..."
    DECODERS_SRC="$PREFIX/share/libsigrokdecode/decoders"
    if [ -d "$DECODERS_SRC" ]; then
        cp -r "$DECODERS_SRC" "$DIST_DIR/decoders"
        echo "    $(ls "$DIST_DIR/decoders" | wc -l) decoders"
    fi

    echo ""
    echo "===== PACKAGE COMPLETE ====="
    echo "  $DIST_DIR/"
    echo ""
    echo "To distribute: copy the entire dist/LogicAnalyzer/ folder."
    echo "To run: double-click LogicAnalyzer.exe"
fi

