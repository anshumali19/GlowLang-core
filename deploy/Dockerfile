# Multi-stage Docker build for GlowLang applications
# Stage 1: Build the GlowLang runtime and gdu package manager
FROM ubuntu:22.04 AS builder

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    gcc \
    make \
    flex \
    bison \
    libfl-dev \
    libsqlite3-dev \
    libssl-dev \
    zlib1g-dev \
    libc6-dev \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /build
COPY src/ ./src/
COPY tools/ ./tools/
COPY tests/ffi/ ./tests/ffi/
COPY Makefile ./

RUN make

# Stage 2: Runtime image
FROM ubuntu:22.04 AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends \
    ca-certificates \
    libsqlite3-0 \
    libssl3 \
    zlib1g \
    curl \
    && rm -rf /var/lib/apt/lists/*

# Keep bin/ and lib/ under /opt/glowlang so glowlang finds its standard library
# even when /app is bind-mounted by an application container.
COPY --from=builder /build/bin/glowlang /opt/glowlang/bin/glowlang
COPY --from=builder /build/bin/gdu /opt/glowlang/bin/gdu
COPY lib/ /opt/glowlang/lib/
ENV PATH="/opt/glowlang/bin:${PATH}"

RUN useradd -m -s /bin/bash glowuser
WORKDIR /app
COPY APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/ ./APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/
RUN chown -R glowuser:glowuser /app

USER glowuser

ENTRYPOINT ["glowlang"]
CMD ["run", "APPS_SOFTWARES_WEBSITES_WEBAPPS_MADE_IN_GLOWLANG/softwares/systems-and-ml/hello.glow"]

EXPOSE 8080
