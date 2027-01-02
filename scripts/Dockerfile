# The Linux that build_and_test.sh runs in where the toolchain cannot run, such as on a Mac
FROM ubuntu:24.04
RUN apt-get update \
    && apt-get install -y --no-install-recommends ca-certificates curl gcc git libc6-dev openssl python3 xz-utils \
    && rm -rf /var/lib/apt/lists/* \
    && mkdir -m 1777 /cache
# The checkout is mounted, and can belong to another user
RUN git config --system --add safe.directory '*'
# Not in the checkout: a folder of a Mac takes no Unix sockets, and the tests need them
ENV HARMONY_PLUGINS_CACHE=/cache WORK=/cache/host_tests HOME=/tmp
