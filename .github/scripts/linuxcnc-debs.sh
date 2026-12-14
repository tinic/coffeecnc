#!/bin/sh
# Downloads linuxcnc-uspace and linuxcnc-uspace-dev 2.9.10 for Debian 13 (trixie) and this
# machine's architecture (amd64 or arm64) into the directory given, for the CI builds.
#
# The files come from this repository's release linuxcnc-debs-2.9.10, a copy of linuxcnc.org's
# `trixie 2.9-uspace` packages: linuxcnc.org refuses GitHub's runners now and then. linuxcnc.org
# is tried only when the release cannot be reached. Each file must match its SHA256 below, the
# value in linuxcnc.org's Packages index (its InRelease is signed by the LinuxCNC Archive Signing
# Key, 0CE3E44425B11F871BBCC6F5E43B5A8E78CC2927; both are assets of the release too).
#
# A new LinuxCNC version needs a new release with the same assets and new values here.
set -eu

dir=$1
version=2.9.10
release=https://github.com/tinic/coffeecnc/releases/download/linuxcnc-debs-$version
arch=$(dpkg --print-architecture)
mirror=https://www.linuxcnc.org/dists/trixie/2.9-uspace/binary-$arch

case $arch in
  amd64)
    sums="8c71102765ca0df4d4e7b0a342848195f51f2d713e434500ff09c1a324f9d771  linuxcnc-uspace_${version}_amd64.deb
21185f7ce02bf59dfe6ace4b064f6787d41b184f902444c2d96aa89f010af50d  linuxcnc-uspace-dev_${version}_amd64.deb" ;;
  arm64)
    sums="5ae73409aa1229d0bceb3e9e017a5ed8cebc2c9e7fface91a23be40a1436ca85  linuxcnc-uspace_${version}_arm64.deb
82042f884ba51d843f375d911ed6b4e66951c8c86d35b366f079d071d097aa82  linuxcnc-uspace-dev_${version}_arm64.deb" ;;
  *)
    echo "No LinuxCNC packages for architecture $arch" >&2
    exit 1 ;;
esac

mkdir -p "$dir"
cd "$dir"
printf '%s\n' "$sums" | while read -r sum file; do
  for url in "$release/$file" "$mirror/$file"; do
    rm -f "$file"
    if curl -fsSL --retry 3 --retry-all-errors --connect-timeout 20 -o "$file" "$url" &&
      printf '%s  %s\n' "$sum" "$file" | sha256sum -c -; then
      continue 2
    fi
    echo "Not usable: $url" >&2
  done
  echo "No source left for $file" >&2
  exit 1
done
ls -l
