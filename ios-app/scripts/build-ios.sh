#!/usr/bin/env bash
set -euo pipefail

app=$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)
root=$(dirname "$app")
build="$app/build"
framework="$app/Frameworks/Ts6usbcore.xcframework"
mobile_version=v0.0.0-20261210021432-8278c22f72ca

fail() { echo "build-ios: $*" >&2; exit 1; }
[[ $(uname -s) == Darwin ]] || fail "Run on macOS with full Xcode installed."
command -v go >/dev/null || fail "Install Go as specified in go-core/go.mod."
command -v xcodebuild >/dev/null || fail "Install Xcode and select it with xcode-select."
sdk=$(xcrun --sdk iphoneos --show-sdk-path)
if ! command -v xcodegen >/dev/null; then
    command -v brew >/dev/null || fail "Install Homebrew or XcodeGen."
    brew install xcodegen
fi

cd "$app"
mkdir -p "$app/Frameworks" "$build/bin"
stage=$(mktemp -d "$build/stage.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
export GOWORK=off GOBIN="$build/bin"
export PATH="$GOBIN:$PATH"
go version
xcodebuild -version
xcodegen --version
plutil -lint Sources/Info.plist WidgetExtension/Info.plist BroadcastExtension/Info.plist
swift_args=(-typecheck -parse-as-library -swift-version 5 -sdk "$sdk" -target arm64-apple-ios16.2)
xcrun swiftc "${swift_args[@]}" Sources/*.swift Shared/*.swift Audio/*.swift
xcrun swiftc "${swift_args[@]}" -application-extension BroadcastExtension/*.swift Audio/*.swift
xcrun swiftc "${swift_args[@]}" -application-extension WidgetExtension/*.swift Shared/*.swift

install_tool() {
    local name=$1
    if [[ ! -x "$GOBIN/$name" ]] ||
        ! go version -m "$GOBIN/$name" | grep -Fq "$mobile_version"; then
        go install "golang.org/x/mobile/cmd/$name@$mobile_version"
    fi
}
install_tool gomobile
gomobile init
# Some gomobile versions install gobind@latest during init. Match the generator to the library.
install_tool gobind

# gomobile needs x/mobile in the module graph. Keep go.mod and go.sum untouched in the checkout.
cp -R "$root/go-core" "$stage/go-core"
ln -s "$app" "$stage/ios-app"
(
    cd "$stage/go-core"
    go get -tool "golang.org/x/mobile/cmd/gobind@$mobile_version"
    gomobile bind -target=ios -iosversion=16.2 -o ../ios-app/Frameworks/Ts6usbcore.xcframework .
)

# Check the real Clang-imported names, Swift throws conversion and delegate conformance.
[[ -d "$framework/ios-arm64/Ts6usbcore.framework" ]] || fail "Missing arm64 device slice."
xcrun swiftc "${swift_args[@]}" -F "$framework/ios-arm64" -D REQUIRE_TS6_CORE Sources/*.swift Shared/*.swift Audio/*.swift
xcodegen generate
xcodebuild -project TS6USBStream.xcodeproj -scheme TS6USBStream \
    -configuration Release -sdk iphoneos -destination 'generic/platform=iOS' \
    -derivedDataPath "$build/DerivedData" \
    CODE_SIGNING_ALLOWED=NO CODE_SIGNING_REQUIRED=NO \
    'SWIFT_ACTIVE_COMPILATION_CONDITIONS=$(inherited) REQUIRE_TS6_CORE' build

product="$build/DerivedData/Build/Products/Release-iphoneos/TS6USBStream.app"
[[ -x "$product/TS6USBStream" ]] || fail "Missing device executable."
widget="$product/PlugIns/TS6USBStreamWidget.appex"
[[ -d "$widget" && -x "$widget/TS6USBStreamWidget" ]] || fail "Missing embedded Live Activity widget."
plutil -lint "$widget/Info.plist"
broadcast="$product/PlugIns/TS6USBStreamBroadcast.appex"
[[ -d "$broadcast" && -x "$broadcast/TS6USBStreamBroadcast" ]] || fail "Missing embedded broadcast extension."
plutil -lint "$broadcast/Info.plist"
mkdir "$stage/Payload"
ditto "$product" "$stage/Payload/TS6USBStream.app"
(
    cd "$stage"
    zip -qry TS6USBStream-unsigned.ipa Payload
    unzip -tq TS6USBStream-unsigned.ipa
    mv -f TS6USBStream-unsigned.ipa "$build/"
)
echo "Built $build/TS6USBStream-unsigned.ipa"
