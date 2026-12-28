# Multi-stage Dockerfile for openGauss-QVM (ASPLOS '27 Artifact Evaluation)
# Base: openEuler 22.03 LTS-SP3 (x86_64) matching official openGauss 5.0.2 binarylibs_2203

ARG BINARYLIBS_URL="https://opengauss.obs.cn-south-1.myhuaweicloud.com/5.0.2/binarylibs_2203/openGauss-third_party_binarylibs_openEuler_2203_x86_64.tar.gz"
ARG TPCH_KIT_URL="https://github.com/gregrahn/tpch-kit/archive/refs/heads/master.tar.gz"

# =============================================================================
# Stage 1: Build openGauss-QVM + official TPC-H dbgen from source
# =============================================================================
FROM openeuler/openeuler:22.03-lts-sp3 AS builder

ARG BINARYLIBS_URL
ARG TPCH_KIT_URL
ARG BUILD_JOBS="4"

RUN dnf --disablerepo='*' --enablerepo=OS,everything --allowerasing install -y \
        gcc gcc-c++ make cmake flex bison patch git curl tar gzip bzip2 xz \
        which findutils diffutils dos2unix perl python3 \
        readline-devel zlib-devel libaio-devel openssl-devel ncurses-devel \
        pam-devel libffi-devel numactl-devel libtool libtool-ltdl \
        autoconf automake && \
    dnf clean all && \
    if [ ! -e /usr/bin/python ]; then ln -s /usr/bin/python3 /usr/bin/python; fi

# Download and extract openGauss 5.0.2 third-party binarylibs (cached layer)
RUN mkdir -p /opt/binarylibs && \
    curl -fsSL --retry 3 "${BINARYLIBS_URL}" \
        | tar -xz --strip-components=1 -C /opt/binarylibs && \
    test -d /opt/binarylibs/buildtools

# Build deterministic TPC-H dbgen utility (cached layer, ~200 KB binary)
RUN mkdir -p /tmp/tpch-kit /usr/local/share/tpch && \
    curl -fsSL --retry 3 "${TPCH_KIT_URL}" \
        | tar -xz --strip-components=1 -C /tmp/tpch-kit && \
    make -C /tmp/tpch-kit/dbgen -j"${BUILD_JOBS}" MACHINE=LINUX DATABASE=POSTGRESQL && \
    install -m 755 /tmp/tpch-kit/dbgen/dbgen /usr/local/bin/dbgen && \
    install -m 644 /tmp/tpch-kit/dbgen/dists.dss /usr/local/share/tpch/dists.dss && \
    rm -rf /tmp/tpch-kit

WORKDIR /src/opengauss-qvm

# Copy only openGauss source tree (excluding artifact/ and README.md) so AE script edits keep C++ build cache intact
COPY GNUmakefile.in Makefile CMakeLists.txt aclocal.m4 configure configure.in build.sh config.sh \
     escan.txt distribute_errmsg.txt distribute_escan.txt dependency.xml COPYRIGHT License ./
COPY src/ ./src/
COPY config/ ./config/
COPY contrib/ ./contrib/
COPY doc/ ./doc/
COPY build/ ./build/
COPY cmake/ ./cmake/
COPY simpleInstall/ ./simpleInstall/

