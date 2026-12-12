#!/bin/sh

dirs=
for dfile in `ls */Dockerfile`
do
	ddir=`dirname $dfile`
	dirs="${dirs}|${ddir}"
done
dirs=`echo "$dirs" | cut -c 2-`

usage="\n	Usage $0 ($dirs) os-image-name os-image-tag\n"

[ -z $1 ] && echo -e "$usage" && exit 1

pkgmgr=dpkg
[ ! -z $1 ] && pkgmgr=$1

os=ubuntu
[ ! -z $2 ] && os=$2

version=24.04
[ ! -z $3 ] && version=$3

container_runtime=${CONTAINER_RUNTIME:-}
if [ -z "$container_runtime" ]; then
	if command -v podman >/dev/null 2>&1; then
		container_runtime=podman
	elif command -v docker >/dev/null 2>&1; then
		container_runtime=docker
	else
		echo "Error: neither podman nor docker was found"
		exit 1
	fi
fi


dockerfile=./$pkgmgr/Dockerfile

[ ! -e  "$dockerfile" ] && echo -e "Error: $dockerfile not found\n$usage" && exit 1

echo $pkgmgr $os $version

set -xe
$container_runtime build \
	--build-arg OS=$os \
	--build-arg RELEASE=$version \
	-f "$dockerfile" \
	-t "prismatik/$os:$version" "./$pkgmgr"

indockerbuild=/tmp/build.sh

cat << EOF > "$indockerbuild"
#!/bin/sh
set -xe

cd /Lightpack/Software/dist_linux
./build-natively.sh $pkgmgr
EOF
chmod +x "$indockerbuild"

container_run_options=
if [ "$pkgmgr" = flatpak ]; then
	container_run_options="--privileged --security-opt=label=disable"
fi

container_user_options="--user=$(id -u):$(id -g)"
if [ "$container_runtime" = podman ]; then
	container_user_options="--userns=keep-id $container_user_options"
fi

container_environment_options=
if [ "$pkgmgr" = flatpak ]; then
	container_environment_options="-e HOME=/tmp/home -e XDG_CONFIG_HOME=/tmp/config -e XDG_DATA_HOME=/tmp/data -e XDG_CACHE_HOME=/tmp/cache"
fi

$container_runtime run \
	$container_run_options \
	$container_environment_options \
	-v "$(pwd)/../..:/Lightpack" \
	-v "$indockerbuild:/build.sh" \
	-v "/etc/localtime:/etc/localtime:ro" \
	$container_user_options \
	--rm \
	--name "prismatik_builder_$pkgmgr" "prismatik/$os:$version"
