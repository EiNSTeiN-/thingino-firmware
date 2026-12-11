#!/bin/sh
set -eu

archive=$1
site=$2
revision=$3
subtree=sysdrv/drv_ko/wifi/hichannel

[ ! -f "$archive" ] || exit 0
mkdir -p "${archive%/*}"
work=$(mktemp -d "${archive}.XXXXXXXX")
trap 'rm -rf "$work"' EXIT
trap 'exit 1' HUP INT TERM

git init -q "$work/sdk"
git -C "$work/sdk" remote add origin "$site"
git -C "$work/sdk" config remote.origin.promisor true
git -C "$work/sdk" config remote.origin.partialclonefilter blob:none
git -C "$work/sdk" -c protocol.version=2 fetch --depth=1 --filter=blob:none origin "$revision"
test "$(git -C "$work/sdk" rev-parse FETCH_HEAD)" = "$revision"
git -C "$work/sdk" sparse-checkout set --no-cone "/$subtree/"
git -C "$work/sdk" -c core.autocrlf=false checkout --detach FETCH_HEAD

LC_ALL=C tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
	--mode='u=rwX,go=rX' --format=gnu -C "$work/sdk/$subtree" -cf "$work/source.tar" .
gzip -n -c "$work/source.tar" >"$work/source.tar.gz"
mv "$work/source.tar.gz" "$archive"