# Configure, build, and install openGauss-QVM into /usr/local/opengauss
RUN set -euxo pipefail; \
    GCC_DIR=$(ls -d /opt/binarylibs/buildtools/gcc* | head -n 1); \
    GCC_BASE=$(basename "$GCC_DIR"); \
    GCC_SHORT="${GCC_BASE#gcc}"; \
    GCC_VER="${GCC_SHORT}.0"; \
    echo "Using binarylibs GCC: ${GCC_DIR} (version ${GCC_VER})"; \
    test -x "${GCC_DIR}/gcc/bin/g++"; \
    export CC="${GCC_DIR}/gcc/bin/gcc"; \
    export CXX="${GCC_DIR}/gcc/bin/g++"; \
    export PATH="${GCC_DIR}/gcc/bin:${PATH}"; \
    export LD_LIBRARY_PATH="${GCC_DIR}/gcc/lib64:${GCC_DIR}/isl/lib:${GCC_DIR}/mpc/lib:${GCC_DIR}/mpfr/lib:${GCC_DIR}/gmp/lib:${LD_LIBRARY_PATH:-}"; \
    export JAVA_HOME="/opt/binarylibs/kernel/platform/huaweijdk8/x86_64/jdk"; \
    chmod 755 configure; \
    ./configure \
        --gcc-version="${GCC_VER}" \
        --prefix=/usr/local/opengauss \
        --3rd=/opt/binarylibs \
        --enable-thread-safety \
        --with-readline \
        --without-zlib \
        CPPFLAGS="-DOPENEULER_MAJOR" \
        CFLAGS="-O2 -DOPENEULER_MAJOR" \
        CC=g++; \
    make -j"${BUILD_JOBS}"; \
    INSTALL_JOBS=$(( BUILD_JOBS > 8 ? 8 : BUILD_JOBS )); \
    make install -j"${INSTALL_JOBS}" || make install -j"${INSTALL_JOBS}"; \
    cp -a "${GCC_DIR}/gcc/lib64"/libstdc++.so* /usr/local/opengauss/lib/ || true; \
    cp -a "${GCC_DIR}/gcc/lib64"/libgcc_s.so* /usr/local/opengauss/lib/ || true; \
    cp -a "${GCC_DIR}/gcc/lib64"/libgomp.so* /usr/local/opengauss/lib/ || true; \
    chmod 444 /usr/local/opengauss/bin/cluster_guc.conf || true; \
    dos2unix /usr/local/opengauss/bin/cluster_guc.conf >/dev/null 2>&1 || true; \
    LD_LIBRARY_PATH="/usr/local/opengauss/lib:/usr/local/opengauss/lib/postgresql" \
        /usr/local/opengauss/bin/gaussdb -V

# =============================================================================
# Stage 2: Minimal runtime image for openGauss-QVM + TPC-H dbgen
# =============================================================================
FROM openeuler/openeuler:22.03-lts-sp3 AS runtime

LABEL org.opencontainers.image.source="https://github.com/lausannel/opengauss-qvm" \
      org.opencontainers.image.description="openGauss 5.0.2 with QVM (Query Memory Virtualization) for ASPLOS '27 Artifact Evaluation"

RUN dnf --disablerepo='*' --enablerepo=OS,everything --allowerasing install -y \
        libaio numactl-libs readline ncurses-libs bzip2 xz \
        procps-ng util-linux shadow-utils findutils which \
        python3 sed && \
    dnf clean all && \
    groupadd -g 1000 omm && \
    useradd -u 1000 -g omm -m -s /bin/bash omm && \
    mkdir -p /var/lib/opengauss/data /var/run/opengauss /usr/local/opengauss /tmp/gausslog && \
    chown -R omm:omm /var/lib/opengauss /var/run/opengauss /usr/local/opengauss /tmp/gausslog

COPY --from=builder --chown=omm:omm /usr/local/opengauss /usr/local/opengauss
COPY --from=builder /usr/local/bin/dbgen /usr/local/bin/dbgen
COPY --from=builder /usr/local/share/tpch /usr/local/share/tpch
COPY artifact/docker-entrypoint.sh /usr/local/bin/docker-entrypoint.sh
RUN chmod 755 /usr/local/bin/docker-entrypoint.sh

ENV GAUSSHOME=/usr/local/opengauss \
    PATH=/usr/local/opengauss/bin:/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin \
    LD_LIBRARY_PATH=/usr/local/opengauss/lib:/usr/local/opengauss/lib/postgresql \
    PGDATA=/var/lib/opengauss/data \
    GAUSSLOG=/tmp/gausslog \
    LANG=C.utf8 \
    LC_ALL=C.utf8

# Strict build-time verification: fail immediately if any shared library is missing
RUN set -eux; \
    for bin in gaussdb gsql gs_initdb gs_ctl; do \
        deps="$(ldd "/usr/local/opengauss/bin/$bin")"; \
        if printf '%s\n' "$deps" | grep -qi "not found"; then \
            printf 'Missing shared library for %s:\n%s\n' "$bin" "$deps" >&2; \
            exit 1; \
        fi; \
    done; \
    gaussdb -V; \
    gsql -V; \
    gs_initdb -V; \
    gs_ctl -V; \
    test -x /usr/local/bin/dbgen && test -f /usr/local/share/tpch/dists.dss

VOLUME ["/var/lib/opengauss/data"]
EXPOSE 5432

ENTRYPOINT ["/usr/local/bin/docker-entrypoint.sh"]
CMD ["gaussdb"]
