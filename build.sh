#!/bin/sh
set -eu
sdk=$(cd "$1" && pwd)
sm=$(cd "$2" && pwd)
cd "$(dirname "$0")"
common=../common
if [ -d common ]; then common=common; fi
dest=cstrike/addons/sourcemod
mkdir -p "$dest/extensions" "$dest/plugins" "$dest/data/srcdsprof" build
gcc -std=gnu99 -m32 -O2 -Wall -Wextra -fPIC -fvisibility=hidden -I"$common" -c "$common/profile.c" -o build/profile.o
g++ -std=c++17 -m32 -O2 -fno-rtti -fno-exceptions -fPIC -fvisibility=hidden -D_LINUX -DPOSIX -DLINUX \
    -Isrc -I"$common" -I"$sdk/public" -I"$sdk/public/amtl" -I"$sdk/public/amtl/amtl" -I"$sdk/sourcepawn/include" \
    -shared -static-libstdc++ -static-libgcc -Wl,-z,defs,-z,noexecstack -o "$dest/extensions/srcdsprof.ext.so" \
    "$sdk/public/smsdk_ext.cpp" src/extension.cpp build/profile.o -ldl -lrt -pthread
compiler="$sm/scripting/spcomp64"
if [ ! -x "$compiler" ]; then cp "$compiler" build/spcomp64; chmod 755 build/spcomp64; compiler=build/spcomp64; fi
"$compiler" src/srcdsprof.sp "-i$sm/scripting/include" "-o$dest/plugins/srcdsprof.smx"
out="$PWD/$dest/data/srcdsprof/srcdsprof-upload"
(cd "$common/uploader" && go test ./... && CGO_ENABLED=0 GOOS=linux GOARCH=386 go build -trimpath -buildvcs=false -ldflags="-s -w" -o "$out" .)
