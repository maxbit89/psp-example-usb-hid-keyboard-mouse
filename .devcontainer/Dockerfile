# PSP Hello World - Dev Container build environment
#
# Based on the official PSPDEV SDK image, which already contains the
# complete PSP toolchain (psp-gcc) and pspsdk (headers, libraries and
# build tools like psp-config, mksfoex, pack-pbp) pre-installed under
# /usr/local/pspdev.
#
#   - Image docs:   https://pspdev.github.io/installation/docker.html
#   - PSPDEV SDK:   https://github.com/pspdev/pspsdk
FROM pspdev/pspdev:latest

# Create a non-root user for the VS Code remote session.
# UID/GID 1000 match the default first user on most Linux hosts, so
# files on the bind-mounted workspace are owned by this user.
# -S (system user) defaults the shell to /sbin/nologin on Alpine, which
# stops VS Code from opening a terminal, so set bash explicitly.
RUN addgroup -S -g 1000 vscode && \
    adduser -S -u 1000 -G vscode -h /home/vscode -s /bin/bash vscode

WORKDIR /workspace
