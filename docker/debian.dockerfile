# syntax=docker/dockerfile:1
ARG BASE=ubuntu
ARG TAG=26.04
ARG SUNSHINE_PACKAGE_STAGE=sunshine-built-package
FROM ${BASE}:${TAG} AS sunshine-base

ENV DEBIAN_FRONTEND=noninteractive

FROM sunshine-base AS sunshine-deps

ARG SUNSHINE_ENABLE_CONSOLE=OFF
ARG CUDA_PATCHES=false
ARG UBUNTU_TEST_REPO=false

SHELL ["/bin/bash", "-o", "pipefail", "-c"]

# Copy only the build script and conditional patches first for better layer caching
WORKDIR /build/sunshine/
COPY --link scripts/linux_build.sh ./scripts/linux_build.sh
COPY --link packaging/linux/patches/ ./packaging/linux/patches/

# Install dependencies first - this layer will be cached
RUN <<_DEPS
#!/bin/bash
set -e
chmod +x ./scripts/linux_build.sh

dependency_options=()
if [[ "${SUNSHINE_ENABLE_CONSOLE}" == "ON" ]]; then
  # The Canvas uploads CPU frames through FFmpeg. Only desktop CUDA capture needs nvcc.
  dependency_options+=(--skip-cuda)
fi
if [[ "${CUDA_PATCHES}" == "true" ]]; then
  dependency_options+=(--cuda-patches)
fi
if [[ "${UBUNTU_TEST_REPO}" == "true" ]]; then
  dependency_options+=(--ubuntu-test-repo)
fi

./scripts/linux_build.sh \
  --step=deps \
  "${dependency_options[@]}" \
  --sudo-off
if [[ "${SUNSHINE_ENABLE_CONSOLE}" == "ON" ]]; then
  apt-get install -y --no-install-recommends ccache
