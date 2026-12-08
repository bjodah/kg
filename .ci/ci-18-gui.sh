#!/bin/bash
# The WITH_GUI=1 configuration: kg-gui has to build, link and answer -V
# with no display, its desktop metadata has to validate, and the suite
# has to pass beside it.
#
# WITH_GUI defaults OFF -- GTK4 is a build-time dependency -- so this is
# the lane that covers the enabled build, as ci-17 is for enchant.  A box
# without GTK4 SKIPs with the reason named; the portable half of the GUI
# (the gui/ sources) is built and tested by every `make check` regardless.  The
# validators are skipped individually when absent, locally; there is no
# display server here, so the window itself gets a manual checklist, not
# a fake (doc/plans/2026-12-08-kg-gui.md section 7).
set -euo pipefail

cd "$(dirname "$0")/.."
source .ci/ci-env.sh

if ! pkg-config --exists gtk4; then
	echo "SKIP: no gtk4 known to pkg-config;" \
	     "install libgtk-4-dev to run this lane"
	exit 0
fi

make clean
make -j"${JOBS}" WITH_GUI=1

# -V and -h are answered before gtk_init(): no display needed.
out=$(env -u DISPLAY -u WAYLAND_DISPLAY gui/kg-gui -V)
echo "$out"
case "$out" in
kg-gui\ *) ;;
*) echo "FAIL: kg-gui -V did not start with 'kg-gui'" >&2; exit 1 ;;
esac
env -u DISPLAY -u WAYLAND_DISPLAY gui/kg-gui -h >/dev/null

make gui-data
app_id=$(make -s -p -n gui-data 2>/dev/null | sed -n 's/^APP_ID = //p' | head -1)
app_id=${app_id:-se.bjodah.kg}
if command -v desktop-file-validate >/dev/null 2>&1; then
	desktop-file-validate "gui/.gen/${app_id}.desktop"
else
	echo "SKIP desktop-file-validate: not installed"
fi
if command -v appstreamcli >/dev/null 2>&1; then
	appstreamcli validate --no-net "gui/.gen/${app_id}.metainfo.xml"
else
	echo "SKIP appstreamcli validate: not installed"
fi

make gui-icons-check
make install-gui-check WITH_GUI=1

# Static analysis of the toolkit file, best effort: a missing tool is a
# named skip, never a failure.
if command -v cppcheck >/dev/null 2>&1; then
	cppcheck --error-exitcode=1 --enable=warning --inline-suppr --quiet \
		--suppress=missingIncludeSystem -Isrc -Igui \
		$(pkg-config --cflags-only-I gtk4) gui/gtk/kg-gui.c
else
	echo "SKIP cppcheck: not installed"
fi
if command -v clang-tidy >/dev/null 2>&1; then
	clang-tidy --quiet gui/gtk/kg-gui.c -- -std=c23 -Isrc -Igui \
		$(pkg-config --cflags gtk4) -DKG_APP_ID='"se.bjodah.kg"' \
		-DKG_VERSION_STRING='"0"' \
		2>&1 | grep -E 'error:' && exit 1 || true
else
	echo "SKIP clang-tidy: not installed"
fi

make check WITH_GUI=1

# Leave the tree in no configuration at all, as ci-17 does.
make clean
