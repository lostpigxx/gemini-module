ARG RUST_IMAGE=rust:1-bookworm
ARG CARGO_FEATURES=full

FROM ${RUST_IMAGE} AS builder
ARG CARGO_FEATURES

RUN apt-get update && apt-get install -y --no-install-recommends cmake pkg-config \
    && rm -rf /var/lib/apt/lists/*

WORKDIR /src
COPY Cargo.toml Cargo.lock ./
COPY src ./src

RUN if [ -n "${CARGO_FEATURES}" ]; then \
      cargo build --release --locked --features "${CARGO_FEATURES}"; \
    else \
      cargo build --release --locked; \
    fi

FROM debian:bookworm-slim AS runtime

RUN apt-get update && apt-get install -y --no-install-recommends ca-certificates \
    && rm -rf /var/lib/apt/lists/* \
    && useradd --system --uid 10001 --create-home --shell /usr/sbin/nologin syncer \
    && mkdir -p /var/lib/crdt-syncer \
    && chown syncer:syncer /var/lib/crdt-syncer

COPY --from=builder /src/target/release/gemini-crdt-syncer /usr/local/bin/gemini-crdt-syncer

USER syncer
WORKDIR /var/lib/crdt-syncer
EXPOSE 8080 9090
ENTRYPOINT ["/usr/local/bin/gemini-crdt-syncer"]
