FROM debian:13
RUN apt-get update && apt-get install -y --no-install-recommends \
	bc bison cpio flex gcc libc6-dev libelf-dev libssl-dev make perl python3 xz-utils \
	&& rm -rf /var/lib/apt/lists/*
ADD --checksum=sha256:d11c81147c62c5e79497a5b21c53e157cc76ffca768b677f52d8433664896536 \
	https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.18.71.tar.xz /linux.tar.xz
RUN mkdir /linux && tar -xf /linux.tar.xz -C /linux --strip-components=1 && rm /linux.tar.xz
