#!/bin/sh
kde_version=${KDE_VERSION:-6.10}
flatpak_id=de.psieg.Prismatik
destdir=tmp
VERSION=`cat ../../RELEASE_VERSION`

set -xe

sed '
	s#__APP_ID__#'"$flatpak_id"'#
	s#__KDE_VERSION__#'"$kde_version"'#
	' manifest.yml.template > "$flatpak_id.yml"

[ ! -e "$flatpak_id.yml" ] && echo "manifest $flatpak_id.yml not found" && exit 1

rm -rf "$destdir/flatdir" "$destdir/repo"
if ! flatpak info org.kde.Sdk//"$kde_version" >/dev/null 2>&1 || ! flatpak info org.kde.Platform//"$kde_version" >/dev/null 2>&1; then
	flatpak remote-add --user --if-not-exists flathub https://dl.flathub.org/repo/flathub.flatpakrepo
	flatpak install --user --assumeyes org.kde.Sdk//"$kde_version" org.kde.Platform//"$kde_version"
fi
flatpak-builder --disable-rofiles-fuse --delete-build-dirs --repo="$destdir/repo" "$destdir/flatdir" "$flatpak_id.yml"
# flatpak build-export "$destdir/repo" "$destdir/flatdir"
flatpak build-bundle "$destdir/repo" "prismatik_$VERSION.flatpak" "$flatpak_id"
# flatpak run de.psieg.Prismatik
rm -rf "$destdir"
rm -rf .flatpak-builder
rm -rf "$flatpak_id.yml"
