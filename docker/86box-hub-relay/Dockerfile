# Tiny standalone 86Box-hub Rendezvous + Zero-Knowledge Encrypted Relay container
# Build from repository root:
#   docker build -f docker/86box-hub-relay/Dockerfile -t 86box-hub-relay .
FROM alpine:3.20 AS build

RUN apk add --no-cache gcc musl-dev

WORKDIR /src
COPY src/include /src/src/include
COPY src/network/hub_main.c \
     src/network/net_hub_core.c \
     src/network/net_hub_crypto.c \
     src/network/net_hub_nat.c \
     src/network/net_hub_relay.c \
     /src/src/network/

RUN gcc -O2 -Wall -Wextra -I/src/src/include \
    /src/src/network/hub_main.c \
    /src/src/network/net_hub_core.c \
    /src/src/network/net_hub_crypto.c \
    /src/src/network/net_hub_nat.c \
    /src/src/network/net_hub_relay.c \
    -lpthread -ldl -o /86Box-hub

FROM alpine:3.20
RUN apk add --no-cache ca-certificates wget
COPY --from=build /86Box-hub /usr/local/bin/86Box-hub

EXPOSE 8080/tcp 8087/udp

ENTRYPOINT ["/usr/local/bin/86Box-hub"]
CMD ["--relay", "--port", "8087", "--ws-port", "8080"]
