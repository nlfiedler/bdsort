# Linux development environment for bdsort, with both GCC and Clang so the
# code can be checked with more than one compiler.
FROM mcr.microsoft.com/devcontainers/base:trixie

RUN apt-get update \
	&& DEBIAN_FRONTEND=noninteractive apt-get install -y --no-install-recommends \
		build-essential \
		clang \
		libclang-rt-dev \
		gdb \
		valgrind \
	&& rm -rf /var/lib/apt/lists/*