fi
apt-get clean
rm -rf /var/lib/apt/lists/*
_DEPS

FROM sunshine-deps AS sunshine-build

ARG BASE
ARG BRANCH
ARG BUILD_VERSION
ARG COMMIT
ARG CONSOLE_PROJECT_URL=https://github.com/samnyan/Sunshine-console
ARG TAG
# note: BUILD_VERSION may be blank

ENV BRANCH=${BRANCH}
ENV BUILD_VERSION=${BUILD_VERSION}
ENV COMMIT=${COMMIT}
ENV DEBIAN_PACKAGE_RELEASE=1+${BASE}${TAG}

# Now copy the full repository
COPY --link .. .

# Configure, validate, build and package
RUN --mount=type=cache,target=/var/cache/ccache <<_BUILD
#!/bin/bash
set -e
capture_options=()
publisher_name=LizardByte
publisher_website=https://app.lizardbyte.dev
publisher_issue_url=https://app.lizardbyte.dev/support
if [[ "${SUNSHINE_ENABLE_CONSOLE}" == "ON" ]]; then
  export CCACHE_DIR=/var/cache/ccache CCACHE_MAXSIZE=600M CCACHE_COMPILERCHECK=content
  export CMAKE_C_COMPILER_LAUNCHER=ccache CMAKE_CXX_COMPILER_LAUNCHER=ccache
  publisher_name='Sunshine Console'
  publisher_website="${CONSOLE_PROJECT_URL%/}"
  publisher_issue_url="$publisher_website/issues"
  capture_options+=(--skip-cuda)
fi
./scripts/linux_build.sh \
  "${capture_options[@]}" \
  --step=cmake \
  --publisher-name="$publisher_name" \
  --publisher-website="$publisher_website" \
  --publisher-issue-url="$publisher_issue_url" \
  --sudo-off

./scripts/linux_build.sh \
  --step=validation \
  --sudo-off

./scripts/linux_build.sh \
  --step=build \
  --sudo-off

if [[ "${SUNSHINE_ENABLE_CONSOLE}" == "ON" ]]; then
  ccache --show-stats
fi

./scripts/linux_build.sh \
  --step=package \
  --sudo-off

if [[ "${SUNSHINE_ENABLE_CONSOLE}" != "ON" ]]; then
  package_dependencies="$(dpkg-deb --field build/cpack_artifacts/*.deb Depends)"
  package_dependencies_valid=false
  case "${package_dependencies}" in
    *libqt5*) ;;
    *libqt6widgets6*libqt6svg6* | *libqt6svg6*libqt6widgets6*) package_dependencies_valid=true ;;
  esac
  if [[ "${package_dependencies_valid}" == "false" ]]; then
    echo "Unexpected Qt package dependencies: ${package_dependencies}"
    exit 1
  fi
fi
_BUILD

# run tests
WORKDIR /build/sunshine/build/tests
RUN <<_TEST
#!/bin/bash
set -e
xvfb-run -a -s '-screen 0 1280x720x24 -noreset -nolisten tcp' ./test_sunshine --gtest_color=yes
_TEST

FROM scratch AS sunshine-built-package

COPY --link --from=sunshine-build /build/sunshine/build/cpack_artifacts/*.deb /artifacts/

FROM scratch AS sunshine-local-package

# To repackage a verified .deb, provide its directory as the console_package build context.
COPY --link --from=console_package /*.deb /artifacts/

FROM ${SUNSHINE_PACKAGE_STAGE} AS sunshine-package

FROM sunshine-base AS sunshine-container

# network setup
EXPOSE 47984-47990/tcp
EXPOSE 48010
EXPOSE 47998-48000/udp

# setup user
ARG PGID=1001
ENV PGID=${PGID}
ARG PUID=1001
ENV PUID=${PUID}
ENV TZ="UTC"
ARG UNAME=lizard
ENV UNAME=${UNAME}

ENV HOME=/home/$UNAME

# setup user
RUN <<_SETUP_USER
#!/bin/bash
set -e
groupadd -f -g "${PGID}" "${UNAME}"
useradd -lm -d "${HOME}" -s /bin/bash -g "${PGID}" -u "${PUID}" "${UNAME}"
mkdir -p "${HOME}/.config/sunshine"
ln -s "${HOME}/.config/sunshine" /config
chown -R "${UNAME}" "${HOME}"
_SETUP_USER

FROM sunshine-container AS sunshine-runtime

ARG BASE
ARG COMMIT
ARG TAG
ARG TARGETARCH
ARG SUNSHINE_APT_REFRESH=true
ARG SUNSHINE_ENABLE_CONSOLE=OFF

LABEL org.opencontainers.image.revision="${COMMIT}"

# install sunshine
RUN --mount=type=bind,from=sunshine-package,source=/artifacts,target=/debs <<_INSTALL_SUNSHINE
#!/bin/bash
set -e
packages=(/debs/*.deb)
if [[ "${#packages[@]}" != 1 || ! -f "${packages[0]}" ]]; then
  echo "Expected exactly one Sunshine Debian package" >&2
  exit 1
fi
# A pre-seeded runtime base can reuse its installed and cached packages.
if [[ "${SUNSHINE_APT_REFRESH}" == "true" ]]; then
  apt-get -o Acquire::Retries=3 update -y
fi
runtime_packages=("${packages[0]}")
if [[ "${SUNSHINE_ENABLE_CONSOLE}" == "ON" ]]; then
  runtime_packages+=(curl)
  if [[ "${TARGETARCH}" == "amd64" ]]; then
    runtime_packages+=(intel-media-va-driver-non-free)
  fi
fi
apt-get -o Acquire::Retries=3 install -y --no-install-recommends "${runtime_packages[@]}"
apt-get clean
rm -rf /var/lib/apt/lists/*
# systemd 261 creates this mode-000 runtime directory, which prevents BuildKit's
# local exporter from copying Ubuntu 26.10 arm64 images.
rm -rf /run/systemd/dissect-root
_INSTALL_SUNSHINE

USER ${UNAME}
WORKDIR ${HOME}

# entrypoint
ENTRYPOINT ["/usr/bin/sunshine"]

# Only the dependency relationships enter the APT cache key, not the package version or payload.
FROM sunshine-base AS sunshine-console-metadata
RUN --mount=type=bind,from=sunshine-package,source=/artifacts,target=/debs <<'METADATA'
#!/bin/sh
set -eu
set -- /debs/*.deb
test "$#" -eq 1
for field in Pre-Depends Depends; do
  dpkg-deb -f "$1" "$field"
done > /dependencies
touch -d @0 /dependencies
METADATA

FROM sunshine-container AS sunshine-console-runtime-deps
ARG TARGETARCH
ARG SUNSHINE_APT_REFRESH=true
COPY --from=sunshine-console-metadata /dependencies /tmp/sunshine-dependencies
RUN <<'RUNTIME_DEPS'
#!/bin/bash
set -eu
if [[ "${SUNSHINE_APT_REFRESH}" == "true" ]]; then
  apt-get -o Acquire::Retries=3 update
fi
packages=(curl)
if [[ "${TARGETARCH}" == "amd64" ]]; then
  packages+=(intel-media-va-driver-non-free)
fi
while IFS= read -r relation; do
  if [[ -n "$relation" ]]; then
    packages+=("$relation")
  fi
done < /tmp/sunshine-dependencies
apt-get -o Acquire::Retries=3 satisfy -y --no-install-recommends "${packages[@]}"
apt-get clean
rm -rf /var/lib/apt/lists/* /run/systemd/dissect-root /tmp/sunshine-dependencies
RUNTIME_DEPS

FROM sunshine-console-runtime-deps AS sunshine-console
RUN --mount=type=bind,from=sunshine-package,source=/artifacts,target=/debs \
    dpkg --path-exclude=/usr/share/sunshine/console-source.zip --install /debs/*.deb
ARG COMMIT
LABEL org.opencontainers.image.revision="${COMMIT}"
WORKDIR ${HOME}

COPY --chmod=755 docker/console-entrypoint.sh /usr/local/bin/sunshine-console
RUN test -x /usr/bin/sunshine-psn-register && command -v curl

USER root
ENTRYPOINT ["/usr/local/bin/sunshine-console"]
CMD ["capture=console"]
HEALTHCHECK --interval=10s --timeout=4s --start-period=20s --retries=3 \
  CMD curl --noproxy '*' --fail --insecure --silent --show-error --max-time 3 --output /dev/null \
      "https://127.0.0.1:${SUNSHINE_HEALTH_PORT:-47990}/welcome"

# The shared desktop/package workflow exports /artifacts from the default target.
FROM sunshine-runtime AS sunshine

COPY --link --from=sunshine-package /artifacts/ /artifacts/
