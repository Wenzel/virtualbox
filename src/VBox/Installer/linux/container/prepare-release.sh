#!/bin/bash
# Prepare a directory of packages from build-deb.sh for a GitHub release:
# replaces the .sha256 files with one SHA256SUMS and prints the release notes header.
# Usage: prepare-release.sh PACKAGE_DIR
set -euo pipefail
SRC=$(realpath "$(dirname "$(realpath "$0")")/../../../../..")
PROTOCOL=$(sed -n 's/^#define VMI_VERSION  *UINT32_C(\([0-9]*\)).*/\1/p' "$SRC/include/VBox/vmm/vmi.h")
[ -n "$PROTOCOL" ] || { echo "no VMI_VERSION in vmi.h" >&2; exit 1; }
cd "$1"
cat -- *.deb.sha256 | sha256sum --check --strict >&2
rm -- *.deb.sha256
sha256sum -- *.deb >SHA256SUMS
cat <<NOTES
VirtualBox with the VBoxVMI introspection server (**protocol version $PROTOCOL**), packaged for Ubuntu amd64.
Headless open source edition, hardened build: no GUI, Guest Additions, manual or Extension Pack.

> Unofficial build, not made or supported by Oracle.

Download the file for your Ubuntu release, then install it:

NOTES
for f in virtualbox-7.2_*_ubuntu*_amd64.deb; do
  ubuntu=${f##*_ubuntu}
  cat <<NOTES
**Ubuntu ${ubuntu%_amd64.deb}**
\`\`\`
sudo apt install ./$f
\`\`\`

NOTES
done
cat <<NOTES
- The kernel modules are compiled during installation and need the headers of the running kernel
  (\`linux-headers-\$(uname -r)\`). If they were missing, install them and run \`sudo /sbin/vboxconfig\`.
- With Secure Boot enabled, the modules must be signed with an enrolled key before they load.
- \`virtualbox-7.2-dbg_*.deb\` has the debug symbols and is optional.
- Check the downloads with \`sha256sum --check --ignore-missing SHA256SUMS\`.
NOTES
