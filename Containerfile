# SPDX-License-Identifier: Apache-2.0 AND LicenseRef-Commons-Clause-1.0
# daylight_server on Linux, as one of two images (server/README.md, Containers):
#
#   api   the HTTP API alone: /docs, /openapi.json, /jobs, /run ... No web app, no browser.
#           podman build --target api -t kit-sim-api .
#           podman run --rm --device nvidia.com/gpu=all -p 8080:8080 -v kit-sim-data:/data kit-sim-api
#
#   app   the API plus the web app, and a headless Chrome for the agent routes: remote agents get screenshots and PDF
#         reports over POST /mcp without a browser window anywhere. Build the web app on the host first (it needs the
#         submodules and private packages the host already has):
#           cd web && npm run core && npm run build && cd ..
#           podman build --target app -t kit-sim-app .
#           podman run --rm --init --device nvidia.com/gpu=all -p 8080:8080 -v kit-sim-data:/data \
#               -e DAYLIGHT_MCP_TOKEN=<a long random string> kit-sim-app
#
# Both run the CUDA ray tracing backend wherever CUDA runs; OptiX is compiled in too (--build-arg OPTIX=OFF leaves it
# out) and is used where the host's driver brings it into the container. /health names the backend in use.
ARG CUDA=12.6.3

FROM docker.io/nvidia/cuda:${CUDA}-devel-ubuntu24.04 AS server-build
ARG OPTIX=ON
ARG OPTIX_DEV_TAG=v9.0.0
RUN apt-get update && apt-get install -y --no-install-recommends cmake ninja-build git ca-certificates \
    && rm -rf /var/lib/apt/lists/*
RUN if [ "$OPTIX" = ON ]; then git clone --depth 1 --branch "$OPTIX_DEV_TAG" https://github.com/NVIDIA/optix-dev /opt/optix; fi
ENV OptiX_INSTALL_DIR=/opt/optix
WORKDIR /src
COPY kit-sim_daylight kit-sim_daylight
COPY server server
RUN cd server && cmake --preset linux -DDAYLIGHT_OPTIX=$OPTIX \
      "-DDAYLIGHT_CUDA_ARCHITECTURES=70-real;75-real;80-real;86-real;89-real;90-real;90-virtual" \
    && cmake --build --preset linux-release --target daylight_server

FROM docker.io/nvidia/cuda:${CUDA}-base-ubuntu24.04 AS api
# curl: the server downloads weather files with it
RUN apt-get update && apt-get install -y --no-install-recommends curl ca-certificates && rm -rf /var/lib/apt/lists/*
COPY --from=server-build /src/server/build/RelWithDebInfo/daylight_server /usr/local/bin/
# Docker's --gpus mounts the driver's libraries by this list (Podman's CDI spec decides by itself); add `graphics`
# on a host with the full driver to give OptiX its libraries.
ENV NVIDIA_DRIVER_CAPABILITIES=compute,utility
EXPOSE 8080
VOLUME /data
CMD ["daylight_server", "--port", "8080", "--cache", "/data"]

FROM api AS app
# Chrome for Testing, one pinned build (a new version takes its checksum too), with the packages its deb.deps names
# and fonts for report text that kit-ui's own faces lack.
ARG CHROME=158.0.8127.107
ARG CHROME_SHA256=6cd5523dce2a8fe69e1578f36602afcee2ddda3d89ca8030abe25d60929353f7
RUN apt-get update && apt-get install -y --no-install-recommends unzip fonts-liberation fonts-noto-core \
    && curl -fsSLo /tmp/chrome.zip "https://storage.googleapis.com/chrome-for-testing-public/${CHROME}/linux64/chrome-linux64.zip" \
    && echo "${CHROME_SHA256}  /tmp/chrome.zip" | sha256sum -c - \
    && unzip -q /tmp/chrome.zip -d /opt && mv /opt/chrome-linux64 /opt/chrome && rm /tmp/chrome.zip \
    && while read -r dep; do apt-get satisfy -y --no-install-recommends "$dep"; done < /opt/chrome/deb.deps \
    && rm -rf /var/lib/apt/lists/*
# Chrome's own sandbox needs user namespaces, which the default seccomp profile of a container blocks. The browser
# opens this server's app and its report pages, nothing else.
ENV DAYLIGHT_BROWSER_NO_SANDBOX=1
COPY web/dist /app/web
# DAYLIGHT_MCP_TOKEN comes at run time (-e, or a secret), never from the image.
CMD ["daylight_server", "--port", "8080", "--cache", "/data", "--files-root", "/data", "--web", "/app/web", "--mcp", \
     "--browser", "/opt/chrome/chrome"]
