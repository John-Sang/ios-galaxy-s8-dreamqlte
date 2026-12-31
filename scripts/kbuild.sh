#!/bin/bash
# xnu-8796.141.3 (iosxs8 patches) build on Linux for MACHINE_CONFIG=A5XELTE (placeholder for dreamqltechn port)
set -e -o pipefail
export XNU_SRC=/home/user/work/ios-s8/xnu
export XNUDEPS=/home/user/work/ios-s8/deps
export DARWIN_SDK=/home/user/work/sdks/iPhoneOS16.5.sdk
export XNU_CLANG_DIR=/home/user/work/toolchain/LLVM-19.1.7-Linux-X64/bin
export LD_LIBRARY_PATH=/home/user/work/toolchain/shimlib
export XNU_SDK_PATH=$XNUDEPS/sdk/iPhoneOS16.5.xnu.sdk
export XNU_PLATFORM_PATH=$XNUDEPS/sdk/Platforms/iPhoneOS.platform
export XNU_ARCH=arm64
export XNU_CPU_FLAGS=
export XNU_SDK_VERSION=16.5
export KERNEL_CONFIG=DEVELOPMENT
export MACHINE_CONFIG=DREAMQLTE
export ARCH_CONFIG=ARM64
export UPSTREAM_TAG=xnu-8796.141.3
export PATH="$XNUDEPS/host/bin:/home/user/local/bin:$XNU_CLANG_DIR:$PATH"
BD=/home/user/work/hackios-xnu-kernel/kernel/deps
K=/home/user/work/hackios-xnu-kernel/kernel
SL=$XNU_SDK_PATH/usr/local
cd "$XNUDEPS"
mkdir -p $SL/include/kernel/os $SL/include/os $SL/lib/kernel $SL/libexec
cp $XNUDEPS/AvailabilityVersions/availability.pl $SL/libexec/availability.pl
chmod +x $SL/libexec/availability.pl
{ host/bin/unifdef -DOS_FIREHOSE_SPI=1 -DKERNEL=1 libdispatch/os/firehose_buffer_private.h || [ $? -eq 1 ]; } | cat > $SL/include/kernel/os/firehose_buffer_private.h
cp libdispatch/src/firehose/firehose_types.defs $SL/include/kernel/os/firehose_types.defs 2>/dev/null || true

xnumake() {
	HOST_CC="clang -include $XNUDEPS/hostinc/hostcompat.h -I$XNUDEPS/hostinc -Wno-unused-command-line-argument -Wno-error=implicit-function-declaration"
	(cd "$XNU_SRC" && XNU_KERNEL_BUILD=1 make DEFAULT_TARGET=build SDKROOT=iphoneos ARCH_CONFIGS="$ARCH_CONFIG" MACHINE_CONFIGS="$MACHINE_CONFIG" \
		KERNEL_CONFIGS="$KERNEL_CONFIG" ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=$XNU_ARCH RC_DARWIN_KERNEL_VERSION=${UPSTREAM_TAG#xnu-} \
		BUILD_WERROR=0 BUILD_LTO=0 DO_CTFMERGE=0 BUILD_DSYM=0 PLUTIL=plutil \
		HOST_CC="$HOST_CC" \
		HOST_FLEX=flex HOST_BISON=bison HOST_GM4=m4 CC=xnu-clang CXX=xnu-clang++ LOGCOLORS=n OTHER_CFLAGS="-mcpu=cortex-a53 -march=armv8-a+crypto -DCONFIG_UBSAN_MINIMAL=1" "$@")
}

OBJECT=mach.$(printf '%s' "$KERNEL_CONFIG" | tr '[:upper:]' '[:lower:]').$(printf '%s' "$MACHINE_CONFIG" | tr '[:upper:]' '[:lower:]')
if [ "${1:-}" = "build" ]; then
	shift
	cd "$XNUDEPS"
	xnumake -j2 "$@" 2>&1 | tee "$XNUDEPS/build.log"
	ls -la "$XNU_SRC/BUILD/obj/$OBJECT" 2>/dev/null
else
	xnumake "$@" 2>&1 | tee "$XNUDEPS/last.log"
fi