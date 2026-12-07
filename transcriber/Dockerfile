# Waveglass Transcriber in a container, for a server without a compiler or where you'd
# rather not install one. Build it from the repository's top folder:
#
#   docker build -f transcriber/Dockerfile -t waveglass-transcriber .
#   docker run -d --name waveglass-transcriber --restart unless-stopped \
#     -e NAME=my-server -p 8458:8458 -v /var/lib/waveglass-transcriber:/data waveglass-transcriber
#   docker exec waveglass-transcriber waveglass-transcriber add "Kitchen" --address your-server-name
#
# The model (large-v3-turbo, 1.6 GB; MODEL=small and so on to change it) is downloaded into
# /data on first start and kept there, with the certificate and the Station list.

FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends build-essential cmake git ca-certificates libssl-dev \
 && rm -r -f /var/lib/apt/lists/*
WORKDIR /src
RUN git clone -q --depth 1 --branch v1.9.6 https://github.com/ggml-org/whisper.cpp
COPY src/json.c src/json.h src/
COPY transcriber/ transcriber/
RUN make -C transcriber WHISPER=/src/whisper.cpp

FROM debian:bookworm-slim
RUN apt-get update && apt-get install -y --no-install-recommends libssl3 libgomp1 curl ca-certificates \
 && rm -r -f /var/lib/apt/lists/*
COPY --from=build /src/transcriber/build/waveglass-transcriber /usr/local/bin/
ENV WGT_DIR=/data MODEL=large-v3-turbo
VOLUME /data
EXPOSE 8458
COPY transcriber/docker-start.sh /usr/local/bin/
CMD ["docker-start.sh"]
