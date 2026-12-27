# -------------------------------------------------------------------
# OpenSSL built from source for macOS arm64
#
# Source:
#   https://github.com/openssl/openssl/releases/tag/openssl-4.0.3
#
# The same release and the same approach as openssl_linux.BUILD: OpenSSL's
# own Configure + make run inside a genrule, and only the static libraries
# and the generated public headers come back out.
#
# Static on purpose. Linking Homebrew's openssl@3 recorded the absolute
# path /opt/homebrew/opt/openssl@3/lib/libssl.3.dylib in
# libnetwork_kernel.dylib, so the library only loaded on a Mac that had
# that formula installed.
#
# Host tools the genrule needs: perl, make and a C compiler. All three come
# with macOS and the Xcode command line tools.
#
# The deployment target matches the Unity player's macOSTargetOSVersion.
# -------------------------------------------------------------------

package(default_visibility = ["//visibility:public"])

# Every public header that ships as a .h.in template. The genrule writes
# each one's configured .h under generated/, keeping the include/openssl/
# layout so `#include <openssl/ssl.h>` resolves through the includes below.
OPENSSL_GENERATED_HEADERS = [
    template[:-len(".in")]
    for template in glob(["include/openssl/*.h.in"])
]

# The object tree goes in the action's own sandbox directory, which Bazel
# discards when the action ends.
genrule(
    name = "openssl_build",
    srcs = glob(["**"]),
    outs = [
        "lib/libssl.a",
        "lib/libcrypto.a",
    ] + ["generated/" + header for header in OPENSSL_GENERATED_HEADERS],
    cmd = """
set -euo pipefail
SRC_DIR="$$(cd "$$(dirname "$(location Configure)")" && pwd)"
OUT_DIR="$$(pwd)/$(RULEDIR)"
mkdir -p openssl_object_tree
cd openssl_object_tree
if ! perl "$$SRC_DIR/Configure" darwin64-arm64-cc no-shared no-tests \
        -mmacosx-version-min=12.0 > build.log 2>&1 ||
   ! make -j"$$(/usr/sbin/sysctl -n hw.ncpu)" build_libs >> build.log 2>&1; then
    tail -n 80 build.log >&2
    exit 1
fi
mkdir -p "$$OUT_DIR/lib"
cp libssl.a libcrypto.a "$$OUT_DIR/lib/"
for header in {headers}; do
    mkdir -p "$$OUT_DIR/generated/$$(dirname "$$header")"
    cp "$$header" "$$OUT_DIR/generated/$$header"
done
""".replace("{headers}", " ".join(OPENSSL_GENERATED_HEADERS)),
)

cc_library(
    name = "openssl",
    srcs = [
        "lib/libssl.a",
        "lib/libcrypto.a",
    ],
    hdrs = glob(["include/openssl/*.h"]) +
           ["generated/" + header for header in OPENSSL_GENERATED_HEADERS],
    includes = [
        "generated/include",
        "include",
    ],
    linkstatic = True,
)
