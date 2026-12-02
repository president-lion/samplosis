#!/bin/zsh
# Publishes the Mac plugins (Samplosis.clap, .vst3 and .component, zipped as Samplosis-macOS.zip) to the GitHub
# release v<SMP_VERSION> (src/samplosis.h): added to that release when release.bat has made it on Windows, otherwise
# the release is made here from the commit checked out. The Mac's Update Samplosis button installs this zip.
# Needs gh, signed in, and the build tools build.command needs.
set -u
cd "${0:A:h}"
fail() { print -u2 -- "$1"; exit 1; }
VER=$(sed -n 's/^#define SMP_VERSION "\([^"]*\)".*/\1/p' src/samplosis.h)
[[ -n "$VER" ]] || fail "SMP_VERSION not found in src/samplosis.h"
git diff --quiet HEAD || fail "Commit your changes first"
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release >/dev/null || fail "CMake couldn't set up the build."
cmake --build build || fail "The build failed; the messages above say why."
A=build/samplosis_assets
for b in Samplosis.clap Samplosis.vst3 Samplosis.component; do
  [[ -d "$A/$b" ]] || fail "$b wasn't built"
  codesign --force --deep -s - "$A/$b" || fail "Couldn't sign $b"
done
ZIP=build/Samplosis-macOS.zip
rm -f "$ZIP"
(cd "$A" && zip -qry "../${ZIP:t}" Samplosis.clap Samplosis.vst3 Samplosis.component) || fail "Couldn't make $ZIP"
if gh release view "v$VER" >/dev/null 2>&1; then
  gh release upload "v$VER" "$ZIP" --clobber || fail "Couldn't add $ZIP to release v$VER"
  print "Added Samplosis-macOS.zip to release v$VER"
else
  git push origin HEAD || exit 1
  gh release create "v$VER" "$ZIP" --target "$(git rev-parse HEAD)" --title "Samplosis $VER" --generate-notes || exit 1
  print "Released v$VER (Mac only: run release.bat on Windows to add samplosis.clap)"
fi
