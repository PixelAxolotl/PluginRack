#!/usr/bin/env bash
# Packages a built Linux app as PluginRack-<version>-linux-x64.tar.gz.
# Usage: package-linux.sh <version> <build-dir> <output-dir>
set -euo pipefail

[ "$#" -eq 3 ] || { echo "usage: $0 <version> <build-dir> <output-dir>" >&2; exit 2; }
version=${1#v}
repo=$(cd "$(dirname "$0")/../.." && pwd)

mapfile -t found < <(find "$2" -type f -name PluginRack)
[ "${#found[@]}" -eq 1 ] || { echo "expected one PluginRack binary under $2, found ${#found[@]}" >&2; exit 1; }
binary=${found[0]}

# The binary carries its display version; refuse to ship one built for another.
# A build without a pre-release suffix is accepted for a plain version only.
marker=$(LC_ALL=C tr '\0' '\n' < "$binary" | LC_ALL=C grep -a -o 'PLUGINRACK_DISPLAY_VERSION=[0-9A-Za-z.-]*' | sort -u || true)
[ "$marker" = "PLUGINRACK_DISPLAY_VERSION=$version" ] || {
    echo "binary reports '$marker', not version $version" >&2; exit 1; }

name="PluginRack-$version-linux-x64"
mkdir -p "$3"
out=$(cd "$3" && pwd)
stage=$(mktemp -d)
trap 'rm -rf "$stage"' EXIT
mkdir "$stage/$name"

install -m 755 "$binary" "$stage/$name/PluginRack"
install -m 644 "$repo/LICENSE" "$repo/GPL-3.0.txt" "$repo/NOTICE" "$stage/$name/"
install -m 644 "$repo/tools/packaging/third-party-licenses.txt" "$stage/$name/THIRD-PARTY-LICENSES.txt"
cat > "$stage/$name/README.txt" <<TXT
PluginRack $version - experimental Linux x64 build

Run ./PluginRack from this folder. Built on Ubuntu 24.04; it needs ALSA,
FreeType, Fontconfig, libpipewire-0.3 and an X11 session or XWayland. JACK is
used when present. Saves and settings are stored in ~/.config/PluginRack.

Source, license and third-party notices: https://github.com/PixelAxolotl/PluginRack
PluginRack is free software under the GNU Affero General Public License v3.
TXT

tar -C "$stage" -czf "$out/$name.tar.gz" "$name"
echo "Packaged $out/$name.tar.gz"
