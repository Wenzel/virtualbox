#!/bin/bash
# Build and test the headless OSE Debian packages in containers. Only Docker and git are needed.
# Usage: build-deb.sh [OUTPUT_DIR]       (default: out/packages)
# env: UBUNTU=26.10       Ubuntu release to build for, must be in ../distributions_deb
#      RELEASE_TAG=<tag>  vmi-v<VirtualBox version>-<package revision>, e.g. vmi-v7.2.97-1.
#                         Without it the package gets a snapshot version from the HEAD commit.
#      JOBS=<n>           parallel compile jobs and CPU limit (default: all CPUs)
#      INCREMENTAL=1      keep out/debian from the previous build (same UBUNTU only)
set -euo pipefail
HERE=$(dirname "$(realpath "$0")")
SRC=$(realpath "$HERE/../../../../..")
UBUNTU=${UBUNTU:-26.10}
JOBS=${JOBS:-$(nproc)}
IMAGE=vbox-deb:$UBUNTU

kmk_version() { sed -n "s/^VBOX_VERSION_$1 *= *//p" "$SRC/Version.kmk"; }
VERSION=$(kmk_version MAJOR).$(kmk_version MINOR).$(kmk_version BUILD)
if [ -n "${RELEASE_TAG:-}" ]; then
  [[ "$RELEASE_TAG" =~ ^vmi-v([0-9.]+)-([1-9][0-9]*)$ && "${BASH_REMATCH[1]}" == "$VERSION" ]] \
    || { echo "RELEASE_TAG '$RELEASE_TAG' is not vmi-v$VERSION-<revision>" >&2; exit 1; }
  SUFFIX="-${BASH_REMATCH[2]}+vmi"
else
  # Revision 0, so that every release of this VirtualBox version is an upgrade.
  SUFFIX="-0+vmi.$(TZ=UTC git -C "$SRC" log -1 --date=format-local:%Y%m%d%H%M --format=%cd.g%h --abbrev=10)"
fi
# In a git clone, kmk takes the revision from the HEAD commit message, where only Oracle's commits have one.
SVN_REV=$(sed -n 's/^ *VBOX_SVN_REV_CONFIG_FALLBACK := .*\$Rev: \([0-9]*\) .*/\1/p' "$SRC/Config.kmk")
[ -n "$SVN_REV" ] || { echo "no revision in Config.kmk" >&2; exit 1; }

DEST=${1:-$SRC/out/packages}
mkdir -p "$SRC/out" "$DEST"; DEST=$(realpath "$DEST")
[ -f "$SRC/kBuild/kBuild/header.kmk" ] || git -C "$SRC" submodule update --init kBuild
docker build --network host --build-arg "UBUNTU=$UBUNTU" -t "$IMAGE" "$HERE"
[ -n "${INCREMENTAL:-}" ] || rm -rf "$SRC/out/debian"
PKG=$(mktemp -d "$SRC/out/pkg.XXXXXX"); trap 'rm -rf "$PKG"' EXIT
chmod 755 "$PKG"

in_container() { docker run --rm --init --cpus "$JOBS" --user "$(id -u):$(id -g)" -e HOME=/tmp -v "$SRC:$SRC" -w "$SRC" "$@"; }

# Hardening is on by default. Compile unprivileged, package under fakeroot.
in_container -e OSE=1 -e HEADLESS=1 -e WITHOUTADDITIONS=1 -e WITHOUTDOCS=1 -e NOJAVA=1 -e NOWEBSVC=1 \
    -e JOBS="$JOBS" -e PKGDIR="$PKG" -e NOSUBVER=1 -e VERSUFFIX="$SUFFIX" -e svn_revision="$SVN_REV" "$IMAGE" bash -ec '
  R=src/VBox/Installer/linux/debian/rules
  make -f $R build
  fakeroot make -f $R binary'

# The package ships the kernel modules as source: check that they compile for the distribution kernel.
in_container -e PKG="$PKG" "$IMAGE" bash -ec '
  dpkg-deb -x "$PKG"/virtualbox-7.2_*.deb /tmp/pkg
  strings -a /tmp/pkg/usr/lib/virtualbox/VBoxVMM.so | grep -q "VBoxVMI" || { echo "VBoxVMM.so has no VBoxVMI server" >&2; exit 1; }
  for build in /lib/modules/*/build; do
    ver=$(basename "$(dirname "$build")")
    cp -r /tmp/pkg/usr/share/virtualbox/src/vboxhost /tmp/mod-$ver
    make -C /tmp/mod-$ver KERN_DIR=$build KERN_VER=$ver -j"$(nproc)"
    modinfo -F vermagic /tmp/mod-$ver/vboxdrv.ko /tmp/mod-$ver/vboxnetflt.ko /tmp/mod-$ver/vboxnetadp.ko
  done'

docker run --rm --network host --cpus "$JOBS" -v "$PKG:/pkg:ro" -v "$HERE/test-install.sh:/test-install.sh:ro" \
    "ubuntu:$UBUNTU" bash /test-install.sh /pkg

# GitHub replaces "~" in release asset names, which would break the checksum files.
cd "$DEST"
for f in "$PKG"/*.deb; do
  name=$(basename "$f"); name=${name/"~headless~Ubuntu~"*_amd64/_ubuntu${UBUNTU}_amd64}
  install -m 0644 "$f" "$name"
  sha256sum "$name" | tee "$name.sha256"
done
