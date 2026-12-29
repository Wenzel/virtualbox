#!/bin/bash
# Install the package in a clean Ubuntu container (run by build-deb.sh as: test-install.sh /pkg).
# Checks what fails silently otherwise: the /usr/bin wrappers and the kernel module build.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
apt-get update -qq
dpkg -i "$1"/virtualbox-7.2_*.deb >/dev/null 2>&1 || true   # unpacks; dependencies are missing
apt-get -y -f install >/tmp/apt.log 2>&1 || { tail -50 /tmp/apt.log; exit 1; }
dpkg -s virtualbox-7.2 | grep '^Status: install ok installed'
echo "== postinst output (no headers for the host's running kernel, so its module build fails here)"
sed -n '/Setting up virtualbox-7.2/,/^\(Setting up\|Processing\) [^v]/p' /tmp/apt.log
echo "== module build through the installed vboxdrv.sh"
KVER=$(basename "$(dirname "$(ls -d /lib/modules/*/build | sort -V | tail -1)")")
/usr/lib/virtualbox/vboxdrv.sh setup "$KVER" || true         # no permission to load modules in a container
for m in vboxdrv vboxnetflt vboxnetadp; do
  [[ "$(modinfo -F vermagic "/lib/modules/$KVER/misc/$m.ko")" == "$KVER "* ]] || { cat /var/log/vbox-setup.log; exit 1; }
  echo "$m.ko built for $KVER"
done
echo "== command line tools"
useradd -m tester
su - tester -c 'VBoxManage --version && VBoxManage createvm --name t --ostype Linux26_64 --register' >/tmp/vbm.log 2>&1 \
  || { cat /tmp/vbm.log; exit 1; }
grep -E '^[0-9]+\.[0-9]+|registered' /tmp/vbm.log
find /usr/lib/virtualbox -type f \( -name '*.so' -o -perm -100 \) -exec sh -c 'ldd "$1" 2>/dev/null | grep "not found" | sed "s|^|$1 |"' _ {} \; >/tmp/missing
[ ! -s /tmp/missing ] || { cat /tmp/missing; exit 1; }
