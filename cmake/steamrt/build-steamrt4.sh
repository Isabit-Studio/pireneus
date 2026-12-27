#!/bin/sh
# Builds Pireneus for the Steam Linux Runtime 4.0 (steamrt4, Debian 13), the runtime Valve recommends
# for native Linux games on Steam and SteamOS (Steam Deck). The build runs inside Valve's official SDK
# image, so that the binary only depends on libraries the runtime provides (glibc 2.41, libstdc++ of
# GCC 14...) : a binary built on the host distribution may need newer ones and fail to start there.
#
#     cmake/steamrt/build-steamrt4.sh [Release|Debug|RelWithDebInfo] [build directory]
#
# Needs Docker or Podman. The result (build-steamrt4/bin/Release) is the editor and its tools : the
# games they make (docs/Standalone-Games.md) are what goes into the Steam depot, with "Steam Linux Runtime 4.0" selected as the
# app's Linux runtime in Steamworks. See docs/Linux.md.

set -eu

config="${1:-Release}"
source_dir="$(cd "$(dirname "$0")/../.." && pwd)"
build_dir="${2:-$source_dir/build-steamrt4}"
image="${PIRENEUS_STEAMRT_IMAGE:-registry.gitlab.steamos.cloud/steamrt/steamrt4/sdk:latest}"

if command -v podman >/dev/null 2>&1; then
    engine=podman
    # Rootless Podman : the container's root is the calling user, files stay owned by them.
    user_options="--userns=keep-id"
elif command -v docker >/dev/null 2>&1; then
    engine=docker
    user_options="--user $(id -u):$(id -g)"
else
    echo "Docker or Podman is required (see docs/Linux.md)." >&2
    exit 1
fi

mkdir -p "$build_dir"

# The source and build trees are mounted at the same paths as on the host : CMake's cache and the
# demo projects' directory (PIRENEUS_DEMOS_DIRECTORY) keep the host's absolute paths. HOME is a
# writable directory for git (FetchContent) under an arbitrary user id.
# shellcheck disable=SC2086
exec "$engine" run --rm $user_options \
    -v "$source_dir:$source_dir" \
    -v "$build_dir:$build_dir" \
    -w "$source_dir" \
    -e HOME=/tmp \
    "$image" \
    sh -c "cmake -S '$source_dir' -B '$build_dir' -G Ninja -DCMAKE_BUILD_TYPE='$config' && cmake --build '$build_dir'"
