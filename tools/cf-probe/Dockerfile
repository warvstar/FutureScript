# syntax=docker/dockerfile:1
# Cross-compiled on the build machine (no emulation needed on an arm64 Mac), run as linux/amd64.
FROM --platform=$BUILDPLATFORM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends gcc-x86-64-linux-gnu libc6-dev-amd64-cross \
  && rm -rf /var/lib/apt/lists/*
COPY probe.c /src/
RUN x86_64-linux-gnu-gcc -O2 -Wall -static -o /probe /src/probe.c

FROM scratch
COPY --from=build /probe /probe
EXPOSE 8080
CMD ["/probe"]
