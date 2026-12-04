# Dev build image for LibreEcho-UI ARM32 daemons (dev/debug Echos only).
#
# Same compiler family as the signed release build (Ubuntu 24.04
# gcc-arm-linux-gnueabihf, static links) and the same pinned mbedTLS and Opus
# prefixes, built once here by the Platform's own builders. Rebuilding a
# daemon afterwards is an incremental make inside a cached volume.
#
# Built and run by tools/dev/le-dev; you never need to call docker yourself.
FROM ubuntu:24.04

ENV DEBIAN_FRONTEND=noninteractive
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      gcc-arm-linux-gnueabihf g++-arm-linux-gnueabihf binutils-arm-linux-gnueabihf \
      binutils make python3 python3-venv curl ca-certificates rsync file bzip2 xz-utils \
      git \
 && rm -rf /var/lib/apt/lists/*

# Platform owns the packaging contract (source locks, builders, the OTA health
# adapter applied to every shipped UI build). Fetch exactly those files from
# the Platform fork at PLATFORM_REF instead of a full kernel-tree checkout.
ARG PLATFORM_REPO=powdermilkman/LibreEcho-Platform
ARG PLATFORM_REF=release/0.16.0
WORKDIR /opt/le
RUN set -eu; \
    base="https://raw.githubusercontent.com/${PLATFORM_REPO}/${PLATFORM_REF}/tools/mt8163-arm32"; \
    for f in ui/build_opus.sh ui/opus/SOURCE.lock ui/ota_v3_health.py ui/ota_v3_health.h \
             mbedtls/build_mbedtls.sh mbedtls/SOURCE.lock; do \
      mkdir -p "platform/$(dirname "$f")"; \
      curl -fsSL --retry 4 -o "platform/$f" "$base/$f"; \
    done; \
    chmod +x platform/ui/build_opus.sh platform/mbedtls/build_mbedtls.sh; \
    echo "${PLATFORM_REPO}@${PLATFORM_REF}" > platform/REF

# mbedTLS build interpreter, pinned to the Platform lock's build requirements.
RUN python3 -m venv /opt/le/venv \
 && /opt/le/venv/bin/pip install --no-cache-dir \
      "$(python3 -c 'import json;r=json.load(open("/opt/le/platform/mbedtls/SOURCE.lock"))["build_requirements"];print("jinja2=="+r["jinja2"])')" \
      "$(python3 -c 'import json;r=json.load(open("/opt/le/platform/mbedtls/SOURCE.lock"))["build_requirements"];print("jsonschema=="+r["jsonschema"])')"

# Pinned ARM32 mbedTLS prefix (HTTPS in web/radiod, Noise in esphomed).
RUN set -eu; \
    url=$(python3 -c 'import json;print(json.load(open("/opt/le/platform/mbedtls/SOURCE.lock"))["source_url"])'); \
    mkdir -p /opt/le/src && curl -fsSL --retry 4 -o "/opt/le/src/$(basename "$url")" "$url"; \
    /opt/le/platform/mbedtls/build_mbedtls.sh --archive "/opt/le/src/$(basename "$url")" \
      --output /opt/le/mbedtls --cc /usr/bin/arm-linux-gnueabihf-gcc \
      --python /opt/le/venv/bin/python --jobs "$(nproc)"; \
    rm -rf /opt/le/src

# Pinned ARM32 Opus decode prefix (radiod). The GitHub mirrors are only a
# fallback for downloads.xiph.org; build_opus.sh checks every archive against
# the SOURCE.lock hashes either way.
RUN set -eu; mkdir -p /opt/le/src; cd /opt/le/src; \
    for c in libogg opus opusfile; do \
      url=$(python3 -c "import json,sys;print(json.load(open('/opt/le/platform/ui/opus/SOURCE.lock'))['components']['$c']['source_url'])"); \
      case "$c" in \
        libogg) mirror=https://github.com/xiph/ogg/releases/download/v1.3.5/libogg-1.3.5.tar.gz ;; \
        opus) mirror=https://github.com/xiph/opus/releases/download/v1.4/opus-1.4.tar.gz ;; \
        *) mirror=$url ;; \
      esac; \
      curl -fsSL --retry 4 -o "$c.tar.gz" "$url" || curl -fsSL --retry 4 -o "$c.tar.gz" "$mirror"; \
    done; \
    /opt/le/platform/ui/build_opus.sh --ogg-archive libogg.tar.gz --opus-archive opus.tar.gz \
      --opusfile-archive opusfile.tar.gz --output /opt/le/opus \
      --cc /usr/bin/arm-linux-gnueabihf-gcc --ar /usr/bin/arm-linux-gnueabihf-ar \
      --host arm-linux-gnueabihf --jobs "$(nproc)"; \
    cd / && rm -rf /opt/le/src

COPY container-build.sh /usr/local/bin/le-dev-build
COPY apply_platform_adapter.py /opt/le/apply_platform_adapter.py
RUN chmod +x /usr/local/bin/le-dev-build
ENTRYPOINT ["/usr/local/bin/le-dev-build"]
