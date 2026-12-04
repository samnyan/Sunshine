#!/usr/bin/env bash
set -euo pipefail

image=sunshine-console:ci
project=sunshine-console-ci
cache_targets=(sunshine-console-runtime-deps sunshine-deps)
export SUNSHINE_CONSOLE_IMAGE="$image"

case "${1:?specify build, smoke, cleanup, or cache}" in
  build|cache)
    revision=$(git rev-parse HEAD)
    version=$(date --utc --date="@$(git show -s --format=%ct HEAD)" '+%Y.%m%d.%H%M%S')
    build_args=(
      --platform linux/amd64 --file docker/debian.dockerfile
      --build-arg TAG=24.04 --build-arg SUNSHINE_ENABLE_CONSOLE=ON
      --build-arg "BRANCH=${GITHUB_REF_NAME}" --build-arg "BUILD_VERSION=${version}" --build-arg "COMMIT=${revision}"
      --build-arg "CONSOLE_PROJECT_URL=${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}"
    )
    cache_args=()
    if [[ -n "${CONSOLE_REGISTRY_IMAGE:-}" ]]; then
      for target in "${cache_targets[@]}"; do
        cache_args+=(--cache-from "type=registry,ref=${CONSOLE_REGISTRY_IMAGE}:cache-${target}")
      done
    fi

    if [[ "$1" == cache ]]; then
      # Export only the dependency targets from the build already used for smoke tests.
      cache_status=0
      for target in "${cache_targets[@]}"; do
        cache_ref="${CONSOLE_REGISTRY_IMAGE:?specify a GHCR image}:cache-${target}"
        if ! timeout --kill-after=15s 4m docker buildx build "${build_args[@]}" "${cache_args[@]}" \
          --target "$target" --output type=cacheonly \
          --cache-to "type=registry,ref=${cache_ref},mode=min" .; then
          echo "::warning::Could not save the BuildKit cache for $target"
          cache_status=1
        fi
      done
      exit "$cache_status"
    fi

    python3 -m unittest discover -s tests/integration -p 'test_console_*archive.py'
    node --test tests/integration/test_chiaki_import.mjs tests/integration/test_console_profile.mjs tests/integration/test_console_video_mode.mjs tests/integration/test_webui_csrf.mjs

    docker buildx build --load "${build_args[@]}" "${cache_args[@]}" --target sunshine-console \
      --label "org.opencontainers.image.source=${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}" \
      --label "org.opencontainers.image.version=${version}" --tag "$image" .
    ;;
  smoke)
    docker run --rm --user 1001:1001 --entrypoint bash "$image" -euc '
      for path in /usr/share/sunshine/console-source{,.zip}; do
        test ! -e "$path"
        test ! -L "$path"
      done
      test -s /usr/lib/systemd/user/sunshine-console.service
      sunshine-psn-register --check-wss
      version=$(sunshine --version)
      grep -F "$1" <<< "$version"
      grep -F "Package Publisher: Sunshine Console" <<< "$version"
      grep -F "Get support: $2/issues" <<< "$version"
    ' bash "$(git rev-parse HEAD)" "${GITHUB_SERVER_URL}/${GITHUB_REPOSITORY}"

    docker compose config --quiet
    docker compose -f docker/nvidia/compose.yaml config --quiet
    docker compose -f docker/nas/compose.yaml config --quiet
    docker compose -f docker/nas/nvidia/compose.yaml config --quiet
    docker compose -p "$project" up -d --no-build --wait --wait-timeout 75
    docker compose -p "$project" exec -T sunshine sh -ec '
      awk "/^Uid:/ { if (\$2 != 1001 || \$3 != 1001) exit 1 }
           /^Gid:/ { if (\$2 != 1001 || \$3 != 1001) exit 1 }
           /^Cap(Inh|Prm|Eff|Bnd|Amb):/ { if (\$2 !~ /^0+\$/) exit 1 }
           /^NoNewPrivs:/ { if (\$2 != 1) exit 1 }" /proc/1/status
      test "$(readlink /dev/snd)" = /dev/console-host/snd || test -d /dev/snd
      test "$(readlink /dev/dri)" = /dev/console-host/dri || test -d /dev/dri
    '
    python3 tests/integration/test_console_mdns.py --image "$image"
    ;;
  cleanup)
    docker compose -p "$project" logs --no-color || true
    docker compose -p "$project" down --volumes
    ;;
  *)
    echo "Unknown Console image command: $1" >&2
    exit 2
    ;;
esac
