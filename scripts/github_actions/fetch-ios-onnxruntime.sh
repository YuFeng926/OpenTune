#!/bin/bash
# Download ONNX Runtime 1.20.0 for iOS and unpack it as
# ThirdParty/onnxruntime-ios-1.20.0/{include,onnxruntime.xcframework}.
#
# download.onnxruntime.ai no longer presents a certificate for that hostname,
# so the CocoaPods archive cannot be fetched. The same 1.20.0 static
# xcframework (device, simulator, CoreML EP) is inside the official NuGet
# package, pinned by the same SHA-256 the macOS assembler already uses.
# Nothing here is written back to the repository.
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/../.." && pwd)"
VERSION="1.20.0"
URL="https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime/${VERSION}/microsoft.ml.onnxruntime.${VERSION}.nupkg"
SHA256="36dbafacb1bc532e92d02371bd70582a61105872561fc9982314854d1c7ebf72"
DEST="${ROOT}/ThirdParty/onnxruntime-ios-${VERSION}"
MARKER="${DEST}/onnxruntime.xcframework/ios-arm64/onnxruntime.framework/onnxruntime"

if [ -f "${MARKER}" ] && [ -f "${DEST}/include/onnxruntime_cxx_api.h" ] \
        && [ -f "${DEST}/include/coreml_provider_factory.h" ]; then
    echo "ONNX Runtime iOS ${VERSION} already present: ${DEST}"
    exit 0
fi

work="$(mktemp -d)"
trap 'rm -rf "${work}"' EXIT

archive="${work}/microsoft.ml.onnxruntime.${VERSION}.nupkg"
for attempt in 1 2 3 4 5; do
    if curl -fsSL --retry 3 --retry-delay 2 -o "${archive}" "${URL}"; then
        break
    fi
    if [ "${attempt}" -eq 5 ]; then
        echo "Download failed: ${URL}" >&2
        exit 1
    fi
    sleep $((attempt * 4))
done

actual="$(shasum -a 256 "${archive}" | awk '{print $1}')"
if [ "${actual}" != "${SHA256}" ]; then
    echo "ONNX Runtime NuGet SHA-256 mismatch: expected ${SHA256}, got ${actual}" >&2
    exit 1
fi

unzip -q "${archive}" -d "${work}/nupkg"
unzip -q "${work}/nupkg/runtimes/ios/native/onnxruntime.xcframework.zip" -d "${work}/xcf"

rm -rf "${DEST}"
mkdir -p "${DEST}"
mv "${work}/xcf/onnxruntime.xcframework" "${DEST}/"
cp -R "${DEST}/onnxruntime.xcframework/ios-arm64/onnxruntime.framework/Headers" "${DEST}/include"
cp "${work}/nupkg/LICENSE" "${DEST}/LICENSE"

test -f "${MARKER}"
test -f "${DEST}/onnxruntime.xcframework/ios-arm64_x86_64-simulator/onnxruntime.framework/onnxruntime"
test -f "${DEST}/include/onnxruntime_cxx_api.h"
test -f "${DEST}/include/coreml_provider_factory.h"
echo "ONNX Runtime iOS ${VERSION} unpacked to ${DEST}"
