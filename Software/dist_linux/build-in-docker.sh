#!/bin/sh

dirs=
for dfile in */Dockerfile; do
	[ -e "$dfile" ] || continue
	ddir=$(dirname "$dfile")
	dirs="${dirs:+${dirs}|}${ddir}"
done

usage="Usage: $0 ($dirs) [os-image-name] [os-image-tag]"

if [ -z "${1:-}" ]; then
	printf '\n\t%s\n\n' "$usage" >&2
	exit 1
fi

pkgmgr=$1
case "$pkgmgr" in
	flatpak)
		default_os=fedora
		default_version=latest
		;;
	pacman)
		default_os=archlinux
		default_version=latest
		;;
	*)
		default_os=ubuntu
		default_version=24.04
		;;
esac

os=${2:-$default_os}
version=${3:-$default_version}

container_runtime=${CONTAINER_RUNTIME:-}
if [ -z "$container_runtime" ]; then
	if command -v docker >/dev/null 2>&1; then
		container_runtime=docker
	elif command -v podman >/dev/null 2>&1; then
		container_runtime=podman
	else
		printf 'Error: neither docker nor podman was found\n' >&2
		exit 1
	fi
fi

is_podman=0
case "$("$container_runtime" --version 2>/dev/null)" in
	*[Pp]odman*) is_podman=1 ;;
esac

dockerfile="./$pkgmgr/Dockerfile"
if [ ! -e "$dockerfile" ]; then
	printf 'Error: %s not found\n\n\t%s\n\n' "$dockerfile" "$usage" >&2
	exit 1
fi

printf '%s %s %s\n' "$pkgmgr" "$os" "$version"

set -xe
"$container_runtime" build \
	--build-arg "OS=$os" \
	--build-arg "RELEASE=$version" \
	-f "$dockerfile" \
	-t "prismatik/$os:$version" "./$pkgmgr"

indockerbuild=/tmp/build.sh
cat << EOF > "$indockerbuild"
#!/bin/sh
set -xe

cd /Lightpack/Software/dist_linux
./build-natively.sh "$pkgmgr"
EOF
chmod +x "$indockerbuild"

set --
if [ "$pkgmgr" = flatpak ]; then
	set -- "$@" \
		--privileged \
		-e HOME=/tmp/home \
		-e XDG_CONFIG_HOME=/tmp/config \
		-e XDG_DATA_HOME=/tmp/data \
		-e XDG_CACHE_HOME=/tmp/cache
fi

if [ "$is_podman" -eq 1 ]; then
	set -- "$@" --security-opt=label=disable --userns=keep-id
fi

"$container_runtime" run \
	"$@" \
	-v "$(pwd)/../..:/Lightpack" \
	-v "$indockerbuild:/build.sh" \
	-v "/etc/localtime:/etc/localtime:ro" \
	--user="$(id -u):$(id -g)" \
	--rm \
	--name "prismatik_builder_$pkgmgr" "prismatik/$os:$version"
