#!/bin/bash
# Creates a package for Debian, Ubuntu etc. from a finished build.
#
# usage: build_deb.sh <build directory> <version>
#
# The build must have been configured with -DCMAKE_INSTALL_PREFIX=/usr.
# Requires dpkg-dev and fakeroot.

set -e

if [ $# -ne 2 ]; then
    sed -n '2,8s/^# \{0,1\}//p' "$0"
    exit 1
fi

source=$(cd "$(dirname "$0")/../.." && pwd)
build=$(cd "$1" && pwd)
version=$2
arch=$(dpkg --print-architecture)

work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
root=$work/root

DESTDIR=$root cmake --install "$build" > /dev/null
strip "$root"/usr/bin/*
for page in barrierc barriers; do
    mkdir -p "$root/usr/share/man/man1"
    gzip -9nc "$source/doc/$page.1" > "$root/usr/share/man/man1/$page.1.gz"
done
install -D -m 644 "$source/LICENSE" "$root/usr/share/doc/barrier/copyright"
chmod -R u=rwX,go=rX "$root"

# determine the libraries that are needed
mkdir "$work/debian"
printf 'Source: barrier\n\nPackage: barrier\nArchitecture: any\n' > "$work/debian/control"
depends=$(cd "$work" && dpkg-shlibdeps -O root/usr/bin/* | sed -n 's/^shlibs:Depends=//p')

mkdir "$root/DEBIAN"
cat > "$root/DEBIAN/control" <<CONTROL
Package: barrier
Version: $version
Section: net
Priority: optional
Architecture: $arch
Depends: $depends
Installed-Size: $(du -sk "$root/usr" | cut -f1)
Maintainer: Debauchee Open Source Group <todo@mail.com>
Homepage: https://github.com/debauchee/barrier/
Description: Keyboard and mouse sharing solution
 Barrier allows you to share one mouse and keyboard between multiple computers.
 Work seamlessly across Windows, macOS and Linux.
CONTROL

fakeroot dpkg-deb --build "$root" "$build/barrier_${version}_$arch.deb"
