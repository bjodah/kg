#!/bin/sh
# Stage `make install-gui` into a scratch DESTDIR and assert the file list.
# Usage: check_install_gui.sh APP_ID WITH_GUI [make args...]
set -eu
app=$1
gui=$2
shift 2
dest=$(mktemp -d)
trap 'rm -rf "$dest"' EXIT
${MAKE:-make} install-gui DESTDIR="$dest" prefix=/usr APP_ID="$app" WITH_GUI="$gui" "$@" >/dev/null
actual=$(cd "$dest" && find . -type f | sed 's|^\./||' | sort)
expected="usr/share/man/man1/kg-gui.1
usr/share/applications/$app.desktop
usr/share/metainfo/$app.metainfo.xml
usr/share/icons/hicolor/scalable/apps/$app.svg
usr/share/icons/hicolor/symbolic/apps/$app-symbolic.svg"
for s in 16 24 32 48 64 128 256 512; do
	expected="$expected
usr/share/icons/hicolor/${s}x${s}/apps/$app.png"
done
if [ "$gui" = 1 ]; then
	expected="$expected
usr/bin/kg-gui"
fi
expected=$(echo "$expected" | sort)
if [ "$actual" != "$expected" ]; then
	echo "install-gui-check: file list differs" >&2
	echo "$expected" > "$dest.exp"
	echo "$actual" | diff "$dest.exp" - >&2 || true
	rm -f "$dest.exp"
	exit 1
fi
grep -q "^Icon=$app\$" "$dest/usr/share/applications/$app.desktop"
grep -q "<id>$app</id>" "$dest/usr/share/metainfo/$app.metainfo.xml"
echo "install-gui-check: $(echo "$actual" | wc -l) file(s) staged as expected"
