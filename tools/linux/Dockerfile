# A Linux machine to build and test wika on: the sources are mounted at /wika (or copied there).
#   docker build -t wika-linux tools/linux                      (this machine's arch; --platform linux/amd64 for x86_64)
#   docker run --rm -v "$PWD":/wika -w /wika wika-linux python3 build.py test
FROM ubuntu:24.04
ARG NODE=26.8.1
RUN apt-get update && apt-get install -y --no-install-recommends \
      clang-18 libc++-18-dev libc++abi-18-dev lld-18 llvm-18 python3 libcurl4-openssl-dev ca-certificates git curl xz-utils \
  && rm -rf /var/lib/apt/lists/* \
  && ln -s /usr/bin/clang++-18 /usr/local/bin/clang++ && ln -s /usr/bin/clang-18 /usr/local/bin/clang \
  && ln -s /usr/bin/llvm-objdump-18 /usr/local/bin/objdump \
  && arch=$(uname -m | sed 's/x86_64/x64/; s/aarch64/arm64/') \
  && curl -fsSL "https://nodejs.org/dist/v$NODE/node-v$NODE-linux-$arch.tar.xz" | tar -xJ -C /usr/local --strip-components=1 \
  && git config --global --add safe.directory '*'
