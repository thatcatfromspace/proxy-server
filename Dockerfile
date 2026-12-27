FROM debian:bookworm-slim AS build
RUN apt-get update && apt-get install -y --no-install-recommends g++ make
WORKDIR /src
COPY Makefile main.cpp ./
COPY src src
RUN make LDFLAGS="-static-libstdc++ -static-libgcc" && strip proxy-server

FROM debian:bookworm-slim
COPY --from=build /src/proxy-server /usr/local/bin/proxy-server
USER nobody
EXPOSE 8080
ENTRYPOINT ["proxy-server"]
